/*
   AVCast: Native H.264 CAVLC Residual Decoder (ITU-T H.264 Section 9.2)

   dcv_h264_cavlc.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_h264_internal.h"

typedef struct vlc_entry {
    uint8_t  len;
    uint8_t  sym;   /* packed: coeff_token = (tc << 2) | t1; zeros/run = value */
    uint16_t code;
} vlc_entry_t;

/* O(1) fast lookup tables (built once on first call, ~4.2 KB total in BSS).
   Entry format: uint16_t = (len << 8) | sym; 0 means fallback to linear scan. */
static uint8_t  g_cavlc_lut_ready;
static uint16_t g_ct_lut[3][256];      /* 8-bit fast LUT for coeff_token nC 0..7 */
static uint16_t g_ct_cdc_lut[64];      /* 6-bit fast LUT for chroma DC coeff_token */
static uint16_t g_tz_lut[15][64];      /* 6-bit fast LUT for 4x4 total_zeros */
static uint16_t g_rb_lut[7][16];       /* 4-bit fast LUT for run_before */

static void build_lut_u8(uint16_t *lut, int lut_bits,
                         const uint8_t *lens, const uint8_t *codes, int count) {
    int i;
    const int lut_sz = 1 << lut_bits;
    for (i = 0; i < lut_sz; i++) lut[i] = 0u;
    for (i = 0; i < count; i++) {
        const int len = lens[i];
        if (len > 0 && len <= lut_bits) {
            const int fill = 1 << (lut_bits - len);
            const int base = (int)codes[i] << (lut_bits - len);
            const uint16_t val = (uint16_t)((len << 8) | i);
            int k;
            for (k = 0; k < fill; k++) lut[base + k] = val;
        }
    }
}

static void build_lut_vlc(uint16_t *lut, int lut_bits,
                          const vlc_entry_t *tab, int count) {
    int i;
    const int lut_sz = 1 << lut_bits;
    for (i = 0; i < lut_sz; i++) lut[i] = 0u;
    for (i = 0; i < count; i++) {
        const int len = tab[i].len;
        if (len > 0 && len <= lut_bits) {
            const int fill = 1 << (lut_bits - len);
            const int base = (int)tab[i].code << (lut_bits - len);
            const uint16_t val = (uint16_t)((len << 8) | tab[i].sym);
            int k;
            for (k = 0; k < fill; k++) lut[base + k] = val;
        }
    }
}

/* Compact fallback VLC decoder for rare long codes (> LUT width). */
static int vlc_decode(h264_bs_t *bs, const vlc_entry_t *tab, int count) {
    uint32_t bits = bs_show(bs, 16);
    int i;
    for (i = 0; i < count; i++) {
        const int len = tab[i].len;
        if ((bits >> (16 - len)) == tab[i].code) {
            bs_skip(bs, len);
            return (int)tab[i].sym;
        }
    }
    return -1;
}

/* ======================================================================== */
/* Table 9-5: coeff_token VLC tables (indexed by (TotalCoeff * 4 + T1))     */
/* ======================================================================== */

static const uint8_t g_ct_len[3][68] = {
    { /* 0 <= nC < 2 */
         1, 0, 0, 0,
         6, 2, 0, 0,     8, 6, 3, 0,     9, 8, 7, 5,    10, 9, 8, 6,
        11,10, 9, 7,    13,11,10, 8,    13,13,11, 9,    13,13,13,10,
        14,14,13,11,    14,14,14,13,    15,15,14,14,    15,15,15,14,
        16,15,15,15,    16,16,16,15,    16,16,16,16,    16,16,16,16
    },
    { /* 2 <= nC < 4 */
         2, 0, 0, 0,
         6, 2, 0, 0,     6, 5, 3, 0,     7, 6, 6, 4,     8, 6, 6, 4,
         8, 7, 7, 5,     9, 8, 8, 6,    11, 9, 9, 6,    11,11,11, 7,
        12,11,11, 9,    12,12,12,11,    12,12,12,11,    13,13,13,12,
        13,13,13,13,    13,14,13,13,    14,14,14,13,    14,14,14,14
    },
    { /* 4 <= nC < 8 */
         4, 0, 0, 0,
         6, 4, 0, 0,     6, 5, 4, 0,     6, 5, 5, 4,     7, 5, 5, 4,
         7, 5, 5, 4,     7, 6, 6, 4,     7, 6, 6, 4,     8, 7, 7, 5,
         8, 8, 7, 6,     9, 8, 8, 7,     9, 9, 8, 8,     9, 9, 9, 8,
        10, 9, 9, 9,    10,10,10,10,    10,10,10,10,    10,10,10,10
    }
};

