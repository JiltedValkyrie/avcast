/*
   AVCast: Native Constrained Baseline H.264 Decoder (Core Slice/MB Engine)

   dcv_h264_dec.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_h264_internal.h"
#include "../codecs/dcv_codec_internal.h"

#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

static uint32_t h264_now_us(void) {
#ifdef _arch_dreamcast
    return (uint32_t)timer_us_gettime64();
#else
    return 0u;
#endif
}

/* ======================================================================== */
/* Standard H.264 Tables (ITU-T H.264)                                      */
/* ======================================================================== */

/* Hierarchical 4x4 block Z-order inside a 16x16 macroblock */
static const uint8_t g_blk4_x[16] = {
    0, 1, 0, 1,  2, 3, 2, 3,  0, 1, 0, 1,  2, 3, 2, 3
};
static const uint8_t g_blk4_y[16] = {
    0, 0, 1, 1,  0, 0, 1, 1,  2, 2, 3, 3,  2, 2, 3, 3
};

/* Table 9-4: coded_block_pattern mapping for Intra_4x4 and Inter */
static const uint8_t g_cbp_intra[48] = {
    47, 31, 15,  0, 23, 27, 29, 30,  7, 11, 13, 14, 39, 43, 45, 46,
    16,  3,  5, 10, 12, 19, 21, 26, 28, 35, 37, 42, 44,  1,  2,  4,
     8, 17, 18, 20, 24,  6,  9, 22, 25, 32, 33, 34, 36, 40, 38, 41
};
static const uint8_t g_cbp_inter[48] = {
     0, 16,  1,  2,  4,  8, 32,  3,  5, 10, 12, 15, 47,  7, 11, 13,
    14,  6,  9, 31, 35, 37, 42, 44, 33, 34, 36, 40, 39, 43, 45, 46,
    17, 18, 20, 24, 19, 21, 26, 28, 23, 27, 29, 30, 22, 25, 38, 41
};

/* Table 8-15: Chroma QP mapping from qP_I */
static const uint8_t g_chroma_qp[52] = {
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 29, 30,
    31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38,
    39, 39, 39, 39
};

/* Zero-divide wrap into [0..51] (replaces 40-cycle % 52 on SH-4) */
static inline int wrap_qp(int qp, int delta) {
    int r = ksma_clamp_i32(qp, 0, 51) + ksma_clamp_i32(delta, -52, 52);
    if (r < 0) r += 52;
    else if (r >= 52) r -= 52;
    return r;
}

static inline int16_t median3_i16(int16_t a, int16_t b, int16_t c) {
    if (a > b) { int16_t t = a; a = b; b = t; }
    if (b > c) { b = c; if (a > b) b = a; }
    return b;
}

/* ======================================================================== */
/* RBSP Emulation Prevention Removal (0x00 0x00 0x03 -> 0x00 0x00)          */
/* ======================================================================== */

static size_t nal_to_rbsp(dcv_h264_dec_t *dec, const uint8_t *nal, size_t len) {
    size_t i = 0u, o = 0u;
    int zeros = 0;
    if (len + 16u > dec->rbsp_cap) {
        size_t ncap = len + 4096u;
        uint8_t *nb = (uint8_t *)realloc(dec->rbsp_buf, ncap);
        if (!nb) return 0u;
        dec->rbsp_buf = nb;
        dec->rbsp_cap = ncap;
    }
    while (i < len) {
        uint8_t b = nal[i++];
        if (zeros == 2 && b == 0x03u) {
            zeros = 0;
            continue;
        }
        dec->rbsp_buf[o++] = b;
        zeros = (b == 0u) ? (zeros + 1) : 0;
    }
    ksma_zero_bytes(dec->rbsp_buf + o, 16u);
    return o;
}

/* ======================================================================== */
/* DPB & Frame Buffer Management                                            */
/* ======================================================================== */

static void free_dpb(dcv_h264_dec_t *dec) {
    uint32_t i;
    for (i = 0u; i < DCV_H264_MAX_DPB; i++) {
        dcv_aligned_free(dec->dpb[i].y_alloc);
        dcv_aligned_free(dec->dpb[i].cb_alloc);
        dcv_aligned_free(dec->dpb[i].cr_alloc);
        KSMA_ZERO_OBJECT(&dec->dpb[i]);
    }
    free(dec->mbs);
    dec->mbs = NULL;
    dec->ref_count = 0u;
}

static int alloc_dpb(dcv_h264_dec_t *dec, uint32_t mb_w, uint32_t mb_h) {
    uint32_t i;
    const uint32_t w = mb_w * 16u;
    const uint32_t h = mb_h * 16u;
    const uint32_t cw = mb_w * 8u;
    const uint32_t ch = mb_h * 8u;
    const uint32_t y_stride = (w + 2u * DCV_H264_PAD_Y + 31u) & ~31u;
    const uint32_t c_stride = (cw + 2u * DCV_H264_PAD_C + 31u) & ~31u;
    const uint32_t y_ah = h + 2u * DCV_H264_PAD_Y;
    const uint32_t c_ah = ch + 2u * DCV_H264_PAD_C;

    if (dec->mb_w == mb_w && dec->mb_h == mb_h && dec->dpb[0].y_alloc) {
        return 0;
    }
    free_dpb(dec);

    dec->mb_w = mb_w;
    dec->mb_h = mb_h;
    dec->y_stride = y_stride;
    dec->c_stride = c_stride;
    dec->y_alloc_h = y_ah;
    dec->c_alloc_h = c_ah;

    dec->mbs = (h264_mb_info_t *)calloc((size_t)mb_w * mb_h, sizeof(h264_mb_info_t));
    if (!dec->mbs) return -1;

    for (i = 0u; i < DCV_H264_MAX_DPB; i++) {
        dec->dpb[i].y_alloc  = (uint8_t *)dcv_aligned_zalloc32((size_t)y_stride * y_ah);
        dec->dpb[i].cb_alloc = (uint8_t *)dcv_aligned_zalloc32((size_t)c_stride * c_ah);
        dec->dpb[i].cr_alloc = (uint8_t *)dcv_aligned_zalloc32((size_t)c_stride * c_ah);
        if (!dec->dpb[i].y_alloc || !dec->dpb[i].cb_alloc || !dec->dpb[i].cr_alloc) {
            free_dpb(dec);
            return -1;
        }
        dec->dpb[i].y  = dec->dpb[i].y_alloc  + (size_t)DCV_H264_PAD_Y * y_stride + DCV_H264_PAD_Y;
        dec->dpb[i].cb = dec->dpb[i].cb_alloc + (size_t)DCV_H264_PAD_C * c_stride + DCV_H264_PAD_C;
        dec->dpb[i].cr = dec->dpb[i].cr_alloc + (size_t)DCV_H264_PAD_C * c_stride + DCV_H264_PAD_C;
    }
    return 0;
}

static void pad_plane(uint8_t *plane, uint32_t stride, uint32_t w, uint32_t h, uint32_t pad) {
    uint32_t y;
    for (y = 0u; y < h; y++) {
        uint8_t *row = plane + (size_t)y * stride;
        h264_fill_u8(row - pad, row[0], pad);
        h264_fill_u8(row + w, row[w - 1u], pad);
    }
    {
        const uint8_t *top = plane - pad;
        const uint8_t *bot = plane + (size_t)(h - 1u) * stride - pad;
        const size_t full_w = (size_t)(w + 2u * pad);
        for (y = 1u; y <= pad; y++) {
            shz_memcpy(plane - (size_t)y * stride - pad, top, full_w);
            shz_memcpy(plane + (size_t)(h - 1u + y) * stride - pad, bot, full_w);
        }
    }
}

