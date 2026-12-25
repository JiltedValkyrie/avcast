/*
   AVCast: 2000s Dreamcast Media Player (Saira Bold + Audio Lab)

   dcv_player.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, SH4DER-PVR, HACC, Audio Lab
*/

/** \file    dcv_player.c
    \brief   2000s-style glass AVCast Media Player with Saira Bold 20px font,
             interactive transport controls (Stop/Play/Pause/RW/FF/Prev/Next/Vol/Audio),
             playlist panel, timeline scrubber, fullscreen mini-HUD, 44.1 kHz AICA
             streaming, and live Audio Lab Stereo / Pro Logic II / Binaural HP output.

    Zero forbidden calls: no sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#include "sh4der_mpeg2.h"
#include "dcv_audio.h"
#include "dcv_ui_skin.h"

#include <kos.h>
#include <dc/cdrom.h>
#include <dc/fs_iso9660.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/sound/stream.h>
#include <dc/sq.h>
#include <arch/timer.h>
#include <stdio.h>
#include <stdint.h>

#include "sh4der_pvrx.h"
#include "sh4der_sqsend.h"
#ifdef DCV_FLYCAST_TEST
#define SH4DER_FAULT_EXIT_SCREEN 0
#else
#define SH4DER_FAULT_EXIT_SCREEN 1
#endif
#define SH4DER_FAULT_IMPL
#include "sh4der_fault.h"
#include "hacc/ui/saira_bold_20.h"

#ifdef DCV_FLYCAST_TEST
KOS_INIT_FLAGS(INIT_DEFAULT & ~INIT_CDROM);
#else
KOS_INIT_FLAGS((INIT_DEFAULT & ~INIT_CDROM) | INIT_NO_DCLOAD | INIT_QUIET);
#endif

#define SCR_W           640.0f
#define SCR_H           480.0f
#define VBUF_BYTES      (512u * 1024u)
#define OPB_OVERFLOW    3

#define SAIRA_BYTES     (HACC_SAIRA20_ATLAS_W * HACC_SAIRA20_ATLAS_H * 2u)
#define BG_BYTES        (DCV_UI_BG_W * DCV_UI_BG_H * 2u)
#define ICONS_BYTES     (DCV_UI_ICONS_W * DCV_UI_ICONS_H * 2u)

#define WAV_BUF_BYTES   32768u
#define WAV_CACHE_BYTES 65536u /* 64 KB (~35 ms/read, well under AICA buffer) */
#define QUIT_MASK       (CONT_START | CONT_A | CONT_B | CONT_X | CONT_Y)

/* Optional look-ahead ring buffer tuning (see include/sh4der_mpeg2.h).
   Set DCV_RING_ENABLE to 0 to disable Main-RAM overflow buffering (VRAM ring stays active). */
#define DCV_RING_ENABLE      1
#define DCV_RING_RAM_RESERVE (3u * 1024u * 1024u)
#define DCV_RING_RAM_CAP     (6u * 1024u * 1024u)
#define DCV_RING_PREROLL_PCT 35u
#define DCV_RING_AHEAD_US    14000u

/* Icon indices in dcv_ui_icons_4444 (8x2 grid of 32x32 cells) */
enum {
    IC_STOP = 0, IC_PLAY, IC_PAUSE, IC_RW, IC_FF, IC_PREV, IC_NEXT, IC_FULL,
    IC_MODE, IC_CONFIG, IC_EXIT, IC_LOGO, IC_THUMB, IC_ARROW_L, IC_ARROW_R, IC_PLAY_SM
};

/* Interactive UI rows (Playlist is display-only; use LT/RT or Prev/Next) */
enum {
    ROW_TRANSPORT = 0,
    ROW_ACTIONS   = 1,
    ROW_COUNT     = 2
};

/* Transport button indices (ROW_TRANSPORT) */
enum {
    TB_STOP = 0, TB_PLAY, TB_PAUSE, TB_RW, TB_FF, TB_PREV, TB_NEXT, TB_VOL, TB_AUDIO,
    TB_COUNT
};

/* Action button indices (ROW_ACTIONS) */
enum {
    AB_FULL = 0, AB_MODE, AB_CONFIG, AB_EXIT,
    AB_COUNT
};

static sh4der_mpeg2_dec_t      g_dec;
static sh4der_mpeg2_pvr_t      g_pvr;
static sh4der_mpeg2_ring_t     g_ring;
static sh4der_mpeg2_playlist_t g_pl;
static sh4der_mpeg2_frame_t    g_frame;
static int32_t                 g_cur_slot = -1;
static dcv_audio_dsp_t         g_audio_dsp;

static uint16_t       g_saira_ram[HACC_SAIRA20_ATLAS_W * HACC_SAIRA20_ATLAS_H] __attribute__((aligned(32)));
static pvr_ptr_t      g_saira_vram;
static pvr_ptr_t      g_bg_vram;
static pvr_ptr_t      g_icons_vram;

static pvr_poly_hdr_t g_hdr_bg_op;
static pvr_poly_hdr_t g_hdr_rect_tr;
static pvr_poly_hdr_t g_hdr_icons_tr;
static pvr_poly_hdr_t g_hdr_saira_tr;

/* AICA WAV streaming state */
static FILE            *g_wav_fp;
static uint32_t         g_wav_data_off;
static uint32_t         g_wav_data_size;
static uint32_t         g_wav_rate;
static uint32_t         g_wav_ch;
static snd_stream_hnd_t g_snd_hnd = SND_STREAM_INVALID;
static uint8_t          g_wav_buf[WAV_BUF_BYTES] __attribute__((aligned(32)));
static uint8_t          g_wav_cache[WAV_CACHE_BYTES] __attribute__((aligned(32)));
static size_t           g_wav_cache_pos;
static size_t           g_wav_cache_len;
static uint32_t         g_wav_bytes_left;
static uint64_t         g_wav_played_bytes;
static uint32_t         g_vid_frame_base;
static uint64_t         g_vid_time_base_us;
static uint64_t         g_wav_played_base;
static uint64_t         g_pause_start_us;
static int              g_audio_paused;
static int              g_pvr_in_flight;
static int              g_audio_active;
static int              g_volume = 220;
static sh4der_fault_crumbs_t g_fault_crumbs;
static int              g_boot_row = 0;

static inline void pvr_sync_if_busy(void) {
    if (g_pvr_in_flight) {
        sh4der_pvrx_wait_idle();
        g_pvr_in_flight = 0;
    }
}

/* Pre-PVR direct framebuffer boot console (visible even if pvr_init hangs). */
static void boot_vram_clear(uint16_t rgb565) {
    uint32_t i;
    const uint32_t total = 640u * 480u;
    for (i = 0u; i < total; i++) {
        vram_s[i] = rgb565;
    }
    g_boot_row = 0;
}

static void boot_log_vram(const char *msg) {
    bfont_set_encoding(BFONT_CODE_ISO8859_1);
    bfont_draw_str(vram_s + (uint32_t)(24 + g_boot_row * 26) * 640u + 24u,
                   640, 1, (char *)msg);
    g_boot_row++;
    if (g_boot_row >= 16) {
        g_boot_row = 0;
    }
    printf("dcv: %s\n", msg);
    fflush(stdout);
    sh4der_fault_beat(&g_fault_crumbs);
}

static void boot_halt_vram(const char *err) {
    boot_log_vram(err);
    boot_log_vram("HALTED - press START+A+B+X+Y to exit");
    for (;;) {
        maple_device_t *cont = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
        if (cont) {
            cont_state_t *st = (cont_state_t *)maple_dev_status(cont);
            if (st && (st->buttons & QUIT_MASK) == QUIT_MASK) {
                break;
            }
        }
        sh4der_fault_beat(&g_fault_crumbs);
        thd_sleep(50);
    }
}

static const char *mode_name(sh4der_mpeg2_mode_t m) {
    switch (m) {
    case SH4DER_MPEG2_MODE_HYBRID_HACC:      return "Hybrid HACC";
    case SH4DER_MPEG2_MODE_HYBRID_HACC_POST: return "HACC+POST";
    default:                                 return "SH-4 YUV";
    }
}

static const char *loop_name(sh4der_mpeg2_loop_t l) {
    switch (l) {
    case SH4DER_MPEG2_LOOP_ONE: return "Loop One";
    case SH4DER_MPEG2_LOOP_ALL: return "Loop All";
    default:                    return "Loop None";
    }
}

static const char *audio_short_name(al_output_mode_t m) {
    switch (m) {
    case AL_OUTPUT_PLII_RECEIVER:       return "Pro Logic II";
    case AL_OUTPUT_HEADPHONES_BINAURAL: return "Binaural HP";
    default:                            return "Stereo";
    }
}

/* ======================================================================== */
/* Saira Bold 20px font & 2000s glossy UI helpers                           */
/* ======================================================================== */

static void upload_ui_textures(void) {
    uint32_t i;


    for (i = 0u; i < HACC_SAIRA20_PACKED_LEN; i++) {
        const uint8_t b = hacc_saira20_a4[i];
        const uint16_t a0 = (uint16_t)(b & 0x0fu);
        const uint16_t a1 = (uint16_t)((b >> 4) & 0x0fu);
        g_saira_ram[i * 2u]      = (uint16_t)((a0 << 12) | 0x0fffu);
        g_saira_ram[i * 2u + 1u] = (uint16_t)((a1 << 12) | 0x0fffu);
    }

    pvr_txr_load(g_saira_ram, g_saira_vram, SAIRA_BYTES);
    pvr_txr_load(dcv_ui_bg_565, g_bg_vram, BG_BYTES);
    pvr_txr_load(dcv_ui_icons_4444, g_icons_vram, ICONS_BYTES);
}

