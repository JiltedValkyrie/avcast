/*
   AVCast: Retained, Dirty-Tracked 2000s Glass HUD (Main UI + Fullscreen)

   dcv_hud.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    dcv_hud.h
    \brief   Retained vertex-batch HUD that caches pre-built 32-byte TA vertex
             records per logical layer (letterbox, static chrome/buttons,
             scrubber/time, stats, toast) and rebuilds ONLY the layer(s) whose
             inputs actually changed on call.

    Zero forbidden calls: no sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#ifndef DCV_HUD_H
#define DCV_HUD_H

#include <stdint.h>

#include <ksma_sqsend.h>
#include "sh4der_mpeg2.h"
#include "dcv_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

/** \name Application version and screen/icon atlas dimensions
    @{ */
#define DCV_VERSION      "v0.1.2"
#define DCV_HUD_SCR_W    640.0f
#define DCV_HUD_SCR_H    480.0f
#define DCV_HUD_ICONS_W  256u
#define DCV_HUD_ICONS_H  64u
/** @} */

/** \name Dirty layer bitmask returned by dcv_hud_update()
    @{ */
#define DCV_HUD_DIRTY_NONE      0x00u
#define DCV_HUD_DIRTY_LETTERBOX 0x01u /**< video_w/h, fullscreen, has_frame */
#define DCV_HUD_DIRTY_STATIC    0x02u /**< panels, playlist, buttons, focus, theme, paused, vol, audio, loop, codec */
#define DCV_HUD_DIRTY_SCRUB     0x04u /**< scrubber fill/buffer pixels & elapsed HH:MM:SS */
#define DCV_HUD_DIRTY_STATS     0x08u /**< top FPS/Q/ms/codec, bottom perf/mode_fps, fullscreen top bar */
#define DCV_HUD_DIRTY_TOAST     0x10u /**< toast banner text & active visibility */
#define DCV_HUD_DIRTY_ALL       0x1fu
/** @} */

/** \name Retained vertex-batch capacities (4 vertices per quad)
    @{ */
#define DCV_HUD_MAX_LBOX_VTX        16u
#define DCV_HUD_MAX_STATIC_RECT_VTX 448u
#define DCV_HUD_MAX_STATIC_ICON_VTX 96u
#define DCV_HUD_MAX_STATIC_TEXT_VTX 2560u
#define DCV_HUD_MAX_SCRUB_RECT_VTX  16u
#define DCV_HUD_MAX_SCRUB_ICON_VTX  8u
#define DCV_HUD_MAX_SCRUB_TEXT_VTX  128u
#define DCV_HUD_MAX_STATS_TEXT_VTX  1024u
#define DCV_HUD_MAX_TOAST_RECT_VTX  16u
#define DCV_HUD_MAX_TOAST_TEXT_VTX  384u
/** @} */

/** \brief Icon indices in dcv_ui_icons_4444 (8x2 grid of 32x32 cells). */
enum {
    IC_STOP = 0, IC_PLAY, IC_PAUSE, IC_RW, IC_FF, IC_PREV, IC_NEXT, IC_FULL,
    IC_MODE, IC_CONFIG, IC_EXIT, IC_LOGO, IC_THUMB, IC_ARROW_L, IC_ARROW_R, IC_PLAY_SM
};

/** \brief Interactive UI rows (Playlist is display-only; use LT/RT or Prev/Next). */
enum {
    ROW_TRANSPORT = 0,
    ROW_ACTIONS   = 1,
    ROW_COUNT     = 2
};

/** \brief Transport button indices (ROW_TRANSPORT). */
enum {
    TB_STOP = 0, TB_PLAYPAUSE, TB_RW, TB_FF, TB_PREV, TB_NEXT, TB_VOL, TB_AUDIO,
    TB_COUNT
};

/** \brief Action button indices (ROW_ACTIONS). */
enum {
    AB_FULL = 0, AB_MODE, AB_CONFIG, AB_THEME, AB_SAVE, AB_EXIT,
    AB_COUNT
};

/** \brief Snapshot of player state passed to dcv_hud_update(). */
typedef struct dcv_hud_state {
    uint32_t            video_w;
    uint32_t            video_h;
    uint8_t             fullscreen;
    uint8_t             show_hud;
    uint8_t             has_frame;
    uint8_t             paused;

    uint32_t            cur_idx;
    uint32_t            sel_idx;
    uint32_t            wav_rate;
    int                 row;
    int                 col;
    int                 captured;
    int                 vol_pct;
    uint8_t             theme_idx;
    uint8_t             vcodec_id;
    sh4der_mpeg2_mode_t mode;
    al_output_mode_t    audio_mode;
    sh4der_mpeg2_loop_t loop_mode;
    const char         *vcodec_name;

    uint32_t            cur_sec;
    float               play_ratio;
    float               buf_ratio;

    int                 disp_fps_i;
    int                 avg_dec_ms_i;
    uint8_t             cur_q;
    int                 mode_fps_i[SH4DER_MPEG2_MODE_COUNT];
    const char         *perf_line;

    const char         *toast_text;
    uint8_t             toast_active;
} dcv_hud_state_t;

