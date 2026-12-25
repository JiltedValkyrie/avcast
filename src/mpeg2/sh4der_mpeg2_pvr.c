/*
   SH4DER-PVR: sh4der_mpeg2 - Hybrid SH-4 / PVR2 + HACC MPEG-2 Video Layer

   sh4der_mpeg2_pvr.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM
*/

/** \file    sh4der_mpeg2_pvr.c
    \brief   Dreamcast PowerVR2 + HACC backend for sh4der_mpeg2.
             Uses SH4ZAM shz_sq_memcpy32() (with sq_lock/sq_unlock) for all
             PVR_TA_YUV_CONV and VRAM texture uploads, and hacc_sq_rect for
             polygon submission. Never calls sq_cpy or pvr_prim.
*/

#include "sh4der_mpeg2.h"

#ifdef _arch_dreamcast

#include <kos.h>
#include <dc/sq.h>
#include <stdlib.h>

static uint32_t next_pow2_u32(uint32_t v, uint32_t min_v) {
    uint32_t p = min_v;
    while (p < v && p < 1024u) {
        p <<= 1;
    }
    return p;
}

static void pvr_sq_upload_shz(void *phys_dst, const void *src, size_t bytes) {
    const size_t rounded = (bytes + 31u) & ~(size_t)31u;
    void *sq;

    if (rounded == 0u) {
        return;
    }
    sq = sq_lock(phys_dst);
    shz_sq_memcpy32(sq, src, rounded);
    sq_unlock();
}

static void compile_tex_hdr(pvr_poly_hdr_t *hdr, pvr_list_t list,
                            int fmt, int tw, int th, pvr_ptr_t tex,
                            int filter, int env,
                            pvr_blend_mode_t src, pvr_blend_mode_t dst) {
    pvr_poly_cxt_t cxt;

    pvr_poly_cxt_txr(&cxt, list, fmt, tw, th, tex, filter);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.alpha = PVR_ALPHA_ENABLE;
    cxt.txr.env = env;
    cxt.txr.uv_clamp = PVR_UVCLAMP_UV;
    if (list == PVR_LIST_TR_POLY) {
        cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
        cxt.blend.src = src;
        cxt.blend.dst = dst;
        cxt.blend.src_enable = false;
        cxt.blend.dst_enable = false;
    }
    pvr_poly_compile(hdr, &cxt);
}