static void pad_picture(const dcv_h264_dec_t *dec, h264_pic_t *pic) {
    const uint32_t w = dec->mb_w * 16u;
    const uint32_t h = dec->mb_h * 16u;
    pad_plane(pic->y,  dec->y_stride, w,      h,      DCV_H264_PAD_Y);
    pad_plane(pic->cb, dec->c_stride, w >> 1, h >> 1, DCV_H264_PAD_C);
    pad_plane(pic->cr, dec->c_stride, w >> 1, h >> 1, DCV_H264_PAD_C);
}

static uint8_t dpb_alloc_slot(dcv_h264_dec_t *dec) {
    uint32_t i;
    for (i = 0u; i < DCV_H264_MAX_DPB; i++) {
        if (!dec->dpb[i].in_use) return (uint8_t)i;
    }
    /* Evict oldest reference (last in ref_list) */
    if (dec->ref_count > 0u) {
        uint8_t ev = dec->ref_list[dec->ref_count - 1u];
        dec->ref_count--;
        dec->dpb[ev].is_ref = 0u;
        dec->dpb[ev].in_use = 0u;
        return ev;
    }
    return 0u;
}

/* ======================================================================== */
/* SPS & PPS Parsing                                                        */
/* ======================================================================== */

static int parse_sps(dcv_h264_dec_t *dec, const uint8_t *nal, size_t len) {
    size_t rlen = nal_to_rbsp(dec, nal, len);
    h264_bs_t bs;
    h264_sps_t s;
    uint32_t profile_idc, sps_id;
    if (rlen < 4u) return -1;
    KSMA_ZERO_OBJECT(&s);
    bs_init(&bs, dec->rbsp_buf, rlen);

    profile_idc = bs_get(&bs, 8);
    bs_skip(&bs, 16); /* constraint flags + level_idc */
    sps_id = bs_ue(&bs);
    (void)sps_id;

    if (profile_idc == 100u || profile_idc == 110u || profile_idc == 122u ||
        profile_idc == 244u || profile_idc == 44u  || profile_idc == 83u  ||
        profile_idc == 86u  || profile_idc == 118u || profile_idc == 128u) {
        uint32_t cf = bs_ue(&bs);
        if (cf == 3u) bs_skip(&bs, 1);
        (void)bs_ue(&bs);
        (void)bs_ue(&bs);
        bs_skip(&bs, 1);
        if (bs_get1(&bs)) {
            int k, n = (cf != 3u) ? 8 : 12;
            for (k = 0; k < n; k++) {
                if (bs_get1(&bs)) {
                    int sz = (k < 6) ? 16 : 64;
                    int j, last = 8, next = 8;
                    for (j = 0; j < sz; j++) {
                        if (next != 0) {
                            int32_t ds = bs_se(&bs);
                            next = (last + ds + 256) & 255;
                        }
                        last = (next == 0) ? last : next;
                    }
                }
            }
        }
    }

    s.profile_idc = profile_idc;
    s.log2_max_frame_num = bs_ue(&bs) + 4u;
    if (s.log2_max_frame_num > 16u) return -1;
    s.pic_order_cnt_type = bs_ue(&bs);
    if (s.pic_order_cnt_type == 0u) {
        s.log2_max_poc_lsb = bs_ue(&bs) + 4u;
        if (s.log2_max_poc_lsb > 16u) return -1;
    } else if (s.pic_order_cnt_type == 1u) {
        uint32_t i, nref;
        bs_skip(&bs, 1);
        (void)bs_se(&bs);
        (void)bs_se(&bs);
        nref = bs_ue(&bs);
        if (nref > 255u) return -1;
        for (i = 0u; i < nref; i++) (void)bs_se(&bs);
    }

    s.max_num_ref_frames = bs_ue(&bs);
    if (s.max_num_ref_frames >= DCV_H264_MAX_DPB) {
        s.max_num_ref_frames = DCV_H264_MAX_DPB - 1u;
    }
    bs_skip(&bs, 1); /* gaps_in_frame_num_value_allowed_flag */
    s.mb_w = bs_ue(&bs) + 1u;
    s.mb_h = bs_ue(&bs) + 1u;
    if (s.mb_w > 128u || s.mb_h > 128u) return -1;
    if (!bs_get1(&bs)) {
        /* Interlaced (frame_mbs_only_flag == 0) not supported in Baseline */
        bs_skip(&bs, 1);
    }
    bs_skip(&bs, 1); /* direct_8x8_inference_flag */
    if (bs_get1(&bs)) {
        s.crop_left   = bs_ue(&bs) * 2u;
        s.crop_right  = bs_ue(&bs) * 2u;
        s.crop_top    = bs_ue(&bs) * 2u;
        s.crop_bottom = bs_ue(&bs) * 2u;
    }
    if (s.crop_left + s.crop_right >= s.mb_w * 16u ||
        s.crop_top + s.crop_bottom >= s.mb_h * 16u) {
        return -1;
    }
    s.disp_w = s.mb_w * 16u - s.crop_left - s.crop_right;
    s.disp_h = s.mb_h * 16u - s.crop_top  - s.crop_bottom;
    s.valid = 1u;
    dec->sps = s;
    return alloc_dpb(dec, s.mb_w, s.mb_h);
}

static int parse_pps(dcv_h264_dec_t *dec, const uint8_t *nal, size_t len) {
    size_t rlen = nal_to_rbsp(dec, nal, len);
    h264_bs_t bs;
    h264_pps_t p;
    uint32_t num_sg;
    if (rlen < 2u) return -1;
    KSMA_ZERO_OBJECT(&p);
    bs_init(&bs, dec->rbsp_buf, rlen);

    (void)bs_ue(&bs); /* pps_id */
    p.sps_id = bs_ue(&bs);
    p.entropy_coding_mode = (uint8_t)bs_get1(&bs);
    if (p.entropy_coding_mode != 0u) {
        return -1; /* CABAC not supported; Constrained Baseline uses CAVLC */
    }
    p.bottom_field_pic_order_in_frame_present = (uint8_t)bs_get1(&bs);
    num_sg = bs_ue(&bs);
    if (num_sg > 0u) return -1; /* FMO not used in Constrained Baseline */
    p.num_ref_idx_l0_default = bs_ue(&bs) + 1u;
    (void)bs_ue(&bs); /* num_ref_idx_l1_default */
    bs_skip(&bs, 1);  /* weighted_pred_flag */
    bs_skip(&bs, 2);  /* weighted_bipred_idc */
    p.pic_init_qp = bs_se(&bs) + 26;
    (void)bs_se(&bs); /* pic_init_qs */
    p.chroma_qp_index_offset = bs_se(&bs);
    p.deblocking_filter_control_present = (uint8_t)bs_get1(&bs);
    p.constrained_intra_pred = (uint8_t)bs_get1(&bs);
    (void)bs_get1(&bs); /* redundant_pic_cnt_present */
    p.valid = 1u;
    dec->pps = p;
    return 0;
}

/* ======================================================================== */
/* Neighbor Helpers (nC, Intra4x4 pred mode, Median MV)                     */
/* ======================================================================== */