static const uint8_t g_ct_bits[3][68] = {
    { /* 0 <= nC < 2 */
         1, 0, 0, 0,
         5, 1, 0, 0,     7, 4, 1, 0,     7, 6, 5, 3,     7, 6, 5, 3,
         7, 6, 5, 4,    15, 6, 5, 4,    11,14, 5, 4,     8,10,13, 4,
        15,14, 9, 4,    11,10,13,12,    15,14, 9,12,    11,10,13, 8,
        15, 1, 9,12,    11,14,13, 8,     7,10, 9,12,     4, 6, 5, 8
    },
    { /* 2 <= nC < 4 */
         3, 0, 0, 0,
        11, 2, 0, 0,     7, 7, 3, 0,     7,10, 9, 5,     7, 6, 5, 4,
         4, 6, 5, 6,     7, 6, 5, 8,    15, 6, 5, 4,    11,14,13, 4,
        15,10, 9, 4,    11,14,13,12,     8,10, 9, 8,    15,14,13,12,
        11,10, 9,12,     7,11, 6, 8,     9, 8,10, 1,     7, 6, 5, 4
    },
    { /* 4 <= nC < 8 */
        15, 0, 0, 0,
        15,14, 0, 0,    11,15,13, 0,     8,12,14,12,    15,10,11,11,
        11, 8, 9,10,     9,14,13, 9,     8,10, 9, 8,    15,14,13,13,
        11,14,10,12,    15,10,13,12,    11,14, 9,12,     8,10,13, 8,
        13, 7, 9,12,     9,12,11,10,     5, 8, 7, 6,     1, 4, 3, 2
    }
};

static const uint8_t g_ct_cdc_len[20] = {
     2, 0, 0, 0,
     6, 1, 0, 0,
     6, 6, 3, 0,
     6, 7, 7, 6,
     6, 8, 8, 7
};

static const uint8_t g_ct_cdc_bits[20] = {
     1, 0, 0, 0,
     7, 1, 0, 0,
     4, 6, 1, 0,
     3, 3, 2, 5,
     2, 3, 2, 0
};

static int decode_coeff_token(h264_bs_t *bs, int nC, int *tc_out, int *t1_out) {
    uint32_t bits;
    int i;
    if (nC >= 8) {
        uint32_t v = bs_get(bs, 6);
        if (v == 3u) {
            *tc_out = 0;
            *t1_out = 0;
            return 0;
        }
        *tc_out = (int)(v >> 2) + 1;
        *t1_out = (int)(v & 3u);
        return 0;
    }
    bits = bs_show(bs, 16);
    if (nC == -1) {
        const uint16_t fast = g_ct_cdc_lut[bits >> 10];
        if (fast != 0u) {
            const int sym = fast & 0xffu;
            bs_skip(bs, fast >> 8);
            *tc_out = sym >> 2;
            *t1_out = sym & 3;
            return 0;
        }
        for (i = 0; i < 20; i++) {
            const int len = g_ct_cdc_len[i];
            if (len > 6 && (bits >> (16 - len)) == g_ct_cdc_bits[i]) {
                bs_skip(bs, len);
                *tc_out = i >> 2;
                *t1_out = i & 3;
                return 0;
            }
        }
        return -1;
    }
    {
        const int tbl = (nC < 2) ? 0 : ((nC < 4) ? 1 : 2);
        const uint16_t fast = g_ct_lut[tbl][bits >> 8];
        if (fast != 0u) {
            const int sym = fast & 0xffu;
            bs_skip(bs, fast >> 8);
            *tc_out = sym >> 2;
            *t1_out = sym & 3;
            return 0;
        }
        {
            const uint8_t *lens = g_ct_len[tbl];
            const uint8_t *code = g_ct_bits[tbl];
            for (i = 0; i < 68; i++) {
                const int len = lens[i];
                if (len > 8 && (bits >> (16 - len)) == code[i]) {
                    bs_skip(bs, len);
                    *tc_out = i >> 2;
                    *t1_out = i & 3;
                    return 0;
                }
            }
        }
    }
    return -1;
}