int sh4der_mpeg2_pvr_init(sh4der_mpeg2_pvr_t *p, uint32_t video_w, uint32_t video_h) {
    const int fmt_yuv = PVR_TXRFMT_YUV422 | PVR_TXRFMT_NONTWIDDLED;
    const int fmt_565 = PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED;
    size_t yuv_bytes, atlas_bytes, intra_bytes;
    int i;

    KSMA_ZERO_OBJECT(p);
    p->video_w = video_w;
    p->video_h = video_h;
    p->mb_w = (video_w + 15u) >> 4;
    p->mb_h = (video_h + 15u) >> 4;
    p->tex_w = next_pow2_u32(video_w, 256u);
    p->tex_h = next_pow2_u32(video_h, 256u);
    p->tex_mb_w = p->tex_w >> 4;

    yuv_bytes   = (size_t)p->tex_w * p->tex_h * 2u;
    atlas_bytes = (size_t)SH4DER_MPEG2_ATLAS_W * SH4DER_MPEG2_ATLAS_H * 2u;
    intra_bytes = (size_t)SH4DER_MPEG2_INTRA_W * SH4DER_MPEG2_INTRA_H * 2u;

    for (i = 0; i < 2; i++) {
        p->ref_yuv[i] = pvr_mem_malloc(yuv_bytes);
        if (!p->ref_yuv[i]) {
            sh4der_mpeg2_pvr_free(p);
            return -1;
        }
    }
    p->b_yuv            = pvr_mem_malloc(yuv_bytes);
    p->pos_atlas_vram   = pvr_mem_malloc(atlas_bytes);
    p->neg_atlas_vram   = pvr_mem_malloc(atlas_bytes);
    p->intra_atlas_vram = pvr_mem_malloc(intra_bytes);

    if (!p->b_yuv || !p->pos_atlas_vram || !p->neg_atlas_vram || !p->intra_atlas_vram) {
        sh4der_mpeg2_pvr_free(p);
        return -1;
    }

    p->mb_stage_bytes = ((size_t)p->mb_h * p->tex_mb_w * KSMA_PVR_YUV_MB_BYTES + 31u) & ~(size_t)31u;
    if (posix_memalign((void **)&p->mb_stage, 32u, p->mb_stage_bytes) != 0) {
        sh4der_mpeg2_pvr_free(p);
        return -1;
    }

    for (i = 0; i < 2; i++) {
        compile_tex_hdr(&p->hdr_ref_op[i], PVR_LIST_OP_POLY, fmt_yuv,
                        (int)p->tex_w, (int)p->tex_h, p->ref_yuv[i],
                        PVR_FILTER_BILINEAR, PVR_TXRENV_MODULATE,
                        PVR_BLEND_ONE, PVR_BLEND_ZERO);
        compile_tex_hdr(&p->hdr_ref_bidir_tr[i], PVR_LIST_TR_POLY, fmt_yuv,
                        (int)p->tex_w, (int)p->tex_h, p->ref_yuv[i],
                        PVR_FILTER_BILINEAR, PVR_TXRENV_MODULATE,
                        PVR_BLEND_ONE, PVR_BLEND_ONE);
    }

    compile_tex_hdr(&p->hdr_b_yuv_op, PVR_LIST_OP_POLY, fmt_yuv,
                    (int)p->tex_w, (int)p->tex_h, p->b_yuv,
                    PVR_FILTER_BILINEAR, PVR_TXRENV_REPLACE,
                    PVR_BLEND_ONE, PVR_BLEND_ZERO);

    compile_tex_hdr(&p->hdr_pos_tr, PVR_LIST_TR_POLY, fmt_565,
                    (int)SH4DER_MPEG2_ATLAS_W, (int)SH4DER_MPEG2_ATLAS_H,
                    p->pos_atlas_vram, PVR_FILTER_NONE, PVR_TXRENV_MODULATE,
                    PVR_BLEND_ONE, PVR_BLEND_ONE);
    compile_tex_hdr(&p->hdr_neg_tr, PVR_LIST_TR_POLY, fmt_565,
                    (int)SH4DER_MPEG2_ATLAS_W, (int)SH4DER_MPEG2_ATLAS_H,
                    p->neg_atlas_vram, PVR_FILTER_NONE, PVR_TXRENV_MODULATE,
                    PVR_BLEND_ONE, PVR_BLEND_ONE);
    compile_tex_hdr(&p->hdr_intra_op, PVR_LIST_OP_POLY, fmt_565,
                    (int)SH4DER_MPEG2_INTRA_W, (int)SH4DER_MPEG2_INTRA_H,
                    p->intra_atlas_vram, PVR_FILTER_NONE, PVR_TXRENV_REPLACE,
                    PVR_BLEND_ONE, PVR_BLEND_ZERO);

    hacc_alu_init(&p->alu);

    /* Subtle ACC2 filmic lift pass header */
    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
        cxt.blend.src = PVR_BLEND_ONE;
        cxt.blend.dst = PVR_BLEND_ZERO;
        cxt.blend.src_enable = false;
        cxt.blend.dst_enable = true;
        pvr_poly_compile(&p->hdr_post_acc2_load, &cxt);
    }

    p->initialized = 1;
    return 0;
}