static int get_luma_nc(const dcv_h264_dec_t *dec, uint32_t mb_x, uint32_t mb_y,
                       int bx, int by) {
    int has_a = 0, has_b = 0, na = 0, nb = 0;
    const h264_mb_info_t *cur = &dec->mbs[mb_y * dec->mb_w + mb_x];
    if (bx > 0) {
        has_a = 1;
        na = cur->nnz_y[by * 4 + (bx - 1)];
    } else if (mb_x > 0u) {
        has_a = 1;
        na = dec->mbs[mb_y * dec->mb_w + (mb_x - 1u)].nnz_y[by * 4 + 3];
    }
    if (by > 0) {
        has_b = 1;
        nb = cur->nnz_y[(by - 1) * 4 + bx];
    } else if (mb_y > 0u) {
        has_b = 1;
        nb = dec->mbs[(mb_y - 1u) * dec->mb_w + mb_x].nnz_y[12 + bx];
    }
    if (has_a && has_b) return (na + nb + 1) >> 1;
    if (has_a) return na;
    if (has_b) return nb;
    return 0;
}

static int get_chroma_nc(const dcv_h264_dec_t *dec, uint32_t mb_x, uint32_t mb_y,
                         int is_cr, int bx, int by) {
    int has_a = 0, has_b = 0, na = 0, nb = 0;
    const h264_mb_info_t *cur = &dec->mbs[mb_y * dec->mb_w + mb_x];
    const uint8_t *cur_nnz = is_cr ? cur->nnz_cr : cur->nnz_cb;
    if (bx > 0) {
        has_a = 1;
        na = cur_nnz[by * 2 + 0];
    } else if (mb_x > 0u) {
        const h264_mb_info_t *l = &dec->mbs[mb_y * dec->mb_w + (mb_x - 1u)];
        has_a = 1;
        na = (is_cr ? l->nnz_cr : l->nnz_cb)[by * 2 + 1];
    }
    if (by > 0) {
        has_b = 1;
        nb = cur_nnz[bx];
    } else if (mb_y > 0u) {
        const h264_mb_info_t *t = &dec->mbs[(mb_y - 1u) * dec->mb_w + mb_x];
        has_b = 1;
        nb = (is_cr ? t->nnz_cr : t->nnz_cb)[2 + bx];
    }
    if (has_a && has_b) return (na + nb + 1) >> 1;
    if (has_a) return na;
    if (has_b) return nb;
    return 0;
}

static int get_pred_ipred4(const dcv_h264_dec_t *dec, uint32_t mb_x, uint32_t mb_y,
                           int bx, int by) {
    int ma = -1, mb = -1;
    const h264_mb_info_t *cur = &dec->mbs[mb_y * dec->mb_w + mb_x];
    if (bx > 0) {
        ma = cur->ipred4[by * 4 + (bx - 1)];
    } else if (mb_x > 0u) {
        const h264_mb_info_t *l = &dec->mbs[mb_y * dec->mb_w + (mb_x - 1u)];
        ma = (l->mb_class == H264_MB_INTRA_4x4) ? l->ipred4[by * 4 + 3] : 2;
    }
    if (by > 0) {
        mb = cur->ipred4[(by - 1) * 4 + bx];
    } else if (mb_y > 0u) {
        const h264_mb_info_t *t = &dec->mbs[(mb_y - 1u) * dec->mb_w + mb_x];
        mb = (t->mb_class == H264_MB_INTRA_4x4) ? t->ipred4[12 + bx] : 2;
    }
    if (ma < 0 || mb < 0) return 2; /* DC if either neighbor unavailable */
    return (ma < mb) ? ma : mb;
}

typedef struct mv_nb {
    int     avail;
    int8_t  ref;
    int16_t mx;
    int16_t my;
} mv_nb_t;

static mv_nb_t get_mv_nb(const dcv_h264_dec_t *dec, int32_t mb_x, int32_t mb_y,
                         int bx, int by) {
    mv_nb_t r = { 0, -1, 0, 0 };
    while (bx < 0) { bx += 4; mb_x--; }
    while (bx >= 4) { bx -= 4; mb_x++; }
    while (by < 0) { by += 4; mb_y--; }
    while (by >= 4) { by -= 4; mb_y++; }
    if (mb_x < 0 || mb_x >= (int32_t)dec->mb_w || mb_y < 0 || mb_y >= (int32_t)dec->mb_h) {
        return r;
    }
    {
        const h264_mb_info_t *m = &dec->mbs[(uint32_t)mb_y * dec->mb_w + (uint32_t)mb_x];
        const int idx = by * 4 + bx;
        r.avail = 1;
        r.ref   = m->ref_idx[idx];
        r.mx    = (r.ref >= 0) ? m->mv_x[idx] : 0;
        r.my    = (r.ref >= 0) ? m->mv_y[idx] : 0;
    }
    return r;
}

/* H.264 Section 8.4.1.3.1 median MV prediction */
static void predict_mv(const dcv_h264_dec_t *dec, int32_t mb_x, int32_t mb_y,
                       int bx, int by, int bw, int bh, int8_t cur_ref,
                       int mode_dir, int16_t *mvp_x, int16_t *mvp_y) {
    mv_nb_t a = get_mv_nb(dec, mb_x, mb_y, bx - 1, by);
    mv_nb_t b = get_mv_nb(dec, mb_x, mb_y, bx, by - 1);
    mv_nb_t c = { 0, -1, 0, 0 };

    /* Top-right neighbor C is only available if already decoded in Z/MB order */
    {
        int cx = bx + bw;
        int cy = by - 1;
        int c_ok = 1;
        if (cx >= 4 && cy >= 0) c_ok = 0; /* right MB not decoded yet */
        else if (cx == 2 && (cy == 0 || cy == 2)) c_ok = 0; /* (2,0) after (1,1), (2,2) after (1,3) */
        else if (cx == 3 && cy == 1 && by == 2 && bw == 1) c_ok = 1;
        else if (cx < 4 && cy >= 0) {
            /* Check if (cx, cy) has already been decoded before (bx, by) */
            if ((bx == 1 && by == 1 && bw == 1) || (bx == 1 && by == 3 && bw == 1) ||
                (bx == 1 && by == 1 && bw == 2) || (bx == 1 && by == 3 && bw == 2)) {
                c_ok = 0;
            }
        }
        if (c_ok) {
            c = get_mv_nb(dec, mb_x, mb_y, cx, cy);
        }
        if (!c.avail) {
            c = get_mv_nb(dec, mb_x, mb_y, bx - 1, by - 1); /* fallback D */
        }
    }

    /* Directional overrides for 16x8 and 8x16 partitions */
    if (mode_dir == 1) { /* 16x8 top */
        if (b.avail && b.ref == cur_ref) { *mvp_x = b.mx; *mvp_y = b.my; return; }
    } else if (mode_dir == 2) { /* 16x8 bottom */
        if (a.avail && a.ref == cur_ref) { *mvp_x = a.mx; *mvp_y = a.my; return; }
    } else if (mode_dir == 3) { /* 8x16 left */
        if (a.avail && a.ref == cur_ref) { *mvp_x = a.mx; *mvp_y = a.my; return; }
    } else if (mode_dir == 4) { /* 8x16 right */
        if (c.avail && c.ref == cur_ref) { *mvp_x = c.mx; *mvp_y = c.my; return; }
    }

    (void)bh;
    if (!b.avail && !c.avail && a.avail) {
        *mvp_x = a.mx;
        *mvp_y = a.my;
        return;
    }

    {
        const int ma = (a.avail && a.ref == cur_ref) ? 1 : 0;
        const int mb = (b.avail && b.ref == cur_ref) ? 1 : 0;
        const int mc = (c.avail && c.ref == cur_ref) ? 1 : 0;
        if (ma + mb + mc == 1) {
            if (ma)      { *mvp_x = a.mx; *mvp_y = a.my; }
            else if (mb) { *mvp_x = b.mx; *mvp_y = b.my; }
            else         { *mvp_x = c.mx; *mvp_y = c.my; }
            return;
        }
    }
    *mvp_x = median3_i16(a.mx, b.mx, c.mx);
    *mvp_y = median3_i16(a.my, b.my, c.my);
}

