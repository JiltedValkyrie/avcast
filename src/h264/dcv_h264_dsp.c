/*
   AVCast: Native H.264 Baseline DSP Kernels (IDCT, Intra Pred, Qpel & Chroma MC)
           Dispatches hot kernels to hand-written SH-4 assembly on Dreamcast.

   dcv_h264_dsp.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_h264_internal.h"

/* ======================================================================== */
/* 4x4 Integer IDCT + Add + Clamp (ITU-T H.264 Section 8.5.12)              */
/* ======================================================================== */

void h264_idct4x4_add(uint8_t *dst, int stride, int16_t *block) {
#ifdef _arch_dreamcast
    sh4_h264_idct4x4_add_asm(dst, stride, block);
#else
    int i;
    int16_t tmp[16];
    for (i = 0; i < 4; i++) {
        const int c0 = block[i * 4 + 0];
        const int c1 = block[i * 4 + 1];
        const int c2 = block[i * 4 + 2];
        const int c3 = block[i * 4 + 3];
        const int z0 = c0 + c2;
        const int z1 = c0 - c2;
        const int z2 = (c1 >> 1) - c3;
        const int z3 = c1 + (c3 >> 1);
        tmp[i * 4 + 0] = (int16_t)(z0 + z3);
        tmp[i * 4 + 1] = (int16_t)(z1 + z2);
        tmp[i * 4 + 2] = (int16_t)(z1 - z2);
        tmp[i * 4 + 3] = (int16_t)(z0 - z3);
    }
    for (i = 0; i < 4; i++) {
        const int c0 = tmp[0 + i];
        const int c1 = tmp[4 + i];
        const int c2 = tmp[8 + i];
        const int c3 = tmp[12 + i];
        const int z0 = c0 + c2;
        const int z1 = c0 - c2;
        const int z2 = (c1 >> 1) - c3;
        const int z3 = c1 + (c3 >> 1);
        dst[0 * stride + i] = h264_clip_u8((int32_t)dst[0 * stride + i] + ((z0 + z3 + 32) >> 6));
        dst[1 * stride + i] = h264_clip_u8((int32_t)dst[1 * stride + i] + ((z1 + z2 + 32) >> 6));
        dst[2 * stride + i] = h264_clip_u8((int32_t)dst[2 * stride + i] + ((z1 - z2 + 32) >> 6));
        dst[3 * stride + i] = h264_clip_u8((int32_t)dst[3 * stride + i] + ((z0 - z3 + 32) >> 6));
    }
#endif
}

void h264_idct4x4_dc_add(uint8_t *dst, int stride, int16_t dc_val) {
#ifdef _arch_dreamcast
    sh4_h264_idct4x4_dc_add_asm(dst, stride, (int32_t)dc_val);
#else
    const int32_t dc = ((int32_t)dc_val + 32) >> 6;
    int y;
    for (y = 0; y < 4; y++) {
        uint8_t *row = dst + y * stride;
        row[0] = h264_clip_u8((int32_t)row[0] + dc);
        row[1] = h264_clip_u8((int32_t)row[1] + dc);
        row[2] = h264_clip_u8((int32_t)row[2] + dc);
        row[3] = h264_clip_u8((int32_t)row[3] + dc);
    }
#endif
}

static const uint8_t g_dc_scale[6] = { 10, 11, 13, 14, 16, 18 };

void h264_luma_dc_dequant_idct(int16_t *out16, const int16_t *in16, int qp) {
    int32_t tmp[16];
    const int qmul = (int)g_dc_scale[g_h264_qp_mod6[qp]];
    const int qdiv = (int)g_h264_qp_div6[qp];
    int i;
    for (i = 0; i < 4; i++) {
        const int32_t z0 = in16[i * 4 + 0] + in16[i * 4 + 2];
        const int32_t z1 = in16[i * 4 + 0] - in16[i * 4 + 2];
        const int32_t z2 = in16[i * 4 + 1] - in16[i * 4 + 3];
        const int32_t z3 = in16[i * 4 + 1] + in16[i * 4 + 3];
        tmp[i * 4 + 0] = z0 + z3;
        tmp[i * 4 + 1] = z1 + z2;
        tmp[i * 4 + 2] = z1 - z2;
        tmp[i * 4 + 3] = z0 - z3;
    }
    for (i = 0; i < 4; i++) {
        const int32_t z0 = tmp[0 + i] + tmp[8 + i];
        const int32_t z1 = tmp[0 + i] - tmp[8 + i];
        const int32_t z2 = tmp[4 + i] - tmp[12 + i];
        const int32_t z3 = tmp[4 + i] + tmp[12 + i];
        int32_t v[4];
        int r;
        v[0] = z0 + z3;
        v[1] = z1 + z2;
        v[2] = z1 - z2;
        v[3] = z0 - z3;
        for (r = 0; r < 4; r++) {
            if (qdiv >= 2) {
                out16[r * 4 + i] = (int16_t)((v[r] * qmul) << (qdiv - 2));
            } else {
                const int sh = 2 - qdiv;
                out16[r * 4 + i] = (int16_t)((v[r] * qmul + (1 << (sh - 1))) >> sh);
            }
        }
    }
}