void sh4der_mpeg2_pvr_free(sh4der_mpeg2_pvr_t *p) {
    int i;
    for (i = 0; i < 2; i++) {
        if (p->ref_yuv[i]) { pvr_mem_free(p->ref_yuv[i]); p->ref_yuv[i] = NULL; }
    }
    if (p->b_yuv)            { pvr_mem_free(p->b_yuv);            p->b_yuv = NULL; }
    if (p->pos_atlas_vram)   { pvr_mem_free(p->pos_atlas_vram);   p->pos_atlas_vram = NULL; }
    if (p->neg_atlas_vram)   { pvr_mem_free(p->neg_atlas_vram);   p->neg_atlas_vram = NULL; }
    if (p->intra_atlas_vram) { pvr_mem_free(p->intra_atlas_vram); p->intra_atlas_vram = NULL; }
    if (p->mb_stage)         { free(p->mb_stage);                 p->mb_stage = NULL; }
    p->initialized = 0;
}

static void upload_yuv420_to_vram(sh4der_mpeg2_pvr_t *p, pvr_ptr_t dst_vram,
                                  const uint8_t *y_p, const uint8_t *cb_p, const uint8_t *cr_p,
                                  uint32_t mb_w, uint32_t mb_h) {
    const size_t row_bytes = (size_t)p->tex_mb_w * KSMA_PVR_YUV_MB_BYTES;
    uint32_t my;

    for (my = 0u; my < mb_h; my++) {
        sh4der_mpeg2_pack_yuv420_mb_row(p->mb_stage + my * row_bytes,
                                        p->tex_mb_w, y_p, cb_p, cr_p,
                                        mb_w, mb_h, my);
    }

    PVR_SET(PVR_YUV_ADDR, ((uint32_t)(uintptr_t)dst_vram) & 0x00ffffffu);
    PVR_SET(PVR_YUV_CFG, (0x00u << 24) | ((mb_h - 1u) << 8) | (p->tex_mb_w - 1u));
    (void)PVR_GET(PVR_YUV_CFG);

    pvr_sq_upload_shz((void *)PVR_TA_YUV_CONV, p->mb_stage, (size_t)mb_h * row_bytes);
}

static void upload_atlas_rows(pvr_ptr_t vram_dst, const uint16_t *src,
                              uint32_t blk_count, uint32_t cols, uint32_t atlas_w) {
    uint32_t rows_used;
    size_t bytes;

    if (blk_count == 0u) {
        return;
    }
    rows_used = ((blk_count + cols - 1u) / cols) * 8u;
    bytes = (size_t)rows_used * atlas_w * 2u;
    pvr_sq_upload_shz((void *)(PVR_TA_TEX_MEM | ((uintptr_t)vram_dst & 0x007fffffu)),
                      src, bytes);
}

void sh4der_mpeg2_pvr_upload_frame(sh4der_mpeg2_pvr_t *p,
                                   const sh4der_mpeg2_dec_t *dec,
                                   const sh4der_mpeg2_frame_t *frame) {
    uint32_t s;
    for (s = 0u; s < 2u; s++) {
        if (dec->ref_gen[s] != p->uploaded_gen[s]) {
            upload_yuv420_to_vram(p, p->ref_yuv[s],
                                  dec->ref_y[s], dec->ref_cb[s], dec->ref_cr[s],
                                  frame->mb_w, frame->mb_h);
            p->uploaded_gen[s] = dec->ref_gen[s];
        }
    }
    if (!frame->is_gpu_bframe) {
        if (frame->pic_type == SH4DER_MPEG2_PIC_B) {
            upload_yuv420_to_vram(p, p->b_yuv, frame->y, frame->cb, frame->cr,
                                  frame->mb_w, frame->mb_h);
        }
        return;
    }

    upload_atlas_rows(p->pos_atlas_vram, frame->pos_atlas_565,
                      frame->pos_blk_count, SH4DER_MPEG2_ATLAS_COLS, SH4DER_MPEG2_ATLAS_W);
    upload_atlas_rows(p->neg_atlas_vram, frame->neg_atlas_565,
                      frame->neg_blk_count, SH4DER_MPEG2_ATLAS_COLS, SH4DER_MPEG2_ATLAS_W);
    upload_atlas_rows(p->intra_atlas_vram, frame->intra_atlas_565,
                      frame->intra_blk_count, SH4DER_MPEG2_INTRA_COLS, SH4DER_MPEG2_INTRA_W);
}