/* ======================================================================== */
/* Tables 9-7, 9-8, 9-9: total_zeros                                        */
/* ======================================================================== */

#define TZ(z, l, c) { (l), (z), (c) }

static const vlc_entry_t g_tz_4x4[15][16] = {
    /* tc = 1 */
    { TZ(0,1,1), TZ(1,3,3), TZ(2,3,2), TZ(3,4,3), TZ(4,4,2), TZ(5,5,3), TZ(6,5,2), TZ(7,6,3),
      TZ(8,6,2), TZ(9,7,3), TZ(10,7,2), TZ(11,8,3), TZ(12,8,2), TZ(13,9,3), TZ(14,9,2), TZ(15,9,1) },
    /* tc = 2 */
    { TZ(0,3,7), TZ(1,3,6), TZ(2,3,5), TZ(3,3,4), TZ(4,3,3), TZ(5,4,5), TZ(6,4,4), TZ(7,4,3),
      TZ(8,4,2), TZ(9,5,3), TZ(10,5,2), TZ(11,6,3), TZ(12,6,2), TZ(13,6,1), TZ(14,6,0) },
    /* tc = 3 */
    { TZ(0,4,5), TZ(1,3,7), TZ(2,3,6), TZ(3,3,5), TZ(4,4,4), TZ(5,4,3), TZ(6,3,4), TZ(7,3,3),
      TZ(8,4,2), TZ(9,5,3), TZ(10,5,2), TZ(11,6,1), TZ(12,5,1), TZ(13,6,0) },
    /* tc = 4 */
    { TZ(0,5,3), TZ(1,3,7), TZ(2,4,5), TZ(3,4,4), TZ(4,3,6), TZ(5,3,5), TZ(6,3,4), TZ(7,4,3),
      TZ(8,3,3), TZ(9,4,2), TZ(10,5,2), TZ(11,5,1), TZ(12,5,0) },
    /* tc = 5 */
    { TZ(0,4,5), TZ(1,4,4), TZ(2,4,3), TZ(3,3,7), TZ(4,3,6), TZ(5,3,5), TZ(6,3,4), TZ(7,3,3),
      TZ(8,4,2), TZ(9,5,1), TZ(10,4,1), TZ(11,5,0) },
    /* tc = 6 */
    { TZ(0,6,1), TZ(1,5,1), TZ(2,3,7), TZ(3,3,6), TZ(4,3,5), TZ(5,3,4), TZ(6,3,3), TZ(7,3,2),
      TZ(8,4,1), TZ(9,3,1), TZ(10,6,0) },
    /* tc = 7 */
    { TZ(0,6,1), TZ(1,5,1), TZ(2,3,5), TZ(3,3,4), TZ(4,3,3), TZ(5,2,3), TZ(6,3,2), TZ(7,4,1),
      TZ(8,3,1), TZ(9,6,0) },
    /* tc = 8 */
    { TZ(0,6,1), TZ(1,4,1), TZ(2,5,1), TZ(3,3,3), TZ(4,2,3), TZ(5,2,2), TZ(6,3,2), TZ(7,3,1),
      TZ(8,6,0) },
    /* tc = 9 */
    { TZ(0,6,1), TZ(1,6,0), TZ(2,4,1), TZ(3,2,3), TZ(4,2,2), TZ(5,3,1), TZ(6,2,1), TZ(7,5,1) },
    /* tc = 10 */
    { TZ(0,5,1), TZ(1,5,0), TZ(2,3,1), TZ(3,2,3), TZ(4,2,2), TZ(5,2,1), TZ(6,4,1) },
    /* tc = 11 */
    { TZ(0,4,0), TZ(1,4,1), TZ(2,3,1), TZ(3,3,2), TZ(4,1,1), TZ(5,3,3) },
    /* tc = 12 */
    { TZ(0,4,0), TZ(1,4,1), TZ(2,2,1), TZ(3,1,1), TZ(4,3,1) },
    /* tc = 13 */
    { TZ(0,3,0), TZ(1,3,1), TZ(2,1,1), TZ(3,2,1) },
    /* tc = 14 */
    { TZ(0,2,0), TZ(1,2,1), TZ(2,1,1) },
    /* tc = 15 */
    { TZ(0,1,0), TZ(1,1,1) }
};