static void fill_mb_mv(h264_mb_info_t *mb, int bx, int by, int bw, int bh,
                       int16_t mx, int16_t my, int8_t ref) {
    int y, x;
    for (y = by; y < by + bh; y++) {
        for (x = bx; x < bx + bw; x++) {
            mb->mv_x[y * 4 + x] = mx;
            mb->mv_y[y * 4 + x] = my;
            mb->ref_idx[y * 4 + x] = ref;
        }
    }
}

/* ======================================================================== */
/* Motion Compensation Execution for a Sub-Partition                        */
/* ======================================================================== */

static void do_mc_part(const dcv_h264_dec_t *dec, h264_pic_t *dst_pic,
                       uint32_t mb_x, uint32_t mb_y,
                       int bx, int by, int bw, int bh,
                       int16_t mvx, int16_t mvy, int8_t ref_idx) {
    const uint32_t rslot = (ref_idx >= 0 && (uint32_t)ref_idx < dec->ref_count)
                               ? dec->ref_list[ref_idx]
                               : (dec->ref_count > 0u ? dec->ref_list[0] : dec->cur_slot);
    const h264_pic_t *ref = &dec->dpb[rslot];
    const int pw = bw * 4;
    const int ph = bh * 4;
    const int px = (int)mb_x * 16 + bx * 4;
    const int py = (int)mb_y * 16 + by * 4;
    const int max_w = (int)(dec->mb_w * 16u);
    const int max_h = (int)(dec->mb_h * 16u);

    /* Luma MC */
    {
        int sx = px + (mvx >> 2);
        int sy = py + (mvy >> 2);
        const int dx = mvx & 3;
        const int dy = mvy & 3;
        if (sx < -22) sx = -22;
        if (sy < -22) sy = -22;
        if (sx > max_w + 2) sx = max_w + 2;
        if (sy > max_h + 2) sy = max_h + 2;
        h264_mc_luma(dst_pic->y + py * (int)dec->y_stride + px, (int)dec->y_stride,
                     ref->y + sy * (int)dec->y_stride + sx, (int)dec->y_stride,
                     pw, ph, dx, dy);
    }

    /* Chroma MC (4:2:0: 1/8-pel units = same mvx/mvy values!) */
    {
        const int cw = pw >> 1;
        const int ch = ph >> 1;
        const int cpx = px >> 1;
        const int cpy = py >> 1;
        int csx = cpx + (mvx >> 3);
        int csy = cpy + (mvy >> 3);
        const int cdx = mvx & 7;
        const int cdy = mvy & 7;
        const int cmax_w = max_w >> 1;
        const int cmax_h = max_h >> 1;
        if (csx < -10) csx = -10;
        if (csy < -10) csy = -10;
        if (csx > cmax_w) csx = cmax_w;
        if (csy > cmax_h) csy = cmax_h;
        h264_mc_chroma(dst_pic->cb + cpy * (int)dec->c_stride + cpx, (int)dec->c_stride,
                       ref->cb + csy * (int)dec->c_stride + csx, (int)dec->c_stride,
                       cw, ch, cdx, cdy);
        h264_mc_chroma(dst_pic->cr + cpy * (int)dec->c_stride + cpx, (int)dec->c_stride,
                       ref->cr + csy * (int)dec->c_stride + csx, (int)dec->c_stride,
                       cw, ch, cdx, cdy);
    }
}

/* ======================================================================== */
/* Residual Decoding (Luma 4x4 / 16x16 + Chroma 8x8)                        */
/* ======================================================================== */

static int decode_chroma_residual(dcv_h264_dec_t *dec, h264_bs_t *bs,
                                  h264_pic_t *pic, uint32_t mb_x, uint32_t mb_y,
                                  int cbp_c, int qp_y, int skip_idct) {
    h264_mb_info_t *mb = &dec->mbs[mb_y * dec->mb_w + mb_x];
    const int qpi = qp_y + dec->pps.chroma_qp_index_offset;
    const int qp_c = (int)g_chroma_qp[(qpi < 0) ? 0 : ((qpi > 51) ? 51 : qpi)];
    int16_t dc_in[2][4];
    int16_t dc_out[2][4];
    int pl, i;

    ksma_zero_bytes(dc_in, sizeof(dc_in));
    ksma_zero_bytes(dc_out, sizeof(dc_out));

    /* Chroma DC (2x2 Hadamard) */
    for (pl = 0; pl < 2; pl++) {
        int tc = h264_cavlc_decode_block(bs, dc_in[pl], -1, 4, qp_c, 1, 0);
        if (tc < 0) return -1;
        if (tc > 0 && !skip_idct) {
            h264_chroma_dc_dequant_idct(dc_out[pl], dc_in[pl], qp_c);
        }
    }

    /* Chroma AC (if cbp_c == 2) */
    for (pl = 0; pl < 2; pl++) {
        uint8_t *plane = (pl == 0) ? pic->cb : pic->cr;
        uint8_t *nnz_c = (pl == 0) ? mb->nnz_cb : mb->nnz_cr;
        uint8_t *base  = plane + (mb_y * 8u) * dec->c_stride + (mb_x * 8u);
        for (i = 0; i < 4; i++) {
            const int bx = i & 1;
            const int by = i >> 1;
            int16_t blk[16];
            int tc = 0;
            ksma_zero_bytes(blk, sizeof(blk));
            if (cbp_c == 2) {
                int nC = get_chroma_nc(dec, mb_x, mb_y, pl, bx, by);
                tc = h264_cavlc_decode_block(bs, blk, nC, 15, qp_c, 0, 1);
                if (tc < 0) return -1;
                nnz_c[by * 2 + bx] = (uint8_t)tc;
            }
            if (!skip_idct) {
                uint8_t *dst = base + (by * 4) * (int)dec->c_stride + (bx * 4);
                blk[0] = dc_out[pl][i];
                if (tc > 0) {
                    h264_idct4x4_add(dst, (int)dec->c_stride, blk);
                } else if (blk[0] != 0) {
                    h264_idct4x4_dc_add(dst, (int)dec->c_stride, blk[0]);
                }
            }
        }
    }
    return 0;
}