static inline uint32_t pvr_sq_quad(uint32_t sq,
                                   float x0, float y0, float x1, float y1,
                                   float z,
                                   float u0, float v0, float u1, float v1,
                                   uint32_t col) {
    sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX,     x0, y0, z, u0, v0, col);
    sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX,     x1, y0, z, u1, v0, col);
    sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX,     x0, y1, z, u0, v1, col);
    sq = sh4der_sqsend_vtx(sq, PVR_CMD_VERTEX_EOL, x1, y1, z, u1, v1, col);
    return sq;
}

static void pvr_draw_atlas_blks(const pvr_poly_hdr_t *hdr,
                                const sh4der_mpeg2_res_blk_t *blks,
                                uint32_t count,
                                uint32_t cols,
                                shz_vec2_t inv_atlas,
                                float x0, float y0,
                                shz_vec2_t scale,
                                float z,
                                bool use_exp_mod) {
    static const uint32_t mod_col[4] = { HACC_COL_WHITE, HACC_COL_HALF, 0xff404040u, 0xff202020u };
    uint32_t sq, i;

    if (count == 0u) {
        return;
    }
    sq = sh4der_sqsend_begin();
    sq = sh4der_sqsend_hdr(sq, hdr);
    for (i = 0u; i < count; i++) {
        const sh4der_mpeg2_res_blk_t *blk = &blks[i];
        const float ax = (float)((blk->atlas_idx % cols) * 8u);
        const float ay = (float)((blk->atlas_idx / cols) * 8u);
        const float dx0 = x0 + (float)blk->dst_x * scale.x;
        const float dy0 = y0 + (float)blk->dst_y * scale.y;
        const uint32_t col = use_exp_mod ? mod_col[blk->exp_shift & 3u] : HACC_COL_WHITE;

        sq = pvr_sq_quad(sq, dx0, dy0, dx0 + 8.0f * scale.x, dy0 + 8.0f * scale.y, z,
                         ax * inv_atlas.x, ay * inv_atlas.y,
                         (ax + 8.0f) * inv_atlas.x, (ay + 8.0f) * inv_atlas.y,
                         col);
    }
    sh4der_sqsend_end(sq);
}

