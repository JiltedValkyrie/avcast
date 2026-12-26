/*
   AVCast: Retained, Dirty-Tracked 2000s Glass HUD (Main UI + Fullscreen)

   dcv_hud.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_hud.h"
#include "dcv_codec.h"
#include "dcv_vmu.h"

#include <ksma_fill.h>
#include <sh4zam/shz_sh4zam.h>
#include <stdio.h>

#include "hacc/core/types.h"
#include "hacc/ui/saira_bold_20.h"

_Static_assert(SH4DER_MPEG2_MODE_COUNT == 2, "HUD caches 2 video post-FX mode FPS slots");

/* Case-sensitive FNV-1a hash for UI strings and playlist content. */
static uint32_t hud_fnv1a_bytes(uint32_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    for (i = 0u; i < len; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t hud_hash_str(const char *s) {
    uint32_t h = 2166136261u;
    if (!s || s[0] == '\0') return 0u;
    while (*s != '\0') {
        h ^= (uint32_t)(uint8_t)(*s++);
        h *= 16777619u;
    }
    return h;
}

static uint32_t hud_hash_playlist(const sh4der_mpeg2_playlist_t *pl) {
    uint32_t h = 2166136261u;
    uint32_t i;
    if (!pl) return 0u;
    h = hud_fnv1a_bytes(h, &pl->count, sizeof(pl->count));
    for (i = 0u; i < pl->count && i < 6u; i++) {
        const sh4der_mpeg2_entry_t *it = &pl->items[i];
        h = hud_fnv1a_bytes(h, &it->duration_sec, sizeof(it->duration_sec));
        h = hud_fnv1a_bytes(h, &it->width, sizeof(it->width));
        h = hud_fnv1a_bytes(h, &it->height, sizeof(it->height));
        h ^= hud_hash_str(it->title);
        h *= 16777619u;
    }
    return h;
}

/* ======================================================================== */
/* Labels & Local Quad Emitters                                             */
/* ======================================================================== */

static const char *hud_mode_name(sh4der_mpeg2_mode_t m) {
    switch (m) {
    case SH4DER_MPEG2_MODE_YUV_ACC2: return "YUV + ACC2";
    default:                         return "Direct YUV";
    }
}

static const char *hud_mode_short(sh4der_mpeg2_mode_t m) {
    return (m == SH4DER_MPEG2_MODE_YUV_ACC2) ? "ACC2" : "YUV";
}

static const char *hud_loop_name(sh4der_mpeg2_loop_t l) {
    switch (l) {
    case SH4DER_MPEG2_LOOP_ONE: return "Loop One";
    case SH4DER_MPEG2_LOOP_ALL: return "Loop All";
    default:                    return "Loop None";
    }
}

static const char *hud_audio_name(al_output_mode_t m) {
    switch (m) {
    case AL_OUTPUT_PLII_RECEIVER:       return "Pro Logic II";
    case AL_OUTPUT_HEADPHONES_BINAURAL: return "Binaural HP";
    default:                            return "Stereo";
    }
}

static inline void emit_vtx(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                            uint32_t flags, float x, float y, float z,
                            float u, float v, uint32_t argb) {
    if (*cnt < cap) {
        ksma_sqsend_rec_t *r = &dst[(*cnt)++];
        r->flags = flags;
        r->x = x; r->y = y; r->z = z;
        r->u = u; r->v = v;
        r->argb = argb;
        r->oargb = 0u;
    }
}

static void emit_quad(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                      float x0, float y0, float x1, float y1, float z,
                      float u0, float v0, float u1, float v1, uint32_t col) {
    if (*cnt + 4u > cap) {
        return;
    }
    emit_vtx(dst, cnt, cap, KSMA_SQSEND_CMD_VTX, x0, y0, z, u0, v0, col);
    emit_vtx(dst, cnt, cap, KSMA_SQSEND_CMD_VTX, x1, y0, z, u1, v0, col);
    emit_vtx(dst, cnt, cap, KSMA_SQSEND_CMD_VTX, x0, y1, z, u0, v1, col);
    emit_vtx(dst, cnt, cap, KSMA_SQSEND_CMD_EOL, x1, y1, z, u1, v1, col);
}

static inline void emit_rect(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                             float x0, float y0, float x1, float y1, float z, uint32_t col) {
    emit_quad(dst, cnt, cap, x0, y0, x1, y1, z, 0.0f, 0.0f, 1.0f, 1.0f, col);
}

static void emit_glass_panel(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                             float x0, float y0, float x1, float y1, float z,
                             uint32_t fill, uint32_t border, int gloss) {
    emit_rect(dst, cnt, cap, x0 - 1.0f, y0 - 1.0f, x1 + 1.0f, y1 + 1.0f, z, border);
    emit_rect(dst, cnt, cap, x0, y0, x1, y1, z + 0.05f, fill);
    if (gloss) {
        const float mid = y0 + (y1 - y0) * 0.45f;
        emit_rect(dst, cnt, cap, x0 + 1.0f, y0 + 1.0f, x1 - 1.0f, mid, z + 0.08f, 0x26c8e8ffu);
    }
}

static void emit_glass_button(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                              const dcv_theme_t *th,
                              float x0, float y0, float x1, float y1, float z, int focused) {
    if (focused) {
        emit_rect(dst, cnt, cap, x0 - 3.0f, y0 - 3.0f, x1 + 3.0f, y1 + 3.0f, z, th->btn_foc_glow);
        emit_glass_panel(dst, cnt, cap, x0, y0, x1, y1, z + 0.05f,
                         th->btn_foc_bg, th->btn_foc_border, 1);
    } else {
        emit_glass_panel(dst, cnt, cap, x0, y0, x1, y1, z + 0.05f,
                         th->btn_bg, th->btn_border, 1);
    }
}

static void emit_icon(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                      int id, float cx, float cy, float size, float z, uint32_t col) {
    const float inv_w = 1.0f / (float)DCV_HUD_ICONS_W;
    const float inv_h = 1.0f / (float)DCV_HUD_ICONS_H;
    const float u0 = (float)((id & 7) * 32) * inv_w;
    const float v0 = (float)((id >> 3) * 32) * inv_h;
    const float hs = size * 0.5f;

    emit_quad(dst, cnt, cap, cx - hs, cy - hs, cx + hs, cy + hs, z,
              u0, v0, u0 + 32.0f * inv_w, v0 + 32.0f * inv_h, col);
}

/* ======================================================================== */
/* Saira Bold 20px Font Utilities                                           */
/* ======================================================================== */

void dcv_hud_unpack_saira_4444(uint16_t *dst_argb4444) {
    uint32_t i;
    if (!dst_argb4444) return;
    for (i = 0u; i < HACC_SAIRA20_PACKED_LEN; i++) {
        const uint8_t b = hacc_saira20_a4[i];
        const uint16_t a0 = (uint16_t)(b & 0x0fu);
        const uint16_t a1 = (uint16_t)((b >> 4) & 0x0fu);
        dst_argb4444[i * 2u]      = (uint16_t)((a0 << 12) | 0x0fffu);
        dst_argb4444[i * 2u + 1u] = (uint16_t)((a1 << 12) | 0x0fffu);
    }
}

float dcv_hud_saira_measure(const char *s, float scale) {
    float w = 0.0f;
    if (!s) return 0.0f;
    while (*s != '\0') {
        const uint32_t ch = (uint32_t)(uint8_t)(*s++);
        if (ch >= HACC_SAIRA20_FIRST_CH && ch <= HACC_SAIRA20_LAST_CH) {
            w += (float)hacc_saira20_glyphs[ch - HACC_SAIRA20_FIRST_CH].xadv * scale;
        }
    }
    return w;
}

static void emit_text_pass(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                           float x, float y, float z, float scale, uint32_t col,
                           const char *s) {
    const float inv_w = 1.0f / (float)HACC_SAIRA20_ATLAS_W;
    const float inv_h = 1.0f / (float)HACC_SAIRA20_ATLAS_H;
    float cx = x;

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
                emit_quad(dst, cnt, cap, gx0, gy0, gx1, gy1, z, u0, v0, u1, v1, col);
            }
            cx += (float)g->xadv * scale;
        }
    }
}