void h264_chroma_dc_dequant_idct(int16_t *out4, const int16_t *in4, int qp) {
    const int qmul = (int)g_dc_scale[g_h264_qp_mod6[qp]];
    const int qdiv = (int)g_h264_qp_div6[qp];
    const int32_t a = in4[0] + in4[1];
    const int32_t b = in4[0] - in4[1];
    const int32_t c = in4[2] + in4[3];
    const int32_t d = in4[2] - in4[3];
    int32_t v[4];
    int i;
    v[0] = a + c;
    v[1] = b + d;
    v[2] = a - c;
    v[3] = b - d;
    for (i = 0; i < 4; i++) {
        out4[i] = (int16_t)(((v[i] * qmul) << qdiv) >> 1);
    }
}

/* ======================================================================== */
/* Intra 4x4, 16x16, and 8x8 Chroma Prediction (ITU-T H.264 Section 8.3)    */
/* ======================================================================== */

void h264_pred4x4(uint8_t *dst, int stride, int mode,
                  int has_left, int has_top, int has_tr, int has_tl) {
    uint8_t t[8], l[4], tl;
    int i, y;

    if (has_top) {
        t[0] = dst[-stride + 0]; t[1] = dst[-stride + 1];
        t[2] = dst[-stride + 2]; t[3] = dst[-stride + 3];
        if (has_tr) {
            t[4] = dst[-stride + 4]; t[5] = dst[-stride + 5];
            t[6] = dst[-stride + 6]; t[7] = dst[-stride + 7];
        } else {
            t[4] = t[5] = t[6] = t[7] = t[3];
        }
    } else {
        t[0] = t[1] = t[2] = t[3] = t[4] = t[5] = t[6] = t[7] = 128u;
    }

    if (has_left) {
        l[0] = dst[0 * stride - 1]; l[1] = dst[1 * stride - 1];
        l[2] = dst[2 * stride - 1]; l[3] = dst[3 * stride - 1];
    } else {
        l[0] = l[1] = l[2] = l[3] = 128u;
    }
    tl = has_tl ? dst[-stride - 1] : 128u;

    switch (mode) {
    case 0: /* Vertical */
        for (y = 0; y < 4; y++) {
            uint8_t *r = dst + y * stride;
            r[0] = t[0]; r[1] = t[1]; r[2] = t[2]; r[3] = t[3];
        }
        break;
    case 1: /* Horizontal */
        for (y = 0; y < 4; y++) {
            uint8_t *r = dst + y * stride;
            r[0] = r[1] = r[2] = r[3] = l[y];
        }
        break;
    case 2: /* DC */
    {
        uint8_t dc;
        if (has_left && has_top) {
            dc = (uint8_t)((t[0] + t[1] + t[2] + t[3] + l[0] + l[1] + l[2] + l[3] + 4) >> 3);
        } else if (has_top) {
            dc = (uint8_t)((t[0] + t[1] + t[2] + t[3] + 2) >> 2);
        } else if (has_left) {
            dc = (uint8_t)((l[0] + l[1] + l[2] + l[3] + 2) >> 2);
        } else {
            dc = 128u;
        }
        for (y = 0; y < 4; y++) {
            uint8_t *r = dst + y * stride;
            r[0] = r[1] = r[2] = r[3] = dc;
        }
        break;
    }
    case 3: /* Diagonal Down-Left */
    {
        uint8_t p[7];
        p[0] = (uint8_t)((t[0] + 2 * t[1] + t[2] + 2) >> 2);
        p[1] = (uint8_t)((t[1] + 2 * t[2] + t[3] + 2) >> 2);
        p[2] = (uint8_t)((t[2] + 2 * t[3] + t[4] + 2) >> 2);
        p[3] = (uint8_t)((t[3] + 2 * t[4] + t[5] + 2) >> 2);
        p[4] = (uint8_t)((t[4] + 2 * t[5] + t[6] + 2) >> 2);
        p[5] = (uint8_t)((t[5] + 2 * t[6] + t[7] + 2) >> 2);
        p[6] = (uint8_t)((t[6] + 3 * t[7] + 2) >> 2);
        for (y = 0; y < 4; y++) {
            uint8_t *r = dst + y * stride;
            for (i = 0; i < 4; i++) r[i] = p[y + i];
        }
        break;
    }
    case 4: /* Diagonal Down-Right */
    {
        uint8_t p[7];
        p[0] = (uint8_t)((l[3] + 2 * l[2] + l[1] + 2) >> 2);
        p[1] = (uint8_t)((l[2] + 2 * l[1] + l[0] + 2) >> 2);
        p[2] = (uint8_t)((l[1] + 2 * l[0] + tl   + 2) >> 2);
        p[3] = (uint8_t)((l[0] + 2 * tl   + t[0] + 2) >> 2);
        p[4] = (uint8_t)((tl   + 2 * t[0] + t[1] + 2) >> 2);
        p[5] = (uint8_t)((t[0] + 2 * t[1] + t[2] + 2) >> 2);
        p[6] = (uint8_t)((t[1] + 2 * t[2] + t[3] + 2) >> 2);
        for (y = 0; y < 4; y++) {
            uint8_t *r = dst + y * stride;
            for (i = 0; i < 4; i++) r[i] = p[3 + i - y];
        }
        break;
    }
    case 5: /* Vertical-Right */
    {
        const uint8_t v0 = (uint8_t)((tl   + t[0] + 1) >> 1);
        const uint8_t v1 = (uint8_t)((t[0] + t[1] + 1) >> 1);
        const uint8_t v2 = (uint8_t)((t[1] + t[2] + 1) >> 1);
        const uint8_t v3 = (uint8_t)((t[2] + t[3] + 1) >> 1);
        const uint8_t w0 = (uint8_t)((l[0] + 2 * tl   + t[0] + 2) >> 2);
        const uint8_t w1 = (uint8_t)((tl   + 2 * t[0] + t[1] + 2) >> 2);
        const uint8_t w2 = (uint8_t)((t[0] + 2 * t[1] + t[2] + 2) >> 2);
        const uint8_t w3 = (uint8_t)((t[1] + 2 * t[2] + t[3] + 2) >> 2);
        const uint8_t a0 = (uint8_t)((tl   + 2 * l[0] + l[1] + 2) >> 2);
        const uint8_t a1 = (uint8_t)((l[0] + 2 * l[1] + l[2] + 2) >> 2);
        uint8_t *r0 = dst;
        uint8_t *r1 = dst + stride;
        uint8_t *r2 = dst + 2 * stride;
        uint8_t *r3 = dst + 3 * stride;
        r0[0] = v0; r0[1] = v1; r0[2] = v2; r0[3] = v3;
        r1[0] = w0; r1[1] = w1; r1[2] = w2; r1[3] = w3;
        r2[0] = a0; r2[1] = v0; r2[2] = v1; r2[3] = v2;
        r3[0] = a1; r3[1] = w0; r3[2] = w1; r3[3] = w2;
        break;
    }
    case 6: /* Horizontal-Down */
    {
        const uint8_t h0 = (uint8_t)((tl   + l[0] + 1) >> 1);
        const uint8_t h1 = (uint8_t)((l[0] + l[1] + 1) >> 1);
        const uint8_t h2 = (uint8_t)((l[1] + l[2] + 1) >> 1);
        const uint8_t h3 = (uint8_t)((l[2] + l[3] + 1) >> 1);
        const uint8_t d0 = (uint8_t)((l[0] + 2 * tl   + t[0] + 2) >> 2);
        const uint8_t d1 = (uint8_t)((tl   + 2 * l[0] + l[1] + 2) >> 2);
        const uint8_t d2 = (uint8_t)((l[0] + 2 * l[1] + l[2] + 2) >> 2);
        const uint8_t d3 = (uint8_t)((l[1] + 2 * l[2] + l[3] + 2) >> 2);
        const uint8_t e0 = (uint8_t)((tl   + 2 * t[0] + t[1] + 2) >> 2);
        const uint8_t e1 = (uint8_t)((t[0] + 2 * t[1] + t[2] + 2) >> 2);
        uint8_t *r0 = dst;
        uint8_t *r1 = dst + stride;
        uint8_t *r2 = dst + 2 * stride;
        uint8_t *r3 = dst + 3 * stride;
        r0[0] = h0; r0[1] = d0; r0[2] = e0; r0[3] = e1;
        r1[0] = h1; r1[1] = d1; r1[2] = h0; r1[3] = d0;
        r2[0] = h2; r2[1] = d2; r2[2] = h1; r2[3] = d1;
        r3[0] = h3; r3[1] = d3; r3[2] = h2; r3[3] = d2;
        break;
    }
    case 7: /* Vertical-Left */
    {
        const uint8_t a0 = (uint8_t)((t[0] + t[1] + 1) >> 1);
        const uint8_t a1 = (uint8_t)((t[1] + t[2] + 1) >> 1);
        const uint8_t a2 = (uint8_t)((t[2] + t[3] + 1) >> 1);
        const uint8_t a3 = (uint8_t)((t[3] + t[4] + 1) >> 1);
        const uint8_t a4 = (uint8_t)((t[4] + t[5] + 1) >> 1);
        const uint8_t b0 = (uint8_t)((t[0] + 2 * t[1] + t[2] + 2) >> 2);
        const uint8_t b1 = (uint8_t)((t[1] + 2 * t[2] + t[3] + 2) >> 2);
        const uint8_t b2 = (uint8_t)((t[2] + 2 * t[3] + t[4] + 2) >> 2);
        const uint8_t b3 = (uint8_t)((t[3] + 2 * t[4] + t[5] + 2) >> 2);
        const uint8_t b4 = (uint8_t)((t[4] + 2 * t[5] + t[6] + 2) >> 2);
        uint8_t *r0 = dst;
        uint8_t *r1 = dst + stride;
        uint8_t *r2 = dst + 2 * stride;
        uint8_t *r3 = dst + 3 * stride;
        r0[0] = a0; r0[1] = a1; r0[2] = a2; r0[3] = a3;
        r1[0] = b0; r1[1] = b1; r1[2] = b2; r1[3] = b3;
        r2[0] = a1; r2[1] = a2; r2[2] = a3; r2[3] = a4;
        r3[0] = b1; r3[1] = b2; r3[2] = b3; r3[3] = b4;
        break;
    }
    case 8: /* Horizontal-Up */
    {
        const uint8_t u0 = (uint8_t)((l[0] + l[1] + 1) >> 1);
        const uint8_t u1 = (uint8_t)((l[0] + 2 * l[1] + l[2] + 2) >> 2);
        const uint8_t u2 = (uint8_t)((l[1] + l[2] + 1) >> 1);
        const uint8_t u3 = (uint8_t)((l[1] + 2 * l[2] + l[3] + 2) >> 2);
        const uint8_t u4 = (uint8_t)((l[2] + l[3] + 1) >> 1);
        const uint8_t u5 = (uint8_t)((l[2] + 3 * l[3] + 2) >> 2);
        const uint8_t u6 = l[3];
        uint8_t *r0 = dst;
        uint8_t *r1 = dst + stride;
        uint8_t *r2 = dst + 2 * stride;
        uint8_t *r3 = dst + 3 * stride;
        r0[0] = u0; r0[1] = u1; r0[2] = u2; r0[3] = u3;
        r1[0] = u2; r1[1] = u3; r1[2] = u4; r1[3] = u5;
        r2[0] = u4; r2[1] = u5; r2[2] = u6; r2[3] = u6;
        r3[0] = u6; r3[1] = u6; r3[2] = u6; r3[3] = u6;
        break;
    }
    default:
        break;
    }
}