void sh4der_mpeg2_pvr_draw_op(const sh4der_mpeg2_pvr_t *p,
                              const sh4der_mpeg2_frame_t *frame,
                              float x0, float y0, float x1, float y1) {
    const shz_vec2_t inv_tex = shz_vec2_init(shz_invf_fsrra((float)p->tex_w),
                                             shz_invf_fsrra((float)p->tex_h));
    if (!frame->is_gpu_bframe) {
        const pvr_poly_hdr_t *hdr = (frame->pic_type == SH4DER_MPEG2_PIC_B)
                                        ? &p->hdr_b_yuv_op
                                        : &p->hdr_ref_op[frame->ref_slot & 1u];
        hacc_sq_rect(hdr, x0, y0, x1, y1, 1.0f, 0.0f, 0.0f,
                     (float)frame->width * inv_tex.x,
                     (float)frame->height * inv_tex.y,
                     HACC_COL_WHITE, HACC_COL_WHITE);
        return;
    }

    const shz_vec2_t scale = shz_vec2_init((x1 - x0) * shz_invf_fsrra((float)frame->width),
                                           (y1 - y0) * shz_invf_fsrra((float)frame->height));
    const shz_vec2_t inv_intra = shz_vec2_init(shz_invf_fsrra((float)SH4DER_MPEG2_INTRA_W),
                                               shz_invf_fsrra((float)SH4DER_MPEG2_INTRA_H));
    uint32_t i, n_fwd = 0u, n_bwd = 0u, sq;

    for (i = 0u; i < frame->mb_count; i++) {
        const uint8_t fl = frame->mbs[i].flags;
        if (fl & SH4DER_MPEG2_MB_FWD) n_fwd++;
        else if (fl & SH4DER_MPEG2_MB_BWD) n_bwd++;
    }

    if (n_fwd > 0u) {
        sq = sh4der_sqsend_begin();
        sq = sh4der_sqsend_hdr(sq, &p->hdr_ref_op[frame->fwd_slot & 1u]);
        for (i = 0u; i < frame->mb_count; i++) {
            const sh4der_mpeg2_mb_t *m = &frame->mbs[i];
            if (!(m->flags & SH4DER_MPEG2_MB_FWD)) continue;
            const bool bidir = (m->flags & SH4DER_MPEG2_MB_BWD) != 0u;
            const float bx = (float)m->mb_x * 16.0f;
            const float by = (float)m->mb_y * 16.0f;
            const float u0 = (bx + (float)m->mv_fwd_x * 0.5f) * inv_tex.x;
            const float v0 = (by + (float)m->mv_fwd_y * 0.5f) * inv_tex.y;
            const uint32_t col = bidir ? HACC_COL_HALF : HACC_COL_WHITE;
            sq = pvr_sq_quad(sq, x0 + bx * scale.x, y0 + by * scale.y,
                             x0 + (bx + 16.0f) * scale.x, y0 + (by + 16.0f) * scale.y,
                             1.0f, u0, v0, u0 + 16.0f * inv_tex.x, v0 + 16.0f * inv_tex.y, col);
        }
        sh4der_sqsend_end(sq);
    }

    if (n_bwd > 0u) {
        sq = sh4der_sqsend_begin();
        sq = sh4der_sqsend_hdr(sq, &p->hdr_ref_op[frame->bwd_slot & 1u]);
        for (i = 0u; i < frame->mb_count; i++) {
            const sh4der_mpeg2_mb_t *m = &frame->mbs[i];
            if ((m->flags & SH4DER_MPEG2_MB_FWD) || !(m->flags & SH4DER_MPEG2_MB_BWD)) continue;
            const float bx = (float)m->mb_x * 16.0f;
            const float by = (float)m->mb_y * 16.0f;
            const float u0 = (bx + (float)m->mv_bwd_x * 0.5f) * inv_tex.x;
            const float v0 = (by + (float)m->mv_bwd_y * 0.5f) * inv_tex.y;
            sq = pvr_sq_quad(sq, x0 + bx * scale.x, y0 + by * scale.y,
                             x0 + (bx + 16.0f) * scale.x, y0 + (by + 16.0f) * scale.y,
                             1.0f, u0, v0, u0 + 16.0f * inv_tex.x, v0 + 16.0f * inv_tex.y,
                             HACC_COL_WHITE);
        }
        sh4der_sqsend_end(sq);
    }

    pvr_draw_atlas_blks(&p->hdr_intra_op, frame->intra_blks, frame->intra_blk_count,
                        SH4DER_MPEG2_INTRA_COLS, inv_intra, x0, y0, scale, 2.0f, false);
}