static int decode_luma_4x4_residual(dcv_h264_dec_t *dec, h264_bs_t *bs,
                                    h264_pic_t *pic, uint32_t mb_x, uint32_t mb_y,
                                    int cbp_l, int qp, int skip_idct) {
    h264_mb_info_t *mb = &dec->mbs[mb_y * dec->mb_w + mb_x];
    uint8_t *y_base = pic->y + (mb_y * 16u) * dec->y_stride + (mb_x * 16u);
    int i8, i4;

    for (i8 = 0; i8 < 4; i8++) {
        if ((cbp_l & (1 << i8)) == 0) continue;
        for (i4 = 0; i4 < 4; i4++) {
            const int idx = i8 * 4 + i4;
            const int bx = g_blk4_x[idx];
            const int by = g_blk4_y[idx];
            int16_t blk[16];
            int nC = get_luma_nc(dec, mb_x, mb_y, bx, by);
            int tc;
            ksma_zero_bytes(blk, sizeof(blk));
            tc = h264_cavlc_decode_block(bs, blk, nC, 16, qp, 0, 0);
            if (tc < 0) return -1;
            mb->nnz_y[by * 4 + bx] = (uint8_t)tc;
            if (tc > 0 && !skip_idct) {
                uint8_t *dst = y_base + (by * 4) * (int)dec->y_stride + (bx * 4);
                if (tc == 1 && blk[0] != 0) {
                    h264_idct4x4_dc_add(dst, (int)dec->y_stride, blk[0]);
                } else {
                    h264_idct4x4_add(dst, (int)dec->y_stride, blk);
                }
            }
        }
    }
    return 0;
}

/* ======================================================================== */
/* Macroblock Decoders (Intra & Inter)                                      */
/* ======================================================================== */

