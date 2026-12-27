/*
   AVCast: Internal Definitions for Native SH-4 H.264 Baseline Decoder

   dcv_h264_internal.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#ifndef DCV_H264_INTERNAL_H
#define DCV_H264_INTERNAL_H

#include "dcv_h264.h"
#include "sh4der_mpeg2.h"
#include <ksma_block2d.h>
#include <ksma_fill.h>
#include <sh4zam/shz_sh4zam.h>

#define H264_MB_INTRA_4x4    0u
#define H264_MB_INTRA_16x16  1u
#define H264_MB_INTER        2u

/* ======================================================================== */
/* Fast MSB Bitstream Reader (operates on RBSP-unescaped buffer)            */
/* ======================================================================== */

typedef struct h264_bs {
    const uint8_t *buf;
    size_t         len;
    size_t         byte_pos;
    uint32_t       cache;
    int            bits_left;
} h264_bs_t;

static inline void bs_init(h264_bs_t *bs, const uint8_t *buf, size_t len) {
    bs->buf = buf;
    bs->len = len;
    bs->byte_pos = 0u;
    bs->cache = 0u;
    bs->bits_left = 0;
}

static inline void bs_refill(h264_bs_t *bs) {
    while (bs->bits_left <= 24 && bs->byte_pos < bs->len) {
        bs->cache |= (uint32_t)bs->buf[bs->byte_pos++] << (24 - bs->bits_left);
        bs->bits_left += 8;
    }
}

static inline uint32_t bs_show(h264_bs_t *bs, int n) {
    if (n <= 0) return 0u;
    if (bs->bits_left < n) bs_refill(bs);
    return bs->cache >> (32 - n);
}

static inline void bs_skip(h264_bs_t *bs, int n) {
    if (n <= 0) return;
    if (bs->bits_left < n) bs_refill(bs);
    if (n >= 32) {
        bs->cache = 0u;
        bs->bits_left = 0;
    } else {
        bs->cache <<= n;
        bs->bits_left -= n;
        if (bs->bits_left < 0) bs->bits_left = 0;
    }
}

static inline uint32_t bs_get(h264_bs_t *bs, int n) {
    if (n > 24) {
        uint32_t hi = bs_show(bs, 16);
        bs_skip(bs, 16);
        {
            int rem = n - 16;
            uint32_t lo = bs_show(bs, rem);
            bs_skip(bs, rem);
            return (hi << rem) | lo;
        }
    }
    {
        uint32_t v = bs_show(bs, n);
        bs_skip(bs, n);
        return v;
    }
}

static inline uint32_t bs_get1(h264_bs_t *bs) {
    if (bs->bits_left < 1) bs_refill(bs);
    {
        uint32_t v = bs->cache >> 31;
        bs->cache <<= 1;
        if (bs->bits_left > 0) bs->bits_left--;
        return v;
    }
}

static inline uint32_t bs_ue(h264_bs_t *bs) {
    int lz = 0;
    while (lz < 31 && bs_get1(bs) == 0u) {
        lz++;
    }
    if (lz == 0) return 0u;
    return ((1u << lz) - 1u) + bs_get(bs, lz);
}

static inline int32_t bs_se(h264_bs_t *bs) {
    uint32_t u = bs_ue(bs);
    return (u & 1u) ? (int32_t)((u + 1u) >> 1) : -(int32_t)(u >> 1);
}

static inline uint8_t h264_clip_u8(int32_t v) {
    return (uint8_t)ksma_clamp_i32(v, 0, 255);
}

static inline void h264_fill_u8(uint8_t *dst, uint8_t val, size_t n) {
    if (n >= 8u && (((uintptr_t)dst | n) & 7u) == 0u) {
        shz_memset8(dst, (uint64_t)val * 0x0101010101010101ull, n);
        return;
    }
    {
        size_t i;
        for (i = 0u; i < n; i++) dst[i] = val;
    }
}

/* Zero-divide QP lookup tables (avoids 40-cycle __sdivsi3_i4i on SH-4) */
static const uint8_t g_h264_qp_div6[52] = {
    0,0,0,0,0,0, 1,1,1,1,1,1, 2,2,2,2,2,2, 3,3,3,3,3,3,
    4,4,4,4,4,4, 5,5,5,5,5,5, 6,6,6,6,6,6, 7,7,7,7,7,7,
    8,8,8,8
};
static const uint8_t g_h264_qp_mod6[52] = {
    0,1,2,3,4,5, 0,1,2,3,4,5, 0,1,2,3,4,5, 0,1,2,3,4,5,
    0,1,2,3,4,5, 0,1,2,3,4,5, 0,1,2,3,4,5, 0,1,2,3,4,5,
    0,1,2,3
};

/* ======================================================================== */
/* SPS / PPS / DPB / Decoder Context                                        */
/* ======================================================================== */

typedef struct h264_sps {
    uint8_t  valid;
    uint32_t profile_idc;
    uint32_t log2_max_frame_num;
    uint32_t pic_order_cnt_type;
    uint32_t log2_max_poc_lsb;
    uint32_t max_num_ref_frames;
    uint32_t mb_w;
    uint32_t mb_h;
    uint32_t crop_left, crop_right, crop_top, crop_bottom;
    uint32_t disp_w, disp_h;
} h264_sps_t;