static const vlc_entry_t g_tz_cdc[3][4] = {
    { TZ(0,1,1), TZ(1,2,1), TZ(2,3,1), TZ(3,3,0) },
    { TZ(0,1,1), TZ(1,2,1), TZ(2,2,0) },
    { TZ(0,1,1), TZ(1,1,0) }
};

#undef TZ

/* Table 9-10: run_before (zeros_left = 1..6, and >= 7) */
#define RB(r, l, c) { (l), (r), (c) }

static const vlc_entry_t g_rb_tab[7][15] = {
    /* zl = 1 */
    { RB(0,1,1), RB(1,1,0) },
    /* zl = 2 */
    { RB(0,1,1), RB(1,2,1), RB(2,2,0) },
    /* zl = 3 */
    { RB(0,2,3), RB(1,2,2), RB(2,2,1), RB(3,2,0) },
    /* zl = 4 */
    { RB(0,2,3), RB(1,2,2), RB(2,2,1), RB(3,3,1), RB(4,3,0) },
    /* zl = 5 */
    { RB(0,2,3), RB(1,2,2), RB(2,3,3), RB(3,3,2), RB(4,3,1), RB(5,3,0) },
    /* zl = 6 */
    { RB(0,2,3), RB(1,3,0), RB(2,3,1), RB(3,3,3), RB(4,3,2), RB(5,3,5), RB(6,3,4) },
    /* zl >= 7 */
    { RB(0,3,7), RB(1,3,6), RB(2,3,5), RB(3,3,4), RB(4,3,3), RB(5,3,2), RB(6,3,1),
      RB(7,4,1), RB(8,5,1), RB(9,6,1), RB(10,7,1), RB(11,8,1), RB(12,9,1), RB(13,10,1), RB(14,11,1) }
};

static const uint8_t g_rb_cnt[7] = { 2, 3, 4, 5, 6, 7, 15 };

#undef RB

/* Standard 4x4 zigzag scan order */
static const uint8_t g_zigzag4x4[16] = {
     0,  1,  4,  8,
     5,  2,  3,  6,
     9, 12, 13, 10,
     7, 11, 14, 15
};

/* Dequantization scale factors v(qp%6, pos) from ITU-T H.264 Table 8-14 */
static const uint8_t g_dequant4x4[6][16] = {
    { 10,13,10,13, 13,16,13,16, 10,13,10,13, 13,16,13,16 },
    { 11,14,11,14, 14,18,14,18, 11,14,11,14, 14,18,14,18 },
    { 13,16,13,16, 16,20,16,20, 13,16,13,16, 16,20,16,20 },
    { 14,18,14,18, 18,23,18,23, 14,18,14,18, 18,23,18,23 },
    { 16,20,16,20, 20,25,20,25, 16,20,16,20, 20,25,20,25 },
    { 18,23,18,23, 23,29,23,29, 18,23,18,23, 23,29,23,29 }
};

static void cavlc_init_luts(void) {
    int i;
    for (i = 0; i < 3; i++) {
        build_lut_u8(g_ct_lut[i], 8, g_ct_len[i], g_ct_bits[i], 68);
    }
    build_lut_u8(g_ct_cdc_lut, 6, g_ct_cdc_len, g_ct_cdc_bits, 20);
    for (i = 0; i < 15; i++) {
        build_lut_vlc(g_tz_lut[i], 6, g_tz_4x4[i], 16 - i);
    }
    for (i = 0; i < 7; i++) {
        build_lut_vlc(g_rb_lut[i], 4, g_rb_tab[i], (int)g_rb_cnt[i]);
    }
    g_cavlc_lut_ready = 1u;
}