static int decode_mb_intra(dcv_h264_dec_t *dec, h264_bs_t *bs, h264_pic_t *pic,
                           uint32_t mb_x, uint32_t mb_y, uint32_t i_type, int *cur_qp) {
    h264_mb_info_t *mb = &dec->mbs[mb_y * dec->mb_w + mb_x];
    uint8_t *y_base  = pic->y  + (mb_y * 16u) * dec->y_stride + (mb_x * 16u);
    uint8_t *cb_base = pic->cb + (mb_y * 8u)  * dec->c_stride + (mb_x * 8u);
    uint8_t *cr_base = pic->cr + (mb_y * 8u)  * dec->c_stride + (mb_x * 8u);
    const int has_left = (mb_x > 0u) ? 1 : 0;
    const int has_top  = (mb_y > 0u) ? 1 : 0;
    const int skip_c_idct = (dec->quality >= SH4DER_MPEG2_Q_SKIP_B) ? 1 : 0;
    int i;

    KSMA_ZERO_OBJECT(mb);
    for (i = 0; i < 16; i++) mb->ref_idx[i] = -1;

    if (i_type > 25u) return -1;
    if (i_type == 25u) { /* I_PCM */
        int y, x;
        while (bs->bits_left & 7) bs_skip(bs, 1);
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++)
                y_base[y * (int)dec->y_stride + x] = (uint8_t)bs_get(bs, 8);
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++)
                cb_base[y * (int)dec->c_stride + x] = (uint8_t)bs_get(bs, 8);
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++)
                cr_base[y * (int)dec->c_stride + x] = (uint8_t)bs_get(bs, 8);
        for (i = 0; i < 16; i++) { mb->nnz_y[i] = 16u; mb->ipred4[i] = 2u; }
        for (i = 0; i < 4; i++)  { mb->nnz_cb[i] = 16u; mb->nnz_cr[i] = 16u; }
        mb->mb_class = H264_MB_INTRA_4x4;
        return 0;
    }

    if (i_type == 0u) { /* I_4x4 */
        int cbp_code, cbp, cbp_l, cbp_c, chroma_mode;
        mb->mb_class = H264_MB_INTRA_4x4;
        for (i = 0; i < 16; i++) {
            const int bx = g_blk4_x[i];
            const int by = g_blk4_y[i];
            int pred_m = get_pred_ipred4(dec, mb_x, mb_y, bx, by);
            int mode;
            if (bs_get1(bs)) {
                mode = pred_m;
            } else {
                int rem = (int)bs_get(bs, 3);
                mode = (rem < pred_m) ? rem : (rem + 1);
            }
            mb->ipred4[by * 4 + bx] = (uint8_t)mode;
        }
        chroma_mode = (int)bs_ue(bs);
        cbp_code = (int)bs_ue(bs);
        if (cbp_code < 0 || cbp_code >= 48) return -1;
        cbp = (int)g_cbp_intra[cbp_code];
        cbp_l = cbp & 15;
        cbp_c = cbp >> 4;
        if (cbp != 0) {
            *cur_qp = wrap_qp(*cur_qp, bs_se(bs));
        }

        /* Reconstruct 4x4 luma blocks in Z-order (pred + residual per 4x4!) */
        for (i = 0; i < 16; i++) {
            const int bx = g_blk4_x[i];
            const int by = g_blk4_y[i];
            const int i8 = i >> 2;
            const int hl = (bx > 0 || has_left) ? 1 : 0;
            const int ht = (by > 0 || has_top)  ? 1 : 0;
            const int htl = (hl && ht) ? 1 : 0;
            int htr = 1;
            if (i == 3 || i == 11 || (bx == 3 && by > 0)) htr = 0;
            else if (by == 0 && bx == 3) htr = (has_top && mb_x + 1u < dec->mb_w) ? 1 : 0;
            else if (by == 0) htr = has_top;

            uint8_t *dst = y_base + (by * 4) * (int)dec->y_stride + (bx * 4);
            h264_pred4x4(dst, (int)dec->y_stride, mb->ipred4[by * 4 + bx], hl, ht, htr, htl);

            if (cbp_l & (1 << i8)) {
                int16_t blk[16];
                int nC = get_luma_nc(dec, mb_x, mb_y, bx, by);
                int tc;
                ksma_zero_bytes(blk, sizeof(blk));
                tc = h264_cavlc_decode_block(bs, blk, nC, 16, *cur_qp, 0, 0);
                if (tc < 0) return -1;
                mb->nnz_y[by * 4 + bx] = (uint8_t)tc;
                if (tc > 0) {
                    if (tc == 1 && blk[0] != 0) {
                        h264_idct4x4_dc_add(dst, (int)dec->y_stride, blk[0]);
                    } else {
                        h264_idct4x4_add(dst, (int)dec->y_stride, blk);
                    }
                }
            }
        }

        h264_pred8x8c(cb_base, (int)dec->c_stride, chroma_mode, has_left, has_top);
        h264_pred8x8c(cr_base, (int)dec->c_stride, chroma_mode, has_left, has_top);
        if (cbp_c > 0) {
            if (decode_chroma_residual(dec, bs, pic, mb_x, mb_y, cbp_c, *cur_qp, skip_c_idct) != 0) {
                return -1;
            }
        }
        return 0;
    }

    /* I_16x16 (i_type = 1..24) */
    {
        const int idx = (int)i_type - 1;
        const int pred_mode = idx & 3;
        const int cbp_c     = (idx >> 2) % 3;
        const int cbp_l     = (idx >= 12) ? 15 : 0;
        const int chroma_mode = (int)bs_ue(bs);
        int16_t dc_in[16], dc_out[16];
        int tc_dc;

        mb->mb_class = H264_MB_INTRA_16x16;
        for (i = 0; i < 16; i++) mb->ipred4[i] = 2u;
        *cur_qp = wrap_qp(*cur_qp, bs_se(bs));

        h264_pred16x16(y_base, (int)dec->y_stride, pred_mode, has_left, has_top);

        ksma_zero_bytes(dc_in, sizeof(dc_in));
        ksma_zero_bytes(dc_out, sizeof(dc_out));
        {
            int nC = get_luma_nc(dec, mb_x, mb_y, 0, 0);
            tc_dc = h264_cavlc_decode_block(bs, dc_in, nC, 16, *cur_qp, 1, 0);
            if (tc_dc < 0) return -1;
            if (tc_dc > 0) {
                h264_luma_dc_dequant_idct(dc_out, dc_in, *cur_qp);
            }
        }

        for (i = 0; i < 16; i++) {
            const int bx = g_blk4_x[i];
            const int by = g_blk4_y[i];
            int16_t blk[16];
            int tc = 0;
            uint8_t *dst = y_base + (by * 4) * (int)dec->y_stride + (bx * 4);
            ksma_zero_bytes(blk, sizeof(blk));
            if (cbp_l) {
                int nC = get_luma_nc(dec, mb_x, mb_y, bx, by);
                tc = h264_cavlc_decode_block(bs, blk, nC, 15, *cur_qp, 0, 1);
                if (tc < 0) return -1;
                mb->nnz_y[by * 4 + bx] = (uint8_t)tc;
            }
            blk[0] = dc_out[by * 4 + bx];
            if (tc > 0) {
                h264_idct4x4_add(dst, (int)dec->y_stride, blk);
            } else if (blk[0] != 0) {
                h264_idct4x4_dc_add(dst, (int)dec->y_stride, blk[0]);
            }
        }

        h264_pred8x8c(cb_base, (int)dec->c_stride, chroma_mode, has_left, has_top);
        h264_pred8x8c(cr_base, (int)dec->c_stride, chroma_mode, has_left, has_top);
        if (cbp_c > 0) {
            if (decode_chroma_residual(dec, bs, pic, mb_x, mb_y, cbp_c, *cur_qp, skip_c_idct) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int decode_mb_p_skip(dcv_h264_dec_t *dec, h264_pic_t *pic,
                            uint32_t mb_x, uint32_t mb_y) {
    h264_mb_info_t *mb = &dec->mbs[mb_y * dec->mb_w + mb_x];
    mv_nb_t a = get_mv_nb(dec, (int32_t)mb_x, (int32_t)mb_y, -1, 0);
    mv_nb_t b = get_mv_nb(dec, (int32_t)mb_x, (int32_t)mb_y, 0, -1);
    int16_t mx = 0, my = 0;

    KSMA_ZERO_OBJECT(mb);
    mb->mb_class = H264_MB_INTER;
    if (a.avail && b.avail &&
        !(a.ref == 0 && a.mx == 0 && a.my == 0) &&
        !(b.ref == 0 && b.mx == 0 && b.my == 0)) {
        predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, 0, 0, 4, 4, 0, 0, &mx, &my);
    }
    fill_mb_mv(mb, 0, 0, 4, 4, mx, my, 0);
    do_mc_part(dec, pic, mb_x, mb_y, 0, 0, 4, 4, mx, my, 0);
    return 0;
}

static int32_t read_ref_idx(h264_bs_t *bs, uint32_t num_refs) {
    if (num_refs <= 1u) return 0;
    if (num_refs == 2u) return (int32_t)(1u - bs_get1(bs));
    return (int32_t)bs_ue(bs);
}

static int decode_mb_inter(dcv_h264_dec_t *dec, h264_bs_t *bs, h264_pic_t *pic,
                           uint32_t mb_x, uint32_t mb_y, uint32_t mb_type,
                           uint32_t num_refs, int *cur_qp) {
    h264_mb_info_t *mb = &dec->mbs[mb_y * dec->mb_w + mb_x];
    int cbp_code, cbp, cbp_l, cbp_c;
    const int skip_l_idct = (dec->quality >= SH4DER_MPEG2_Q_FAST) ? 1 : 0;
    const int skip_c_idct = (dec->quality >= SH4DER_MPEG2_Q_MED)  ? 1 : 0;

    KSMA_ZERO_OBJECT(mb);
    mb->mb_class = H264_MB_INTER;

    if (mb_type == 0u) { /* P_L0_16x16 */
        int8_t ref = (int8_t)read_ref_idx(bs, num_refs);
        int16_t mpx, mpy, mx, my;
        predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, 0, 0, 4, 4, ref, 0, &mpx, &mpy);
        mx = (int16_t)(mpx + bs_se(bs));
        my = (int16_t)(mpy + bs_se(bs));
        fill_mb_mv(mb, 0, 0, 4, 4, mx, my, ref);
        do_mc_part(dec, pic, mb_x, mb_y, 0, 0, 4, 4, mx, my, ref);
    } else if (mb_type == 1u) { /* P_L0_L0_16x8 */
        int8_t ref0 = (int8_t)read_ref_idx(bs, num_refs);
        int8_t ref1 = (int8_t)read_ref_idx(bs, num_refs);
        int16_t mpx, mpy, mx, my;
        predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, 0, 0, 4, 2, ref0, 1, &mpx, &mpy);
        mx = (int16_t)(mpx + bs_se(bs));
        my = (int16_t)(mpy + bs_se(bs));
        fill_mb_mv(mb, 0, 0, 4, 2, mx, my, ref0);
        do_mc_part(dec, pic, mb_x, mb_y, 0, 0, 4, 2, mx, my, ref0);

        predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, 0, 2, 4, 2, ref1, 2, &mpx, &mpy);
        mx = (int16_t)(mpx + bs_se(bs));
        my = (int16_t)(mpy + bs_se(bs));
        fill_mb_mv(mb, 0, 2, 4, 2, mx, my, ref1);
        do_mc_part(dec, pic, mb_x, mb_y, 0, 2, 4, 2, mx, my, ref1);
    } else if (mb_type == 2u) { /* P_L0_L0_8x16 */
        int8_t ref0 = (int8_t)read_ref_idx(bs, num_refs);
        int8_t ref1 = (int8_t)read_ref_idx(bs, num_refs);
        int16_t mpx, mpy, mx, my;
        predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, 0, 0, 2, 4, ref0, 3, &mpx, &mpy);
        mx = (int16_t)(mpx + bs_se(bs));
        my = (int16_t)(mpy + bs_se(bs));
        fill_mb_mv(mb, 0, 0, 2, 4, mx, my, ref0);
        do_mc_part(dec, pic, mb_x, mb_y, 0, 0, 2, 4, mx, my, ref0);

        predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, 2, 0, 2, 4, ref1, 4, &mpx, &mpy);
        mx = (int16_t)(mpx + bs_se(bs));
        my = (int16_t)(mpy + bs_se(bs));
        fill_mb_mv(mb, 2, 0, 2, 4, mx, my, ref1);
        do_mc_part(dec, pic, mb_x, mb_y, 2, 0, 2, 4, mx, my, ref1);
    } else { /* P_8x8 (3) or P_8x8ref0 (4) */
        uint32_t sub_type[4];
        int8_t ref[4] = { 0, 0, 0, 0 };
        int p;
        for (p = 0; p < 4; p++) {
            sub_type[p] = bs_ue(bs);
            if (sub_type[p] > 3u) return -1;
        }
        if (mb_type == 3u && num_refs > 1u) {
            for (p = 0; p < 4; p++) ref[p] = (int8_t)read_ref_idx(bs, num_refs);
        }
        for (p = 0; p < 4; p++) {
            const int ox = (p & 1) * 2;
            const int oy = (p >> 1) * 2;
            int16_t mpx, mpy, mx, my;
            if (sub_type[p] == 0u) { /* 8x8 */
                predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, ox, oy, 2, 2, ref[p], 0, &mpx, &mpy);
                mx = (int16_t)(mpx + bs_se(bs));
                my = (int16_t)(mpy + bs_se(bs));
                fill_mb_mv(mb, ox, oy, 2, 2, mx, my, ref[p]);
                do_mc_part(dec, pic, mb_x, mb_y, ox, oy, 2, 2, mx, my, ref[p]);
            } else if (sub_type[p] == 1u) { /* 8x4 */
                int s;
                for (s = 0; s < 2; s++) {
                    predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, ox, oy + s, 2, 1, ref[p], 0, &mpx, &mpy);
                    mx = (int16_t)(mpx + bs_se(bs));
                    my = (int16_t)(mpy + bs_se(bs));
                    fill_mb_mv(mb, ox, oy + s, 2, 1, mx, my, ref[p]);
                    do_mc_part(dec, pic, mb_x, mb_y, ox, oy + s, 2, 1, mx, my, ref[p]);
                }
            } else if (sub_type[p] == 2u) { /* 4x8 */
                int s;
                for (s = 0; s < 2; s++) {
                    predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, ox + s, oy, 1, 2, ref[p], 0, &mpx, &mpy);
                    mx = (int16_t)(mpx + bs_se(bs));
                    my = (int16_t)(mpy + bs_se(bs));
                    fill_mb_mv(mb, ox + s, oy, 1, 2, mx, my, ref[p]);
                    do_mc_part(dec, pic, mb_x, mb_y, ox + s, oy, 1, 2, mx, my, ref[p]);
                }
            } else { /* 4x4 */
                int s;
                for (s = 0; s < 4; s++) {
                    const int sx = ox + (s & 1);
                    const int sy = oy + (s >> 1);
                    predict_mv(dec, (int32_t)mb_x, (int32_t)mb_y, sx, sy, 1, 1, ref[p], 0, &mpx, &mpy);
                    mx = (int16_t)(mpx + bs_se(bs));
                    my = (int16_t)(mpy + bs_se(bs));
                    fill_mb_mv(mb, sx, sy, 1, 1, mx, my, ref[p]);
                    do_mc_part(dec, pic, mb_x, mb_y, sx, sy, 1, 1, mx, my, ref[p]);
                }
            }
        }
    }

    cbp_code = (int)bs_ue(bs);
    if (cbp_code < 0 || cbp_code >= 48) return -1;
    cbp = (int)g_cbp_inter[cbp_code];
    cbp_l = cbp & 15;
    cbp_c = cbp >> 4;
    if (cbp != 0) {
        *cur_qp = wrap_qp(*cur_qp, bs_se(bs));
    }
    if (cbp_l != 0) {
        if (decode_luma_4x4_residual(dec, bs, pic, mb_x, mb_y, cbp_l, *cur_qp, skip_l_idct) != 0) {
            return -1;
        }
    }
    if (cbp_c != 0) {
        if (decode_chroma_residual(dec, bs, pic, mb_x, mb_y, cbp_c, *cur_qp, skip_c_idct) != 0) {
            return -1;
        }
    }
    return 0;
}