static void init_ui_headers(void) {
    pvr_poly_cxt_t cxt;

    pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY,
                     PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED,
                     (int)DCV_UI_BG_W, (int)DCV_UI_BG_H,
                     g_bg_vram, PVR_FILTER_BILINEAR);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.txr.env = PVR_TXRENV_REPLACE;
    cxt.txr.uv_clamp = PVR_UVCLAMP_UV;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    pvr_poly_compile(&g_hdr_bg_op, &cxt);

    pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.alpha = PVR_ALPHA_ENABLE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.blend.src = PVR_BLEND_SRCALPHA;
    cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
    pvr_poly_compile(&g_hdr_rect_tr, &cxt);

    pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY,
                     PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_NONTWIDDLED,
                     (int)DCV_UI_ICONS_W, (int)DCV_UI_ICONS_H,
                     g_icons_vram, PVR_FILTER_BILINEAR);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.alpha = PVR_ALPHA_ENABLE;
    cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
    cxt.txr.env = PVR_TXRENV_MODULATE;
    cxt.txr.uv_clamp = PVR_UVCLAMP_UV;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.blend.src = PVR_BLEND_SRCALPHA;
    cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
    pvr_poly_compile(&g_hdr_icons_tr, &cxt);

    pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY,
                     PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_NONTWIDDLED,
                     (int)HACC_SAIRA20_ATLAS_W, (int)HACC_SAIRA20_ATLAS_H,
                     g_saira_vram, PVR_FILTER_BILINEAR);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.alpha = PVR_ALPHA_ENABLE;
    cxt.txr.alpha = PVR_TXRALPHA_ENABLE;
    cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
    cxt.txr.uv_clamp = PVR_UVCLAMP_UV;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.blend.src = PVR_BLEND_SRCALPHA;
    cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
    pvr_poly_compile(&g_hdr_saira_tr, &cxt);
}

static inline void draw_rect(float x0, float y0, float x1, float y1, float z, uint32_t col) {
    hacc_sq_rect(&g_hdr_rect_tr, x0, y0, x1, y1, z, 0.0f, 0.0f, 1.0f, 1.0f, col, col);
}

static void draw_glass_panel(float x0, float y0, float x1, float y1, float z,
                             uint32_t fill, uint32_t border, int gloss) {
    draw_rect(x0 - 1.0f, y0 - 1.0f, x1 + 1.0f, y1 + 1.0f, z, border);
    draw_rect(x0, y0, x1, y1, z + 0.05f, fill);
    if (gloss) {
        float mid = y0 + (y1 - y0) * 0.45f;
        draw_rect(x0 + 1.0f, y0 + 1.0f, x1 - 1.0f, mid, z + 0.08f, 0x26c8e8ffu);
    }
}

static void draw_glass_button(float x0, float y0, float x1, float y1, float z, int focused) {
    if (focused) {
        draw_rect(x0 - 3.0f, y0 - 3.0f, x1 + 3.0f, y1 + 3.0f, z, 0x8060d0ffu);
        draw_glass_panel(x0, y0, x1, y1, z + 0.05f, 0xe02a78e8u, 0xffdaf6ffu, 1);
    } else {
        draw_glass_panel(x0, y0, x1, y1, z + 0.05f, 0xb8184098u, 0xb08ec2f8u, 1);
    }
}

static void draw_icon(int id, float cx, float cy, float size, float z, uint32_t col) {
    const float inv_w = shz_invf_fsrra((float)DCV_UI_ICONS_W);
    const float inv_h = shz_invf_fsrra((float)DCV_UI_ICONS_H);
    const float u0 = (float)((id & 7) * 32) * inv_w;
    const float v0 = (float)((id >> 3) * 32) * inv_h;
    const float hs = size * 0.5f;

    hacc_sq_rect(&g_hdr_icons_tr, cx - hs, cy - hs, cx + hs, cy + hs, z,
                 u0, v0, u0 + 32.0f * inv_w, v0 + 32.0f * inv_h, col, col);
}

static float saira_measure(const char *s, float scale) {
    float w = 0.0f;
    while (*s != '\0') {
        const uint32_t ch = (uint32_t)(uint8_t)(*s++);
        if (ch >= HACC_SAIRA20_FIRST_CH && ch <= HACC_SAIRA20_LAST_CH) {
            w += (float)hacc_saira20_glyphs[ch - HACC_SAIRA20_FIRST_CH].xadv * scale;
        }
    }
    return w;
}

static void draw_saira_pass(float x, float y, float z, float scale, uint32_t col, const char *s) {
    const float inv_w = shz_invf_fsrra((float)HACC_SAIRA20_ATLAS_W);
    const float inv_h = shz_invf_fsrra((float)HACC_SAIRA20_ATLAS_H);
    const char *p = s;
    int has_drawable = 0;
    float cx = x;
    uint32_t sq;

    while (*p != '\0') {
        const uint32_t ch = (uint32_t)(uint8_t)(*p++);
        if (ch >= HACC_SAIRA20_FIRST_CH && ch <= HACC_SAIRA20_LAST_CH) {
            const hacc_glyph_t *g = &hacc_saira20_glyphs[ch - HACC_SAIRA20_FIRST_CH];
            if (g->w > 0u && g->h > 0u) {
                has_drawable = 1;
                break;
            }
        }
    }
    if (!has_drawable) {
        return;
    }

    sq = sh4der_sqsend_begin();
    sq = sh4der_sqsend_hdr(sq, &g_hdr_saira_tr);
    while (*s != '\0') {
        const uint32_t ch = (uint32_t)(uint8_t)(*s++);
        if (ch >= HACC_SAIRA20_FIRST_CH && ch <= HACC_SAIRA20_LAST_CH) {
            const hacc_glyph_t *g = &hacc_saira20_glyphs[ch - HACC_SAIRA20_FIRST_CH];
            if (g->w > 0u && g->h > 0u) {
                const float gx0 = cx + (float)g->xoff * scale;
                const float gy0 = y + (float)g->yoff * scale;
                const float gx1 = gx0 + (float)g->w * scale;
                const float gy1 = gy0 + (float)g->h * scale;
                const float u0 = (float)g->x * inv_w;
                const float v0 = (float)g->y * inv_h;
                const float u1 = (float)(g->x + g->w) * inv_w;
                const float v1 = (float)(g->y + g->h) * inv_h;

                sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX,     gx0, gy0, z, u0, v0, col);
                sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX,     gx1, gy0, z, u1, v0, col);
                sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX,     gx0, gy1, z, u0, v1, col);
                sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX_EOL, gx1, gy1, z, u1, v1, col);
            }
            cx += (float)g->xadv * scale;
        }
    }
    sh4der_sqsend_end(sq);
}

static inline void draw_saira(float x, float y, float z, float scale, uint32_t col, const char *s) {
    draw_saira_pass(x + 1.0f, y + 1.0f, z, scale, 0xa0000c22u, s);
    draw_saira_pass(x, y, z + 0.02f, scale, col, s);
}

static inline void draw_saira_plain(float x, float y, float z, float scale, uint32_t col, const char *s) {
    draw_saira_pass(x, y, z + 0.02f, scale, col, s);
}

/* ======================================================================== */
/* AICA WAV Streaming + 128 KB Read-Ahead Cache + Audio Lab Spatial DSP     */
/* ======================================================================== */

static void *wav_stream_cb(snd_stream_hnd_t hnd, int req, int *done) {
    size_t want, got = 0u;
    (void)hnd;
    if (!g_wav_fp || req <= 0) {
        *done = 0;
        return NULL;
    }
    want = (size_t)req;
    if (want > sizeof(g_wav_buf)) {
        want = sizeof(g_wav_buf);
    }
    while (got < want) {
        size_t avail = g_wav_cache_len - g_wav_cache_pos;
        if (avail == 0u) {
            size_t to_read = sizeof(g_wav_cache);
            if (g_wav_bytes_left == 0u) break;
            if ((uint32_t)to_read > g_wav_bytes_left) {
                to_read = (size_t)g_wav_bytes_left;
            }
            g_wav_cache_len = fread(g_wav_cache, 1u, to_read, g_wav_fp);
            g_wav_cache_pos = 0u;
            if (g_wav_cache_len == 0u) {
                g_wav_bytes_left = 0u;
                break;
            }
            g_wav_bytes_left -= (uint32_t)g_wav_cache_len;
            avail = g_wav_cache_len;
        }
        {
            size_t chunk = want - got;
            if (chunk > avail) chunk = avail;
            shz_memcpy(g_wav_buf + got, g_wav_cache + g_wav_cache_pos, chunk);
            g_wav_cache_pos += chunk;
            got += chunk;
        }
    }
    if (got >= 4u && g_wav_ch == 2u) {
        dcv_audio_process_i16(&g_audio_dsp, (int16_t *)(void *)g_wav_buf, got >> 2);
    }
    g_wav_played_bytes += (uint64_t)got;
    *done = (int)got;
    return (got > 0u) ? (void *)g_wav_buf : NULL;
}

