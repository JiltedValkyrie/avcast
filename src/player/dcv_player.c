/*
   dc-videocodec: Dreamcast Hybrid MPEG-2 Video Player + Audio Lab Spatial Output

   dcv_player.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, SH4DER-PVR, HACC, Audio Lab
*/

/** \file    dcv_player.c
    \brief   Dreamcast MPEG-2 video player with playlist browser UI, standard
             playback controls, timeline scrubber, AICA WAV streaming with live
             Audio Lab output modes (STEREO / PRO LOGIC II / BINAURAL HP), and
             live video mode switching (HYBRID HACC / HACC+POST / SH-4 YUV).

    Zero forbidden calls: no sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#include "sh4der_mpeg2.h"
#include "dcv_audio.h"

#include <kos.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/sound/stream.h>
#include <dc/sq.h>
#include <arch/timer.h>
#include <stdio.h>
#include <stdint.h>

#include "sh4der_pvrx.h"
#include "sh4der_sqsend.h"

#define SCR_W           640.0f
#define SCR_H           480.0f
#define VBUF_BYTES      (1024u * 1024u)
#define OPB_OVERFLOW    3

#define FONT_TEX_W      256u
#define FONT_TEX_H      256u
#define FONT_BYTES      (FONT_TEX_W * FONT_TEX_H * 2u)
#define GLYPH_W         12u
#define GLYPH_H         24u
#define GLYPH_CELL_W    16u
#define FONT_FIRST_CH   32u
#define FONT_LAST_CH    127u

#define WAV_BUF_BYTES   32768u
#define QUIT_MASK       (CONT_START | CONT_A | CONT_B | CONT_X | CONT_Y)

typedef enum ui_state {
    UI_PLAYLIST = 0,
    UI_PLAYING  = 1
} ui_state_t;

static sh4der_mpeg2_dec_t      g_dec;
static sh4der_mpeg2_pvr_t      g_pvr;
static sh4der_mpeg2_playlist_t g_pl;
static sh4der_mpeg2_frame_t    g_frame;
static dcv_audio_dsp_t         g_audio_dsp;

static uint16_t       g_font_ram[FONT_TEX_W * FONT_TEX_H] __attribute__((aligned(32)));
static uint16_t       g_glyph_tmp[GLYPH_W * GLYPH_H];
static pvr_ptr_t      g_font_vram;
static pvr_poly_hdr_t g_hdr_rect_op;
static pvr_poly_hdr_t g_hdr_rect_tr;
static pvr_poly_hdr_t g_hdr_font_tr;

/* AICA WAV streaming state */
static FILE            *g_wav_fp;
static uint32_t         g_wav_data_off;
static uint32_t         g_wav_data_size;
static uint32_t         g_wav_rate;
static uint32_t         g_wav_ch;
static snd_stream_hnd_t g_snd_hnd = SND_STREAM_INVALID;
static uint8_t          g_wav_buf[WAV_BUF_BYTES] __attribute__((aligned(32)));
static int              g_audio_active;
static int              g_volume = 220;
static char             g_status[80];

static const char *mode_name(sh4der_mpeg2_mode_t m) {
    switch (m) {
    case SH4DER_MPEG2_MODE_HYBRID_HACC:      return "HYBRID HACC";
    case SH4DER_MPEG2_MODE_HYBRID_HACC_POST: return "HACC+POST";
    default:                                 return "SH-4 YUV";
    }
}

static const char *loop_name(sh4der_mpeg2_loop_t l) {
    switch (l) {
    case SH4DER_MPEG2_LOOP_ONE: return "LOOP ONE";
    case SH4DER_MPEG2_LOOP_ALL: return "LOOP ALL";
    default:                    return "LOOP OFF";
    }
}

static const char *pic_char(uint8_t pt) {
    if (pt == SH4DER_MPEG2_PIC_I) return "I";
    if (pt == SH4DER_MPEG2_PIC_P) return "P";
    return "B";
}