void dcv_hud_emit_text(ksma_sqsend_rec_t *dst, uint32_t *cnt, uint32_t cap,
                       float x, float y, float z, float scale, uint32_t col,
                       int shadow, const char *s) {
    if (!dst || !cnt || !s || s[0] == '\0') return;
    if (shadow) {
        emit_text_pass(dst, cnt, cap, x + 1.0f, y + 1.0f, z, scale, 0xa0000c22u, s);
        emit_text_pass(dst, cnt, cap, x, y, z + 0.02f, scale, col, s);
    } else {
        emit_text_pass(dst, cnt, cap, x, y, z + 0.02f, scale, col, s);
    }
}

/* ======================================================================== */
/* 4:3 Letterbox Geometry                                                   */
/* ======================================================================== */

static void hud_calc_fit_rect(float bx0, float by0, float bx1, float by1,
                              uint32_t vw, uint32_t vh,
                              float *dx0, float *dy0, float *dx1, float *dy1) {
    const float bw = bx1 - bx0;
    const float bh = by1 - by0;
    if (vw == 0u || vh == 0u || bw <= 0.0f || bh <= 0.0f) {
        *dx0 = bx0; *dy0 = by0; *dx1 = bx1; *dy1 = by1;
        return;
    }
    {
        const float box_ar = bw / bh;
        const float vid_ar = (float)vw / (float)vh;
        if (vid_ar > box_ar) {
            const float h = bw / vid_ar;
            const float pad = (bh - h) * 0.5f;
            *dx0 = bx0; *dx1 = bx1;
            *dy0 = by0 + pad; *dy1 = by1 - pad;
        } else {
            const float w = bh * vid_ar;
            const float pad = (bw - w) * 0.5f;
            *dy0 = by0; *dy1 = by1;
            *dx0 = bx0 + pad; *dx1 = bx1 - pad;
        }
    }
}