void h264_pred16x16(uint8_t *dst, int stride, int mode, int has_left, int has_top) {
    int y, x;
    if (mode == 0 && has_top) { /* Vertical */
        const uint8_t *top = dst - stride;
        for (y = 0; y < 16; y++) shz_memcpy(dst + y * stride, top, 16u);
    } else if (mode == 1 && has_left) { /* Horizontal */
        for (y = 0; y < 16; y++) h264_fill_u8(dst + y * stride, dst[y * stride - 1], 16u);
    } else if (mode == 3 && has_left && has_top) { /* Plane */
        int H = 0, V = 0;
        const uint8_t *top = dst - stride;
        int a, b, c;
        for (x = 0; x < 8; x++) {
            H += (x + 1) * ((int)top[8 + x] - (int)top[6 - x]);
            V += (x + 1) * ((int)dst[(8 + x) * stride - 1] - (int)dst[(6 - x) * stride - 1]);
        }
        a = 16 * ((int)dst[15 * stride - 1] + (int)top[15]);
        b = (5 * H + 32) >> 6;
        c = (5 * V + 32) >> 6;
        for (y = 0; y < 16; y++) {
            uint8_t *r = dst + y * stride;
            int base = a + c * (y - 7) + 16;
            for (x = 0; x < 16; x++) {
                r[x] = h264_clip_u8((base + b * (x - 7)) >> 5);
            }
        }
    } else { /* DC */
        int sum = 0;
        uint8_t dc = 128u;
        if (has_top) {
            for (x = 0; x < 16; x++) sum += dst[-stride + x];
        }
        if (has_left) {
            for (y = 0; y < 16; y++) sum += dst[y * stride - 1];
        }
        if (has_left && has_top) dc = (uint8_t)((sum + 16) >> 5);
        else if (has_left || has_top) dc = (uint8_t)((sum + 8) >> 4);
        for (y = 0; y < 16; y++) h264_fill_u8(dst + y * stride, dc, 16u);
    }
}

