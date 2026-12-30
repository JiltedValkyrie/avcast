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
#include "dcv_audio_clock.h"
#include "dcv_codec.h"
#include "dcv_hud.h"
#include "dcv_vmu.h"
#include "dcv_vmu_lcd.h"
#include "dcv_ui_skin.h"

#include <kos.h>
#include <dc/cdrom.h>
#include <dc/fs_iso9660.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/sound/stream.h>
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

_Static_assert(DCV_HUD_ICONS_W == DCV_UI_ICONS_W && DCV_HUD_ICONS_H == DCV_UI_ICONS_H,
               "DCV_HUD_ICONS dims must match dcv_ui_skin.h");

#ifdef DCV_FLYCAST_TEST
KOS_INIT_FLAGS(INIT_DEFAULT & ~INIT_CDROM);
#else
KOS_INIT_FLAGS((INIT_DEFAULT & ~INIT_CDROM) | INIT_NO_DCLOAD | INIT_QUIET);
#endif

#define SCR_W           DCV_HUD_SCR_W
#define SCR_H           DCV_HUD_SCR_H
#define VBUF_BYTES      (512u * 1024u)
#define OPB_OVERFLOW    3

#define SAIRA_BYTES     (256u * 128u * 2u)
#define BG_BYTES        (DCV_UI_BG_W * DCV_UI_BG_H * 2u)
#define ICONS_BYTES     (DCV_UI_ICONS_W * DCV_UI_ICONS_H * 2u)

#define WAV_BUF_BYTES   32768u
#define QUIT_MASK       (CONT_START | CONT_A | CONT_B | CONT_X | CONT_Y)

/* Optional look-ahead ring buffer tuning (see include/sh4der_mpeg2.h).
   Set DCV_RING_ENABLE to 0 to disable Main-RAM overflow buffering (VRAM ring stays active). */
#define DCV_RING_ENABLE      1
#define DCV_RING_RAM_RESERVE (2u * 1024u * 1024u)
#define DCV_RING_RAM_CAP     (8u * 1024u * 1024u)
#define DCV_RING_PREROLL_PCT 35u
#define DCV_RING_AHEAD_US    14000u

static sh4der_mpeg2_pvr_t      g_pvr;
static sh4der_mpeg2_ring_t     g_ring;
static sh4der_mpeg2_playlist_t g_pl;
static sh4der_mpeg2_frame_t    g_frame;
static dcv_vcodec_t            g_vcodec;
static dcv_acodec_t            g_sidecar_audio;
static dcv_hud_t               g_hud;
static dcv_vmu_state_t         g_vmu;
static dcv_vmu_lcd_t           g_vmu_lcd;
static dcv_audio_dsp_t         g_audio_dsp;
static float                   g_play_sec = 0.0f;
static uint64_t                g_last_tick_us = 0ull;
static char                    g_toast[48];
static uint64_t                g_toast_until_us = 0ull;

static uint16_t       g_saira_ram[256u * 128u] __attribute__((aligned(32)));
static pvr_ptr_t      g_saira_vram;
static pvr_ptr_t      g_bg_vram;
static pvr_ptr_t      g_icons_vram;

static pvr_poly_hdr_t g_hdr_bg_op;
static pvr_poly_hdr_t g_hdr_rect_tr;
static pvr_poly_hdr_t g_hdr_icons_tr;
static pvr_poly_hdr_t g_hdr_saira_tr;

/* AICA audio streaming state */
static uint32_t         g_wav_rate;
static uint32_t         g_wav_ch;
static snd_stream_hnd_t g_snd_hnd = SND_STREAM_INVALID;
static uint8_t          g_wav_buf[WAV_BUF_BYTES] __attribute__((aligned(32)));
static uint64_t         g_wav_played_bytes;
static uint32_t         g_vid_frame_base;
static uint64_t         g_vid_time_base_us;
static uint64_t         g_vid_pts_base_us;
static uint64_t         g_vid_pts_cur_us;
static uint8_t          g_vid_has_pts;
static float            g_avg_work_ms;
static uint8_t          g_cur_q = SH4DER_MPEG2_Q_HIGH;
static int              g_good_frames;
static uint64_t         g_wav_played_base;
static uint64_t         g_audio_clock_max_us;
static uint64_t         g_audio_last_adv_us;
static int              g_audio_got_any;
static uint64_t         g_pause_start_us;
static int              g_audio_paused;
static int              g_pvr_in_flight;
static int              g_audio_active;
static int              g_volume = 220;
static int              g_force_render = 2;
static uint64_t         g_prof_ready_wait_us;
static char             g_perf_line[64];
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

/* ======================================================================== */
/* Saira Bold 20px font & retained HUD submission helpers                   */
/* ======================================================================== */