static void rebuild_letterbox(dcv_hud_t *hud, const dcv_hud_state_t *st) {
    const float bx0 = st->fullscreen ? 0.0f : 18.0f;
    const float by0 = st->fullscreen ? 0.0f : 60.0f;
    const float bx1 = st->fullscreen ? DCV_HUD_SCR_W : 390.0f;
    const float by1 = st->fullscreen ? DCV_HUD_SCR_H : 312.0f;

    hud->lbox_rects_cnt = 0u;
    if (st->has_frame) {
        hud_calc_fit_rect(bx0, by0, bx1, by1, st->video_w, st->video_h,
                          &hud->vx0, &hud->vy0, &hud->vx1, &hud->vy1);
        if (hud->vy0 > by0 + 0.5f) {
            emit_rect(hud->lbox_rects, &hud->lbox_rects_cnt, DCV_HUD_MAX_LBOX_VTX,
                      bx0, by0, bx1, hud->vy0, 0.9f, 0xff000000u);
            emit_rect(hud->lbox_rects, &hud->lbox_rects_cnt, DCV_HUD_MAX_LBOX_VTX,
                      bx0, hud->vy1, bx1, by1, 0.9f, 0xff000000u);
        }
        if (hud->vx0 > bx0 + 0.5f) {
            emit_rect(hud->lbox_rects, &hud->lbox_rects_cnt, DCV_HUD_MAX_LBOX_VTX,
                      bx0, by0, hud->vx0, by1, 0.9f, 0xff000000u);
            emit_rect(hud->lbox_rects, &hud->lbox_rects_cnt, DCV_HUD_MAX_LBOX_VTX,
                      hud->vx1, by0, bx1, by1, 0.9f, 0xff000000u);
        }
    } else {
        hud->vx0 = bx0; hud->vy0 = by0; hud->vx1 = bx1; hud->vy1 = by1;
    }
    hud->rebuilds_lbox++;
}

/* ======================================================================== */
/* Static Chrome, Playlist, Buttons & Labels                                */
/* ======================================================================== */