void sh4der_mpeg2_pvr_draw_tr(const sh4der_mpeg2_pvr_t *p,
                              const sh4der_mpeg2_frame_t *frame,
                              sh4der_mpeg2_mode_t mode,
                              float x0, float y0, float x1, float y1) {
    float z = 3.0f;

    if (frame->is_gpu_bframe) {
        const shz_vec2_t scale = shz_vec2_init((x1 - x0) * shz_invf_fsrra((float)frame->width),
                                               (y1 - y0) * shz_invf_fsrra((float)frame->height));
        const shz_vec2_t inv_tex = shz_vec2_init(shz_invf_fsrra((float)p->tex_w),
                                                 shz_invf_fsrra((float)p->tex_h));
        const shz_vec2_t inv_atlas = shz_vec2_init(shz_invf_fsrra((float)SH4DER_MPEG2_ATLAS_W),
                                                   shz_invf_fsrra((float)SH4DER_MPEG2_ATLAS_H));
        uint32_t i, n_bidir = 0u;

        /* 1. Bidirectional MBs: +0.5 * bwd (batched under one header) */
        for (i = 0u; i < frame->mb_count; i++) {
            if ((frame->mbs[i].flags & SH4DER_MPEG2_MB_BIDIR) == SH4DER_MPEG2_MB_BIDIR) n_bidir++;
        }
        if (n_bidir > 0u) {
            uint32_t sq = sh4der_sqsend_begin();
            sq = sh4der_sqsend_hdr(sq, &p->hdr_ref_bidir_tr[frame->bwd_slot & 1u]);
            for (i = 0u; i < frame->mb_count; i++) {
                const sh4der_mpeg2_mb_t *m = &frame->mbs[i];
                if ((m->flags & SH4DER_MPEG2_MB_BIDIR) != SH4DER_MPEG2_MB_BIDIR) continue;
                const float bx = (float)m->mb_x * 16.0f;
                const float by = (float)m->mb_y * 16.0f;
                const float u0 = (bx + (float)m->mv_bwd_x * 0.5f) * inv_tex.x;
                const float v0 = (by + (float)m->mv_bwd_y * 0.5f) * inv_tex.y;
                sq = pvr_sq_quad(sq, x0 + bx * scale.x, y0 + by * scale.y,
                                 x0 + (bx + 16.0f) * scale.x, y0 + (by + 16.0f) * scale.y,
                                 z, u0, v0, u0 + 16.0f * inv_tex.x, v0 + 16.0f * inv_tex.y,
                                 HACC_COL_HALF);
            }
            sh4der_sqsend_end(sq);
        }
        z += HACC_ALU_LAYER_Z_STEP;

        /* 2. Positive coded 8x8 residuals */
        pvr_draw_atlas_blks(&p->hdr_pos_tr, frame->pos_blks, frame->pos_blk_count,
                            SH4DER_MPEG2_ATLAS_COLS, inv_atlas, x0, y0, scale, z, true);
        z += HACC_ALU_LAYER_Z_STEP;

        /* 3. Negative coded 8x8 residuals via HACC 2-quad INV -> ADD -> INV (viewport-scoped) */
        if (frame->neg_blk_count > 0u) {
            hacc_sq_rect(&p->alu.hdr_col_inv_r0, x0, y0, x1, y1, z,
                         0.0f, 0.0f, 1.0f, 1.0f, HACC_COL_WHITE, HACC_COL_WHITE);
            z += HACC_ALU_LAYER_Z_STEP;
            pvr_draw_atlas_blks(&p->hdr_neg_tr, frame->neg_blks, frame->neg_blk_count,
                                SH4DER_MPEG2_ATLAS_COLS, inv_atlas, x0, y0, scale, z, true);
            z += HACC_ALU_LAYER_Z_STEP;
            hacc_sq_rect(&p->alu.hdr_col_inv_r0, x0, y0, x1, y1, z,
                         0.0f, 0.0f, 1.0f, 1.0f, HACC_COL_WHITE, HACC_COL_WHITE);
            z += HACC_ALU_LAYER_Z_STEP;
        }
    }

    /* 4. Optional ACC2 post pass */
    if (mode == SH4DER_MPEG2_MODE_HYBRID_HACC_POST) {
        hacc_sq_rect(&p->hdr_post_acc2_load, x0, y0, x1, y1, z,
                     0.0f, 0.0f, 1.0f, 1.0f, 0xff0c0c10u, 0xff08080cu);
        z += HACC_ALU_LAYER_Z_STEP;
        hacc_math_add_r1_to_r0(&p->alu, x1, y1, z);
    }
}

#endif /* _arch_dreamcast */