int h264_cavlc_decode_block(h264_bs_t *bs, int16_t *out16, int nC,
                            int max_coeffs, int qp, int is_dc, int start_idx) {
    int tc = 0, t1 = 0;
    int32_t level[16];
    int run[16];
    int i, suffix_len, zeros_left;

    if (!g_cavlc_lut_ready) cavlc_init_luts();

    if (decode_coeff_token(bs, nC, &tc, &t1) != 0) return -1;
    if (tc == 0) return 0;
    if (tc > max_coeffs) return -1;

    /* 1. Trailing ones signs */
    for (i = 0; i < t1; i++) {
        level[i] = bs_get1(bs) ? -1 : 1;
    }

    /* 2. Remaining non-zero levels */
    suffix_len = (tc > 10 && t1 < 3) ? 1 : 0;
    for (i = t1; i < tc; i++) {
        int prefix = 0;
        int level_code;
        while (prefix < 28 && bs_get1(bs) == 0u) prefix++;
        if (prefix < 14) {
            level_code = (prefix << suffix_len) + (int)bs_get(bs, suffix_len);
        } else if (prefix == 14 && suffix_len == 0) {
            level_code = 14 + (int)bs_get(bs, 4);
        } else if (prefix == 14) {
            level_code = (14 << suffix_len) + (int)bs_get(bs, suffix_len);
        } else {
            int sbits = (prefix >= 16) ? (prefix - 3) : 12;
            int offset = (prefix >= 16) ? ((1 << (prefix - 3)) - 4096) : 0;
            if (suffix_len == 0) {
                level_code = 30 + (int)bs_get(bs, sbits) + offset;
            } else {
                level_code = (15 << suffix_len) + (int)bs_get(bs, sbits) + offset;
            }
        }
        if (i == t1 && t1 < 3) level_code += 2;
        if ((level_code & 1) == 0) {
            level[i] = (level_code + 2) >> 1;
        } else {
            level[i] = -(level_code + 1) >> 1;
        }
        if (suffix_len == 0) suffix_len = 1;
        if (suffix_len < 6) {
            int abs_l = (level[i] < 0) ? -level[i] : level[i];
            if (abs_l > (3 << (suffix_len - 1))) suffix_len++;
        }
    }

    /* 3. Total zeros (O(1) 6-bit LUT fast path) */
    if (tc < max_coeffs) {
        if (max_coeffs == 4) {
            zeros_left = vlc_decode(bs, g_tz_cdc[tc - 1], 5 - tc);
        } else {
            const uint16_t fast = g_tz_lut[tc - 1][bs_show(bs, 6)];
            if (fast != 0u) {
                bs_skip(bs, fast >> 8);
                zeros_left = (int)(fast & 0xffu);
            } else {
                zeros_left = vlc_decode(bs, g_tz_4x4[tc - 1], 17 - tc);
            }
        }
        if (zeros_left < 0) return -1;
    } else {
        zeros_left = 0;
    }

    /* 4. Run before (O(1) 4-bit LUT fast path) */
    for (i = 0; i < tc - 1; i++) {
        if (zeros_left > 0) {
            const int tbl = (zeros_left > 7) ? 6 : (zeros_left - 1);
            const uint16_t fast = g_rb_lut[tbl][bs_show(bs, 4)];
            int r;
            if (fast != 0u) {
                bs_skip(bs, fast >> 8);
                r = (int)(fast & 0xffu);
            } else {
                r = vlc_decode(bs, g_rb_tab[tbl], (int)g_rb_cnt[tbl]);
                if (r < 0) return -1;
            }
            run[i] = r;
            zeros_left -= r;
            if (zeros_left < 0) zeros_left = 0;
        } else {
            run[i] = 0;
        }
    }
    run[tc - 1] = zeros_left;

    /* 5. Reverse-scan into zigzag positions & dequantize (zero-divide QP LUT) */
    {
        int coeff_num = -1;
        const int qp_div = (int)g_h264_qp_div6[qp];
        const int qp_mod = (int)g_h264_qp_mod6[qp];
        const uint8_t *dq = g_dequant4x4[qp_mod];
        for (i = tc - 1; i >= 0; i--) {
            coeff_num += run[i] + 1;
            {
                const int scan_idx = coeff_num + start_idx;
                if (scan_idx < 0 || scan_idx >= (max_coeffs + start_idx)) return -1;
                if (is_dc) {
                    const int pos = (max_coeffs == 4) ? scan_idx : (int)g_zigzag4x4[scan_idx];
                    out16[pos] = (int16_t)level[i];
                } else {
                    const int pos = (int)g_zigzag4x4[scan_idx];
                    out16[pos] = (int16_t)((level[i] * (int32_t)dq[pos]) << qp_div);
                }
            }
        }
    }
    return tc;
}