static void rebuild_static(dcv_hud_t *hud, const dcv_hud_state_t *st,
                           const sh4der_mpeg2_playlist_t *pl) {
    static const float tb_x0[TB_COUNT] = { 22, 78, 152, 214, 276, 336, 396, 474 };
    static const float tb_x1[TB_COUNT] = { 72, 146, 208, 270, 330, 390, 468, 618 };
    static const int ab_ic[AB_COUNT] = { IC_FULL, IC_MODE, IC_CONFIG, IC_CONFIG, IC_PLAY_SM, IC_EXIT };
    const dcv_theme_t *th = dcv_theme_get(st->theme_idx);
    const sh4der_mpeg2_entry_t *e = (pl && pl->count > 0u) ? &pl->items[st->cur_idx % pl->count] : NULL;
    char buf[96];
    uint32_t i;

    hud->static_rects_cnt = 0u;
    hud->static_icons_cnt = 0u;
    hud->static_text_cnt  = 0u;

    if (st->fullscreen) {
        if (!st->show_hud) {
            hud->rebuilds_static++;
            return;
        }
        /* Top bar & bottom panel */
        emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                         14.0f, 12.0f, 626.0f, 42.0f, 15.0f, th->panel_dark, th->border, 1);
        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  IC_LOGO, 30.0f, 27.0f, 20.0f, 15.5f, HACC_COL_WHITE);

        emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                         14.0f, 404.0f, 626.0f, 468.0f, 15.0f, th->panel_dark, th->border, 1);
        emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                  88.0f, 416.0f, 550.0f, 424.0f, 15.3f, 0xdc06102au);

        if (e) {
            snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
                     (unsigned long)(e->duration_sec / 3600u),
                     (unsigned long)((e->duration_sec / 60u) % 60u),
                     (unsigned long)(e->duration_sec % 60u));
            dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                              560.0f, 413.0f, 16.0f, 0.64f, 0xffecf6ffu, 1, buf);
        }

        emit_glass_button(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                          th, 26.0f, 431.0f, 74.0f, 461.0f, 15.2f, 0);
        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  IC_STOP, 50.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        emit_glass_button(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                          th, 82.0f, 431.0f, 130.0f, 461.0f, 15.2f, 1);
        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  st->paused ? IC_PLAY : IC_PAUSE, 106.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        emit_glass_button(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                          th, 138.0f, 431.0f, 186.0f, 461.0f, 15.2f, 0);
        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  IC_PREV, 162.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);
        emit_glass_button(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                          th, 194.0f, 431.0f, 242.0f, 461.0f, 15.2f, 0);
        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  IC_NEXT, 218.0f, 446.0f, 18.0f, 15.8f, HACC_COL_WHITE);

        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          260.0f, 439.0f, 16.0f, 0.58f, 0xffdceeffu, 1,
                          "A:Play/Pause  Y:PostFX  UP:Audio  B:Menu  X:HUD");
        hud->rebuilds_static++;
        return;
    }

    /* Main 2000s glass UI: exclude the (18,60)-(390,312) video viewport from
       theme tint when video is active so tint never paints over video or ACC2 post-FX. */
    if (th->bg_tint != 0u) {
        if (st->has_frame) {
            emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                      0.0f, 0.0f, DCV_HUD_SCR_W, 60.0f, 0.6f, th->bg_tint);
            emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                      0.0f, 312.0f, DCV_HUD_SCR_W, DCV_HUD_SCR_H, 0.6f, th->bg_tint);
            emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                      0.0f, 60.0f, 18.0f, 312.0f, 0.6f, th->bg_tint);
            emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                      390.0f, 60.0f, DCV_HUD_SCR_W, 312.0f, 0.6f, th->bg_tint);
        } else {
            emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                      0.0f, 0.0f, DCV_HUD_SCR_W, DCV_HUD_SCR_H, 0.6f, th->bg_tint);
        }
    }
    if (!st->has_frame) {
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          60.0f, 170.0f, 11.0f, 0.85f, HACC_COL_WHITE, 1,
                          "Select a track or press Play");
    }

    /* Top bar: AVCast logo + title + glossy build pill + subtitle */
    emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                     14.0f, 10.0f, 626.0f, 48.0f, 10.0f, th->panel_bg, th->border, 1);
    emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
              IC_LOGO, 38.0f, 29.0f, 28.0f, 10.5f, HACC_COL_WHITE);
    {
        const float title_x = 60.0f;
        const float title_w = dcv_hud_saira_measure("AVCast", 1.0f);
        const float ver_scale = 0.64f;
        const float ver_w = dcv_hud_saira_measure(DCV_VERSION, ver_scale);
        const float pill_x0 = title_x + title_w + 8.0f;
        const float pill_x1 = pill_x0 + ver_w + 12.0f;

        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          title_x, 20.0f, 11.0f, 1.0f, HACC_COL_WHITE, 1, "AVCast");
        emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                         pill_x0, 19.0f, pill_x1, 39.0f, 10.4f, th->panel_dark, th->accent, 1);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          pill_x0 + 6.0f, 23.0f, 11.0f, ver_scale, 0xffe4f4ffu, 1, DCV_VERSION);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          pill_x1 + 10.0f, 22.0f, 11.0f, 0.82f, 0xffd2e8ffu, 1, "Media Player");
    }

    /* Video border */
    emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
              17.0f, 59.0f, 391.0f, 60.0f, 10.2f, th->border);
    emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
              17.0f, 312.0f, 391.0f, 313.0f, 10.2f, th->border);
    emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
              17.0f, 59.0f, 18.0f, 313.0f, 10.2f, th->border);
    emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
              390.0f, 59.0f, 391.0f, 313.0f, 10.2f, th->border);

    /* Playlist panel */
    emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                     404.0f, 56.0f, 626.0f, 316.0f, 10.0f, th->panel_dark, th->border, 1);
    dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                      416.0f, 64.0f, 11.0f, 0.85f, 0xffeef8ffu, 1, "Playlist (LT/RT)");
    emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
              412.0f, 86.0f, 618.0f, 87.0f, 10.5f, th->border);

    if (pl) {
        for (i = 0u; i < pl->count && i < 6u; i++) {
            const sh4der_mpeg2_entry_t *it = &pl->items[i];
            const float ry = 94.0f + (float)i * 32.0f;
            const int is_sel = (i == st->sel_idx);
            char dur[16];
            snprintf(dur, sizeof(dur), "%02lu:%02lu",
                     (unsigned long)(it->duration_sec / 60u),
                     (unsigned long)(it->duration_sec % 60u));
            if (is_sel) {
                emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                                 410.0f, ry - 3.0f, 620.0f, ry + 24.0f, 10.3f,
                                 th->sel_bg, th->btn_foc_border, 1);
            }
            if (i == st->cur_idx) {
                emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                          IC_PLAY_SM, 419.0f, ry + 10.0f, 14.0f, 10.8f, HACC_COL_WHITE);
            }
            snprintf(buf, sizeof(buf), "%lu. %.18s", (unsigned long)(i + 1u), it->title);
            dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                              429.0f, ry + 3.0f, 11.0f, 0.70f,
                              is_sel ? HACC_COL_WHITE : 0xffd2e4fau, is_sel, buf);
            dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                              614.0f - dcv_hud_saira_measure(dur, 0.68f), ry + 3.0f, 11.0f, 0.68f,
                              0xffebf6ffu, 0, dur);
        }
        snprintf(buf, sizeof(buf), "%lu / %lu", (unsigned long)(st->sel_idx + 1u), (unsigned long)pl->count);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          515.0f - dcv_hud_saira_measure(buf, 0.78f) * 0.5f, 290.0f, 11.0f, 0.78f,
                          0xffd7e8ffu, 1, buf);
    }

    /* Timeline scrubber track & total duration */
    emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                     14.0f, 323.0f, 626.0f, 353.0f, 10.0f, th->panel_dark, th->border, 0);
    emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
              96.0f, 334.0f, 544.0f, 342.0f, 10.3f, 0xdc0a1844u);
    if (e) {
        snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
                 (unsigned long)(e->duration_sec / 3600u),
                 (unsigned long)((e->duration_sec / 60u) % 60u),
                 (unsigned long)(e->duration_sec % 60u));
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          558.0f, 331.0f, 11.0f, 0.70f, 0xffecf6ffu, 1, buf);
    }

    /* Transport bar */
    emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                     14.0f, 360.0f, 626.0f, 408.0f, 10.0f, th->panel_bg, th->border, 1);
    for (i = 0u; i < TB_COUNT; i++) {
        const int is_cap = (st->captured && st->row == ROW_TRANSPORT && st->col == (int)i);
        const int foc = (st->row == ROW_TRANSPORT && st->col == (int)i) ||
                        (st->row != ROW_TRANSPORT && i == TB_PLAYPAUSE);
        if (is_cap) {
            emit_rect(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                      tb_x0[i] - 3.0f, 363.0f, tb_x1[i] + 3.0f, 405.0f, 10.2f, 0x90ffe060u);
            emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                             tb_x0[i], 366.0f, tb_x1[i], 402.0f, 10.25f, 0xe81e58a8u, 0xffffe060u, 1);
        } else {
            emit_glass_button(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                              th, tb_x0[i], 366.0f, tb_x1[i], 402.0f, 10.2f, foc);
        }
        if (i == TB_STOP)           emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX, IC_STOP, (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 22.0f, 10.8f, HACC_COL_WHITE);
        else if (i == TB_PLAYPAUSE) emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX, (st->has_frame && !st->paused) ? IC_PAUSE : IC_PLAY, (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 24.0f, 10.8f, HACC_COL_WHITE);
        else if (i == TB_RW)        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX, IC_RW, (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 22.0f, 10.8f, HACC_COL_WHITE);
        else if (i == TB_FF)        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX, IC_FF, (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 22.0f, 10.8f, HACC_COL_WHITE);
        else if (i == TB_PREV)      emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX, IC_PREV, (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 22.0f, 10.8f, HACC_COL_WHITE);
        else if (i == TB_NEXT)      emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX, IC_NEXT, (tb_x0[i] + tb_x1[i]) * 0.5f, 384.0f, 22.0f, 10.8f, HACC_COL_WHITE);
    }
    {
        const int vol_cap = (st->captured && st->row == ROW_TRANSPORT && st->col == TB_VOL);
        const int aud_cap = (st->captured && st->row == ROW_TRANSPORT && st->col == TB_AUDIO);
        const uint32_t vol_col = vol_cap ? 0xffffe468u : HACC_COL_WHITE;
        const uint32_t aud_col = aud_cap ? 0xffffe468u : HACC_COL_WHITE;
        const char *an = hud_audio_name(st->audio_mode);
        const char *albl = aud_cap ? "L/R Mode" : "Audio:";

        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          408.0f, 369.0f, 11.0f, 0.62f, vol_cap ? 0xffffe468u : 0xffd2e8ffu, 0,
                          vol_cap ? "<Vol>" : "Vol");
        snprintf(buf, sizeof(buf), "%d%%", st->vol_pct);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          408.0f, 384.0f, 11.0f, 0.72f, vol_col, 1, buf);

        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  IC_ARROW_L, 486.0f, 384.0f, 14.0f, 10.8f, aud_col);
        emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                  IC_ARROW_R, 606.0f, 384.0f, 14.0f, 10.8f, aud_col);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          546.0f - dcv_hud_saira_measure(albl, 0.58f) * 0.5f, 368.0f, 11.0f, 0.58f,
                          aud_cap ? 0xffffe468u : 0xffc3e0ffu, 0, albl);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          546.0f - dcv_hud_saira_measure(an, 0.68f) * 0.5f, 382.0f, 11.0f, 0.68f,
                          aud_col, 1, an);
    }

    /* Bottom info card (static lines) */
    emit_glass_panel(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                     14.0f, 416.0f, 264.0f, 470.0f, 10.0f, th->panel_dark, th->border, 1);
    if (e) {
        snprintf(buf, sizeof(buf), "%.26s", e->title);
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          24.0f, 421.0f, 11.0f, 0.64f, HACC_COL_WHITE, 1, buf);
        snprintf(buf, sizeof(buf), "%s %lux%lu | %luHz",
                 st->vcodec_name ? st->vcodec_name : "None",
                 (unsigned long)e->width, (unsigned long)e->height,
                 (unsigned long)(st->wav_rate ? st->wav_rate : 48000u));
        dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                          24.0f, 437.0f, 11.0f, 0.54f, 0xffd0e4fcu, 0, buf);
    }

    /* Bottom 6 action buttons */
    {
        const char *ab_lbl[AB_COUNT];
        ab_lbl[AB_FULL]   = "Full";
        ab_lbl[AB_MODE]   = hud_mode_short(st->mode);
        ab_lbl[AB_CONFIG] = hud_loop_name(st->loop_mode);
        ab_lbl[AB_THEME]  = th->name;
        ab_lbl[AB_SAVE]   = "Save";
        ab_lbl[AB_EXIT]   = "Exit";
        for (i = 0u; i < AB_COUNT; i++) {
            const float ax0 = 274.0f + (float)i * 59.0f;
            const float ax1 = ax0 + 54.0f;
            const int foc = (st->row == ROW_ACTIONS && st->col == (int)i);
            const float lscale = (i == AB_CONFIG) ? 0.44f : 0.54f;
            emit_glass_button(hud->static_rects, &hud->static_rects_cnt, DCV_HUD_MAX_STATIC_RECT_VTX,
                              th, ax0, 416.0f, ax1, 470.0f, 10.2f, foc);
            emit_icon(hud->static_icons, &hud->static_icons_cnt, DCV_HUD_MAX_STATIC_ICON_VTX,
                      ab_ic[i], (ax0 + ax1) * 0.5f, 436.0f, 20.0f, 10.8f, HACC_COL_WHITE);
            dcv_hud_emit_text(hud->static_text, &hud->static_text_cnt, DCV_HUD_MAX_STATIC_TEXT_VTX,
                              (ax0 + ax1) * 0.5f - dcv_hud_saira_measure(ab_lbl[i], lscale) * 0.5f,
                              452.0f, 11.0f, lscale, 0xfff0f8ffu, 1, ab_lbl[i]);
        }
    }

    hud->rebuilds_static++;
}