/* ======================================================================== */
/* Slice Decoding                                                           */
/* ======================================================================== */

static int decode_slice(dcv_h264_dec_t *dec, const uint8_t *nal, size_t len,
                        uint8_t nal_type, uint8_t nal_ref_idc) {
    size_t rlen = nal_to_rbsp(dec, nal, len);
    h264_bs_t bs;
    uint32_t first_mb, slice_type, pps_id, frame_num;
    uint32_t num_refs_l0;
    int cur_qp;
    uint8_t slot;
    h264_pic_t *pic;
    uint32_t mb_idx, total_mbs;

    if (!dec->sps.valid || !dec->pps.valid || rlen < 2u) return -1;
    bs_init(&bs, dec->rbsp_buf, rlen);

    first_mb = bs_ue(&bs);
    slice_type = bs_ue(&bs) % 5u;
    if (slice_type != 0u && slice_type != 2u) {
        return -1; /* Only P (0) and I (2) slices in Constrained Baseline */
    }
    pps_id = bs_ue(&bs);
    (void)pps_id;
    frame_num = bs_get(&bs, (int)dec->sps.log2_max_frame_num);

    if (nal_type == 5u) { /* IDR */
        (void)bs_ue(&bs); /* idr_pic_id */
        dcv_h264_flush(dec);
    }
    if (dec->sps.pic_order_cnt_type == 0u) {
        (void)bs_get(&bs, (int)dec->sps.log2_max_poc_lsb);
        if (dec->pps.bottom_field_pic_order_in_frame_present) (void)bs_se(&bs);
    } else if (dec->sps.pic_order_cnt_type == 1u) {
        (void)bs_se(&bs);
    }

    num_refs_l0 = dec->pps.num_ref_idx_l0_default;
    if (slice_type == 0u) {
        if (bs_get1(&bs)) { /* num_ref_idx_active_override_flag */
            num_refs_l0 = bs_ue(&bs) + 1u;
        }
    }

    /* ref_pic_list_modification */
    if (slice_type == 0u) {
        if (bs_get1(&bs)) {
            int guard = 0;
            while (guard++ < 32 && (bs.byte_pos < bs.len || bs.bits_left > 0)) {
                uint32_t op = bs_ue(&bs);
                if (op == 3u) break;
                (void)bs_ue(&bs);
            }
        }
    }

    /* dec_ref_pic_marking */
    if (nal_ref_idc != 0u) {
        if (nal_type == 5u) {
            bs_skip(&bs, 2); /* no_output_of_prior_pics + long_term_reference */
        } else if (bs_get1(&bs)) { /* adaptive_ref_pic_marking_mode_flag */
            int guard = 0;
            while (guard++ < 32 && (bs.byte_pos < bs.len || bs.bits_left > 0)) {
                uint32_t op = bs_ue(&bs);
                if (op == 0u) break;
                if (op == 1u || op == 2u || op == 4u || op == 6u) (void)bs_ue(&bs);
                else if (op == 3u) { (void)bs_ue(&bs); (void)bs_ue(&bs); }
            }
        }
    }

    cur_qp = wrap_qp(dec->pps.pic_init_qp, bs_se(&bs));
    if (dec->pps.deblocking_filter_control_present) {
        uint32_t df_idc = bs_ue(&bs);
        if (df_idc != 1u) {
            (void)bs_se(&bs);
            (void)bs_se(&bs);
        }
    }

    if (first_mb == 0u) {
        slot = dpb_alloc_slot(dec);
        dec->cur_slot = slot;
        dec->dpb[slot].in_use = 1u;
        dec->dpb[slot].is_ref = (nal_ref_idc != 0u) ? 1u : 0u;
        dec->dpb[slot].frame_num = (int32_t)frame_num;
    } else {
        slot = dec->cur_slot;
    }
    pic = &dec->dpb[slot];

    total_mbs = dec->mb_w * dec->mb_h;
    if (first_mb >= total_mbs) return -1;
    mb_idx = first_mb;
    {
        uint32_t mb_x = first_mb % dec->mb_w;
        uint32_t mb_y = first_mb / dec->mb_w;

        while (mb_idx < total_mbs) {
            if (slice_type == 0u) {
                uint32_t skip_run = bs_ue(&bs);
                while (skip_run > 0u && mb_idx < total_mbs) {
                    decode_mb_p_skip(dec, pic, mb_x, mb_y);
                    mb_idx++;
                    if (++mb_x == dec->mb_w) { mb_x = 0u; mb_y++; }
                    skip_run--;
                }
                if (mb_idx >= total_mbs) break;
                /* Check for RBSP trailing bits after trailing P_Skip run */
                if (bs.byte_pos >= bs.len && bs.bits_left <= 8) {
                    if (bs.bits_left <= 0) break;
                    {
                        uint32_t rem = bs_show(&bs, bs.bits_left);
                        if (rem == (1u << (bs.bits_left - 1))) break;
                    }
                }
            }

            {
                uint32_t mb_type = bs_ue(&bs);
                int rc;
                if (slice_type == 2u) {
                    rc = decode_mb_intra(dec, &bs, pic, mb_x, mb_y, mb_type, &cur_qp);
                } else if (mb_type >= 5u) {
                    rc = decode_mb_intra(dec, &bs, pic, mb_x, mb_y, mb_type - 5u, &cur_qp);
                } else {
                    rc = decode_mb_inter(dec, &bs, pic, mb_x, mb_y, mb_type, num_refs_l0, &cur_qp);
                }
                if (rc != 0) return -1;
                mb_idx++;
                if (++mb_x == dec->mb_w) { mb_x = 0u; mb_y++; }
            }
        }
    }

    if (mb_idx < total_mbs) {
        return 0; /* multi-slice picture: wait for final slice */
    }
    pad_picture(dec, pic);

    /* Insert current reference picture at head of L0 ref_list (sliding window) */
    if (pic->is_ref) {
        uint32_t max_r = dec->sps.max_num_ref_frames ? dec->sps.max_num_ref_frames : 1u;
        uint32_t i;
        if (dec->ref_count >= max_r) {
            uint8_t ev = dec->ref_list[dec->ref_count - 1u];
            if (ev != slot) {
                dec->dpb[ev].is_ref = 0u;
                dec->dpb[ev].in_use = 0u;
            }
            dec->ref_count--;
        }
        for (i = dec->ref_count; i > 0u; i--) {
            dec->ref_list[i] = dec->ref_list[i - 1u];
        }
        dec->ref_list[0] = slot;
        dec->ref_count++;
    } else {
        pic->in_use = 0u;
    }

    return 1;
}