static void upload_ui_textures(void) {
    dcv_hud_unpack_saira_4444(g_saira_ram);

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
                     256, 128,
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

static void submit_hud_batch(const pvr_poly_hdr_t *hdr,
                             const ksma_sqsend_rec_t *recs,
                             uint32_t count) {
    uint32_t sq, i;
    if (count == 0u) {
        return;
    }
    sq = sh4der_sqsend_begin();
    sq = sh4der_sqsend_hdr(sq, hdr);
    for (i = 0u; i < count; i++) {
        if (i + 2u < count) {
            SHZ_PREFETCH(&recs[i + 2u]);
        }
        sq = sh4der_sqsend_rec_put_c(sq, &recs[i], recs[i].flags);
    }
    sh4der_sqsend_end(sq);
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

static void show_toast(const char *msg) {
    snprintf(g_toast, sizeof(g_toast), "%s", msg);
    g_toast_until_us = timer_us_gettime64() + 2600000ull;
}

static void draw_saira_boot(float x, float y, float z, float scale, uint32_t col, const char *s) {
    static ksma_sqsend_rec_t boot_vtx[384];
    uint32_t cnt = 0u;
    dcv_hud_emit_text(boot_vtx, &cnt, 384u, x, y, z, scale, col, 1, s);
    submit_hud_batch(&g_hdr_saira_tr, boot_vtx, cnt);
}

/* ======================================================================== */
/* AICA Audio Streaming + Audio Lab Spatial DSP                             */
/* ======================================================================== */

static void *wav_stream_cb(snd_stream_hnd_t hnd, int req, int *done) {
    size_t want, got = 0u;
    (void)hnd;
    if (req <= 0) {
        *done = 0;
        return NULL;
    }
    want = (size_t)req;
    if (want > sizeof(g_wav_buf)) {
        want = sizeof(g_wav_buf);
    }
    if (g_vcodec.has_embedded_audio) {
        got = dcv_vcodec_read_audio_pcm(&g_vcodec, g_wav_buf, want);
    } else {
        got = dcv_acodec_read_pcm(&g_sidecar_audio, g_wav_buf, want);
    }
    if (got >= 4u && g_wav_ch == 2u) {
        const uint64_t at0 = timer_us_gettime64();
        dcv_audio_process_i16(&g_audio_dsp, (int16_t *)(void *)g_wav_buf, got >> 2);
        dcv_prof_add_adec(timer_us_gettime64() - at0);
    }
    if (got > 0u) {
        g_audio_last_adv_us = timer_us_gettime64();
        g_audio_got_any = 1;
    }
    g_wav_played_bytes += (uint64_t)got;
    *done = (int)got;
    return (got > 0u) ? (void *)g_wav_buf : NULL;
}

static uint64_t get_audio_clock_us(void) {
    uint64_t now;
    if (g_audio_paused) {
        return g_pause_start_us - g_vid_time_base_us;
    }
    now = timer_us_gettime64();
    if (!g_audio_active || g_wav_rate == 0u || g_wav_ch == 0u ||
        !g_audio_got_any ||
        (now > g_audio_last_adv_us && (now - g_audio_last_adv_us) > 500000ull)) {
        return now - g_vid_time_base_us;
    }
    {
        const uint64_t delta_b = (g_wav_played_bytes >= g_wav_played_base)
                                     ? (g_wav_played_bytes - g_wav_played_base)
                                     : 0ull;
        uint64_t frames = 0u;
        /* KOS exposes submitted PCM bytes here; physical consumption still needs a cursor API. */
        if (!dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM16, g_wav_ch, delta_b, &frames)) {
            return now - g_vid_time_base_us;
        }
        const uint64_t us = dcv_audio_frames_to_us(frames, g_wav_rate);
        const uint64_t base_us = (us > 90000ull) ? (us - 90000ull) : 0ull;
        uint64_t interp = (now > g_audio_last_adv_us) ? (now - g_audio_last_adv_us) : 0ull;
        if (interp > 120000ull) {
            interp = 120000ull;
        }
        {
            uint64_t clk = base_us + interp;
            if (clk < g_audio_clock_max_us) {
                clk = g_audio_clock_max_us;
            } else {
                g_audio_clock_max_us = clk;
            }
            return clk;
        }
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
        g_audio_last_adv_us = timer_us_gettime64();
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
    dcv_acodec_close(&g_sidecar_audio);
    g_wav_played_bytes = 0u;
    g_wav_played_base = 0u;
    g_audio_clock_max_us = 0ull;
    g_audio_got_any = 0;
    g_audio_last_adv_us = timer_us_gettime64();
    g_audio_paused = 0;
    g_audio_active = 0;
}

static void audio_open_embedded(uint32_t rate, uint32_t ch, al_output_mode_t audio_mode) {
    audio_close();
    if (rate == 0u || ch == 0u) return;
    g_wav_rate = rate;
    g_wav_ch = ch;
    g_wav_played_bytes = 0u;
    g_wav_played_base = 0u;
    dcv_audio_init(&g_audio_dsp, g_wav_rate, audio_mode);
    g_snd_hnd = snd_stream_alloc(wav_stream_cb, SND_STREAM_BUFFER_MAX / 2);
    if (g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_volume(g_snd_hnd, g_volume);
        snd_stream_start(g_snd_hnd, (int)g_wav_rate, (g_wav_ch == 2u) ? 1 : 0);
        g_audio_active = 1;
        g_audio_paused = 0;
        printf("dcv: audio_open_embedded rate=%lu ch=%lu\n",
               (unsigned long)g_wav_rate, (unsigned long)g_wav_ch);
        fflush(stdout);
    }
}

static void audio_open_wav(const char *path, al_output_mode_t audio_mode) {
    audio_close();
    if (!path || path[0] == '\0') return;
    if (dcv_acodec_open_file(&g_sidecar_audio, path) != 0) {
        return;
    }
    g_wav_rate = g_sidecar_audio.sample_rate;
    g_wav_ch = g_sidecar_audio.channels;
    g_wav_played_bytes = 0u;
    g_wav_played_base = 0u;
    dcv_audio_init(&g_audio_dsp, g_wav_rate, audio_mode);
    g_snd_hnd = snd_stream_alloc(wav_stream_cb, SND_STREAM_BUFFER_MAX / 2);
    if (g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_volume(g_snd_hnd, g_volume);
        snd_stream_start(g_snd_hnd, (int)g_wav_rate, (g_wav_ch == 2u) ? 1 : 0);
        g_audio_active = 1;
        g_audio_paused = 0;
        printf("dcv: audio_open %s rate=%lu ch=%lu\n",
               dcv_acodec_name(&g_sidecar_audio),
               (unsigned long)g_wav_rate, (unsigned long)g_wav_ch);
        fflush(stdout);
    } else {
        dcv_acodec_close(&g_sidecar_audio);
        printf("dcv: audio_open snd_stream_alloc failed\n");
        fflush(stdout);
    }
}

static void audio_seek_ratio(float ratio, float duration_sec) {
    uint32_t off;
    if (!g_sidecar_audio.ops || g_sidecar_audio.data_bytes == 0u) return;
    ratio = shz_clampf(ratio, 0.0f, 1.0f);
    off = (uint32_t)(ratio * (float)g_sidecar_audio.data_bytes) & ~3u;
    dcv_acodec_seek_sec(&g_sidecar_audio, ratio * duration_sec, duration_sec);
    g_wav_played_bytes = (uint64_t)off;
    g_wav_played_base = (uint64_t)off;
    dcv_audio_reset(&g_audio_dsp);
}

static void account_m2_prof(sh4der_mpeg2_dec_t *m2, uint64_t io0, uint32_t decode_us) {
    const uint64_t io_dt = (m2->prof_io_us >= io0) ? (m2->prof_io_us - io0) : 0ull;
    if (m2->prof_io_bytes > 0u || m2->prof_io_us > 0u) {
        dcv_prof_add_io(m2->prof_io_us, (size_t)m2->prof_io_bytes);
        m2->prof_io_us = 0ull;
        m2->prof_io_bytes = 0ull;
    }
    if (decode_us > 0u) {
        const uint64_t dec_us = (uint64_t)decode_us;
        dcv_prof_add_vdec((dec_us > io_dt) ? (dec_us - io_dt) : 0ull);
    }
}

static int open_playlist_entry(uint32_t idx, al_output_mode_t audio_mode,
                               int *has_frame, float *avg_dec_ms_out,
                               float mode_fps_out[SH4DER_MPEG2_MODE_COUNT]) {
    const sh4der_mpeg2_entry_t *e;

    if (g_pl.count == 0u || idx >= g_pl.count) {
        *has_frame = 0;
        return -1;
    }
    e = &g_pl.items[idx];

    g_perf_line[0] = '\0';
    if (avg_dec_ms_out) *avg_dec_ms_out = 0.0f;
    if (mode_fps_out) {
        mode_fps_out[0] = 0.0f;
        mode_fps_out[1] = 0.0f;
    }

    audio_close();
    sh4der_mpeg2_ring_free(&g_ring);
    dcv_vcodec_close(&g_vcodec);
    if (g_pvr.initialized) {
        sh4der_mpeg2_pvr_ring_reset(&g_pvr);
    }
    sh4der_fault_beat(&g_fault_crumbs);
    if (dcv_vcodec_open(&g_vcodec, e->m2v_path, e->width, e->height, e->fps) != 0) {
        printf("dcv: open_entry failed media=%s\n", e->m2v_path);
        fflush(stdout);
        show_toast("Open failed");
        *has_frame = 0;
        return -1;
    }

    {
        dcv_codec_frame_t mf;
        sh4der_mpeg2_dec_t *m2 = dcv_vcodec_get_m2_dec(&g_vcodec);
        g_play_sec = 0.0f;
        g_vmu.last_track_idx = idx;
        g_vmu.last_path_hash = dcv_vmu_hash(e->m2v_path);

        if (dcv_vcodec_decode_video(&g_vcodec, &mf) <= 0) {
            printf("dcv: open_entry first decode failed media=%s\n", e->m2v_path);
            fflush(stdout);
            dcv_vcodec_close(&g_vcodec);
            *has_frame = 0;
            return -1;
        }

        if (g_pvr.initialized &&
            (g_pvr.video_w != mf.width || g_pvr.video_h != mf.height ||
             g_pvr.is_vq != mf.is_vq || (mf.is_vq && g_pvr.tex_w != mf.vq_tex_dim))) {
            pvr_sync_if_busy();
            sh4der_mpeg2_pvr_free(&g_pvr);
        }
        if (!g_pvr.initialized) {
            int prc = mf.is_vq
                ? sh4der_mpeg2_pvr_init_vq(&g_pvr, mf.width, mf.height, mf.vq_tex_dim)
                : sh4der_mpeg2_pvr_init(&g_pvr, mf.width, mf.height);
            if (prc != 0) {
                printf("dcv: open_entry pvr_init failed %lux%lu\n",
                       (unsigned long)mf.width, (unsigned long)mf.height);
                fflush(stdout);
                dcv_vcodec_close(&g_vcodec);
                *has_frame = 0;
                return -1;
            }
        }

        if (mf.is_vq) {
            sh4der_mpeg2_pvr_upload_vq(&g_pvr, mf.vq_data, mf.vq_bytes,
                                       mf.frame_index, mf.decode_us,
                                       mf.stream_byte_off, &g_frame);
        } else if (mf.is_native_m2 && m2) {
            g_frame = mf.native_frame;
            sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_frame);
        } else {
            sh4der_mpeg2_pvr_upload_yuv_strided(&g_pvr, mf.y, mf.y_stride,
                                                mf.cb, mf.cr, mf.c_stride,
                                                mf.frame_index, mf.decode_us,
                                                mf.stream_byte_off, &g_frame);
        }
        g_vid_has_pts = mf.has_pts;
        g_vid_pts_base_us = mf.has_pts ? mf.pts_us : 0ull;
        g_vid_pts_cur_us = g_vid_pts_base_us;

        if ((g_vcodec.id == DCV_VCODEC_MPEG2 || g_vcodec.id == DCV_VCODEC_MPEG1) && m2) {
            const uint64_t pt0 = timer_us_gettime64();
            sh4der_mpeg2_frame_t tmp;
#if DCV_RING_ENABLE
            {
                sh4der_mpeg2_ring_cfg_t rcfg;
                KSMA_ZERO_OBJECT(&rcfg);
                rcfg.ram_budget_bytes = sh4der_mpeg2_ring_query_ram_budget(
                    DCV_RING_RAM_RESERVE, DCV_RING_RAM_CAP);
                rcfg.max_frames = 0u;
                rcfg.preroll_pct = DCV_RING_PREROLL_PCT;
                rcfg.decode_budget_us = DCV_RING_AHEAD_US;
                (void)sh4der_mpeg2_ring_init(&g_ring, &rcfg);
            }
#endif
            sh4der_fault_beat(&g_fault_crumbs);
            while (sh4der_mpeg2_pvr_ring_has_space(&g_pvr) &&
                   (timer_us_gettime64() - pt0) < 350000ull) {
                const uint64_t io0 = m2->prof_io_us;
                if (sh4der_mpeg2_decode_next(m2, &tmp) <= 0) {
                    account_m2_prof(m2, io0, 0u);
                    break;
                }
                account_m2_prof(m2, io0, tmp.decode_us);
                sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &tmp);
            }
            if (g_ring.enabled) {
                const uint64_t elapsed = timer_us_gettime64() - pt0;
                if (elapsed < 350000ull) {
                    const uint64_t io0 = m2->prof_io_us;
                    sh4der_mpeg2_ring_preroll(&g_ring, m2, (uint32_t)(350000ull - elapsed));
                    account_m2_prof(m2, io0, 0u);
                }
            }
            sh4der_fault_beat(&g_fault_crumbs);
            g_vid_has_pts = 0u;
        } else if (g_vcodec.id == DCV_VCODEC_VQ) {
            /* Pre-roll native PowerVR2 VQ VRAM streaming ring. */
            const uint64_t pt0 = timer_us_gettime64();
            sh4der_fault_beat(&g_fault_crumbs);
            while (!g_vcodec.eof && sh4der_mpeg2_pvr_ring_has_space(&g_pvr) &&
                   (timer_us_gettime64() - pt0) < 350000ull) {
                dcv_codec_frame_t nf;
                if (dcv_vcodec_decode_video(&g_vcodec, &nf) <= 0) break;
                sh4der_mpeg2_pvr_ring_push_vq(&g_pvr, nf.vq_data, nf.vq_bytes,
                                              nf.frame_index, nf.decode_us,
                                              nf.stream_byte_off);
                sh4der_fault_beat(&g_fault_crumbs);
            }
            g_vid_has_pts = 0u;
        } else {
            /* Pre-roll VRAM YUV422 ring + 8 MB Main-RAM overflow ring for H.264 (.MP4). */
            const uint64_t pt0 = timer_us_gettime64();
#if DCV_RING_ENABLE
            {
                sh4der_mpeg2_ring_cfg_t rcfg;
                KSMA_ZERO_OBJECT(&rcfg);
                rcfg.ram_budget_bytes = sh4der_mpeg2_ring_query_ram_budget(
                    DCV_RING_RAM_RESERVE, DCV_RING_RAM_CAP);
                rcfg.max_frames = 0u;
                rcfg.preroll_pct = DCV_RING_PREROLL_PCT;
                rcfg.decode_budget_us = DCV_RING_AHEAD_US;
                (void)sh4der_mpeg2_ring_init(&g_ring, &rcfg);
            }
#endif
            sh4der_fault_beat(&g_fault_crumbs);
            while (!g_vcodec.eof && (timer_us_gettime64() - pt0) < 350000ull) {
                const bool vram_ok = sh4der_mpeg2_pvr_ring_has_space(&g_pvr);
                const bool ram_ok = !vram_ok && g_ring.enabled &&
                    sh4der_mpeg2_ring_can_accept_dims(&g_ring, g_pvr.video_w, g_pvr.video_h);
                dcv_codec_frame_t nf;
                if (!vram_ok && !ram_ok) break;
                if (dcv_vcodec_decode_video(&g_vcodec, &nf) <= 0) {
                    break;
                }
                if (vram_ok) {
                    if (nf.is_native_m2 && m2) {
                        sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &nf.native_frame);
                    } else {
                        sh4der_mpeg2_pvr_ring_push_yuv_strided(&g_pvr, nf.y, nf.y_stride,
                                                               nf.cb, nf.cr, nf.c_stride,
                                                               nf.frame_index, nf.decode_us,
                                                               nf.stream_byte_off);
                    }
                } else {
                    sh4der_mpeg2_ring_push_yuv_strided(&g_ring, nf.y, nf.y_stride,
                                                       nf.cb, nf.cr, nf.c_stride,
                                                       nf.width, nf.height,
                                                       nf.frame_index, nf.decode_us,
                                                       nf.stream_byte_off);
                }
                sh4der_fault_beat(&g_fault_crumbs);
            }
            g_vid_has_pts = 0u;
        }
    }

    if (g_vcodec.has_embedded_audio) {
        audio_open_embedded(g_vcodec.audio_rate, g_vcodec.audio_ch, audio_mode);
    } else {
        audio_open_wav(e->wav_path, audio_mode);
    }
    g_vid_frame_base = g_frame.frame_index;
    g_vid_time_base_us = timer_us_gettime64();
    g_last_tick_us = g_vid_time_base_us;
    g_pause_start_us = g_vid_time_base_us;
    g_avg_work_ms = 0.0f;
    g_cur_q = SH4DER_MPEG2_Q_HIGH;
    g_good_frames = 0;
    *has_frame = 1;
    g_force_render = 2;
    printf("dcv: open_entry ok idx=%lu %s %lux%lu fps=%lu\n",
           (unsigned long)idx, dcv_vcodec_name(&g_vcodec),
           (unsigned long)g_frame.width, (unsigned long)g_frame.height,
           (unsigned long)(g_vcodec.fps + 0.5f));
    fflush(stdout);
    return 0;
}