/* ======================================================================== */
/* Scrubber, Stats & Toast Layers                                           */
/* ======================================================================== */

static void rebuild_scrub(dcv_hud_t *hud, const dcv_hud_state_t *st, int fx_px, int bx_px) {
    const dcv_theme_t *th = dcv_theme_get(st->theme_idx);
    char buf[32];

    hud->scrub_rects_cnt = 0u;
    hud->scrub_icons_cnt = 0u;
    hud->scrub_text_cnt  = 0u;

    if (st->fullscreen && !st->show_hud) {
        hud->rebuilds_scrub++;
        return;
    }

    {
        const float sx0 = st->fullscreen ? 88.0f : 96.0f;
        const float sy  = st->fullscreen ? 420.0f : 338.0f;
        const float z_b = st->fullscreen ? 15.35f : 10.35f;
        const float z_f = st->fullscreen ? 15.4f : 10.4f;
        const float z_t = st->fullscreen ? 15.6f : 10.6f;
        const float th_sz = st->fullscreen ? 10.0f : 12.0f;
        const float tx = 24.0f;
        const float ty = st->fullscreen ? 413.0f : 331.0f;
        const float tz = st->fullscreen ? 16.0f : 11.0f;
        const float ts = st->fullscreen ? 0.64f : 0.70f;
        const float fx = (float)fx_px;
        const float bx = (float)bx_px;

        if (bx > fx + 0.5f) {
            emit_rect(hud->scrub_rects, &hud->scrub_rects_cnt, DCV_HUD_MAX_SCRUB_RECT_VTX,
                      fx, sy - 4.0f, bx, sy + 4.0f, z_b, 0xe0bcc8dcu);
        }
        if (fx > sx0 + 1.0f) {
            emit_rect(hud->scrub_rects, &hud->scrub_rects_cnt, DCV_HUD_MAX_SCRUB_RECT_VTX,
                      sx0, sy - 4.0f, fx, sy + 4.0f, z_f, th->accent);
        }
        emit_icon(hud->scrub_icons, &hud->scrub_icons_cnt, DCV_HUD_MAX_SCRUB_ICON_VTX,
                  IC_THUMB, fx, sy, th_sz, z_t, HACC_COL_WHITE);

        snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu",
                 (unsigned long)(st->cur_sec / 3600u),
                 (unsigned long)((st->cur_sec / 60u) % 60u),
                 (unsigned long)(st->cur_sec % 60u));
        dcv_hud_emit_text(hud->scrub_text, &hud->scrub_text_cnt, DCV_HUD_MAX_SCRUB_TEXT_VTX,
                          tx, ty, tz, ts, 0xffecf6ffu, 1, buf);
    }

    hud->rebuilds_scrub++;
}