/* ======================================================================== */
/* Bitmap font & UI rect helpers                                            */
/* ======================================================================== */

static void build_font_atlas(void) {
    uint32_t c, x, y;
    void *sq;

    shz_memset8(g_font_ram, 0u, sizeof(g_font_ram));
    for (c = FONT_FIRST_CH; c < FONT_LAST_CH; c++) {
        uint32_t idx = c - FONT_FIRST_CH;
        uint32_t bx = (idx & 15u) * GLYPH_CELL_W;
        uint32_t by = (idx >> 4) * GLYPH_H;

        ksma_zero_bytes(g_glyph_tmp, sizeof(g_glyph_tmp));
        bfont_draw(g_glyph_tmp, GLYPH_W, false, (int)c);
        for (y = 0u; y < GLYPH_H; y++) {
            uint32_t dst_row = (by + y) * FONT_TEX_W + bx;
            for (x = 0u; x < GLYPH_W; x++) {
                if (g_glyph_tmp[y * GLYPH_W + x] != 0u) {
                    g_font_ram[dst_row + x] = 0xffffu;
                    g_font_ram[dst_row + x + 1u] = 0xffffu;
                }
            }
        }
    }

    sq = sq_lock((void *)(PVR_TA_TEX_MEM | ((uintptr_t)g_font_vram & 0x007fffffu)));
    shz_sq_memcpy32(sq, g_font_ram, FONT_BYTES);
    sq_unlock();
}

static void init_ui_headers(void) {
    pvr_poly_cxt_t cxt;

    pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    pvr_poly_compile(&g_hdr_rect_op, &cxt);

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
                     (int)FONT_TEX_W, (int)FONT_TEX_H,
                     g_font_vram, PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.alpha = PVR_ALPHA_ENABLE;
    cxt.txr.env = PVR_TXRENV_MODULATE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.blend.src = PVR_BLEND_SRCALPHA;
    cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
    pvr_poly_compile(&g_hdr_font_tr, &cxt);
}

static void draw_rect_op(float x0, float y0, float x1, float y1, float z, uint32_t col) {
    hacc_sq_rect(&g_hdr_rect_op, x0, y0, x1, y1, z, 0.0f, 0.0f, 1.0f, 1.0f, col, col);
}

static void draw_rect_tr(float x0, float y0, float x1, float y1, float z, uint32_t col) {
    hacc_sq_rect(&g_hdr_rect_tr, x0, y0, x1, y1, z, 0.0f, 0.0f, 1.0f, 1.0f, col, col);
}

static void draw_text(float x, float y, float z, float scale, uint32_t col, const char *s) {
    const float inv_w = shz_invf_fsrra((float)FONT_TEX_W);
    const float inv_h = shz_invf_fsrra((float)FONT_TEX_H);
    const float cw = (float)GLYPH_W * scale;
    const float ch = (float)GLYPH_H * scale;
    float cx = x;

    while (*s != '\0') {
        uint8_t ch_b = (uint8_t)*s++;
        if (ch_b >= FONT_FIRST_CH && ch_b < FONT_LAST_CH) {
            uint32_t idx = (uint32_t)(ch_b - FONT_FIRST_CH);
            float u0 = (float)((idx & 15u) * GLYPH_CELL_W) * inv_w;
            float v0 = (float)((idx >> 4) * GLYPH_H) * inv_h;
            hacc_sq_rect(&g_hdr_font_tr, cx, y, cx + cw, y + ch, z,
                         u0, v0, u0 + (float)GLYPH_W * inv_w, v0 + (float)GLYPH_H * inv_h,
                         col, col);
        }
        cx += cw * 0.85f;
    }
}

/* ======================================================================== */
/* AICA WAV Streaming + Audio Lab 3-Mode Spatial DSP                        */
/* ======================================================================== */