static void seek_delta_pct(float delta_ratio, int *has_frame, int paused) {
    float cur_ratio = 0.0f;
    float new_ratio;
    float dur_s = (g_pl.count > 0u && g_pl.items[g_vmu.last_track_idx % g_pl.count].duration_sec > 0u)
                      ? (float)g_pl.items[g_vmu.last_track_idx % g_pl.count].duration_sec
                      : 180.0f;
    dcv_codec_frame_t mf;
    sh4der_mpeg2_dec_t *m2 = dcv_vcodec_get_m2_dec(&g_vcodec);

    if (dur_s > 0.0f) {
        cur_ratio = shz_clampf(g_play_sec * shz_invf_fsrra(dur_s), 0.0f, 1.0f);
    }
    new_ratio = shz_clampf(cur_ratio + delta_ratio, 0.0f, 0.99f);
    g_play_sec = new_ratio * dur_s;

    audio_pause();
    sh4der_mpeg2_ring_reset(&g_ring);
    if (g_pvr.initialized) {
        sh4der_mpeg2_pvr_ring_reset(&g_pvr);
    }
    dcv_vcodec_seek_sec(&g_vcodec, g_play_sec, dur_s);
    if (!g_vcodec.has_embedded_audio) {
        audio_seek_ratio(new_ratio, dur_s);
    }
    g_wav_played_base = g_wav_played_bytes;
    g_audio_clock_max_us = 0ull;
    g_audio_got_any = 0;
    g_audio_last_adv_us = timer_us_gettime64();
    dcv_audio_reset(&g_audio_dsp);
    g_vid_time_base_us = timer_us_gettime64();
    g_last_tick_us = g_vid_time_base_us;
    g_pause_start_us = g_vid_time_base_us;

    if (dcv_vcodec_decode_video(&g_vcodec, &mf) > 0) {
        if (mf.is_vq) {
            sh4der_mpeg2_pvr_upload_vq(&g_pvr, mf.vq_data, mf.vq_bytes,
                                       mf.frame_index, mf.decode_us,
                                       mf.stream_byte_off, &g_frame);
        } else if (mf.is_native_m2 && m2) {
            g_frame = mf.native_frame;
            sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_frame);
        } else {
            sh4der_mpeg2_pvr_upload_yuv_strided(&g_pvr, mf.y, mf.y_stride,
                                                mf.cb, mf.cr, mf.c_stride,
                                                mf.frame_index, mf.decode_us,
                                                mf.stream_byte_off, &g_frame);
        }
        g_vid_has_pts = 0u;
        g_vid_pts_base_us = mf.has_pts ? mf.pts_us : 0ull;
        g_vid_pts_cur_us = g_vid_pts_base_us;
        g_vid_frame_base = g_frame.frame_index;
        *has_frame = 1;
        g_force_render = 2;

        /* Pre-roll ~220 ms of post-seek video into VRAM ring while AICA is stopped
           so video and audio launch together without post-seek starvation or drift. */
        {
            const uint64_t pt0 = timer_us_gettime64();
            int pr_cnt = 0;
            while (!g_vcodec.eof && sh4der_mpeg2_pvr_ring_has_space(&g_pvr) &&
                   pr_cnt++ < 8 && (timer_us_gettime64() - pt0) < 220000ull) {
                dcv_codec_frame_t nf;
                if (dcv_vcodec_decode_video(&g_vcodec, &nf) <= 0) break;
                if (nf.is_vq) {
                    sh4der_mpeg2_pvr_ring_push_vq(&g_pvr, nf.vq_data, nf.vq_bytes,
                                                  nf.frame_index, nf.decode_us,
                                                  nf.stream_byte_off);
                } else if (nf.is_native_m2 && m2) {
                    sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &nf.native_frame);
                } else {
                    sh4der_mpeg2_pvr_ring_push_yuv_strided(&g_pvr, nf.y, nf.y_stride,
                                                           nf.cb, nf.cr, nf.c_stride,
                                                           nf.frame_index, nf.decode_us,
                                                           nf.stream_byte_off);
                }
                sh4der_fault_beat(&g_fault_crumbs);
            }
        }
        g_vid_time_base_us = timer_us_gettime64();
        g_last_tick_us = g_vid_time_base_us;
        g_pause_start_us = g_vid_time_base_us;
    }
    if (paused) {
        audio_pause();
    } else if (g_audio_active && g_snd_hnd != SND_STREAM_INVALID) {
        g_wav_played_base = g_wav_played_bytes;
        g_audio_clock_max_us = 0ull;
        g_audio_got_any = 0;
        g_audio_last_adv_us = timer_us_gettime64();
        g_audio_paused = 0;
        snd_stream_volume(g_snd_hnd, g_volume);
        snd_stream_start(g_snd_hnd, (int)g_wav_rate, (g_wav_ch == 2u) ? 1 : 0);
    }
}