static void rebuild_stats(dcv_hud_t *hud, const dcv_hud_state_t *st,
                          const sh4der_mpeg2_playlist_t *pl) {
    char buf[112];
    hud->stats_text_cnt = 0u;

    if (st->fullscreen) {
        if (st->show_hud && pl && pl->count > 0u) {
            const sh4der_mpeg2_entry_t *e = &pl->items[st->cur_idx % pl->count];
            const char *rhs = (st->perf_line && st->perf_line[0] != '\0')
                                  ? st->perf_line
                                  : hud_audio_name(st->audio_mode);
            snprintf(buf, sizeof(buf), "%.16s | %d fps Q%u | %s | %s",
                     e->title, st->disp_fps_i, (unsigned)st->cur_q,
                     hud_mode_short(st->mode), rhs);
            dcv_hud_emit_text(hud->stats_text, &hud->stats_text_cnt, DCV_HUD_MAX_STATS_TEXT_VTX,
                              46.0f, 19.0f, 16.0f, 0.64f, HACC_COL_WHITE, 1, buf);
        }
        hud->rebuilds_stats++;
        return;
    }

    /* Main UI top-right stats */
    snprintf(buf, sizeof(buf), "%d fps (Q%u %dms) | %s",
             st->disp_fps_i, (unsigned)st->cur_q, st->avg_dec_ms_i,
             hud_mode_name(st->mode));
    dcv_hud_emit_text(hud->stats_text, &hud->stats_text_cnt, DCV_HUD_MAX_STATS_TEXT_VTX,
                      612.0f - dcv_hud_saira_measure(buf, 0.70f), 22.0f, 11.0f, 0.70f,
                      0xffe0f0ffu, 1, buf);

    /* Main UI bottom info card line 3 */
    if (st->vcodec_id == DCV_VCODEC_MPEG2 || !st->perf_line || st->perf_line[0] == '\0') {
        snprintf(buf, sizeof(buf), "FPS YUV:%d ACC2:%d",
                 st->mode_fps_i[SH4DER_MPEG2_MODE_SH4_YUV],
                 st->mode_fps_i[SH4DER_MPEG2_MODE_YUV_ACC2]);
        dcv_hud_emit_text(hud->stats_text, &hud->stats_text_cnt, DCV_HUD_MAX_STATS_TEXT_VTX,
                          24.0f, 452.0f, 11.0f, 0.52f, 0xffafdaffu, 0, buf);
    } else {
        dcv_hud_emit_text(hud->stats_text, &hud->stats_text_cnt, DCV_HUD_MAX_STATS_TEXT_VTX,
                          24.0f, 452.0f, 11.0f, 0.52f, 0xffafdaffu, 0, st->perf_line);
    }

    hud->rebuilds_stats++;
}