static uint64_t get_audio_clock_us(void) {
    if (g_audio_paused) {
        return g_pause_start_us - g_vid_time_base_us;
    }
    if (!g_audio_active || g_wav_rate == 0u || g_wav_ch == 0u) {
        return timer_us_gettime64() - g_vid_time_base_us;
    }
    {
        const uint64_t delta_b = (g_wav_played_bytes >= g_wav_played_base)
                                     ? (g_wav_played_bytes - g_wav_played_base)
                                     : 0ull;
        const uint64_t frames = delta_b / (uint64_t)(g_wav_ch * 2u);
        const uint64_t us = (frames * 1000000ull) / (uint64_t)g_wav_rate;
        return (us > 90000ull) ? (us - 90000ull) : 0ull;
    }
}

static void audio_pause(void) {
    if (g_audio_active && !g_audio_paused && g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_stop(g_snd_hnd);
        g_audio_paused = 1;
    }
}

static void audio_resume(void) {
    if (g_audio_active && g_audio_paused && g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_volume(g_snd_hnd, g_volume);
        snd_stream_start(g_snd_hnd, (int)g_wav_rate, (g_wav_ch == 2u) ? 1 : 0);
        g_audio_paused = 0;
    }
}

static void set_paused(int *paused_var, int want, uint64_t *next_frame_us) {
    if (*paused_var == want) return;
    if (want) {
        *paused_var = 1;
        g_pause_start_us = timer_us_gettime64();
        audio_pause();
    } else {
        uint64_t now = timer_us_gettime64();
        if (g_pause_start_us > 0ull && now > g_pause_start_us) {
            g_vid_time_base_us += (now - g_pause_start_us);
        }
        *next_frame_us = now;
        *paused_var = 0;
        audio_resume();
    }
}

static void audio_close(void) {
    if (g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_stop(g_snd_hnd);
        snd_stream_destroy(g_snd_hnd);
        g_snd_hnd = SND_STREAM_INVALID;
    }
    if (g_wav_fp) {
        fclose(g_wav_fp);
        g_wav_fp = NULL;
    }
    g_wav_cache_pos = 0u;
    g_wav_cache_len = 0u;
    g_wav_bytes_left = 0u;
    g_wav_played_bytes = 0u;
    g_wav_played_base = 0u;
    g_audio_paused = 0;
    g_audio_active = 0;
}

static uint32_t read_u32_le(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void audio_open_wav(const char *path, al_output_mode_t audio_mode) {
    uint8_t hdr[12];
    int found_fmt = 0, found_data = 0;

    audio_close();
    if (!path || path[0] == '\0') return;
    g_wav_fp = fopen(path, "rb");
    if (!g_wav_fp) return;
    setvbuf(g_wav_fp, NULL, _IONBF, 0u);
    if (fread(hdr, 1u, 12u, g_wav_fp) != 12u ||
        hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        audio_close();
        return;
    }

    for (;;) {
        uint8_t chdr[8];
        uint32_t csz;
        if (fread(chdr, 1u, 8u, g_wav_fp) != 8u) break;
        csz = read_u32_le(chdr + 4);
        if (chdr[0] == 'f' && chdr[1] == 'm' && chdr[2] == 't' && chdr[3] == ' ') {
            uint8_t fbuf[16];
            if (csz < 16u || fread(fbuf, 1u, 16u, g_wav_fp) != 16u) {
                audio_close();
                return;
            }
            g_wav_ch = (uint32_t)fbuf[2] | ((uint32_t)fbuf[3] << 8);
            g_wav_rate = read_u32_le(fbuf + 4);
            if (csz > 16u) fseek(g_wav_fp, (long)((csz - 16u + 1u) & ~1u), SEEK_CUR);
            found_fmt = 1;
        } else if (chdr[0] == 'd' && chdr[1] == 'a' && chdr[2] == 't' && chdr[3] == 'a') {
            long pos = ftell(g_wav_fp);
            g_wav_data_off = (pos > 0) ? (uint32_t)pos : 44u;
            g_wav_data_size = csz;
            found_data = 1;
            break;
        } else {
            fseek(g_wav_fp, (long)((csz + 1u) & ~1u), SEEK_CUR);
        }
    }

    if (!found_fmt || !found_data || g_wav_ch == 0u || g_wav_rate == 0u) {
        audio_close();
        return;
    }

    g_wav_cache_pos = 0u;
    g_wav_cache_len = 0u;
    g_wav_bytes_left = g_wav_data_size;
    g_wav_played_bytes = 0u;
    dcv_audio_init(&g_audio_dsp, g_wav_rate, audio_mode);
    g_snd_hnd = snd_stream_alloc(wav_stream_cb, SND_STREAM_BUFFER_MAX / 2);
    if (g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_volume(g_snd_hnd, g_volume);
        snd_stream_start(g_snd_hnd, (int)g_wav_rate, (g_wav_ch == 2u) ? 1 : 0);
        g_audio_active = 1;
        g_audio_paused = 0;
        printf("dcv: audio_open rate=%lu ch=%lu buf=%u\n",
               (unsigned long)g_wav_rate, (unsigned long)g_wav_ch,
               (unsigned)(SND_STREAM_BUFFER_MAX / 2));
        fflush(stdout);
    } else {
        printf("dcv: audio_open snd_stream_alloc failed\n");
        fflush(stdout);
    }
}

static void audio_seek_ratio(float ratio) {
    uint32_t off;
    if (!g_wav_fp || g_wav_data_size == 0u) return;
    ratio = shz_clampf(ratio, 0.0f, 1.0f);
    off = (uint32_t)(ratio * (float)g_wav_data_size) & ~3u;
    fseek(g_wav_fp, (long)(g_wav_data_off + off), SEEK_SET);
    g_wav_cache_pos = 0u;
    g_wav_cache_len = 0u;
    g_wav_bytes_left = (off < g_wav_data_size) ? (g_wav_data_size - off) : 0u;
    g_wav_played_bytes = (uint64_t)off;
    g_wav_played_base = (uint64_t)off;
    dcv_audio_reset(&g_audio_dsp);
}

static int open_playlist_entry(uint32_t idx, sh4der_mpeg2_mode_t mode,
                               al_output_mode_t audio_mode, int *has_frame) {
    const sh4der_mpeg2_entry_t *e;
    bool gpu_b = (mode != SH4DER_MPEG2_MODE_SH4_YUV);

    if (g_pl.count == 0u || idx >= g_pl.count) {
        *has_frame = 0;
        return -1;
    }
    e = &g_pl.items[idx];

    audio_close();
    sh4der_mpeg2_ring_release(&g_ring, g_cur_slot);
    g_cur_slot = -1;
    sh4der_mpeg2_ring_reset(&g_ring);
    if (g_pvr.initialized) {
        sh4der_mpeg2_pvr_ring_reset(&g_pvr);
    }
    if (sh4der_mpeg2_open_file(&g_dec, e->m2v_path) != 0) {
        printf("dcv: open_entry failed m2v=%s\n", e->m2v_path);
        fflush(stdout);
        *has_frame = 0;
        return -1;
    }
    if (sh4der_mpeg2_decode_next(&g_dec, gpu_b, &g_frame) <= 0) {
        printf("dcv: open_entry first decode failed m2v=%s\n", e->m2v_path);
        fflush(stdout);
        sh4der_mpeg2_close(&g_dec);
        *has_frame = 0;
        return -1;
    }
    if (g_pvr.initialized && (g_pvr.video_w != g_frame.width || g_pvr.video_h != g_frame.height)) {
        pvr_sync_if_busy();
        sh4der_mpeg2_pvr_free(&g_pvr);
    }
    if (!g_pvr.initialized && sh4der_mpeg2_pvr_init(&g_pvr, g_frame.width, g_frame.height) != 0) {
        printf("dcv: open_entry pvr_init failed %lux%lu\n",
               (unsigned long)g_frame.width, (unsigned long)g_frame.height);
        fflush(stdout);
        sh4der_mpeg2_close(&g_dec);
        *has_frame = 0;
        return -1;
    }
    sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_dec, &g_frame);

    /* Brief VRAM-first pre-roll before starting AICA audio. */
    {
        const uint64_t pt0 = timer_us_gettime64();
        sh4der_fault_beat(&g_fault_crumbs);
        if (!gpu_b) {
            sh4der_mpeg2_frame_t tmp;
            while (sh4der_mpeg2_pvr_ring_has_space(&g_pvr) &&
                   (timer_us_gettime64() - pt0) < 350000ull) {
                if (sh4der_mpeg2_decode_next(&g_dec, false, &tmp) <= 0) break;
                sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &tmp);
            }
        } else if (g_ring.enabled) {
            sh4der_mpeg2_ring_preroll(&g_ring, &g_dec, true, 350000u);
        }
        sh4der_fault_beat(&g_fault_crumbs);
    }

    audio_open_wav(e->wav_path, audio_mode);
    g_wav_played_base = g_wav_played_bytes;
    g_vid_frame_base = g_frame.frame_index;
    g_vid_time_base_us = timer_us_gettime64();
    g_pause_start_us = g_vid_time_base_us;
    *has_frame = 1;
    printf("dcv: open_entry ok idx=%lu %lux%lu fps=%lu\n",
           (unsigned long)idx, (unsigned long)g_frame.width,
           (unsigned long)g_frame.height, (unsigned long)(g_dec.fps + 0.5f));
    fflush(stdout);
    return 0;
}