/** \brief Retained HUD vertex batches, cached layer keys, and rebuild counters. */
typedef struct dcv_hud {
    /* Cached video destination rect (4:3 letterboxed). */
    float vx0, vy0, vx1, vy1;

    /* Pre-baked 32-byte TA vertex batches. */
    ksma_sqsend_rec_t lbox_rects[DCV_HUD_MAX_LBOX_VTX];
    uint32_t          lbox_rects_cnt;

    ksma_sqsend_rec_t static_rects[DCV_HUD_MAX_STATIC_RECT_VTX];
    uint32_t          static_rects_cnt;
    ksma_sqsend_rec_t static_icons[DCV_HUD_MAX_STATIC_ICON_VTX];
    uint32_t          static_icons_cnt;
    ksma_sqsend_rec_t static_text[DCV_HUD_MAX_STATIC_TEXT_VTX];
    uint32_t          static_text_cnt;

    ksma_sqsend_rec_t scrub_rects[DCV_HUD_MAX_SCRUB_RECT_VTX];
    uint32_t          scrub_rects_cnt;
    ksma_sqsend_rec_t scrub_icons[DCV_HUD_MAX_SCRUB_ICON_VTX];
    uint32_t          scrub_icons_cnt;
    ksma_sqsend_rec_t scrub_text[DCV_HUD_MAX_SCRUB_TEXT_VTX];
    uint32_t          scrub_text_cnt;

    ksma_sqsend_rec_t stats_text[DCV_HUD_MAX_STATS_TEXT_VTX];
    uint32_t          stats_text_cnt;

    ksma_sqsend_rec_t toast_rects[DCV_HUD_MAX_TOAST_RECT_VTX];
    uint32_t          toast_rects_cnt;
    ksma_sqsend_rec_t toast_text[DCV_HUD_MAX_TOAST_TEXT_VTX];
    uint32_t          toast_text_cnt;

    /* Cached keys for letterbox layer. */
    uint32_t k_vw, k_vh;
    uint8_t  k_lbox_fs, k_lbox_has_frame;

    /* Cached keys for static chrome/buttons/playlist layer. */
    uint8_t  k_theme, k_paused, k_has_frame, k_fs, k_show_hud;
    uint32_t k_cur_idx, k_sel_idx, k_wav_rate, k_pl_count;
    uint32_t k_vcodec_name_hash, k_pl_hash;
    int      k_row, k_col, k_captured, k_vol_pct;
    int      k_audio_mode, k_loop_mode, k_static_mode;

    /* Cached keys for scrubber layer (quantized to integer pixels). */
    uint32_t k_cur_sec;
    int      k_fx_px, k_bx_px;
    uint8_t  k_scrub_theme, k_scrub_fs, k_scrub_show;

    /* Cached keys for stats layer. */
    int      k_fps_i, k_dec_ms_i;
    uint8_t  k_cur_q, k_vcodec_id_s, k_stats_fs, k_stats_show;
    int      k_mode, k_audio_s;
    int      k_m_fps[SH4DER_MPEG2_MODE_COUNT];
    uint32_t k_perf_hash, k_stats_cur_idx;

    /* Cached keys for toast layer. */
    uint8_t  k_toast_active, k_toast_theme, k_toast_fs;
    uint32_t k_toast_hash;

    /* Explicit invalidation mask (replaces sentinel hacks). */
    uint8_t  dirty_override;

    /* Diagnostic rebuild counters. */
    uint32_t rebuilds_lbox;
    uint32_t rebuilds_static;
    uint32_t rebuilds_scrub;
    uint32_t rebuilds_stats;
    uint32_t rebuilds_toast;

    uint8_t  initialized;
} dcv_hud_t;

/** \brief Zero and reset the retained HUD state so the next update builds all layers. */
void dcv_hud_init(dcv_hud_t *hud);

/** \brief Force specific dirty layer bit(s) to rebuild on the next dcv_hud_update(). */
void dcv_hud_invalidate(dcv_hud_t *hud, uint32_t mask);

/** \brief Compare snapshot keys and rebuild ONLY changed HUD layers.
    Returns the bitmask of layers that were rebuilt (DCV_HUD_DIRTY_NONE if unchanged). */
uint32_t dcv_hud_update(dcv_hud_t *hud,
                        const dcv_hud_state_t *st,
                        const sh4der_mpeg2_playlist_t *pl);

/** \brief Unpack the Saira Bold 20px 4-bit alpha atlas into ARGB4444. */
void dcv_hud_unpack_saira_4444(uint16_t *dst_argb4444);

/** \brief Measure pixel width of an ASCII string rendered in Saira Bold 20px. */
float dcv_hud_saira_measure(const char *s, float scale);

/** \brief Emit Saira Bold 20px glyph quads into a ksma_sqsend_rec_t batch. */
void dcv_hud_emit_text(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                       float x, float y, float z, float scale, uint32_t col,
                       int shadow, const char *s);

#ifdef __cplusplus
}
#endif

#endif /* DCV_HUD_H */