/* ======================================================================== */
/* Rendering: 2000s Glass Main Player & Fullscreen Mini-HUD                 */
/* ======================================================================== */

static float get_play_ratio(uint32_t cur_idx, int has_frame) {
    const sh4der_mpeg2_entry_t *e;
    if (!has_frame || g_pl.count == 0u) return 0.0f;
    e = &g_pl.items[cur_idx % g_pl.count];
    if (e->duration_sec > 0u) {
        return shz_clampf(g_play_sec * shz_invf_fsrra((float)e->duration_sec), 0.0f, 1.0f);
    }
    if (g_vcodec.file_size > 0u && g_frame.stream_byte_off > 0u) {
        return shz_clampf((float)g_frame.stream_byte_off * shz_invf_fsrra((float)g_vcodec.file_size),
                          0.0f, 1.0f);
    }
    return 0.0f;
}

static float get_buf_ratio(uint32_t cur_idx, int has_frame, float play_ratio) {
    const sh4der_mpeg2_entry_t *e;
    const sh4der_mpeg2_dec_t *m2 = dcv_vcodec_get_m2_dec(&g_vcodec);
    const uint32_t queued = sh4der_mpeg2_pvr_ring_queued(&g_pvr) + sh4der_mpeg2_ring_queued(&g_ring);
    const size_t bs_unread = (m2 && m2->bs_len > m2->bs_pos) ? (m2->bs_len - m2->bs_pos) : 0u;
    float buf_r = play_ratio;

    if (!has_frame || g_pl.count == 0u) {
        return play_ratio;
    }
    e = &g_pl.items[cur_idx % g_pl.count];
    if (g_vcodec.eof || g_ring.eof || (m2 && m2->eof)) {
        return 1.0f;
    }
    if (queued > 0u && e->duration_sec > 0u) {
        const float fps = (m2 && m2->fps > 1.0f) ? m2->fps : (float)(e->fps ? e->fps : 25u);
        const float total_frames = (float)e->duration_sec * fps;
        float add = (float)queued * shz_invf_fsrra(total_frames);
        /* Keep active buffer visibly distinct (~5 px) even on long 44-min movies. */
        if (add < 0.012f) add = 0.012f;
        buf_r += add;
    }
    if (bs_unread > 0u && m2 && m2->file_size > 0u) {
        buf_r += (float)bs_unread * shz_invf_fsrra((float)m2->file_size);
    }
    return shz_clampf(buf_r, play_ratio, 1.0f);
}