void h264_pred8x8c(uint8_t *dst, int stride, int mode, int has_left, int has_top) {
    int y, x;
    if (mode == 1 && has_left) { /* Horizontal */
        for (y = 0; y < 8; y++) h264_fill_u8(dst + y * stride, dst[y * stride - 1], 8u);
    } else if (mode == 2 && has_top) { /* Vertical */
        const uint8_t *top = dst - stride;
        for (y = 0; y < 8; y++) shz_memcpy(dst + y * stride, top, 8u);
    } else if (mode == 3 && has_left && has_top) { /* Plane */
        int H = 0, V = 0;
        const uint8_t *top = dst - stride;
        int a, b, c;
        for (x = 0; x < 4; x++) {
            H += (x + 1) * ((int)top[4 + x] - (int)top[2 - x]);
            V += (x + 1) * ((int)dst[(4 + x) * stride - 1] - (int)dst[(2 - x) * stride - 1]);
        }
        a = 16 * ((int)dst[7 * stride - 1] + (int)top[7]);
        b = (17 * H + 16) >> 5;
        c = (17 * V + 16) >> 5;
        for (y = 0; y < 8; y++) {
            uint8_t *r = dst + y * stride;
            int base = a + c * (y - 3) + 16;
            for (x = 0; x < 8; x++) {
                r[x] = h264_clip_u8((base + b * (x - 3)) >> 5);
            }
        }
    } else { /* DC (4 separate 4x4 chroma quadrants per H.264 8.3.4.1) */
        int s_t0 = 0, s_t1 = 0, s_l0 = 0, s_l1 = 0;
        uint8_t dc00, dc01, dc10, dc11;
        if (has_top) {
            for (x = 0; x < 4; x++) { s_t0 += dst[-stride + x]; s_t1 += dst[-stride + 4 + x]; }
        }
        if (has_left) {
            for (y = 0; y < 4; y++) { s_l0 += dst[y * stride - 1]; s_l1 += dst[(y + 4) * stride - 1]; }
        }
        if (has_left && has_top) {
            dc00 = (uint8_t)((s_t0 + s_l0 + 4) >> 3);
            dc01 = (uint8_t)((s_t1 + 2) >> 2);
            dc10 = (uint8_t)((s_l1 + 2) >> 2);
            dc11 = (uint8_t)((s_t1 + s_l1 + 4) >> 3);
        } else if (has_top) {
            dc00 = dc10 = (uint8_t)((s_t0 + 2) >> 2);
            dc01 = dc11 = (uint8_t)((s_t1 + 2) >> 2);
        } else if (has_left) {
            dc00 = dc01 = (uint8_t)((s_l0 + 2) >> 2);
            dc10 = dc11 = (uint8_t)((s_l1 + 2) >> 2);
        } else {
            dc00 = dc01 = dc10 = dc11 = 128u;
        }
        for (y = 0; y < 4; y++) {
            uint8_t *r0 = dst + y * stride;
            uint8_t *r1 = dst + (y + 4) * stride;
            r0[0] = r0[1] = r0[2] = r0[3] = dc00;
            r0[4] = r0[5] = r0[6] = r0[7] = dc01;
            r1[0] = r1[1] = r1[2] = r1[3] = dc10;
            r1[4] = r1[5] = r1[6] = r1[7] = dc11;
        }
    }
}