static void seek_delta_pct(float delta_ratio, sh4der_mpeg2_mode_t mode, int *has_frame, int paused) {
    float cur_ratio = 0.0f;
    float new_ratio;
    bool gpu_b = (mode != SH4DER_MPEG2_MODE_SH4_YUV);
    if (g_dec.file_size == 0u) return;
    cur_ratio = (float)sh4der_mpeg2_tell_byte(&g_dec) * shz_invf_fsrra((float)g_dec.file_size);
    if (*has_frame && g_frame.stream_byte_off > 0u) {
        cur_ratio = (float)g_frame.stream_byte_off * shz_invf_fsrra((float)g_dec.file_size);
    }
    new_ratio = shz_clampf(cur_ratio + delta_ratio, 0.0f, 0.99f);
    sh4der_mpeg2_ring_release(&g_ring, g_cur_slot);
    g_cur_slot = -1;
    sh4der_mpeg2_ring_reset(&g_ring);
    if (g_pvr.initialized) {
        sh4der_mpeg2_pvr_ring_reset(&g_pvr);
    }
    sh4der_mpeg2_seek_byte(&g_dec, (uint64_t)(new_ratio * (float)g_dec.file_size));
    audio_seek_ratio(new_ratio);
    {
        const sh4der_mpeg2_entry_t *e = (g_pl.count > 0u) ? &g_pl.items[0] : NULL;
        const float fps = (g_dec.fps > 1.0f) ? g_dec.fps : 25.0f;
        const uint32_t dur_s = e ? e->duration_sec : 213u;
        const uint32_t seek_frames = (uint32_t)(new_ratio * (float)dur_s * fps);
        g_dec.display_index = seek_frames;
        g_vid_frame_base = seek_frames;
        g_vid_time_base_us = timer_us_gettime64();
        g_pause_start_us = g_vid_time_base_us;
    }
    if (sh4der_mpeg2_decode_next(&g_dec, gpu_b, &g_frame) > 0) {
        sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_dec, &g_frame);
        g_vid_frame_base = g_frame.frame_index;
        *has_frame = 1;
    }
    if (paused) {
        audio_pause();
    }
}

/* ======================================================================== */
/* Rendering: 2000s Glass Main Player & Fullscreen Mini-HUD                 */
/* ======================================================================== */

static float get_play_ratio(int has_frame) {
    if (g_dec.file_size == 0u) return 0.0f;
    if (has_frame && g_frame.stream_byte_off > 0u) {
        return shz_clampf((float)g_frame.stream_byte_off * shz_invf_fsrra((float)g_dec.file_size),
                          0.0f, 1.0f);
    }
    return shz_clampf((float)sh4der_mpeg2_tell_byte(&g_dec) * shz_invf_fsrra((float)g_dec.file_size),
                      0.0f, 1.0f);
}

static float get_buf_ratio(uint32_t cur_idx, int has_frame, float play_ratio) {
    const sh4der_mpeg2_entry_t *e = &g_pl.items[cur_idx];
    const uint32_t queued = sh4der_mpeg2_pvr_ring_queued(&g_pvr) + sh4der_mpeg2_ring_queued(&g_ring);
    const size_t bs_unread = (g_dec.bs_len > g_dec.bs_pos) ? (g_dec.bs_len - g_dec.bs_pos) : 0u;
    float buf_r = play_ratio;

    if (!has_frame) {
        return play_ratio;
    }
    if (g_ring.eof || g_dec.eof) {
        return 1.0f;
    }
    if (queued > 0u && e->duration_sec > 0u) {
        const float fps = (g_dec.fps > 1.0f) ? g_dec.fps : (float)(e->fps ? e->fps : 25u);
        const float total_frames = (float)e->duration_sec * fps;
        buf_r += (float)queued * shz_invf_fsrra(total_frames);
    }
    if (bs_unread > 0u && g_dec.file_size > 0u) {
        buf_r += (float)bs_unread * shz_invf_fsrra((float)g_dec.file_size);
    }
    return shz_clampf(buf_r, play_ratio, 1.0f);
}