static void *wav_stream_cb(snd_stream_hnd_t hnd, int req, int *done) {
    size_t n;
    (void)hnd;
    if (!g_wav_fp) {
        *done = 0;
        return NULL;
    }
    if ((size_t)req > sizeof(g_wav_buf)) {
        req = (int)sizeof(g_wav_buf);
    }
    n = fread(g_wav_buf, 1u, (size_t)req, g_wav_fp);
    if (n >= 4u && g_wav_ch == 2u) {
        dcv_audio_process_i16(&g_audio_dsp, (int16_t *)(void *)g_wav_buf, n >> 2);
    }
    *done = (int)n;
    return (n > 0u) ? (void *)g_wav_buf : NULL;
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
    g_audio_active = 0;
}

static uint32_t read_u32_le(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void audio_open_wav(const char *path, al_output_mode_t audio_mode) {
    uint8_t hdr[12];
    int found_fmt = 0;
    int found_data = 0;

    audio_close();
    if (!path || path[0] == '\0') {
        return;
    }
    g_wav_fp = fopen(path, "rb");
    if (!g_wav_fp) {
        return;
    }
    if (fread(hdr, 1u, 12u, g_wav_fp) != 12u ||
        hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        audio_close();
        return;
    }

    for (;;) {
        uint8_t chdr[8];
        uint32_t csz;
        if (fread(chdr, 1u, 8u, g_wav_fp) != 8u) {
            break;
        }
        csz = read_u32_le(chdr + 4);
        if (chdr[0] == 'f' && chdr[1] == 'm' && chdr[2] == 't' && chdr[3] == ' ') {
            uint8_t fbuf[16];
            if (csz < 16u || fread(fbuf, 1u, 16u, g_wav_fp) != 16u) {
                audio_close();
                return;
            }
            g_wav_ch = (uint32_t)fbuf[2] | ((uint32_t)fbuf[3] << 8);
            g_wav_rate = read_u32_le(fbuf + 4);
            if (csz > 16u) {
                fseek(g_wav_fp, (long)((csz - 16u + 1u) & ~1u), SEEK_CUR);
            }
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

    dcv_audio_init(&g_audio_dsp, g_wav_rate, audio_mode);

    g_snd_hnd = snd_stream_alloc(wav_stream_cb, SND_STREAM_BUFFER_MAX / 4);
    if (g_snd_hnd != SND_STREAM_INVALID) {
        snd_stream_volume(g_snd_hnd, g_volume);
        snd_stream_start(g_snd_hnd, (int)g_wav_rate, (g_wav_ch == 2u) ? 1 : 0);
        g_audio_active = 1;
    }
}

static void audio_seek_ratio(float ratio) {
    uint32_t off;
    if (!g_wav_fp || g_wav_data_size == 0u) {
        return;
    }
    ratio = shz_clampf(ratio, 0.0f, 1.0f);
    off = (uint32_t)(ratio * (float)g_wav_data_size) & ~3u;
    fseek(g_wav_fp, (long)(g_wav_data_off + off), SEEK_SET);
    dcv_audio_reset(&g_audio_dsp);
}

/* ======================================================================== */
/* Video Playback Control                                                   */
/* ======================================================================== */

static int open_playlist_entry(uint32_t idx, sh4der_mpeg2_mode_t mode,
                               al_output_mode_t audio_mode, int *has_frame) {
    const sh4der_mpeg2_entry_t *e = &g_pl.items[idx];
    bool gpu_b = (mode != SH4DER_MPEG2_MODE_SH4_YUV);

    audio_close();
    if (sh4der_mpeg2_open_file(&g_dec, e->m2v_path) != 0) {
        return -1;
    }
    if (sh4der_mpeg2_decode_next(&g_dec, gpu_b, &g_frame) <= 0) {
        sh4der_mpeg2_close(&g_dec);
        return -1;
    }
    if (g_pvr.initialized && (g_pvr.video_w != g_frame.width || g_pvr.video_h != g_frame.height)) {
        sh4der_mpeg2_pvr_free(&g_pvr);
    }
    if (!g_pvr.initialized) {
        if (sh4der_mpeg2_pvr_init(&g_pvr, g_frame.width, g_frame.height) != 0) {
            sh4der_mpeg2_close(&g_dec);
            return -1;
        }
    }
    sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_dec, &g_frame);
    audio_open_wav(e->wav_path, audio_mode);
    *has_frame = 1;
    return 0;
}

static void render_playlist_screen(uint32_t sel, sh4der_mpeg2_mode_t mode,
                                   al_output_mode_t audio_mode,
                                   sh4der_mpeg2_loop_t loop_mode) {
    char line[112];
    uint32_t i;

    sh4der_pvrx_scene_begin();

    pvr_list_begin(PVR_LIST_OP_POLY);
    draw_rect_op(0.0f, 0.0f, SCR_W, SCR_H, 0.5f, 0xff0d1220u);
    draw_rect_op(24.0f, 24.0f, SCR_W - 24.0f, 78.0f, 0.6f, 0xff192542u);
    draw_rect_op(24.0f, 92.0f, SCR_W - 24.0f, 386.0f, 0.6f, 0xff131b30u);
    draw_rect_op(24.0f, 400.0f, SCR_W - 24.0f, 456.0f, 0.6f, 0xff192542u);
    pvr_list_finish();

    pvr_list_begin(PVR_LIST_TR_POLY);
    draw_text(40.0f, 34.0f, 1.0f, 1.0f, 0xff00e8ffu, "DC-VIDEOCODEC MPEG-2 PLAYER");
    snprintf(line, sizeof(line), "VIDEO: %s  |  AUDIO: %s  |  %s",
             mode_name(mode), dcv_audio_mode_name(audio_mode), loop_name(loop_mode));
    draw_text(40.0f, 58.0f, 1.0f, 0.58f, 0xfffff040u, line);

    for (i = 0u; i < g_pl.count && i < 8u; i++) {
        const sh4der_mpeg2_entry_t *e = &g_pl.items[i];
        float ry = 108.0f + (float)i * 34.0f;
        uint32_t mm = e->duration_sec / 60u;
        uint32_t ss = e->duration_sec % 60u;
        if (i == sel) {
            draw_rect_tr(36.0f, ry - 4.0f, SCR_W - 36.0f, ry + 24.0f, 0.9f, 0xaa1e60a8u);
        }
        snprintf(line, sizeof(line), "%lu. %s [%lux%lu %lufps %02lu:%02lu]",
                 (unsigned long)(i + 1u), e->title,
                 (unsigned long)e->width, (unsigned long)e->height,
                 (unsigned long)e->fps, (unsigned long)mm, (unsigned long)ss);
        draw_text(44.0f, ry, 1.1f, 0.70f, (i == sel) ? HACC_COL_WHITE : 0xffb8c4dcu, line);
    }

    if (g_pl.count == 1u) {
        draw_text(44.0f, 170.0f, 1.0f, 0.65f, 0xff7080a0u,
                  "Add more entries in VIDEOS/PLAYLIST.TXT");
    }
    if (g_status[0] != '\0') {
        draw_text(44.0f, 356.0f, 1.0f, 0.62f, 0xffff7070u, g_status);
    }

    draw_text(40.0f, 412.0f, 1.0f, 0.62f, 0xff90f4ffu,
              "A/START: Play  UP/DN: Select  L/R D-Pad: Audio Mode");
    draw_text(40.0f, 432.0f, 1.0f, 0.62f, 0xff90f4ffu,
              "Y: Video Mode  X: Loop  L/R Trig: Prev/Next");
    pvr_list_finish();

    sh4der_pvrx_scene_finish();
    sh4der_pvrx_wait_idle();
}

static void render_playback_screen(uint32_t cur_idx, sh4der_mpeg2_mode_t mode,
                                   al_output_mode_t audio_mode,
                                   int paused, int show_hud, float disp_fps) {
    char line[112];
    const sh4der_mpeg2_entry_t *e = &g_pl.items[cur_idx];
    float ratio = 0.0f;

    if (g_dec.file_size > 0u) {
        ratio = shz_clampf((float)sh4der_mpeg2_tell_byte(&g_dec) *
                           shz_invf_fsrra((float)g_dec.file_size),
                           0.0f, 1.0f);
    }

    sh4der_pvrx_scene_begin();

    pvr_list_begin(PVR_LIST_OP_POLY);
    sh4der_mpeg2_pvr_draw_op(&g_pvr, &g_frame, 0.0f, 0.0f, SCR_W, SCR_H);
    pvr_list_finish();

    pvr_list_begin(PVR_LIST_TR_POLY);
    sh4der_mpeg2_pvr_draw_tr(&g_pvr, &g_frame, mode, 0.0f, 0.0f, SCR_W, SCR_H);

    if (show_hud) {
        uint32_t cur_s = (uint32_t)(ratio * (float)e->duration_sec);
        float bar_x0 = 32.0f, bar_x1 = SCR_W - 32.0f;
        float bar_fill = bar_x0 + (bar_x1 - bar_x0) * ratio;

        draw_rect_tr(0.0f, 0.0f, SCR_W, 56.0f, 15.0f, 0xb0080c18u);
        draw_rect_tr(0.0f, SCR_H - 64.0f, SCR_W, SCR_H, 15.0f, 0xb0080c18u);

        snprintf(line, sizeof(line), "%s  %s", paused ? "[PAUSED]" : "[PLAYING]", e->title);
        draw_text(20.0f, 8.0f, 16.0f, 0.72f, HACC_COL_WHITE, line);

        snprintf(line, sizeof(line), "VID:%s  AUD:%s  PIC:%s  FPS:%d  DEC:%luus  VOL:%d",
                 mode_name(mode), dcv_audio_mode_name(audio_mode), pic_char(g_frame.pic_type),
                 (int)(disp_fps + 0.5f), (unsigned long)g_frame.decode_us, g_volume);
        draw_text(20.0f, 30.0f, 16.0f, 0.52f, 0xfffff040u, line);

        draw_rect_tr(bar_x0, SCR_H - 42.0f, bar_x1, SCR_H - 32.0f, 16.0f, 0xff303c58u);
        draw_rect_tr(bar_x0, SCR_H - 42.0f, bar_fill, SCR_H - 32.0f, 17.0f, 0xff00e8ffu);

        snprintf(line, sizeof(line), "%02lu:%02lu / %02lu:%02lu  B:List  X:HUD  Y:Video  UP:Audio",
                 (unsigned long)(cur_s / 60u), (unsigned long)(cur_s % 60u),
                 (unsigned long)(e->duration_sec / 60u), (unsigned long)(e->duration_sec % 60u));
        draw_text(20.0f, SCR_H - 24.0f, 16.0f, 0.55f, 0xffd0e0ffu, line);
    }

    pvr_list_finish();
    sh4der_pvrx_scene_finish();
    sh4der_pvrx_wait_idle();
}

int main(void) {
    pvr_init_params_t params = {
        { PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_0 },
        VBUF_BYTES, 0, 0, 1 /* autosort_disabled = 1 for strict pre-sorted TR_POLY */,
        OPB_OVERFLOW, 0
    };
    ui_state_t state = UI_PLAYLIST;
    sh4der_mpeg2_mode_t mode = SH4DER_MPEG2_MODE_HYBRID_HACC;
    al_output_mode_t audio_mode = AL_OUTPUT_STEREO;
    sh4der_mpeg2_loop_t loop_mode = SH4DER_MPEG2_LOOP_ALL;
    uint32_t sel = 0u;
    uint32_t prev_btn = 0u;
    int paused = 0;
    int show_hud = 1;
    int has_frame = 0;
    uint64_t next_frame_us = 0u;
    uint64_t last_fps_us = 0u;
    uint32_t fps_frames = 0u;
    float disp_fps = 25.0f;

    vid_set_mode(DM_640x480, PM_RGB565);
    if (pvr_init(&params) != 0) {
        printf("dc-videocodec: pvr_init failed\n");
        return 1;
    }
    sh4der_pvrx_wait_hook(1);
    sh4der_pvrx_ta_errors_hook(1);
    pvr_set_bg_color(0.0f, 0.0f, 0.0f);

    snd_stream_init();
    dcv_audio_init(&g_audio_dsp, 22050u, audio_mode);

    g_font_vram = pvr_mem_malloc(FONT_BYTES);
    if (!g_font_vram || sh4der_mpeg2_init(&g_dec) != 0) {
        printf("dc-videocodec: init failed\n");
        goto cleanup;
    }
    build_font_atlas();
    init_ui_headers();

    if (sh4der_mpeg2_playlist_load_file(&g_pl, "/cd/VIDEOS/PLAYLIST.TXT") != 0 &&
        sh4der_mpeg2_playlist_load_file(&g_pl, "/cd/videos/playlist.txt") != 0) {
        sh4der_mpeg2_playlist_init_default(&g_pl);
    }

    last_fps_us = timer_us_gettime64();

    for (;;) {
        maple_device_t *cont = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
        uint32_t btn = 0u;
        uint32_t trig = 0u;
        int joy_y = 0;

        if (cont) {
            cont_state_t *st = (cont_state_t *)maple_dev_status(cont);
            if (st) {
                btn = st->buttons;
                trig = btn & ~prev_btn;
                joy_y = st->joyy;
                if (st->ltrig > 128) trig |= (1u << 28);
                if (st->rtrig > 128) trig |= (1u << 29);
            }
        }
        prev_btn = btn;

        if ((btn & QUIT_MASK) == QUIT_MASK) {
            break;
        }

        if (state == UI_PLAYLIST) {
            if ((trig & CONT_DPAD_UP) && g_pl.count > 0u) {
                sel = (sel == 0u) ? (g_pl.count - 1u) : (sel - 1u);
            }
            if ((trig & CONT_DPAD_DOWN) && g_pl.count > 0u) {
                sel = (sel + 1u) % g_pl.count;
            }
            if (trig & (CONT_DPAD_LEFT | CONT_DPAD_RIGHT)) {
                audio_mode = dcv_audio_next_mode(audio_mode);
            }
            if (trig & CONT_Y) {
                mode = (sh4der_mpeg2_mode_t)(((int)mode + 1) % SH4DER_MPEG2_MODE_COUNT);
            }
            if (trig & CONT_X) {
                loop_mode = (sh4der_mpeg2_loop_t)(((int)loop_mode + 1) % SH4DER_MPEG2_LOOP_COUNT);
            }
            if ((trig & (CONT_A | CONT_START)) && g_pl.count > 0u) {
                if (open_playlist_entry(sel, mode, audio_mode, &has_frame) == 0) {
                    g_status[0] = '\0';
                    paused = 0;
                    state = UI_PLAYING;
                    next_frame_us = timer_us_gettime64();
                } else {
                    snprintf(g_status, sizeof(g_status), "ERR: Could not open video");
                }
            }
            render_playlist_screen(sel, mode, audio_mode, loop_mode);
        } else {
            uint64_t now = timer_us_gettime64();

            if (g_audio_active && !paused) {
                snd_stream_poll(g_snd_hnd);
            }
            if (joy_y < -40 || joy_y > 40) {
                g_volume = (int)shz_clampf((float)(g_volume - (joy_y >> 5)), 0.0f, 255.0f);
                if (g_snd_hnd != SND_STREAM_INVALID) {
                    snd_stream_volume(g_snd_hnd, g_volume);
                }
            }
            if (trig & (CONT_A | CONT_START)) {
                paused = !paused;
            }
            if (trig & CONT_B) {
                audio_close();
                sh4der_mpeg2_close(&g_dec);
                has_frame = 0;
                state = UI_PLAYLIST;
                continue;
            }
            if (trig & CONT_X) {
                show_hud = !show_hud;
            }
            if (trig & CONT_Y) {
                mode = (sh4der_mpeg2_mode_t)(((int)mode + 1) % SH4DER_MPEG2_MODE_COUNT);
            }
            if (trig & CONT_DPAD_UP) {
                audio_mode = dcv_audio_next_mode(audio_mode);
                dcv_audio_set_mode(&g_audio_dsp, audio_mode);
            }
            if (trig & CONT_DPAD_DOWN) {
                loop_mode = (sh4der_mpeg2_loop_t)(((int)loop_mode + 1) % SH4DER_MPEG2_LOOP_COUNT);
            }
            if ((trig & CONT_DPAD_LEFT) || (trig & CONT_DPAD_RIGHT)) {
                int64_t cur = (int64_t)sh4der_mpeg2_tell_byte(&g_dec);
                int64_t step = (int64_t)(g_dec.file_size / 40u);
                int64_t dst = (trig & CONT_DPAD_RIGHT) ? (cur + step) : (cur - step);
                if (dst < 0) dst = 0;
                sh4der_mpeg2_seek_byte(&g_dec, (uint64_t)dst);
                if (g_dec.file_size > 0u) {
                    audio_seek_ratio((float)dst * shz_invf_fsrra((float)g_dec.file_size));
                }
            }
            if (trig & (1u << 28)) {
                sel = (sel == 0u) ? (g_pl.count - 1u) : (sel - 1u);
                if (open_playlist_entry(sel, mode, audio_mode, &has_frame) != 0) {
                    state = UI_PLAYLIST;
                    continue;
                }
            }
            if (trig & (1u << 29)) {
                sel = (sel + 1u) % g_pl.count;
                if (open_playlist_entry(sel, mode, audio_mode, &has_frame) != 0) {
                    state = UI_PLAYLIST;
                    continue;
                }
            }

            if (!paused && now >= next_frame_us) {
                bool gpu_b = (mode != SH4DER_MPEG2_MODE_SH4_YUV);
                int rc = sh4der_mpeg2_decode_next(&g_dec, gpu_b, &g_frame);
                uint32_t frame_period = (uint32_t)(1000000.0f * shz_invf_fsrra(g_dec.fps));
                if (rc > 0) {
                    sh4der_mpeg2_pvr_upload_frame(&g_pvr, &g_dec, &g_frame);
                    next_frame_us = now + frame_period;
                    fps_frames++;
                } else {
                    if (loop_mode == SH4DER_MPEG2_LOOP_ONE) {
                        open_playlist_entry(sel, mode, audio_mode, &has_frame);
                    } else if (loop_mode == SH4DER_MPEG2_LOOP_ALL) {
                        sel = (sel + 1u) % g_pl.count;
                        open_playlist_entry(sel, mode, audio_mode, &has_frame);
                    } else {
                        audio_close();
                        sh4der_mpeg2_close(&g_dec);
                        state = UI_PLAYLIST;
                        continue;
                    }
                }
            }

            if (now - last_fps_us >= 1000000u) {
                disp_fps = (float)fps_frames;
                fps_frames = 0u;
                last_fps_us = now;
            }

            if (has_frame) {
                render_playback_screen(sel, mode, audio_mode, paused, show_hud, disp_fps);
            }
        }
    }

cleanup:
    audio_close();
    snd_stream_shutdown();
    sh4der_mpeg2_pvr_free(&g_pvr);
    sh4der_mpeg2_free(&g_dec);
    if (g_font_vram) {
        pvr_mem_free(g_font_vram);
        g_font_vram = NULL;
    }
    sh4der_pvrx_ta_errors_hook(0);
    sh4der_pvrx_wait_hook(0);
    pvr_shutdown();
    return 0;
}