/* ======================================================================== */
/* 6-Tap Quarter-Pel Luma MC & 1/8-Pel Chroma MC                            */
/* ======================================================================== */

static inline int32_t tap6(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, int32_t f) {
    const int32_t t = ((c + d) << 2) - (b + e);
    return t + (t << 2) + a + f;
}

static void mc_copy_block(uint8_t *dst, int dst_stride,
                          const uint8_t *src, int src_stride, int w, int h) {
#ifdef _arch_dreamcast
    sh4_h264_mc_copy_asm(dst, src, dst_stride, src_stride, w, h);
#else
    int y;
    for (y = 0; y < h; y++) {
        shz_memcpy(dst + y * dst_stride, src + y * src_stride, (size_t)w);
    }
#endif
}

static void mc_qpel_h(uint8_t *dst, int dst_stride,
                      const uint8_t *src, int src_stride, int w, int h) {
#ifdef _arch_dreamcast
    sh4_h264_qpel_h_asm(dst, src, dst_stride, src_stride, w, h);
#else
    int y, x;
    for (y = 0; y < h; y++) {
        const uint8_t *s = src + y * src_stride;
        uint8_t *d = dst + y * dst_stride;
        for (x = 0; x < w; x++) {
            d[x] = h264_clip_u8((tap6(s[x - 2], s[x - 1], s[x], s[x + 1], s[x + 2], s[x + 3]) + 16) >> 5);
        }
    }
#endif
}