static void render_main_ui(uint32_t cur_idx, uint32_t sel_idx, int row, int col,
                           int captured, sh4der_mpeg2_mode_t mode,
                           al_output_mode_t audio_mode, sh4der_mpeg2_loop_t loop_mode,
                           int paused, int has_frame, float disp_fps, float avg_dec_ms,
                           uint8_t cur_q,
                           const float mode_fps[SH4DER_MPEG2_MODE_COUNT]) {
    static const float tb_x0[TB_COUNT] = { 22, 76, 142, 202, 258, 314, 364, 416, 486 };
    static const float tb_x1[TB_COUNT] = { 70, 136, 196, 252, 308, 358, 408, 480, 618 };
    static const int tb_ic[7] = { IC_STOP, IC_PLAY, IC_PAUSE, IC_RW, IC_FF, IC_PREV, IC_NEXT };
    static const int ab_ic[AB_COUNT] = { IC_FULL, IC_MODE, IC_CONFIG, IC_EXIT };
    const char *ab_lbl[AB_COUNT];
    const sh4der_mpeg2_entry_t *e = &g_pl.items[cur_idx];
    const float ratio = get_play_ratio(has_frame);
    const float buf_ratio = get_buf_ratio(cur_idx, has_frame, ratio);
    const uint32_t cur_s = (uint32_t)(ratio * (float)e->duration_sec);
    const int vol_pct = (g_volume * 100) / 255;
    char buf[96];
    uint32_t i;

    ab_lbl[AB_FULL]   = "Full";
    ab_lbl[AB_MODE]   = "Codec Mode";
    ab_lbl[AB_CONFIG] = loop_name(loop_mode);
    ab_lbl[AB_EXIT]   = "Exit";

    pvr_wait_ready();
    sh4der_pvrx_scene_begin();

    /* Opaque layer: glossy 2000s backdrop + live video viewport */
    pvr_list_begin(PVR_LIST_OP_POLY);
    hacc_sq_rect(&g_hdr_bg_op, 0.0f, 0.0f, SCR_W, SCR_H, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f,
                 HACC_COL_WHITE, HACC_COL_WHITE);
    if (has_frame) {
        sh4der_mpeg2_pvr_draw_op(&g_pvr, &g_frame, 18.0f, 60.0f, 390.0f, 312.0f);
    }
    pvr_list_finish();

    /* Translucent layer: B-frame HACC passes + glass UI + Saira Bold 20px text */
    pvr_list_begin(PVR_LIST_TR_POLY);
    if (has_frame) {
        sh4der_mpeg2_pvr_draw_tr(&g_pvr, &g_frame, mode, 18.0f, 60.0f, 390.0f, 312.0f);
    }

    if (!has_frame) {
        draw_saira(60.0f, 170.0f, 11.0f, 0.85f, HACC_COL_WHITE, "Select a track or press Play");
    }

    /* Top bar */
    draw_glass_panel(14.0f, 10.0f, 626.0f, 48.0f, 10.0f, 0xba123486u, 0xc894ceffu, 1);
    draw_icon(IC_LOGO, 38.0f, 29.0f, 28.0f, 10.5f, HACC_COL_WHITE);
    draw_saira(60.0f, 20.0f, 11.0f, 1.0f, HACC_COL_WHITE, "AVCast Media Player");
    snprintf(buf, sizeof(buf), "%d fps (Q%u %dms) | %s",
             (int)(disp_fps + 0.5f), (unsigned)cur_q,
             (int)(avg_dec_ms + 0.5f), mode_name(mode));
    draw_saira(612.0f - saira_measure(buf, 0.70f), 22.0f, 11.0f, 0.70f, 0xffe0f0ffu, buf);

    /* Video border */
    draw_rect(17.0f, 59.0f, 391.0f, 60.0f, 10.2f, 0xdcaad8ffu);
    draw_rect(17.0f, 312.0f, 391.0f, 313.0f, 10.2f, 0xdcaad8ffu);
    draw_rect(17.0f, 59.0f, 18.0f, 313.0f, 10.2f, 0xdcaad8ffu);
    draw_rect(390.0f, 59.0f, 391.0f, 313.0f, 10.2f, 0xdcaad8ffu);

    /* Playlist panel */
    draw_glass_panel(404.0f, 56.0f, 626.0f, 316.0f, 10.0f, 0xbc0e286cu, 0xc894ceffu, 1);
    draw_saira(416.0f, 64.0f, 11.0f, 0.85f, 0xffeef8ffu, "Playlist (LT/RT)");
    draw_rect(412.0f, 86.0f, 618.0f, 87.0f, 10.5f, 0x908cc8ffu);

    for (i = 0u; i < g_pl.count && i < 6u; i++) {
        const sh4der_mpeg2_entry_t *it = &g_pl.items[i];
        const float ry = 94.0f + (float)i * 32.0f;
        const int is_sel = (i == sel_idx);
        char dur[16];
        snprintf(dur, sizeof(dur), "%02lu:%02lu",
                 (unsigned long)(it->duration_sec / 60u),
                 (unsigned long)(it->duration_sec % 60u));
        if (is_sel) {
            uint32_t bg = 0xb8306ac0u;
            draw_glass_panel(410.0f, ry - 3.0f, 620.0f, ry + 24.0f, 10.3f, bg, 0xe8d2f0ffu, 1);
        }
        if (i == cur_idx) {
            draw_icon(IC_PLAY_SM, 419.0f, ry + 10.0f, 14.0f, 10.8f, HACC_COL_WHITE);
        }
        snprintf(buf, sizeof(buf), "%lu. %.18s", (unsigned long)(i + 1u), it->title);
        if (is_sel) {
            draw_saira(429.0f, ry + 3.0f, 11.0f, 0.70f, HACC_COL_WHITE, buf);
        } else {
            draw_saira_plain(429.0f, ry + 3.0f, 11.0f, 0.70f, 0xffd2e4fau, buf);
        }
        draw_saira_plain(614.0f - saira_measure(dur, 0.68f), ry + 3.0f, 11.0f, 0.68f, 0xffebf6ffu, dur);
    }
    snprintf(buf, sizeof(buf), "%lu / %lu", (unsigned long)(sel_idx + 1u), (unsigned long)g_pl.count);
    draw_saira(515.0f - saira_measure(buf, 0.78f) * 0.5f, 290.0f, 11.0f, 0.78f, 0xffd7e8ffu, buf);

    /* Timeline scrubber (YouTube-style grey look-ahead buffer bar past playhead) */
    draw_glass_panel(14.0f, 323.0f, 626.0f, 353.0f, 10.0f, 0xb4102e7au, 0xc894ceffu, 0);
    {
        const float sx0 = 96.0f, sx1 = 544.0f, sy = 338.0f;
        const float fx = sx0 + (sx1 - sx0) * ratio;
        const float bx = sx0 + (sx1 - sx0) * buf_ratio;
        draw_rect(sx0, sy - 4.0f, sx1, sy + 4.0f, 10.3f, 0xdc0a1844u);
        if (bx > fx + 0.5f) {
            draw_rect(fx, sy - 4.0f, bx, sy + 4.0f, 10.35f, 0xe0bcc8dcu);
        }
        if (fx > sx0 + 1.0f) {
            draw_rect(sx0, sy - 4.0f, fx, sy + 4.0f, 10.4f, 0xff4bc3ffu);
        }
        draw_icon(IC_THUMB, fx, sy, 12.0f, 10.6f, HACC_COL_WHITE);
    }
    snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
             (unsigned long)(cur_s / 3600u), (unsigned long)((cur_s / 60u) % 60u), (unsigned long)(cur_s % 60u));
    draw_saira(24.0f, 331.0f, 11.0f, 0.70f, 0xffecf6ffu, buf);
    snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
             (unsigned long)(e->duration_sec / 3600u),
             (unsigned long)((e->duration_sec / 60u) % 60u),
             (unsigned long)(e->duration_sec % 60u));
    draw_saira(558.0f, 331.0f, 11.0f, 0.70f, 0xffecf6ffu, buf);

    /* Transport bar */
    draw_glass_panel(14.0f, 360.0f, 626.0f, 408.0f, 10.0f, 0xb6123486u, 0xc894ceffu, 1);
    for (i = 0u; i < TB_COUNT; i++) {
        const int is_cap = (captured && row == ROW_TRANSPORT && col == (int)i);
        const int foc = (row == ROW_TRANSPORT && col == (int)i) ||
                        (row != ROW_TRANSPORT && i == (uint32_t)(paused ? TB_PAUSE : TB_PLAY));
        if (is_cap) {
            draw_rect(tb_x0[i] - 3.0f, 363.0f, tb_x1[i] + 3.0f, 405.0f, 10.2f, 0x90ffe060u);
            draw_glass_panel(tb_x0[i], 366.0f, tb_x1[i], 402.0f, 10.25f, 0xe81e58a8u, 0xffffe060u, 1);
        } else {
            draw_glass_button(tb_x0[i], 366.0f, tb_x1[i], 402.0f, 10.2f, foc);
        }
        if (i < 7u) {
            draw_icon(tb_ic[i], (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 22.0f, 10.8f, HACC_COL_WHITE);
        }
    }
    {
        const int vol_cap = (captured && row == ROW_TRANSPORT && col == TB_VOL);
        const int aud_cap = (captured && row == ROW_TRANSPORT && col == TB_AUDIO);
        const uint32_t vol_col = vol_cap ? 0xffffe468u : HACC_COL_WHITE;
        const uint32_t aud_col = aud_cap ? 0xffffe468u : HACC_COL_WHITE;
        draw_saira_plain(426.0f, 369.0f, 11.0f, 0.62f, vol_cap ? 0xffffe468u : 0xffd2e8ffu,
                         vol_cap ? "<Vol>" : "Vol");
        snprintf(buf, sizeof(buf), "%d%%", vol_pct);
        draw_saira(426.0f, 384.0f, 11.0f, 0.72f, vol_col, buf);

        draw_icon(IC_ARROW_L, 496.0f, 384.0f, 14.0f, 10.8f, aud_col);
        draw_icon(IC_ARROW_R, 608.0f, 384.0f, 14.0f, 10.8f, aud_col);
        draw_saira_plain(552.0f - saira_measure(aud_cap ? "L/R Mode" : "Audio:", 0.58f) * 0.5f,
                         368.0f, 11.0f, 0.58f, aud_cap ? 0xffffe468u : 0xffc3e0ffu,
                         aud_cap ? "L/R Mode" : "Audio:");
        {
            const char *an = audio_short_name(audio_mode);
            draw_saira(552.0f - saira_measure(an, 0.68f) * 0.5f, 382.0f, 11.0f, 0.68f, aud_col, an);
        }
    }

    /* Bottom info card */
    draw_glass_panel(14.0f, 416.0f, 324.0f, 470.0f, 10.0f, 0xb80e2a70u, 0xc894ceffu, 1);
    draw_saira(26.0f, 421.0f, 11.0f, 0.70f, HACC_COL_WHITE, e->title);
    snprintf(buf, sizeof(buf), "MPEG-2 %lux%lu | %luHz %s | %s",
             (unsigned long)e->width, (unsigned long)e->height,
             (unsigned long)(g_wav_rate ? g_wav_rate : 44100u),
             audio_short_name(audio_mode), loop_name(loop_mode));
    draw_saira_plain(26.0f, 437.0f, 11.0f, 0.56f, 0xffd0e4fcu, buf);
    snprintf(buf, sizeof(buf), "FPS  YUV:%d  HACC:%d  POST:%d",
             (int)(mode_fps[SH4DER_MPEG2_MODE_SH4_YUV] + 0.5f),
             (int)(mode_fps[SH4DER_MPEG2_MODE_HYBRID_HACC] + 0.5f),
             (int)(mode_fps[SH4DER_MPEG2_MODE_HYBRID_HACC_POST] + 0.5f));
    draw_saira_plain(26.0f, 452.0f, 11.0f, 0.58f, 0xffafdaffu, buf);

    /* Bottom 4 action buttons */
    for (i = 0u; i < AB_COUNT; i++) {
        const float ax0 = 334.0f + (float)i * 74.0f;
        const float ax1 = ax0 + 68.0f;
        const int foc = (row == ROW_ACTIONS && col == (int)i);
        const float lscale = (i == AB_MODE) ? 0.50f : ((i == AB_CONFIG) ? 0.52f : 0.62f);
        draw_glass_button(ax0, 416.0f, ax1, 470.0f, 10.2f, foc);
        draw_icon(ab_ic[i], (ax0 + ax1) * 0.5f, 436.0f, 22.0f, 10.8f, HACC_COL_WHITE);
        draw_saira((ax0 + ax1) * 0.5f - saira_measure(ab_lbl[i], lscale) * 0.5f,
                   452.0f, 11.0f, lscale, 0xfff0f8ffu, ab_lbl[i]);
    }

    pvr_list_finish();
    sh4der_pvrx_scene_finish();
    g_pvr_in_flight = 1;
}