static void render_scene(const dcv_hud_t *hud, sh4der_mpeg2_mode_t mode,
                         int fullscreen, int has_frame) {
    {
        const uint64_t rt0 = timer_us_gettime64();
        pvr_wait_ready();
        g_prof_ready_wait_us += (timer_us_gettime64() - rt0);
    }
    sh4der_pvrx_scene_begin();

    pvr_list_begin(PVR_LIST_OP_POLY);
    if (!fullscreen) {
        hacc_sq_rect(&g_hdr_bg_op, 0.0f, 0.0f, SCR_W, SCR_H, 0.5f,
                     0.0f, 0.0f, 1.0f, 1.0f, HACC_COL_WHITE, HACC_COL_WHITE);
    }
    if (has_frame) {
        sh4der_mpeg2_pvr_draw_op(&g_pvr, &g_frame, hud->vx0, hud->vy0, hud->vx1, hud->vy1);
    }
    pvr_list_finish();

    pvr_list_begin(PVR_LIST_TR_POLY);
    submit_hud_batch(&g_hdr_rect_tr, hud->lbox_rects, hud->lbox_rects_cnt);
    if (has_frame) {
        sh4der_mpeg2_pvr_draw_tr(&g_pvr, mode, hud->vx0, hud->vy0, hud->vx1, hud->vy1);
    }
    submit_hud_batch(&g_hdr_rect_tr,  hud->static_rects, hud->static_rects_cnt);
    submit_hud_batch(&g_hdr_rect_tr,  hud->scrub_rects,  hud->scrub_rects_cnt);
    submit_hud_batch(&g_hdr_icons_tr, hud->static_icons, hud->static_icons_cnt);
    submit_hud_batch(&g_hdr_icons_tr, hud->scrub_icons,  hud->scrub_icons_cnt);
    submit_hud_batch(&g_hdr_saira_tr, hud->static_text,  hud->static_text_cnt);
    submit_hud_batch(&g_hdr_saira_tr, hud->scrub_text,   hud->scrub_text_cnt);
    submit_hud_batch(&g_hdr_saira_tr, hud->stats_text,   hud->stats_text_cnt);
    submit_hud_batch(&g_hdr_rect_tr,  hud->toast_rects,  hud->toast_rects_cnt);
    submit_hud_batch(&g_hdr_saira_tr, hud->toast_text,   hud->toast_text_cnt);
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

static void player_heartbeat(void *ctx) {
    (void)ctx;
    sh4der_fault_beat(&g_fault_crumbs);
    if (g_audio_active && !g_audio_paused && g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_poll(g_snd_hnd);
    }
}

static void render_pvr_boot_status(const char *line1, const char *line2) {
    sh4der_pvrx_scene_begin();

    pvr_list_begin(PVR_LIST_OP_POLY);
    hacc_sq_rect(&g_hdr_bg_op, 0.0f, 0.0f, SCR_W, SCR_H, 0.5f, 0.0f, 0.0f, 1.0f, 1.0f,
                 HACC_COL_WHITE, HACC_COL_WHITE);
    pvr_list_finish();

    pvr_list_begin(PVR_LIST_TR_POLY);
    draw_glass_panel(40.0f, 150.0f, 600.0f, 330.0f, 10.0f, 0xd0102a72u, 0xe89ad4ffu, 1);
    draw_saira_boot(72.0f, 184.0f, 11.0f, 1.0f, HACC_COL_WHITE, "AVCAST " DCV_VERSION " LOADING...");
    draw_rect(68.0f, 214.0f, 572.0f, 215.0f, 10.5f, 0xa08cc8ffu);
    if (line1) {
        draw_saira_boot(72.0f, 236.0f, 11.0f, 0.80f, 0xffeef8ffu, line1);
    }
    if (line2) {
        draw_saira_boot(72.0f, 268.0f, 11.0f, 0.72f, 0xffb8dcffu, line2);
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
    int row = ROW_TRANSPORT, col = TB_PLAYPAUSE, captured = 0;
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
    float mode_fps[SH4DER_MPEG2_MODE_COUNT] = { 0.0f, 0.0f };


    /* KOS already selected the cable and initialised the RGB565 display. */
    boot_vram_clear(0x045fu);
    boot_log_vram("AVCast Media Player " DCV_VERSION);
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

    dcv_vmu_init_defaults(&g_vmu);
    if (dcv_vmu_load(&g_vmu) == 0) {
        uint32_t k;
        loop_mode = (sh4der_mpeg2_loop_t)(g_vmu.loop_mode % SH4DER_MPEG2_LOOP_COUNT);
        audio_mode = (al_output_mode_t)(g_vmu.audio_mode % 3u);
        for (k = 0u; k < g_pl.count; k++) {
            if (dcv_vmu_hash(g_pl.items[k].m2v_path) == g_vmu.last_path_hash) {
                cur_idx = k;
                sel_idx = k;
                break;
            }
        }
        show_toast("Loaded VMU Save");
    }

    dcv_hud_init(&g_hud);
    dcv_vmu_lcd_init(&g_vmu_lcd);
    dcv_codec_set_heartbeat(player_heartbeat, NULL);
    render_pvr_boot_status("Preparing playback controls...", "Select Play to start video");
    printf("dcv: lazy .M2V ring buffer enabled (freed for .MP4/.MPG)\n");
    fflush(stdout);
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
        if (trig & CONT_Y) {
            mode = (sh4der_mpeg2_mode_t)(((int)mode + 1) % SH4DER_MPEG2_MODE_COUNT);
            show_toast((mode == SH4DER_MPEG2_MODE_YUV_ACC2)
                           ? "PostFX: YUV + ACC2" : "PostFX: Direct YUV");
        }
        if (trig & (1u << 28)) {
            cur_idx = (cur_idx == 0u) ? (g_pl.count - 1u) : (cur_idx - 1u);
            sel_idx = cur_idx;
            open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps);
            paused = !has_frame;
            next_frame_us = timer_us_gettime64();
        }
        if (trig & (1u << 29)) {
            cur_idx = (cur_idx + 1u) % g_pl.count;
            sel_idx = cur_idx;
            open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps);
            paused = !has_frame;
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
            if (trig & CONT_DPAD_LEFT)  seek_delta_pct(-0.025f, &has_frame, paused);
            if (trig & CONT_DPAD_RIGHT) seek_delta_pct(+0.025f, &has_frame, paused);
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
                        if (col == TB_STOP)       { if (has_frame) { set_paused(&paused, 1, &next_frame_us); seek_delta_pct(-1.0f, &has_frame, paused); } }
                        else if (col == TB_PLAYPAUSE) {
                            if (!has_frame) {
                                open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps);
                                paused = !has_frame;
                                next_frame_us = timer_us_gettime64();
                            } else {
                                set_paused(&paused, !paused, &next_frame_us);
                            }
                        }
                        else if (col == TB_RW)    { if (has_frame) seek_delta_pct(-0.05f, &has_frame, paused); }
                        else if (col == TB_FF)    { if (has_frame) seek_delta_pct(+0.05f, &has_frame, paused); }
                        else if (col == TB_PREV)  { cur_idx = (cur_idx == 0u) ? (g_pl.count - 1u) : (cur_idx - 1u); sel_idx = cur_idx; open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps); paused = !has_frame; next_frame_us = timer_us_gettime64(); }
                        else if (col == TB_NEXT)  { cur_idx = (cur_idx + 1u) % g_pl.count; sel_idx = cur_idx; open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps); paused = !has_frame; next_frame_us = timer_us_gettime64(); }
                        else if (col == TB_VOL || col == TB_AUDIO) { captured = 1; }
                    } else if (row == ROW_ACTIONS) {
                        if (col == AB_FULL)        fullscreen = has_frame;
                        else if (col == AB_MODE) {
                            mode = (sh4der_mpeg2_mode_t)(((int)mode + 1) % SH4DER_MPEG2_MODE_COUNT);
                            show_toast((mode == SH4DER_MPEG2_MODE_YUV_ACC2)
                                           ? "PostFX: YUV + ACC2" : "PostFX: Direct YUV");
                        }
                        else if (col == AB_CONFIG) {
                            loop_mode = (sh4der_mpeg2_loop_t)(((int)loop_mode + 1) % SH4DER_MPEG2_LOOP_COUNT);
                            g_vmu.loop_mode = (uint8_t)loop_mode;
                        } else if (col == AB_THEME) {
                            char tbuf[32];
                            g_vmu.theme_idx = (uint8_t)((g_vmu.theme_idx + 1u) % DCV_THEME_COUNT);
                            snprintf(tbuf, sizeof(tbuf), "Theme: %s", dcv_theme_get(g_vmu.theme_idx)->name);
                            show_toast(tbuf);
                            (void)dcv_vmu_save(&g_vmu);
                        } else if (col == AB_SAVE) {
                            char tbuf[40];
                            g_vmu.loop_mode = (uint8_t)loop_mode;
                            g_vmu.audio_mode = (uint8_t)audio_mode;
                            if (g_pl.count > 0u) {
                                g_vmu.last_track_idx = cur_idx;
                                dcv_vmu_set_mark(&g_vmu, g_pl.items[cur_idx].m2v_path,
                                                 (uint32_t)(g_play_sec < 0.0f ? 0.0f : g_play_sec),
                                                 g_frame.stream_byte_off);
                            }
                            if (dcv_vmu_save(&g_vmu) == 0) {
                                const uint32_t s = (uint32_t)(g_play_sec < 0.0f ? 0.0f : g_play_sec);
                                snprintf(tbuf, sizeof(tbuf), "Saved %02lu:%02lu -> VMU",
                                         (unsigned long)(s / 60u), (unsigned long)(s % 60u));
                                show_toast(tbuf);
                            } else {
                                show_toast("No VMU found");
                            }
                        } else if (col == AB_EXIT)   { sh4der_fault_disarm(); break; }
                    }
                }
            }
        }

        /* Present next due frame (VRAM ring -> Main-RAM ring -> direct), synced to audio clock. */
        sh4der_fault_stage(&g_fault_crumbs, "decode");
        now = timer_us_gettime64();
        if (has_frame && !paused) {
            const float dt_sec = (g_last_tick_us > 0ull && now > g_last_tick_us)
                                     ? ((float)(now - g_last_tick_us) * 0.000001f)
                                     : 0.0f;
            const float fps = (g_vcodec.fps > 1.0f) ? g_vcodec.fps : 25.0f;
            const uint32_t period = (uint32_t)(1000000.0f / fps + 0.5f);
            const uint64_t clock_us = get_audio_clock_us();
            const uint64_t video_us = g_vid_has_pts
                ? ((g_vid_pts_cur_us >= g_vid_pts_base_us)
                       ? (g_vid_pts_cur_us - g_vid_pts_base_us)
                       : 0ull)
                : ((g_frame.frame_index >= g_vid_frame_base)
                       ? (uint64_t)(((double)(g_frame.frame_index - g_vid_frame_base) * 1000000.0) / (double)fps)
                       : 0ull);
            const int32_t lag_ms = (int32_t)(((int64_t)clock_us - (int64_t)video_us) / 1000);
            const uint32_t total_q = sh4der_mpeg2_pvr_ring_queued(&g_pvr) + sh4der_mpeg2_ring_queued(&g_ring);
            const float dur_max = (g_pl.items[cur_idx].duration_sec > 0u)
                                      ? (float)g_pl.items[cur_idx].duration_sec
                                      : 99999.0f;

            g_last_tick_us = now;
            if (dt_sec > 0.0f && dt_sec < 0.5f) {
                g_play_sec = shz_clampf(g_play_sec + dt_sec, 0.0f, dur_max);
            }

            if (g_audio_active) snd_stream_poll(g_snd_hnd);

            {
                const float period_ms = (float)period * 0.001f;
                const float eff_ms = (g_avg_work_ms > avg_dec_ms) ? g_avg_work_ms : avg_dec_ms;
                if ((lag_ms > 160 && total_q < 4u) || eff_ms > period_ms * 1.45f) {
                    g_cur_q = SH4DER_MPEG2_Q_SKIP_B;
                    g_good_frames = 0;
                } else if ((lag_ms > 90 && total_q < 8u) || eff_ms > period_ms * 1.18f) {
                    g_cur_q = SH4DER_MPEG2_Q_FAST;
                    g_good_frames = 0;
                } else if ((lag_ms > 40 && total_q < 12u) || eff_ms > period_ms * 0.98f) {
                    g_cur_q = SH4DER_MPEG2_Q_MED;
                    g_good_frames = 0;
                } else if (lag_ms < 25 && eff_ms < period_ms * 0.78f) {
                    g_good_frames++;
                    if (g_good_frames >= 15 && g_cur_q > SH4DER_MPEG2_Q_HIGH) {
                        g_cur_q--;
                        g_good_frames = 0;
                    }
                }
            }
            dcv_vcodec_set_quality(&g_vcodec, g_cur_q);

            if (clock_us + 8000ull >= video_us) {
                sh4der_mpeg2_dec_t *m2 = dcv_vcodec_get_m2_dec(&g_vcodec);
                const uint64_t work_t0 = timer_us_gettime64();
                const uint32_t prev_fidx = g_frame.frame_index;
                int got = 0;

                /* 1. Zero-copy pop straight from VRAM streaming ring (drop stale frames if lagging). */
                if (sh4der_mpeg2_pvr_ring_pop(&g_pvr, &g_frame) > 0) {
                    int drop_guard = 0;
                    while (lag_ms > 80 && sh4der_mpeg2_pvr_ring_queued(&g_pvr) > 0u &&
                           drop_guard++ < 6) {
                        const uint64_t cur_vid_us = (g_frame.frame_index >= g_vid_frame_base)
                            ? (uint64_t)(((double)(g_frame.frame_index - g_vid_frame_base) * 1000000.0) / (double)fps)
                            : 0ull;
                        if ((int64_t)clock_us - (int64_t)cur_vid_us <= 25000ll) break;
                        (void)sh4der_mpeg2_pvr_ring_pop(&g_pvr, &g_frame);
                    }
                    g_vid_has_pts = 0u;
                    got = 1;
                } else if (g_ring.enabled && sh4der_mpeg2_ring_queued(&g_ring) > 0u) {
                    /* 2. Pop from Main-RAM overflow ring (dropping stale frames if behind audio). */
                    sh4der_mpeg2_frame_t next_frame;
                    int32_t next_slot = -1;
                    if (sh4der_mpeg2_ring_pop(&g_ring, &next_frame, &next_slot) > 0) {
                        int drop_guard = 0;
                        while (lag_ms > 80 && sh4der_mpeg2_ring_queued(&g_ring) > 0u &&
                               drop_guard++ < 6) {
                            const uint64_t cur_vid_us = (next_frame.frame_index >= g_vid_frame_base)
                                ? (uint64_t)(((double)(next_frame.frame_index - g_vid_frame_base) * 1000000.0) / (double)fps)
                                : 0ull;
                            if ((int64_t)clock_us - (int64_t)cur_vid_us <= 25000ll) break;
                            sh4der_mpeg2_ring_release(&g_ring, next_slot);
                            if (sh4der_mpeg2_ring_pop(&g_ring, &next_frame, &next_slot) <= 0) {
                                next_slot = -1;
                                break;
                            }
                        }
                        if (next_slot >= 0) {
                            sh4der_fault_stage(&g_fault_crumbs, "upload");
                            sh4der_mpeg2_pvr_upload_frame(&g_pvr, &next_frame);
                            sh4der_mpeg2_ring_release(&g_ring, next_slot);
                            next_frame.y = NULL;
                            next_frame.cb = NULL;
                            next_frame.cr = NULL;
                            g_frame = next_frame;
                            g_vid_has_pts = 0u;
                            got = 1;
                        }
                    }
                } else if (!g_vcodec.eof) {
                    /* 3. Direct multi-codec decode fallback (.M2V / .MPG / .MP4 / .VQV).
                          When lagging > 100 ms, skip VRAM upload on stale frames to catch up. */
                    dcv_codec_frame_t mf;
                    int rc = dcv_vcodec_decode_video(&g_vcodec, &mf);
                    int skip_guard = 0;
                    if (g_audio_active) snd_stream_poll(g_snd_hnd);
                    while (rc > 0 && lag_ms > 100 && skip_guard++ < 3 && !g_vcodec.eof) {
                        const uint64_t cur_vid_us = (mf.frame_index >= g_vid_frame_base)
                            ? (uint64_t)(((double)(mf.frame_index - g_vid_frame_base) * 1000000.0) / (double)fps)
                            : 0ull;
                        if ((int64_t)clock_us - (int64_t)cur_vid_us <= 35000ll) break;
                        rc = dcv_vcodec_decode_video(&g_vcodec, &mf);
                        if (g_audio_active) snd_stream_poll(g_snd_hnd);
                    }
                    if (rc > 0) {
                        sh4der_fault_stage(&g_fault_crumbs, "upload");
                        if (mf.is_vq) {
                            sh4der_mpeg2_pvr_upload_vq(&g_pvr, mf.vq_data, mf.vq_bytes,
                                                       mf.frame_index, mf.decode_us,
                                                       mf.stream_byte_off, &g_frame);
                        } else if (mf.is_native_m2 && m2) {
                            g_frame = mf.native_frame;
                            sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_frame);
                        } else {
                            sh4der_mpeg2_pvr_upload_yuv_strided(&g_pvr, mf.y, mf.y_stride,
                                                                mf.cb, mf.cr, mf.c_stride,
                                                                mf.frame_index, mf.decode_us,
                                                                mf.stream_byte_off, &g_frame);
                        }
                        if (mf.has_pts) {
                            g_vid_has_pts = 1u;
                            g_vid_pts_cur_us = mf.pts_us;
                            if (mf.pts_sec > 0.0f && mf.pts_sec <= dur_max) {
                                g_play_sec = mf.pts_sec;
                            }
                        }
                        got = 1;
                    }
                }

                if (got) {
                    const uint64_t work_us = timer_us_gettime64() - work_t0;
                    const uint32_t df = (g_frame.frame_index > prev_fidx)
                                            ? (g_frame.frame_index - prev_fidx) : 1u;
                    const float wms = ((float)work_us * 0.001f) * shz_invf_fsrra((float)df);
                    g_avg_work_ms = (g_avg_work_ms > 0.1f)
                                        ? (g_avg_work_ms * 0.80f + wms * 0.20f)
                                        : wms;
                    if (g_force_render < 1) g_force_render = 1;
                    avg_dec_ms = avg_dec_ms * 0.85f + ((float)g_frame.decode_us * 0.001f) * 0.15f;
                    next_frame_us += period;
                    if (now > next_frame_us + (uint64_t)period * 2u) {
                        next_frame_us = now;
                    }
                    fps_frames++;
                } else if (g_vcodec.eof || (m2 && m2->eof) || g_ring.eof) {
                    if (loop_mode == SH4DER_MPEG2_LOOP_ONE) {
                        open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps);
                        next_frame_us = timer_us_gettime64();
                    } else if (loop_mode == SH4DER_MPEG2_LOOP_ALL) {
                        cur_idx = (cur_idx + 1u) % g_pl.count;
                        sel_idx = cur_idx;
                        open_playlist_entry(cur_idx, audio_mode, &has_frame, &avg_dec_ms, mode_fps);
                        next_frame_us = timer_us_gettime64();
                    } else {
                        set_paused(&paused, 1, &next_frame_us);
                    }
                }
            }
        } else {
            g_last_tick_us = now;
        }

        if (now - last_fps_us >= 1000000u) {
            const uint64_t elapsed_us = now - last_fps_us;
            dcv_codec_prof_t cp;
            sh4der_mpeg2_pvr_prof_t pp;
            uint64_t rwait_us = g_prof_ready_wait_us;
            g_prof_ready_wait_us = 0ull;

            dcv_prof_take(&cp);
            sh4der_mpeg2_pvr_prof_take(&g_pvr, &pp);

            disp_fps = (float)fps_frames * 1000000.0f * shz_invf_fsrra((float)elapsed_us);
            if (!paused && has_frame) {
                mode_fps[(int)mode] = disp_fps;
                if (fps_frames > 0u) {
                    const uint32_t f = fps_frames;
                    const uint32_t io_ms  = (uint32_t)(cp.io_us / (uint64_t)(f * 1000u));
                    const uint32_t vd_ms  = (uint32_t)(cp.vdec_us / (uint64_t)(f * 1000u));
                    const uint32_t ad_ms  = (uint32_t)(cp.adec_us / (uint64_t)(f * 1000u));
                    const uint32_t pk_ms  = (uint32_t)(pp.pack_us / (uint64_t)(f * 1000u));
                    const uint32_t sq_ms  = (uint32_t)(pp.sq_us / (uint64_t)(f * 1000u));
                    const uint32_t yw_ms  = (uint32_t)(pp.yuv_wait_us / (uint64_t)(f * 1000u));
                    const uint32_t sw_ms  = (uint32_t)(pp.scene_wait_us / (uint64_t)(f * 1000u));
                    const uint32_t rw_ms  = (uint32_t)(rwait_us / (uint64_t)(f * 1000u));
                    const uint32_t kbps   = (uint32_t)(((cp.io_bytes * 1000ull) / elapsed_us) * 1000ull / 1024ull);
                    snprintf(g_perf_line, sizeof(g_perf_line),
                             "io:%lu v:%lu a:%lu pk:%lu sq:%lu w:%lu",
                             (unsigned long)io_ms, (unsigned long)vd_ms,
                             (unsigned long)ad_ms, (unsigned long)pk_ms,
                             (unsigned long)sq_ms, (unsigned long)(yw_ms + sw_ms + rw_ms));
                    printf("dcv: perf fps=%.1f io=%lums(%luKiB/s) vdec=%lums adec=%lums "
                           "pack=%lums sq=%lums yw=%lums sw=%lums rw=%lums to=%lu/%lu\n",
                           (double)disp_fps,
                           (unsigned long)io_ms, (unsigned long)kbps,
                           (unsigned long)vd_ms, (unsigned long)ad_ms,
                           (unsigned long)pk_ms, (unsigned long)sq_ms,
                           (unsigned long)yw_ms, (unsigned long)sw_ms,
                           (unsigned long)rw_ms,
                           (unsigned long)pp.yuv_timeouts,
                           (unsigned long)pp.scene_timeouts);
                    fflush(stdout);
                }
            }
            fps_frames = 0u;
            last_fps_us = now;
        }

        if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);

        sh4der_fault_stage(&g_fault_crumbs, "render");
        {
            dcv_hud_state_t hud_st;
            const float play_r = get_play_ratio(cur_idx, has_frame);
            const float buf_r  = get_buf_ratio(cur_idx, has_frame, play_r);
            uint32_t hud_dirty;
            KSMA_ZERO_OBJECT(&hud_st);
            hud_st.video_w      = g_frame.width;
            hud_st.video_h      = g_frame.height;
            hud_st.fullscreen   = (uint8_t)(fullscreen ? 1u : 0u);
            hud_st.show_hud     = (uint8_t)(show_hud ? 1u : 0u);
            hud_st.has_frame    = (uint8_t)(has_frame ? 1u : 0u);
            hud_st.paused       = (uint8_t)(paused ? 1u : 0u);
            hud_st.cur_idx      = cur_idx;
            hud_st.sel_idx      = sel_idx;
            hud_st.wav_rate     = g_wav_rate;
            hud_st.row          = row;
            hud_st.col          = col;
            hud_st.captured     = captured;
            hud_st.vol_pct      = (g_volume * 100) / 255;
            hud_st.theme_idx    = g_vmu.theme_idx;
            hud_st.vcodec_id    = (uint8_t)g_vcodec.id;
            hud_st.mode         = mode;
            hud_st.audio_mode   = audio_mode;
            hud_st.loop_mode    = loop_mode;
            hud_st.vcodec_name  = dcv_vcodec_name(&g_vcodec);
            hud_st.cur_sec      = (uint32_t)(g_play_sec < 0.0f ? 0.0f : g_play_sec);
            hud_st.play_ratio   = play_r;
            hud_st.buf_ratio    = buf_r;
            hud_st.disp_fps_i   = (int)(disp_fps + 0.5f);
            hud_st.avg_dec_ms_i = (int)(avg_dec_ms + 0.5f);
            hud_st.cur_q        = g_cur_q;
            hud_st.mode_fps_i[0] = (int)(mode_fps[0] + 0.5f);
            hud_st.mode_fps_i[1] = (int)(mode_fps[1] + 0.5f);
            hud_st.perf_line    = g_perf_line;
            hud_st.toast_text   = g_toast;
            hud_st.toast_active = (uint8_t)((g_toast[0] != '\0' && now < g_toast_until_us) ? 1u : 0u);

            hud_dirty = dcv_hud_update(&g_hud, &hud_st, &g_pl);
            if (hud_dirty != DCV_HUD_DIRTY_NONE) {
                const int need = (paused || !has_frame) ? 2 : 1;
                if (g_force_render < need) {
                    g_force_render = need;
                }
            }
            if (g_force_render > 0) {
                render_scene(&g_hud, mode, fullscreen, has_frame);
                g_force_render--;
            } else if (paused) {
                thd_sleep(4);
            }
        }
        if (g_pl.count > 0u) {
            const sh4der_mpeg2_entry_t *ve = &g_pl.items[cur_idx % g_pl.count];
            dcv_vmu_lcd_tick(&g_vmu_lcd, now, ve->title,
                             (uint32_t)(g_play_sec + 0.5f),
                             ve->duration_sec,
                             has_frame ? paused : 1);
        }

        /* Overlapped VRAM-first look-ahead for all codecs (.M2V / .MPG / .MP4). */
        {
            sh4der_mpeg2_dec_t *m2 = dcv_vcodec_get_m2_dec(&g_vcodec);
            if (has_frame) {
                const float la_fps = (g_vcodec.fps > 1.0f) ? g_vcodec.fps : 25.0f;
                const uint32_t la_period = (uint32_t)(1000000.0f / la_fps);
                const uint64_t la_clock_us = get_audio_clock_us();
                const uint64_t la_vid_us = g_vid_has_pts
                    ? ((g_vid_pts_cur_us >= g_vid_pts_base_us)
                           ? (g_vid_pts_cur_us - g_vid_pts_base_us)
                           : 0ull)
                    : ((g_frame.frame_index >= g_vid_frame_base)
                           ? (uint64_t)(g_frame.frame_index - g_vid_frame_base) * (uint64_t)la_period
                           : 0ull);
                const uint64_t spare_us = (la_vid_us > la_clock_us)
                                              ? (la_vid_us - la_clock_us)
                                              : 0ull;
                const uint64_t ahead_us = g_ring.decode_budget_us
                                              ? (uint64_t)g_ring.decode_budget_us
                                              : (uint64_t)DCV_RING_AHEAD_US;

                /* 1. Promote oldest RAM-ring frame into free VRAM slot for ALL codecs. */
                if (sh4der_mpeg2_pvr_ring_has_space(&g_pvr) &&
                    sh4der_mpeg2_ring_queued(&g_ring) > 0u) {
                    sh4der_mpeg2_frame_t rf;
                    int32_t rslot = -1;
                    if (sh4der_mpeg2_ring_pop(&g_ring, &rf, &rslot) > 0) {
                        sh4der_fault_stage(&g_fault_crumbs, "upload");
                        sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &rf);
                        sh4der_mpeg2_ring_release(&g_ring, rslot);
                    }
                }

                if ((g_vcodec.id == DCV_VCODEC_MPEG2 || g_vcodec.id == DCV_VCODEC_MPEG1) && m2) {
                    /* 2. Decode one frame ahead only when paused or spare time remains (never stall). */
                    if (!m2->eof && !g_ring.eof &&
                        (paused || spare_us >= ahead_us)) {
                        sh4der_fault_stage(&g_fault_crumbs, "lookahead");
                        if (sh4der_mpeg2_ring_queued(&g_ring) == 0u &&
                            sh4der_mpeg2_pvr_ring_has_space(&g_pvr)) {
                            const uint64_t io0 = m2->prof_io_us;
                            sh4der_mpeg2_frame_t tmp;
                            if (sh4der_mpeg2_decode_next(m2, &tmp) > 0) {
                                account_m2_prof(m2, io0, tmp.decode_us);
                                sh4der_mpeg2_pvr_ring_push_yuv(&g_pvr, &tmp);
                            } else {
                                account_m2_prof(m2, io0, 0u);
                            }
                        } else if (g_ring.enabled && sh4der_mpeg2_ring_can_accept(&g_ring, m2)) {
                            const uint64_t io0 = m2->prof_io_us;
                            const uint64_t dt0 = timer_us_gettime64();
                            const int rc = sh4der_mpeg2_ring_decode_one(&g_ring, m2);
                            const uint32_t dec_us = (rc > 0) ? (uint32_t)(timer_us_gettime64() - dt0) : 0u;
                            account_m2_prof(m2, io0, dec_us);
                        }
                        if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);
                    }
                } else if (g_vcodec.id == DCV_VCODEC_VQ) {
                    if (!g_vcodec.eof && sh4der_mpeg2_pvr_ring_has_space(&g_pvr) &&
                        (paused || spare_us >= ahead_us)) {
                        dcv_codec_frame_t nf;
                        sh4der_fault_stage(&g_fault_crumbs, "lookahead");
                        if (dcv_vcodec_decode_video(&g_vcodec, &nf) > 0) {
                            sh4der_mpeg2_pvr_ring_push_vq(&g_pvr, nf.vq_data, nf.vq_bytes,
                                                          nf.frame_index, nf.decode_us,
                                                          nf.stream_byte_off);
                        }
                        if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);
                    }
                } else if (!g_vcodec.eof && (paused || spare_us >= ahead_us)) {
                    /* Native SH-4 H.264 (.MP4) VRAM + Main-RAM overflow look-ahead. */
                    const bool vram_ok = (sh4der_mpeg2_ring_queued(&g_ring) == 0u) &&
                                         sh4der_mpeg2_pvr_ring_has_space(&g_pvr);
                    const bool ram_ok = !vram_ok && g_ring.enabled &&
                        sh4der_mpeg2_ring_can_accept_dims(&g_ring, g_pvr.video_w, g_pvr.video_h);
                    if (vram_ok || ram_ok) {
                        dcv_codec_frame_t nf;
                        sh4der_fault_stage(&g_fault_crumbs, "lookahead");
                        if (dcv_vcodec_decode_video(&g_vcodec, &nf) > 0) {
                            if (vram_ok) {
                                sh4der_mpeg2_pvr_ring_push_yuv_strided(&g_pvr, nf.y, nf.y_stride,
                                                                       nf.cb, nf.cr, nf.c_stride,
                                                                       nf.frame_index, nf.decode_us,
                                                                       nf.stream_byte_off);
                            } else {
                                sh4der_mpeg2_ring_push_yuv_strided(&g_ring, nf.y, nf.y_stride,
                                                                   nf.cb, nf.cr, nf.c_stride,
                                                                   nf.width, nf.height,
                                                                   nf.frame_index, nf.decode_us,
                                                                   nf.stream_byte_off);
                            }
                        }
                        if (g_audio_active && !paused) snd_stream_poll(g_snd_hnd);
                    }
                }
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
            if (has_frame) {
                seek_delta_pct(0.18f, &has_frame, paused);
            }
        } else if (loop_frames == 12u) {
            pvr_sync_if_busy();
            dcv_flycast_take_shot("dcv_main_ui");
            fullscreen = 1;
        } else if (loop_frames == 16u) {
            sh4der_pvrx_ta_t ta;
            sh4der_pvrx_ta_errors(&ta);
            pvr_sync_if_busy();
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
    dcv_vcodec_close(&g_vcodec);
    if (playback_ready) {
        audio_close();
        snd_stream_shutdown();
    }
    if (pvr_ready) {
        sh4der_mpeg2_pvr_free(&g_pvr);
    }
    sh4der_mpeg2_ring_free(&g_ring);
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