static void rebuild_toast(dcv_hud_t *hud, const dcv_hud_state_t *st) {
    hud->toast_rects_cnt = 0u;
    hud->toast_text_cnt  = 0u;

    if (!st->fullscreen && st->toast_active && st->toast_text && st->toast_text[0] != '\0') {
        const dcv_theme_t *th = dcv_theme_get(st->theme_idx);
        const float tw = dcv_hud_saira_measure(st->toast_text, 0.72f) + 28.0f;
        emit_glass_panel(hud->toast_rects, &hud->toast_rects_cnt, DCV_HUD_MAX_TOAST_RECT_VTX,
                         204.0f - tw * 0.5f, 70.0f, 204.0f + tw * 0.5f, 98.0f, 12.0f,
                         th->panel_dark, th->accent, 1);
        dcv_hud_emit_text(hud->toast_text, &hud->toast_text_cnt, DCV_HUD_MAX_TOAST_TEXT_VTX,
                          204.0f - dcv_hud_saira_measure(st->toast_text, 0.72f) * 0.5f,
                          76.0f, 12.2f, 0.72f, HACC_COL_WHITE, 1, st->toast_text);
    }
    hud->rebuilds_toast++;
}

/* ======================================================================== */
/* Public Retained HUD API                                                  */
/* ======================================================================== */

void dcv_hud_init(dcv_hud_t *hud) {
    if (!hud) return;
    KSMA_ZERO_OBJECT(hud);
}

void dcv_hud_invalidate(dcv_hud_t *hud, uint32_t mask) {
    if (!hud) return;
    hud->dirty_override |= (uint8_t)(mask & DCV_HUD_DIRTY_ALL);
}