static void render_fullscreen(uint32_t cur_idx, sh4der_mpeg2_mode_t mode,
                              al_output_mode_t audio_mode, int show_hud, float disp_fps,
                              uint8_t cur_q) {
    const sh4der_mpeg2_entry_t *e = &g_pl.items[cur_idx];
    const float ratio = get_play_ratio(1);
    const float buf_ratio = get_buf_ratio(cur_idx, 1, ratio);
    const uint32_t cur_s = (uint32_t)(ratio * (float)e->duration_sec);
    char buf[112];

    pvr_wait_ready();
    sh4der_pvrx_scene_begin();

    pvr_list_begin(PVR_LIST_OP_POLY);
    sh4der_mpeg2_pvr_draw_op(&g_pvr, &g_frame, 0.0f, 0.0f, SCR_W, SCR_H);
    pvr_list_finish();

    pvr_list_begin(PVR_LIST_TR_POLY);
    sh4der_mpeg2_pvr_draw_tr(&g_pvr, &g_frame, mode, 0.0f, 0.0f, SCR_W, SCR_H);

    if (show_hud) {
        draw_glass_panel(14.0f, 12.0f, 476.0f, 42.0f, 15.0f, 0xb00a1a44u, 0xc094ceffu, 1);
        draw_icon(IC_LOGO, 30.0f, 27.0f, 20.0f, 15.5f, HACC_COL_WHITE);
        snprintf(buf, sizeof(buf), "%.20s  |  %d fps (Q%u)  |  %s",
                 e->title, (int)(disp_fps + 0.5f), (unsigned)cur_q, audio_short_name(audio_mode));
        draw_saira(46.0f, 19.0f, 16.0f, 0.66f, HACC_COL_WHITE, buf);

        draw_glass_panel(14.0f, 404.0f, 626.0f, 468.0f, 15.0f, 0xb80a1c4cu, 0xc094ceffu, 1);
        {
            const float sx0 = 88.0f, sx1 = 550.0f, sy = 420.0f;
            const float fx = sx0 + (sx1 - sx0) * ratio;
            const float bx = sx0 + (sx1 - sx0) * buf_ratio;
            draw_rect(sx0, sy - 4.0f, sx1, sy + 4.0f, 15.3f, 0xdc06102au);
            if (bx > fx + 0.5f) {
                draw_rect(fx, sy - 4.0f, bx, sy + 4.0f, 15.35f, 0xe0bcc8dcu);
            }
            if (fx > sx0 + 1.0f) {
                draw_rect(sx0, sy - 4.0f, fx, sy + 4.0f, 15.4f, 0xff4bc3ffu);
            }
            draw_icon(IC_THUMB, fx, sy, 10.0f, 15.6f, HACC_COL_WHITE);
        }
        snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
                 (unsigned long)(cur_s / 3600u), (unsigned long)((cur_s / 60u) % 60u), (unsigned long)(cur_s % 60u));
        draw_saira(24.0f, 413.0f, 16.0f, 0.64f, 0xffecf6ffu, buf);
        snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
                 (unsigned long)(e->duration_sec / 3600u),
                 (unsigned long)((e->duration_sec / 60u) % 60u),
                 (unsigned long)(e->duration_sec % 60u));
        draw_saira(560.0f, 413.0f, 16.0f, 0.64f, 0xffecf6ffu, buf);

        draw_glass_button(26.0f, 431.0f, 74.0f, 461.0f, 15.2f, 0);
        draw_icon(IC_STOP, 50.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        draw_glass_button(82.0f, 431.0f, 130.0f, 461.0f, 15.2f, 1);
        draw_icon(IC_PLAY, 106.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        draw_glass_button(138.0f, 431.0f, 186.0f, 461.0f, 15.2f, 0);
        draw_icon(IC_PAUSE, 162.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        draw_glass_button(194.0f, 431.0f, 242.0f, 461.0f, 15.2f, 0);
        draw_icon(IC_PREV, 218.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        draw_glass_button(250.0f, 431.0f, 298.0f, 461.0f, 15.2f, 0);
        draw_icon(IC_NEXT, 274.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);

        draw_saira(314.0f, 439.0f, 16.0f, 0.58f, 0xffdceeffu,
                   "A:Play  Y:Mode  UP:Audio  B:Menu  X:HUD");
    }

    pvr_list_finish();
    sh4der_pvrx_scene_finish();
    g_pvr_in_flight = 1;
}

#ifdef DCV_FLYCAST_TEST
#define DCV_FB_R_CTRL      (*(volatile uint32_t *)0xa05f8044u)
#define DCV_FB_R_SOF1      (*(volatile uint32_t *)0xa05f8050u)
#define DCV_FB_R_SIZE      (*(volatile uint32_t *)0xa05f805cu)
#define DCV_VRAM_LINEAR    0xa5000000u

typedef struct dcv_shot_text {
    char     line[100u * 6u + 1u];
    uint32_t tokens;
    uint16_t pixel;
    uint32_t run;
} dcv_shot_text_t;

static const char dcv_hex_digit[] = "0123456789abcdef";

static char *dcv_put_hex(char *out, uint32_t value, uint32_t nibbles) {
    uint32_t n;
    for (n = 0u; n < nibbles; n++) {
        const uint32_t shift = (nibbles - 1u - n) * 4u;
        *out++ = dcv_hex_digit[(value >> shift) & 0xfu];
    }
    return out;
}

static void dcv_put_run(dcv_shot_text_t *text) {
    char *out = text->line + text->tokens * 6u;
    out = dcv_put_hex(out, text->pixel, 4u);
    out = dcv_put_hex(out, text->run - 1u, 2u);
    *out = '\0';
    text->tokens++;
    if (text->tokens == 100u) {
        puts(text->line);
        text->tokens = 0u;
    }
}

static void dcv_flycast_take_shot(const char *name) {
    static dcv_shot_text_t text;
    const uint32_t depth = (DCV_FB_R_CTRL >> 2) & 3u;
    const uint32_t size = DCV_FB_R_SIZE;
    const uint32_t row_bytes = ((size & 0x3ffu) + 1u) * 4u;
    const uint32_t gap_bytes = (((size >> 20) & 0x3ffu) - 1u) * 4u;
    const uint32_t width = row_bytes / 2u;
    const int interlaced = (gap_bytes == row_bytes);
    const uint32_t rows = (((size >> 10) & 0x3ffu) + 1u) * (interlaced ? 2u : 1u);
    const uint32_t row_step = interlaced ? row_bytes : row_bytes + gap_bytes;
    const uint8_t *fb = (const uint8_t *)(uintptr_t)(DCV_VRAM_LINEAR | DCV_FB_R_SOF1);
    uint32_t y, x;

    if (depth != 1u) {
        printf("dcv_shot %s: not RGB565\n", name);
        fflush(stdout);
        return;
    }
    printf("SHOT %s %u %u\n", name, (unsigned)(width / 2u), (unsigned)(rows / 2u));
    text.tokens = 0u;
    text.run = 0u;
    for (y = 0u; y < rows; y += 2u) {
        const uint16_t *row = (const uint16_t *)(fb + y * row_step);
        for (x = 0u; x < width; x += 2u) {
            uint16_t px = row[x];
            if (text.run != 0u && text.pixel == px && text.run < 256u) {
                text.run++;
            } else {
                if (text.run != 0u) dcv_put_run(&text);
                text.pixel = px;
                text.run = 1u;
            }
        }
    }
    if (text.run != 0u) dcv_put_run(&text);
    if (text.tokens != 0u) puts(text.line);
    printf("SHOT_END %s\n", name);
    fflush(stdout);
}
#endif

static void render_pvr_boot_status(const char *line1, const char *line2) {
    sh4der_pvrx_scene_begin();

    pvr_list_begin(PVR_LIST_OP_POLY);
    hacc_sq_rect(&g_hdr_bg_op, 0.0f, 0.0f, SCR_W, SCR_H, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f,
                 HACC_COL_WHITE, HACC_COL_WHITE);
    pvr_list_finish();

    pvr_list_begin(PVR_LIST_TR_POLY);
    draw_glass_panel(40.0f, 150.0f, 600.0f, 330.0f, 10.0f, 0xd0102a72u, 0xe89ad4ffu, 1);
    draw_saira(72.0f, 184.0f, 11.0f, 1.0f, HACC_COL_WHITE, "AVCAST LOADING...");
    draw_rect(68.0f, 214.0f, 572.0f, 215.0f, 10.5f, 0xa08cc8ffu);
    if (line1) {
        draw_saira(72.0f, 236.0f, 11.0f, 0.80f, 0xffeef8ffu, line1);
    }
    if (line2) {
        draw_saira(72.0f, 268.0f, 11.0f, 0.72f, 0xffb8dcffu, line2);
    }
    pvr_list_finish();

    sh4der_pvrx_scene_finish();
    sh4der_pvrx_wait_idle();
    sh4der_fault_beat(&g_fault_crumbs);
}

int main(void) {
    pvr_init_params_t params = {
        .opb_sizes = { PVR_BINSIZE_16, 0, PVR_BINSIZE_16, 0, 0 },
        .vertex_buf_size = VBUF_BYTES,
        .dma_enabled = 0,
        .autosort_disabled = 1,
        .opb_overflow_count = OPB_OVERFLOW
    };
    sh4der_mpeg2_mode_t mode = SH4DER_MPEG2_MODE_SH4_YUV;
    al_output_mode_t audio_mode = AL_OUTPUT_STEREO;
    sh4der_mpeg2_loop_t loop_mode = SH4DER_MPEG2_LOOP_ALL;
    uint32_t cur_idx = 0u, sel_idx = 0u;
    int row = ROW_TRANSPORT, col = TB_PLAY, captured = 0;
    int fullscreen = 0, show_hud = 1, paused = 1, has_frame = 0;
    int pvr_ready = 0;
    int disc_ready = 0;
    int input_ready = 0;
    int playback_ready = 0;
    uint32_t prev_btn = 0u;
    uint64_t next_frame_us = 0u, last_fps_us = 0u;
    uint32_t fps_frames = 0u, loop_frames = 0u;
    float disp_fps = 25.0f;
    float avg_dec_ms = 0.0f;
    float mode_fps[SH4DER_MPEG2_MODE_COUNT] = { 0.0f, 0.0f, 0.0f };
    int auto_quality = 1;
    uint8_t cur_q = SH4DER_MPEG2_Q_HIGH;
    int good_frames = 0;


    /* KOS already selected the cable and initialised the RGB565 display. */
    boot_vram_clear(0x045fu);
    boot_log_vram("AVCast Media Player");
    boot_log_vram("Starting graphics...");
    sh4der_fault_stage(&g_fault_crumbs, "pvr_init");
    if (pvr_init(&params) != 0) {
        boot_halt_vram("ERROR: pvr_init failed");
        goto cleanup;
    }
    pvr_ready = 1;
    sh4der_pvrx_wait_hook(1);
    pvr_set_bg_color(0.08f, 0.18f, 0.48f);

    g_saira_vram = pvr_mem_malloc(SAIRA_BYTES);
    g_bg_vram    = pvr_mem_malloc(BG_BYTES);
    g_icons_vram = pvr_mem_malloc(ICONS_BYTES);
    if (!g_saira_vram || !g_bg_vram || !g_icons_vram) {
        boot_halt_vram("ERROR: UI VRAM alloc failed");
        goto cleanup;
    }
    upload_ui_textures();
    init_ui_headers();
    render_pvr_boot_status("Starting disc drive...", "Reading playlist only");
    cdrom_init();
    fs_iso9660_init();
    disc_ready = 1;
    if (sh4der_mpeg2_playlist_load_file(&g_pl, "/cd/VIDEOS/PLAYLIST.TXT") != 0 &&
        sh4der_mpeg2_playlist_load_file(&g_pl, "/cd/videos/playlist.txt") != 0) {
        sh4der_mpeg2_playlist_init_default(&g_pl);
    }
    if (g_pl.count == 0u) {
        sh4der_mpeg2_playlist_init_default(&g_pl);
    }

    render_pvr_boot_status("Preparing playback controls...", "Select Play to start video");
    if (sh4der_mpeg2_init(&g_dec) != 0) {
        render_pvr_boot_status("Decoder allocation failed", "Playback unavailable");
        goto cleanup;
    }
#if DCV_RING_ENABLE
    {
        sh4der_mpeg2_ring_cfg_t rcfg;
        rcfg.ram_budget_bytes = sh4der_mpeg2_ring_query_ram_budget(
            DCV_RING_RAM_RESERVE, DCV_RING_RAM_CAP);
        rcfg.max_frames = 0u;
        rcfg.preroll_pct = DCV_RING_PREROLL_PCT;
        rcfg.decode_budget_us = DCV_RING_AHEAD_US;
        if (sh4der_mpeg2_ring_init(&g_ring, &rcfg) == 0 && g_ring.enabled) {
            printf("dcv: ring buffer enabled (%lu KB arena)\n",
                   (unsigned long)(g_ring.arena_bytes / 1024u));
        } else {
            printf("dcv: ring buffer disabled (direct 1-frame decode)\n");
        }
        fflush(stdout);
    }
#endif
    if (snd_stream_init() != 0) {
        render_pvr_boot_status("Audio setup failed", "Playback unavailable");
        goto cleanup;
    }
    playback_ready = 1;
    dcv_audio_init(&g_audio_dsp, 44100u, audio_mode);
    sh4der_fault_init(&g_fault_crumbs);
    sh4der_pvrx_ta_errors_hook(1);
    next_frame_us = timer_us_gettime64();
    last_fps_us = next_frame_us;

    for (;;) {
        maple_device_t *cont = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
        uint32_t btn = 0u, trig = 0u;
        uint64_t now;

        sh4der_fault_beat(&g_fault_crumbs);
        sh4der_fault_stage(&g_fault_crumbs, "input");

        if (cont) {
            cont_state_t *st = (cont_state_t *)maple_dev_status(cont);
            if (st) {
                btn = st->buttons;
                if (st->ltrig > 128) btn |= (1u << 28);
                if (st->rtrig > 128) btn |= (1u << 29);
            }
        }
        if (input_ready) {
            trig = btn & ~prev_btn;
        } else if (cont && maple_dev_status(cont) && btn == 0u && loop_frames > 0u) {
            input_ready = 1;
        }
        prev_btn = btn;
        sh4der_fault_frame(&g_fault_crumbs, loop_frames, btn, (unsigned)cur_idx, (unsigned)mode);
        if ((btn & QUIT_MASK) == QUIT_MASK) {
            sh4der_fault_disarm();
            break;
        }

        if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);

        /* Global shortcuts */
        if (has_frame && (trig & CONT_START)) set_paused(&paused, !paused, &next_frame_us);
        if (trig & CONT_Y)     mode = (sh4der_mpeg2_mode_t)(((int)mode + 1) % SH4DER_MPEG2_MODE_COUNT);
        if (trig & (1u << 28)) {
            cur_idx = (cur_idx == 0u) ? (g_pl.count - 1u) : (cur_idx - 1u);
            sel_idx = cur_idx;
            open_playlist_entry(cur_idx, mode, audio_mode, &has_frame);
            paused = 0;
            next_frame_us = timer_us_gettime64();
        }
        if (trig & (1u << 29)) {
            cur_idx = (cur_idx + 1u) % g_pl.count;
            sel_idx = cur_idx;
            open_playlist_entry(cur_idx, mode, audio_mode, &has_frame);
            paused = 0;
            next_frame_us = timer_us_gettime64();
        }

        if (fullscreen) {
            if (trig & CONT_B) fullscreen = 0;
            if (trig & CONT_X) show_hud = !show_hud;
            if (trig & CONT_A) set_paused(&paused, !paused, &next_frame_us);
            if (trig & CONT_DPAD_UP) {
                audio_mode = dcv_audio_next_mode(audio_mode);
                dcv_audio_set_mode(&g_audio_dsp, audio_mode);
            }
            if (trig & CONT_DPAD_LEFT)  seek_delta_pct(-0.025f, mode, &has_frame, paused);
            if (trig & CONT_DPAD_RIGHT) seek_delta_pct(+0.025f, mode, &has_frame, paused);
        } else {
            if (has_frame && (trig & CONT_X)) { captured = 0; fullscreen = 1; }
            if (captured && row == ROW_TRANSPORT && (col == TB_VOL || col == TB_AUDIO)) {
                if (trig & (CONT_A | CONT_B)) {
                    captured = 0;
                } else if (trig & CONT_DPAD_UP) {
                    captured = 0;
                } else if (trig & CONT_DPAD_DOWN) {
                    captured = 0;
                    row++;
                    if (col >= AB_COUNT) col = AB_COUNT - 1;
                } else if (trig & CONT_DPAD_LEFT) {
                    if (col == TB_VOL) {
                        g_volume = (int)shz_clampf((float)(g_volume - 16), 0.0f, 255.0f);
                        if (g_snd_hnd != SND_STREAM_INVALID) snd_stream_volume(g_snd_hnd, g_volume);
                    } else {
                        /* Previous audio mode */
                        audio_mode = dcv_audio_next_mode(dcv_audio_next_mode(audio_mode));
                        dcv_audio_set_mode(&g_audio_dsp, audio_mode);
                    }
                } else if (trig & CONT_DPAD_RIGHT) {
                    if (col == TB_VOL) {
                        g_volume = (int)shz_clampf((float)(g_volume + 16), 0.0f, 255.0f);
                        if (g_snd_hnd != SND_STREAM_INVALID) snd_stream_volume(g_snd_hnd, g_volume);
                    } else {
                        audio_mode = dcv_audio_next_mode(audio_mode);
                        dcv_audio_set_mode(&g_audio_dsp, audio_mode);
                    }
                }
            } else {
                if (trig & CONT_DPAD_UP) {
                    if (row > ROW_TRANSPORT) row--;
                }
                if (trig & CONT_DPAD_DOWN) {
                    if (row + 1 < ROW_COUNT) {
                        row++;
                        if (row == ROW_ACTIONS && col >= AB_COUNT) col = AB_COUNT - 1;
                    }
                }
                if (trig & CONT_DPAD_LEFT) {
                    if (row == ROW_TRANSPORT && col > 0) col--;
                    else if (row == ROW_ACTIONS && col > 0) col--;
                }
                if (trig & CONT_DPAD_RIGHT) {
                    if (row == ROW_TRANSPORT && col + 1 < TB_COUNT) col++;
                    else if (row == ROW_ACTIONS && col + 1 < AB_COUNT) col++;
                }
                if (trig & CONT_A) {
                    if (row == ROW_TRANSPORT) {
                        if (col == TB_STOP)       { set_paused(&paused, 1, &next_frame_us); seek_delta_pct(-1.0f, mode, &has_frame, paused); }
                        else if (col == TB_PLAY) {
                            if (!has_frame) {
                                open_playlist_entry(cur_idx, mode, audio_mode, &has_frame);
                                paused = !has_frame;
                                next_frame_us = timer_us_gettime64();
                            } else {
                                set_paused(&paused, 0, &next_frame_us);
                            }
                        }
                        else if (col == TB_PAUSE) { set_paused(&paused, !paused, &next_frame_us); }
                        else if (col == TB_RW)    { seek_delta_pct(-0.05f, mode, &has_frame, paused); }
                        else if (col == TB_FF)    { seek_delta_pct(+0.05f, mode, &has_frame, paused); }
                        else if (col == TB_PREV)  { cur_idx = (cur_idx == 0u) ? (g_pl.count - 1u) : (cur_idx - 1u); sel_idx = cur_idx; open_playlist_entry(cur_idx, mode, audio_mode, &has_frame); paused = 0; next_frame_us = timer_us_gettime64(); }
                        else if (col == TB_NEXT)  { cur_idx = (cur_idx + 1u) % g_pl.count; sel_idx = cur_idx; open_playlist_entry(cur_idx, mode, audio_mode, &has_frame); paused = 0; next_frame_us = timer_us_gettime64(); }
                        else if (col == TB_VOL || col == TB_AUDIO) { captured = 1; }
                    } else if (row == ROW_ACTIONS) {
                        if (col == AB_FULL)        fullscreen = has_frame;
                        else if (col == AB_MODE)   mode = (sh4der_mpeg2_mode_t)(((int)mode + 1) % SH4DER_MPEG2_MODE_COUNT);
                        else if (col == AB_CONFIG) loop_mode = (sh4der_mpeg2_loop_t)(((int)loop_mode + 1) % SH4DER_MPEG2_LOOP_COUNT);
                        else if (col == AB_EXIT)   { sh4der_fault_disarm(); break; }
                    }
                }
            }
        }

        /* Present next due frame (VRAM ring -> Main-RAM ring -> direct), synced to audio clock. */
        sh4der_fault_stage(&g_fault_crumbs, "decode");
        now = timer_us_gettime64();
        if (has_frame && !paused) {
            const float fps = (g_dec.fps > 1.0f) ? g_dec.fps : 25.0f;
            const uint32_t period = (uint32_t)(1000000.0f * shz_invf_fsrra(fps));
            const uint64_t clock_us = get_audio_clock_us();
            const uint64_t video_us = (g_frame.frame_index >= g_vid_frame_base)
                                          ? (uint64_t)(g_frame.frame_index - g_vid_frame_base) * (uint64_t)period
                                          : 0ull;
            const int32_t lag_ms = (int32_t)(((int64_t)clock_us - (int64_t)video_us) / 1000);
            const uint32_t total_q = sh4der_mpeg2_pvr_ring_queued(&g_pvr) + sh4der_mpeg2_ring_queued(&g_ring);

            if (g_audio_active) snd_stream_poll(g_snd_hnd);

            if (auto_quality) {
                if (lag_ms > 160 && total_q < 4u) {
                    cur_q = SH4DER_MPEG2_Q_SKIP_B;
                    good_frames = 0;
                } else if (lag_ms > 90 && total_q < 8u) {
                    cur_q = SH4DER_MPEG2_Q_FAST;
                    good_frames = 0;
                } else if (lag_ms > 40 && total_q < 12u) {
                    cur_q = SH4DER_MPEG2_Q_MED;
                    good_frames = 0;
                } else if (lag_ms < 25) {
                    good_frames++;
                    if (good_frames >= 10 && cur_q > SH4DER_MPEG2_Q_HIGH) {
                        cur_q--;
                        good_frames = 0;
                    }
                }
            } else {
                cur_q = SH4DER_MPEG2_Q_HIGH;
            }
            sh4der_mpeg2_set_b_quality(&g_dec, cur_q);

            if (clock_us + 8000ull >= video_us || now >= next_frame_us) {
                bool gpu_b = (mode != SH4DER_MPEG2_MODE_SH4_YUV);
                int got = 0;

                /* 1. Zero-copy pop straight from VRAM streaming ring. */
                if (sh4der_mpeg2_pvr_ring_pop(&g_pvr, &g_frame) > 0) {
                    got = 1;
                } else if (g_ring.enabled && sh4der_mpeg2_ring_queued(&g_ring) > 0u) {
                    /* 2. Pop from Main-RAM overflow ring and upload (TA-only sync). */
                    sh4der_mpeg2_frame_t next_frame;
                    int32_t next_slot = -1;
                    if (sh4der_mpeg2_ring_pop(&g_ring, &next_frame, &next_slot) > 0) {
                        sh4der_fault_stage(&g_fault_crumbs, "upload");
                        sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_dec, &next_frame);
                        sh4der_mpeg2_ring_release(&g_ring, g_cur_slot);
                        g_frame = next_frame;
                        g_cur_slot = next_slot;
                        got = 1;
                    }
                } else if (!g_dec.eof) {
                    /* 3. Direct decode fallback. */
                    int rc = sh4der_mpeg2_decode_next(&g_dec, gpu_b, &g_frame);
                    if (g_audio_active) snd_stream_poll(g_snd_hnd);
                    if (rc > 0) {
                        sh4der_fault_stage(&g_fault_crumbs, "upload");
                        sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_dec, &g_frame);
                        got = 1;
                    }
                }

                if (got) {
                    avg_dec_ms = avg_dec_ms * 0.85f + ((float)g_frame.decode_us * 0.001f) * 0.15f;
                    next_frame_us += period;
                    if (now > next_frame_us + (uint64_t)period * 2u) {
                        next_frame_us = now;
                    }
                    fps_frames++;
                } else if (g_dec.eof || g_ring.eof) {
                    if (loop_mode == SH4DER_MPEG2_LOOP_ONE) {
                        open_playlist_entry(cur_idx, mode, audio_mode, &has_frame);
                        next_frame_us = timer_us_gettime64();
                    } else if (loop_mode == SH4DER_MPEG2_LOOP_ALL) {
                        cur_idx = (cur_idx + 1u) % g_pl.count;
                        sel_idx = cur_idx;
                        open_playlist_entry(cur_idx, mode, audio_mode, &has_frame);
                        next_frame_us = timer_us_gettime64();
                    } else {
                        set_paused(&paused, 1, &next_frame_us);
                    }
                }
            }
        }

        if (now - last_fps_us >= 1000000u) {
            disp_fps = (float)fps_frames;
            if (!paused && has_frame) {
                mode_fps[(int)mode] = disp_fps;
            }
            fps_frames = 0u;
            last_fps_us = now;
        }

        if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);

        sh4der_fault_stage(&g_fault_crumbs, "render");
        if (fullscreen && has_frame) {
            render_fullscreen(cur_idx, mode, audio_mode, show_hud, disp_fps, cur_q);
        } else {
            render_main_ui(cur_idx, sel_idx, row, col, captured, mode, audio_mode,
                           loop_mode, paused, has_frame, disp_fps, avg_dec_ms, cur_q, mode_fps);
        }

        /* Overlapped VRAM-first look-ahead: decode while Holly CORE renders the submitted scene. */
        if (has_frame && !g_dec.eof && !g_ring.eof) {
            const bool gpu_b = (mode != SH4DER_MPEG2_MODE_SH4_YUV);
            const uint64_t now2 = timer_us_gettime64();
            const uint64_t spare_us = (next_frame_us > now2) ? (next_frame_us - now2) : 0ull;
            const uint32_t total_q = sh4der_mpeg2_pvr_ring_queued(&g_pvr) + sh4der_mpeg2_ring_queued(&g_ring);

            if (paused || spare_us >= 14000ull || total_q < 4u) {
                sh4der_fault_stage(&g_fault_crumbs, "lookahead");
                if (!gpu_b && sh4der_mpeg2_ring_queued(&g_ring) == 0u &&
                    sh4der_mpeg2_pvr_ring_has_space(&g_pvr)) {
                    sh4der_mpeg2_frame_t tmp;
                    if (sh4der_mpeg2_decode_next(&g_dec, false, &tmp) > 0) {
                        sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &tmp);
                    }
                } else if (g_ring.enabled && sh4der_mpeg2_ring_can_accept(&g_ring, &g_dec, gpu_b)) {
                    (void)sh4der_mpeg2_ring_decode_one(&g_ring, &g_dec, gpu_b);
                }
                if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);
            }
        }

        loop_frames++;
        if (loop_frames <= 5u || (loop_frames % 60u) == 0u) {
            sh4der_pvrx_ta_t ta;
            sh4der_pvrx_ta_errors(&ta);
            printf("dcv: frame=%lu has=%d fs=%d ta=(%lu,%lu,%lu,%lu,%lu,%lu) to=%lu mis=%lu\n",
                   (unsigned long)loop_frames, has_frame, fullscreen,
                   (unsigned long)ta.n[0], (unsigned long)ta.n[1], (unsigned long)ta.n[2],
                   (unsigned long)ta.n[3], (unsigned long)ta.n[4], (unsigned long)ta.n[5],
                   sh4der_pvrx_wait_timeouts(), sh4der_pvrx_wait_misuse());
            fflush(stdout);
        }