/* ======================================================================== */
/* Public API                                                               */
/* ======================================================================== */

dcv_h264_dec_t *dcv_h264_create(void) {
    dcv_h264_dec_t *dec = (dcv_h264_dec_t *)calloc(1u, sizeof(dcv_h264_dec_t));
    if (!dec) return NULL;
    dec->nal_len_size = 4u;
    dec->quality = SH4DER_MPEG2_Q_HIGH;
    return dec;
}

void dcv_h264_destroy(dcv_h264_dec_t *dec) {
    if (!dec) return;
    free_dpb(dec);
    free(dec->rbsp_buf);
    free(dec);
}

void dcv_h264_flush(dcv_h264_dec_t *dec) {
    uint32_t i;
    if (!dec) return;
    for (i = 0u; i < DCV_H264_MAX_DPB; i++) {
        dec->dpb[i].is_ref = 0u;
        dec->dpb[i].in_use = 0u;
    }
    dec->ref_count = 0u;
}

void dcv_h264_set_quality(dcv_h264_dec_t *dec, uint8_t q_level) {
    if (dec) dec->quality = q_level;
}

int dcv_h264_parse_avcc(dcv_h264_dec_t *dec, const uint8_t *avcc, size_t len) {
    size_t pos;
    uint32_t num_sps, num_pps, i;
    if (!dec || !avcc || len < 7u) return -1;
    dec->nal_len_size = (uint8_t)((avcc[4] & 3u) + 1u);
    num_sps = avcc[5] & 0x1fu;
    pos = 6u;
    for (i = 0u; i < num_sps && pos + 2u <= len; i++) {
        uint16_t sz = (uint16_t)(((uint16_t)avcc[pos] << 8) | avcc[pos + 1u]);
        pos += 2u;
        if (pos + sz > len) return -1;
        if (sz > 1u && (avcc[pos] & 0x1fu) == 7u) {
            if (parse_sps(dec, avcc + pos + 1u, sz - 1u) != 0) return -1;
        }
        pos += sz;
    }
    if (pos >= len) return -1;
    num_pps = avcc[pos++];
    for (i = 0u; i < num_pps && pos + 2u <= len; i++) {
        uint16_t sz = (uint16_t)(((uint16_t)avcc[pos] << 8) | avcc[pos + 1u]);
        pos += 2u;
        if (pos + sz > len) return -1;
        if (sz > 1u && (avcc[pos] & 0x1fu) == 8u) {
            if (parse_pps(dec, avcc + pos + 1u, sz - 1u) != 0) return -1;
        }
        pos += sz;
    }
    return (dec->sps.valid && dec->pps.valid) ? 0 : -1;
}

int dcv_h264_decode_au(dcv_h264_dec_t *dec, const uint8_t *au, size_t len,
                       dcv_h264_frame_t *out) {
    const uint32_t t0 = h264_now_us();
    size_t pos = 0u;
    int produced = 0;

    if (!dec || !au || len == 0u) return -1;

    while (pos + dec->nal_len_size <= len) {
        uint32_t nlen = 0u;
        uint8_t k;
        for (k = 0u; k < dec->nal_len_size; k++) {
            nlen = (nlen << 8) | (uint32_t)au[pos++];
        }
        if (nlen == 0u || nlen > len - pos) break;
        {
            const uint8_t hdr = au[pos];
            const uint8_t nri = (hdr >> 5) & 3u;
            const uint8_t nt  = hdr & 0x1fu;
            const uint8_t *pay = au + pos + 1u;
            const size_t pay_len = nlen - 1u;
            if (nt == 7u) {
                if (parse_sps(dec, pay, pay_len) != 0) return -1;
            } else if (nt == 8u) {
                if (parse_pps(dec, pay, pay_len) != 0) return -1;
            } else if (nt == 1u || nt == 5u) {
                int rc = decode_slice(dec, pay, pay_len, nt, nri);
                if (rc < 0) return -1;
                if (rc > 0) produced = 1;
            }
        }
        pos += nlen;
    }

    if (produced && out) {
        const h264_pic_t *pic = &dec->dpb[dec->cur_slot];
        out->width       = dec->sps.disp_w;
        out->height      = dec->sps.disp_h;
        out->y_stride    = dec->y_stride;
        out->c_stride    = dec->c_stride;
        out->y           = pic->y  + dec->sps.crop_top * dec->y_stride + dec->sps.crop_left;
        out->cb          = pic->cb + (dec->sps.crop_top >> 1) * dec->c_stride + (dec->sps.crop_left >> 1);
        out->cr          = pic->cr + (dec->sps.crop_top >> 1) * dec->c_stride + (dec->sps.crop_left >> 1);
        out->frame_index = dec->frame_index++;
        out->decode_us   = h264_now_us() - t0;
    }
    return produced;
}

uint32_t dcv_h264_width(const dcv_h264_dec_t *dec) {
    return (dec && dec->sps.valid) ? dec->sps.disp_w : 0u;
}

uint32_t dcv_h264_height(const dcv_h264_dec_t *dec) {
    return (dec && dec->sps.valid) ? dec->sps.disp_h : 0u;
}