typedef struct h264_pps {
    uint8_t  valid;
    uint32_t sps_id;
    uint8_t  entropy_coding_mode;
    uint8_t  bottom_field_pic_order_in_frame_present;
    uint32_t num_ref_idx_l0_default;
    int32_t  pic_init_qp;
    int32_t  chroma_qp_index_offset;
    uint8_t  deblocking_filter_control_present;
    uint8_t  constrained_intra_pred;
} h264_pps_t;

typedef struct h264_pic {
    uint8_t *y_alloc;
    uint8_t *cb_alloc;
    uint8_t *cr_alloc;
    uint8_t *y;         /* points past top+left padding */
    uint8_t *cb;
    uint8_t *cr;
    int32_t  frame_num;
    int32_t  poc;
    uint8_t  is_ref;
    uint8_t  in_use;
} h264_pic_t;

typedef struct h264_mb_info {
    uint8_t  mb_class;     /* H264_MB_INTRA_4x4 / _16x16 / _INTER */
    uint8_t  nnz_y[16];    /* 4x4 luma block non-zero coeff counts (raster 4x4) */
    uint8_t  nnz_cb[4];    /* 2x2 Cb block non-zero coeff counts */
    uint8_t  nnz_cr[4];    /* 2x2 Cr block non-zero coeff counts */
    uint8_t  ipred4[16];   /* 4x4 intra prediction modes (raster 4x4) */
    int16_t  mv_x[16];     /* 4x4 sub-block MVs in quarter-pel units (raster 4x4) */
    int16_t  mv_y[16];
    int8_t   ref_idx[16];  /* 4x4 sub-block L0 ref index (-1 = intra) */
} h264_mb_info_t;

struct dcv_h264_dec {
    h264_sps_t     sps;
    h264_pps_t     pps;
    uint8_t        nal_len_size;
    uint8_t        quality;       /* SH4DER_MPEG2_Q_HIGH .. _SKIP_B */
    uint32_t       frame_index;

    uint32_t       mb_w, mb_h;
    uint32_t       y_stride, c_stride;
    uint32_t       y_alloc_h, c_alloc_h;

    h264_pic_t     dpb[DCV_H264_MAX_DPB];
    uint8_t        ref_list[DCV_H264_MAX_DPB]; /* indices into dpb[], L0 order */
    uint32_t       ref_count;
    uint8_t        cur_slot;

    h264_mb_info_t *mbs;          /* mb_w * mb_h */
    uint8_t        *rbsp_buf;
    size_t          rbsp_cap;
};

/* ======================================================================== */
/* CAVLC & DSP Internal Entry Points                                        */
/* ======================================================================== */

int  h264_cavlc_decode_block(h264_bs_t *bs, int16_t *out16, int nC,
                             int max_coeffs, int qp, int is_dc, int start_idx);

/* 4x4 integer IDCT + add + clamp (and DC-only / Hadamard DC transforms) */
void h264_idct4x4_add(uint8_t *dst, int stride, int16_t *block);
void h264_idct4x4_dc_add(uint8_t *dst, int stride, int16_t dc_val);
void h264_luma_dc_dequant_idct(int16_t *out16, const int16_t *in16, int qp);
void h264_chroma_dc_dequant_idct(int16_t *out4, const int16_t *in4, int qp);

/* Intra prediction */
void h264_pred4x4(uint8_t *dst, int stride, int mode,
                  int has_left, int has_top, int has_tr, int has_tl);
void h264_pred16x16(uint8_t *dst, int stride, int mode, int has_left, int has_top);
void h264_pred8x8c(uint8_t *dst, int stride, int mode, int has_left, int has_top);

/* Motion compensation (src points to padded reference plane, in-bounds guaranteed) */
void h264_mc_luma(uint8_t *dst, int dst_stride,
                  const uint8_t *src, int src_stride,
                  int w, int h, int dx, int dy);
void h264_mc_chroma(uint8_t *dst, int dst_stride,
                    const uint8_t *src, int src_stride,
                    int w, int h, int dx, int dy);

/* Hand-written SH-4 assembly kernels (sh4_h264_asm.S, active on Dreamcast) */
#ifdef _arch_dreamcast
void sh4_h264_idct4x4_add_asm(uint8_t *dst, int stride, int16_t *block);
void sh4_h264_idct4x4_dc_add_asm(uint8_t *dst, int stride, int32_t dc_val);
void sh4_h264_qpel_h_asm(uint8_t *dst, const uint8_t *src, int dst_stride, int src_stride, int w, int h);
void sh4_h264_qpel_v_asm(uint8_t *dst, const uint8_t *src, int dst_stride, int src_stride, int w, int h);
void sh4_h264_qpel_hv_asm(uint8_t *dst, const uint8_t *src, int dst_stride, int src_stride, int w, int h, int16_t *tmp);
void sh4_h264_avg2_asm(uint8_t *dst, const uint8_t *a, const uint8_t *b,
                       int dst_stride, int a_stride, int b_stride, int w, int h);
void sh4_h264_mc_copy_asm(uint8_t *dst, const uint8_t *src, int dst_stride, int src_stride, int w, int h);
void sh4_h264_chroma_mc_asm(uint8_t *dst, const uint8_t *src, int dst_stride, int src_stride,
                            int w, int h, uint32_t abcd);
#endif

#endif /* DCV_H264_INTERNAL_H */