static void mc_qpel_v(uint8_t *dst, int dst_stride,
                      const uint8_t *src, int src_stride, int w, int h) {
#ifdef _arch_dreamcast
    sh4_h264_qpel_v_asm(dst, src, dst_stride, src_stride, w, h);
#else
    int y, x;
    const int s2 = 2 * src_stride;
    const int s3 = 3 * src_stride;
    for (y = 0; y < h; y++) {
        const uint8_t *s = src + y * src_stride;
        uint8_t *d = dst + y * dst_stride;
        for (x = 0; x < w; x++) {
            d[x] = h264_clip_u8((tap6(s[x - s2], s[x - src_stride], s[x],
                                      s[x + src_stride], s[x + s2], s[x + s3]) + 16) >> 5);
        }
    }
#endif
}

static void mc_qpel_hv(uint8_t *dst, int dst_stride,
                       const uint8_t *src, int src_stride, int w, int h) {
    int16_t tmp[21 * 16]; /* max h=16 -> 21 rows, max w=16 */
#ifdef _arch_dreamcast
    sh4_h264_qpel_hv_asm(dst, src, dst_stride, src_stride, w, h, tmp);
#else
    int y, x;
    for (y = 0; y < h + 5; y++) {
        const uint8_t *s = src + (y - 2) * src_stride;
        int16_t *trow = tmp + y * 16;
        for (x = 0; x < w; x++) {
            trow[x] = (int16_t)tap6(s[x - 2], s[x - 1], s[x], s[x + 1], s[x + 2], s[x + 3]);
        }
    }
    for (y = 0; y < h; y++) {
        const int16_t *t = tmp + (y + 2) * 16;
        uint8_t *d = dst + y * dst_stride;
        for (x = 0; x < w; x++) {
            d[x] = h264_clip_u8((tap6(t[x - 32], t[x - 16], t[x],
                                      t[x + 16], t[x + 32], t[x + 48]) + 512) >> 10);
        }
    }
#endif
}