uint32_t dcv_hud_update(dcv_hud_t *hud,
                        const dcv_hud_state_t *st,
                        const sh4der_mpeg2_playlist_t *pl) {
    uint32_t dirty = DCV_HUD_DIRTY_NONE;
    uint32_t pl_count, perf_hash, toast_hash, vcodec_name_hash, pl_hash;
    float sx0, sx1;
    int fx_px, bx_px;
    uint8_t ov;

    if (!hud || !st) return DCV_HUD_DIRTY_NONE;

    pl_count = pl ? pl->count : 0u;
    sx0 = st->fullscreen ? 88.0f : 96.0f;
    sx1 = st->fullscreen ? 550.0f : 544.0f;
    fx_px = (int)(sx0 + (sx1 - sx0) * shz_clampf(st->play_ratio, 0.0f, 1.0f) + 0.5f);
    bx_px = (int)(sx0 + (sx1 - sx0) * shz_clampf(st->buf_ratio, 0.0f, 1.0f) + 0.5f);
    perf_hash = hud_hash_str(st->perf_line);
    toast_hash = (st->toast_active && st->toast_text) ? hud_hash_str(st->toast_text) : 0u;
    vcodec_name_hash = hud_hash_str(st->vcodec_name);
    pl_hash = hud_hash_playlist(pl);
    ov = hud->initialized ? hud->dirty_override : (uint8_t)DCV_HUD_DIRTY_ALL;
    hud->dirty_override = 0u;

    if ((ov & DCV_HUD_DIRTY_LETTERBOX) ||
        st->video_w != hud->k_vw || st->video_h != hud->k_vh ||
        st->fullscreen != hud->k_lbox_fs || st->has_frame != hud->k_lbox_has_frame) {
        rebuild_letterbox(hud, st);
        hud->k_vw = st->video_w;
        hud->k_vh = st->video_h;
        hud->k_lbox_fs = st->fullscreen;
        hud->k_lbox_has_frame = st->has_frame;
        dirty |= DCV_HUD_DIRTY_LETTERBOX;
    }

    if ((ov & DCV_HUD_DIRTY_STATIC) ||
        st->theme_idx != hud->k_theme || st->cur_idx != hud->k_cur_idx ||
        st->sel_idx != hud->k_sel_idx || st->row != hud->k_row ||
        st->col != hud->k_col || st->captured != hud->k_captured ||
        st->paused != hud->k_paused || st->has_frame != hud->k_has_frame ||
        st->vol_pct != hud->k_vol_pct || (int)st->audio_mode != hud->k_audio_mode ||
        (int)st->loop_mode != hud->k_loop_mode || (int)st->mode != hud->k_static_mode ||
        vcodec_name_hash != hud->k_vcodec_name_hash || pl_hash != hud->k_pl_hash ||
        st->wav_rate != hud->k_wav_rate || pl_count != hud->k_pl_count ||
        st->fullscreen != hud->k_fs || st->show_hud != hud->k_show_hud) {
        rebuild_static(hud, st, pl);
        hud->k_theme = st->theme_idx;
        hud->k_cur_idx = st->cur_idx;
        hud->k_sel_idx = st->sel_idx;
        hud->k_row = st->row;
        hud->k_col = st->col;
        hud->k_captured = st->captured;
        hud->k_paused = st->paused;
        hud->k_has_frame = st->has_frame;
        hud->k_vol_pct = st->vol_pct;
        hud->k_audio_mode = (int)st->audio_mode;
        hud->k_loop_mode = (int)st->loop_mode;
        hud->k_static_mode = (int)st->mode;
        hud->k_vcodec_name_hash = vcodec_name_hash;
        hud->k_pl_hash = pl_hash;
        hud->k_wav_rate = st->wav_rate;
        hud->k_pl_count = pl_count;
        hud->k_fs = st->fullscreen;
        hud->k_show_hud = st->show_hud;
        dirty |= DCV_HUD_DIRTY_STATIC;
    }

    if ((ov & DCV_HUD_DIRTY_SCRUB) ||
        st->cur_sec != hud->k_cur_sec || fx_px != hud->k_fx_px ||
        bx_px != hud->k_bx_px || st->theme_idx != hud->k_scrub_theme ||
        st->fullscreen != hud->k_scrub_fs || st->show_hud != hud->k_scrub_show) {
        rebuild_scrub(hud, st, fx_px, bx_px);
        hud->k_cur_sec = st->cur_sec;
        hud->k_fx_px = fx_px;
        hud->k_bx_px = bx_px;
        hud->k_scrub_theme = st->theme_idx;
        hud->k_scrub_fs = st->fullscreen;
        hud->k_scrub_show = st->show_hud;
        dirty |= DCV_HUD_DIRTY_SCRUB;
    }

    if ((ov & DCV_HUD_DIRTY_STATS) ||
        st->disp_fps_i != hud->k_fps_i || st->avg_dec_ms_i != hud->k_dec_ms_i ||
        st->cur_q != hud->k_cur_q || (int)st->mode != hud->k_mode ||
        st->vcodec_id != hud->k_vcodec_id_s ||
        perf_hash != hud->k_perf_hash ||
        st->mode_fps_i[0] != hud->k_m_fps[0] ||
        st->mode_fps_i[1] != hud->k_m_fps[1] ||
        (int)st->audio_mode != hud->k_audio_s ||
        st->cur_idx != hud->k_stats_cur_idx ||
        st->fullscreen != hud->k_stats_fs || st->show_hud != hud->k_stats_show) {
        rebuild_stats(hud, st, pl);
        hud->k_fps_i = st->disp_fps_i;
        hud->k_dec_ms_i = st->avg_dec_ms_i;
        hud->k_cur_q = st->cur_q;
        hud->k_mode = (int)st->mode;
        hud->k_vcodec_id_s = st->vcodec_id;
        hud->k_perf_hash = perf_hash;
        hud->k_m_fps[0] = st->mode_fps_i[0];
        hud->k_m_fps[1] = st->mode_fps_i[1];
        hud->k_audio_s = (int)st->audio_mode;
        hud->k_stats_cur_idx = st->cur_idx;
        hud->k_stats_fs = st->fullscreen;
        hud->k_stats_show = st->show_hud;
        dirty |= DCV_HUD_DIRTY_STATS;
    }

    if ((ov & DCV_HUD_DIRTY_TOAST) ||
        st->toast_active != hud->k_toast_active || toast_hash != hud->k_toast_hash ||
        st->theme_idx != hud->k_toast_theme || st->fullscreen != hud->k_toast_fs) {
        rebuild_toast(hud, st);
        hud->k_toast_active = st->toast_active;
        hud->k_toast_hash = toast_hash;
        hud->k_toast_theme = st->theme_idx;
        hud->k_toast_fs = st->fullscreen;
        dirty |= DCV_HUD_DIRTY_TOAST;
    }

    hud->initialized = 1u;
    return dirty;
}