#ifdef DCV_FLYCAST_TEST
        if (loop_frames == 4u) {
            seek_delta_pct(0.18f, mode, &has_frame, paused);
        } else if (loop_frames == 12u) {
            dcv_flycast_take_shot("dcv_main_ui");
            fullscreen = 1;
        } else if (loop_frames == 16u) {
            sh4der_pvrx_ta_t ta;
            sh4der_pvrx_ta_errors(&ta);
            dcv_flycast_take_shot("dcv_fullscreen");
            printf("dcv_flycast_test: TA_ERR=(%lu,%lu,%lu,%lu,%lu,%lu) TIMEOUTS=%lu MISUSE=%lu FRAMES=%lu DONE\n",
                   (unsigned long)ta.n[0], (unsigned long)ta.n[1], (unsigned long)ta.n[2],
                   (unsigned long)ta.n[3], (unsigned long)ta.n[4], (unsigned long)ta.n[5],
                   sh4der_pvrx_wait_timeouts(), sh4der_pvrx_wait_misuse(),
                   (unsigned long)loop_frames);
            fflush(stdout);
            sh4der_fault_disarm();
            break;
        }
#endif
    }

cleanup:
    pvr_sync_if_busy();
    if (playback_ready) {
        audio_close();
        snd_stream_shutdown();
    }
    sh4der_mpeg2_pvr_free(&g_pvr);
    sh4der_mpeg2_ring_free(&g_ring);
    sh4der_mpeg2_free(&g_dec);
    if (g_saira_vram) { pvr_mem_free(g_saira_vram); g_saira_vram = NULL; }
    if (g_bg_vram)    { pvr_mem_free(g_bg_vram);    g_bg_vram = NULL; }
    if (g_icons_vram) { pvr_mem_free(g_icons_vram); g_icons_vram = NULL; }
    if (disc_ready) {
        fs_iso9660_shutdown();
        cdrom_shutdown();
    }
    if (pvr_ready) {
        sh4der_pvrx_ta_errors_hook(0);
        sh4der_pvrx_wait_hook(0);
        pvr_shutdown();
    }
    return 0;
}