static void mc_avg2(uint8_t *dst, int dst_stride,
                    const uint8_t *a, int a_stride,
                    const uint8_t *b, int b_stride, int w, int h) {
#ifdef _arch_dreamcast
    sh4_h264_avg2_asm(dst, a, b, dst_stride, a_stride, b_stride, w, h);
#else
    int y, x;
    for (y = 0; y < h; y++) {
        uint8_t *d = dst + y * dst_stride;
        const uint8_t *pa = a + y * a_stride;
        const uint8_t *pb = b + y * b_stride;
        for (x = 0; x < w; x++) {
            d[x] = (uint8_t)(((uint32_t)pa[x] + (uint32_t)pb[x] + 1u) >> 1);
        }
    }
#endif
}

void h264_mc_luma(uint8_t *dst, int dst_stride,
                  const uint8_t *src, int src_stride,
                  int w, int h, int dx, int dy) {
    uint8_t tmp1[16 * 16];
    uint8_t tmp2[16 * 16];

    switch ((dy << 2) | dx) {
    case 0:  mc_copy_block(dst, dst_stride, src, src_stride, w, h); break;
    case 2:  mc_qpel_h(dst, dst_stride, src, src_stride, w, h); break;
    case 8:  mc_qpel_v(dst, dst_stride, src, src_stride, w, h); break;
    case 10: mc_qpel_hv(dst, dst_stride, src, src_stride, w, h); break;

    case 1:
        mc_qpel_h(tmp1, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, src, src_stride, tmp1, 16, w, h);
        break;
    case 3:
        mc_qpel_h(tmp1, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, src + 1, src_stride, tmp1, 16, w, h);
        break;
    case 4:
        mc_qpel_v(tmp1, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, src, src_stride, tmp1, 16, w, h);
        break;
    case 12:
        mc_qpel_v(tmp1, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, src + src_stride, src_stride, tmp1, 16, w, h);
        break;

    case 5:
        mc_qpel_h(tmp1, 16, src, src_stride, w, h);
        mc_qpel_v(tmp2, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    case 7:
        mc_qpel_h(tmp1, 16, src, src_stride, w, h);
        mc_qpel_v(tmp2, 16, src + 1, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    case 13:
        mc_qpel_h(tmp1, 16, src + src_stride, src_stride, w, h);
        mc_qpel_v(tmp2, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    case 15:
        mc_qpel_h(tmp1, 16, src + src_stride, src_stride, w, h);
        mc_qpel_v(tmp2, 16, src + 1, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;

    case 6:
        mc_qpel_h(tmp1, 16, src, src_stride, w, h);
        mc_qpel_hv(tmp2, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    case 14:
        mc_qpel_h(tmp1, 16, src + src_stride, src_stride, w, h);
        mc_qpel_hv(tmp2, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    case 9:
        mc_qpel_v(tmp1, 16, src, src_stride, w, h);
        mc_qpel_hv(tmp2, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    case 11:
        mc_qpel_v(tmp1, 16, src + 1, src_stride, w, h);
        mc_qpel_hv(tmp2, 16, src, src_stride, w, h);
        mc_avg2(dst, dst_stride, tmp1, 16, tmp2, 16, w, h);
        break;
    default:
        break;
    }
}

void h264_mc_chroma(uint8_t *dst, int dst_stride,
                    const uint8_t *src, int src_stride,
                    int w, int h, int dx, int dy) {
    if (dx == 0 && dy == 0) {
        mc_copy_block(dst, dst_stride, src, src_stride, w, h);
        return;
    }
    {
        const uint32_t A = (uint32_t)((8 - dx) * (8 - dy));
        const uint32_t B = (uint32_t)(dx * (8 - dy));
        const uint32_t C = (uint32_t)((8 - dx) * dy);
        const uint32_t D = (uint32_t)(dx * dy);
#ifdef _arch_dreamcast
        sh4_h264_chroma_mc_asm(dst, src, dst_stride, src_stride, w, h,
                               (A << 24) | (B << 16) | (C << 8) | D);
#else
        int y, x;
        for (y = 0; y < h; y++) {
            const uint8_t *s0 = src + y * src_stride;
            const uint8_t *s1 = s0 + src_stride;
            uint8_t *d = dst + y * dst_stride;
            for (x = 0; x < w; x++) {
                d[x] = (uint8_t)((A * s0[x] + B * s0[x + 1] +
                                  C * s1[x] + D * s1[x + 1] + 32u) >> 6);
            }
        }
#endif
    }
}
