/*
   SH4DER-PVR: sh4der_mpeg2 - Hybrid SH-4 / PVR2 + HACC MPEG-2 Video Layer

   sh4der_mpeg2_dec.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM
*/

/** \file    sh4der_mpeg2_dec.c
    \brief   Progressive ISO/IEC 13818-2 (MPEG-2 Main Profile) decoder built on
             SH4ZAM, KOSMOS Maths (ksma_idct8x8, ksma_block2d, ksma_fill), and HACC.

    Zero forbidden calls: no sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#include "sh4der_mpeg2.h"
#include "sh4der_mpeg2_tables.h"

#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

/* ======================================================================== */
/* Platform allocation & timing helpers                                     */
/* ======================================================================== */

static void *m2_alloc_aligned32(size_t bytes) {
    const size_t rounded = (bytes + 31u) & ~(size_t)31u;
#if defined(_WIN32)
    return _aligned_malloc(rounded, 32u);
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, 32u, rounded) != 0) {
        return NULL;
    }
    return ptr;
#endif
}

static void m2_free_aligned32(void *ptr) {
    if (!ptr) {
        return;
    }
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

static uint32_t m2_now_us(void) {
#ifdef _arch_dreamcast
    return (uint32_t)timer_us_gettime64();
#else
    return 0u;
#endif
}

static size_t m2_strlen(const char *s) {
    size_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static void m2_str_copy(char *dst, size_t cap, const char *src) {
    size_t i = 0u;
    if (cap == 0u) {
        return;
    }
    while (i + 1u < cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* ======================================================================== */
/* Plane descriptor helpers                                                 */
/* ======================================================================== */

static inline ksma_yuv420_t dec_ref_yuv(const sh4der_mpeg2_dec_t *dec, uint8_t slot) {
    return ksma_yuv420_make(dec->ref_y[slot], dec->ref_cb[slot], dec->ref_cr[slot],
                            dec->coded_w, dec->coded_h);
}

static inline ksma_yuv420_t dec_b_yuv(const sh4der_mpeg2_dec_t *dec) {
    return ksma_yuv420_make(dec->b_y, dec->b_cb, dec->b_cr,
                            dec->coded_w, dec->coded_h);
}

void sh4der_mpeg2_idct_8x8(const int16_t in[64], int16_t out[64]) {
    ksma_idct8x8(in, out);
}

/* ======================================================================== */
/* Bitstream reader                                                         */
/* ======================================================================== */

static void bs_refill(sh4der_mpeg2_dec_t *dec) {
    while (dec->bit_cnt <= 56) {
        if (dec->bs_pos >= dec->bs_len) {
            if (dec->mem) {
                if (dec->mem_pos >= dec->mem_size) {
                    dec->eof = 1;
                    break;
                }
                size_t avail = dec->mem_size - dec->mem_pos;
                if (avail > SH4DER_MPEG2_BS_BUF_BYTES) {
                    avail = SH4DER_MPEG2_BS_BUF_BYTES;
                }
                dec->buf_file_off = (uint64_t)dec->mem_pos;
                shz_memcpy(dec->bs_buf, dec->mem + dec->mem_pos, avail);
                dec->mem_pos += avail;
                dec->bs_len = avail;
                dec->bs_pos = 0u;
            } else if (dec->fp) {
                long cur = ftell(dec->fp);
                dec->buf_file_off = (cur >= 0) ? (uint64_t)cur : 0u;
                dec->bs_len = fread(dec->bs_buf, 1u, SH4DER_MPEG2_BS_BUF_BYTES, dec->fp);
                dec->bs_pos = 0u;
                if (dec->bs_len == 0u) {
                    dec->eof = 1;
                    break;
                }
            } else {
                dec->eof = 1;
                break;
            }
        }
        dec->bit_buf |= ((uint64_t)dec->bs_buf[dec->bs_pos++]) << (56 - dec->bit_cnt);
        dec->bit_cnt += 8;
    }
}

static inline uint32_t bs_peek(sh4der_mpeg2_dec_t *dec, int n) {
    if (dec->bit_cnt < n) {
        bs_refill(dec);
    }
    return (uint32_t)(dec->bit_buf >> (64 - n));
}

static inline void bs_flush(sh4der_mpeg2_dec_t *dec, int n) {
    dec->bit_buf <<= n;
    dec->bit_cnt -= n;
}

static void bs_skip(sh4der_mpeg2_dec_t *dec, int n) {
    while (n > 32) {
        (void)bs_peek(dec, 32);
        bs_flush(dec, 32);
        n -= 32;
    }
    if (n > 0) {
        (void)bs_peek(dec, n);
        bs_flush(dec, n);
    }
}

static inline uint32_t bs_get(sh4der_mpeg2_dec_t *dec, int n) {
    uint32_t v = bs_peek(dec, n);
    bs_flush(dec, n);
    return v;
}

static inline int bs_get_bit(sh4der_mpeg2_dec_t *dec) {
    return (int)bs_get(dec, 1);
}

static void bs_byte_align(sh4der_mpeg2_dec_t *dec) {
    const int rem = dec->bit_cnt & 7;
    if (rem != 0) {
        bs_flush(dec, rem);
    }
}

static int bs_next_start_code(sh4der_mpeg2_dec_t *dec) {
    bs_byte_align(dec);
    for (;;) {
        if (dec->bit_cnt < 32) {
            bs_refill(dec);
        }
        if (dec->bit_cnt < 32) {
            return -1;
        }
        if (((uint32_t)(dec->bit_buf >> 32) & 0xffffff00u) == 0x00000100u) {
            uint8_t code = (uint8_t)((dec->bit_buf >> 32) & 0xffu);
            bs_flush(dec, 32);
            return (int)code;
        }
        bs_flush(dec, 8);
    }
}

static int peek_next_slice_code(sh4der_mpeg2_dec_t *dec) {
    bs_byte_align(dec);
    for (;;) {
        if (dec->bit_cnt < 32) {
            bs_refill(dec);
        }
        if (dec->bit_cnt < 32) {
            return -1;
        }
        if ((uint32_t)(dec->bit_buf >> 32) >> 8 == 0x000001u) {
            uint8_t next_c = (uint8_t)((dec->bit_buf >> 32) & 0xffu);
            if (next_c >= M2_SC_SLICE_MIN && next_c <= M2_SC_SLICE_MAX) {
                bs_flush(dec, 32);
                return (int)next_c;
            }
            return 0; /* leave non-slice start code in bit_buf for outer loop */
        }
        bs_flush(dec, 8);
    }
}

/* ======================================================================== */
/* O(1) VLC Lookup Tables (built once in sh4der_mpeg2_init)                 */
/* ======================================================================== */

typedef struct {
    int8_t  val;
    uint8_t len;
} m2_lut_vlc_t;

typedef struct {
    uint8_t run;
    uint8_t level;
    uint8_t len;
    uint8_t pad;
} m2_lut_rl_t;

static m2_lut_vlc_t g_lut_mba[256];
static m2_lut_vlc_t g_lut_cbp[512];
static m2_lut_vlc_t g_lut_mv[1024];
static m2_lut_rl_t  g_lut_b14[256];
static int          g_lut_ready = 0;

static void build_vlc_lut(m2_lut_vlc_t *lut, size_t bits, const m2_vlc_t *tbl) {
    const size_t size = (size_t)1u << bits;
    size_t i;

    ksma_zero_bytes(lut, size * sizeof(*lut));
    for (i = 0u; tbl[i].len != 0u; i++) {
        if (tbl[i].len > bits) {
            continue;
        }
        const uint32_t shift = (uint32_t)bits - (uint32_t)tbl[i].len;
        const size_t start = (size_t)tbl[i].code << shift;
        const size_t count = (size_t)1u << shift;
        size_t j;
        for (j = 0u; j < count; j++) {
            lut[start + j].val = tbl[i].val;
            lut[start + j].len = tbl[i].len;
        }
    }
}

static void init_vlc_luts(void) {
    size_t i;
    if (g_lut_ready) {
        return;
    }
    build_vlc_lut(g_lut_mba, 8u, m2_vlc_mba);
    build_vlc_lut(g_lut_cbp, 9u, m2_vlc_cbp);
    build_vlc_lut(g_lut_mv, 10u, m2_vlc_mv);

    ksma_zero_bytes(g_lut_b14, sizeof(g_lut_b14));
    for (i = 0u; m2_b14_tbl[i].len != 0u; i++) {
        if (m2_b14_tbl[i].len > 8u) {
            continue;
        }
        const uint32_t shift = 8u - (uint32_t)m2_b14_tbl[i].len;
        const size_t start = (size_t)m2_b14_tbl[i].code << shift;
        const size_t count = (size_t)1u << shift;
        size_t j;
        for (j = 0u; j < count; j++) {
            g_lut_b14[start + j].run   = m2_b14_tbl[i].run;
            g_lut_b14[start + j].level = m2_b14_tbl[i].level;
            g_lut_b14[start + j].len   = m2_b14_tbl[i].len;
        }
    }
    g_lut_ready = 1;
}

static int bs_decode_vlc(sh4der_mpeg2_dec_t *dec, const m2_vlc_t *tbl, int max_len) {
    const uint32_t bits = bs_peek(dec, max_len);
    int i;

    for (i = 0; tbl[i].len != 0; i++) {
        const uint32_t shift = (uint32_t)(max_len - tbl[i].len);
        if ((bits >> shift) == tbl[i].code) {
            bs_flush(dec, tbl[i].len);
            return tbl[i].val;
        }
    }
    return -1;
}

static inline int bs_decode_mba_fast(sh4der_mpeg2_dec_t *dec) {
    const uint32_t b8 = bs_peek(dec, 8);
    if (g_lut_mba[b8].len != 0u) {
        bs_flush(dec, g_lut_mba[b8].len);
        return g_lut_mba[b8].val;
    }
    return bs_decode_vlc(dec, m2_vlc_mba, 11);
}

static inline int bs_decode_cbp_fast(sh4der_mpeg2_dec_t *dec) {
    const uint32_t b9 = bs_peek(dec, 9);
    if (g_lut_cbp[b9].len != 0u) {
        bs_flush(dec, g_lut_cbp[b9].len);
        return g_lut_cbp[b9].val;
    }
    return -1;
}

static inline int bs_decode_mv_fast(sh4der_mpeg2_dec_t *dec) {
    const uint32_t b10 = bs_peek(dec, 10);
    if (g_lut_mv[b10].len != 0u) {
        bs_flush(dec, g_lut_mv[b10].len);
        return g_lut_mv[b10].val;
    }
    return -1;
}

/* ======================================================================== */
/* Macroblock & DCT VLC decoding                                            */
/* ======================================================================== */

static int decode_mb_type(sh4der_mpeg2_dec_t *dec) {
    uint32_t v;

    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_I) {
        if (bs_get_bit(dec)) return (int)M2_MBT_INTRA;
        if (bs_get_bit(dec)) return (int)(M2_MBT_INTRA | M2_MBT_QUANT);
        return -1;
    }

    v = bs_peek(dec, 6);
    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_P) {
        if (v >= 32u) { bs_flush(dec, 1); return (int)(M2_MBT_FWD | M2_MBT_PAT); }
        if (v >= 16u) { bs_flush(dec, 2); return (int)M2_MBT_PAT; }
        if (v >= 8u)  { bs_flush(dec, 3); return (int)M2_MBT_FWD; }
        if (v >= 6u)  { bs_flush(dec, 5); return (int)M2_MBT_INTRA; }
        if (v >= 4u)  { bs_flush(dec, 5); return (int)(M2_MBT_FWD | M2_MBT_PAT | M2_MBT_QUANT); }
        if (v >= 2u)  { bs_flush(dec, 5); return (int)(M2_MBT_PAT | M2_MBT_QUANT); }
        if (v == 1u)  { bs_flush(dec, 6); return (int)(M2_MBT_INTRA | M2_MBT_QUANT); }
        return -1;
    }

    /* B-picture Table B.4 */
    if (v >= 32u) { bs_flush(dec, 2); return (int)((v >= 48u) ? (M2_MBT_FWD | M2_MBT_BWD | M2_MBT_PAT) : (M2_MBT_FWD | M2_MBT_BWD)); }
    if (v >= 16u) { bs_flush(dec, 3); return (int)((v >= 24u) ? (M2_MBT_BWD | M2_MBT_PAT) : M2_MBT_BWD); }
    if (v >= 8u)  { bs_flush(dec, 4); return (int)((v >= 12u) ? (M2_MBT_FWD | M2_MBT_PAT) : M2_MBT_FWD); }
    if (v >= 6u)  { bs_flush(dec, 5); return (int)M2_MBT_INTRA; }
    if (v >= 4u)  { bs_flush(dec, 5); return (int)(M2_MBT_FWD | M2_MBT_BWD | M2_MBT_PAT | M2_MBT_QUANT); }
    if (v == 3u)  { bs_flush(dec, 6); return (int)(M2_MBT_FWD | M2_MBT_PAT | M2_MBT_QUANT); }
    if (v == 2u)  { bs_flush(dec, 6); return (int)(M2_MBT_BWD | M2_MBT_PAT | M2_MBT_QUANT); }
    if (v == 1u)  { bs_flush(dec, 6); return (int)(M2_MBT_INTRA | M2_MBT_QUANT); }
    return -1;
}

static int decode_dc_size_lum(sh4der_mpeg2_dec_t *dec) {
    const uint32_t v = bs_peek(dec, 9);
    if ((v >> 7) == 0x0u) { bs_flush(dec, 2); return 1; }
    if ((v >> 7) == 0x1u) { bs_flush(dec, 2); return 2; }
    if ((v >> 6) == 0x4u) { bs_flush(dec, 3); return 0; }
    if ((v >> 6) == 0x5u) { bs_flush(dec, 3); return 3; }
    if ((v >> 6) == 0x6u) { bs_flush(dec, 3); return 4; }
    if ((v >> 5) == 0xEu) { bs_flush(dec, 4); return 5; }
    if ((v >> 4) == 0x1Eu) { bs_flush(dec, 5); return 6; }
    if ((v >> 3) == 0x3Eu) { bs_flush(dec, 6); return 7; }
    if ((v >> 2) == 0x7Eu) { bs_flush(dec, 7); return 8; }
    if ((v >> 1) == 0xFEu) { bs_flush(dec, 8); return 9; }
    if (v == 0x1FEu) { bs_flush(dec, 9); return 10; }
    if (v == 0x1FFu) { bs_flush(dec, 9); return 11; }
    return 0;
}

static int decode_dc_size_chr(sh4der_mpeg2_dec_t *dec) {
    const uint32_t v = bs_peek(dec, 10);
    if ((v >> 8) == 0x0u) { bs_flush(dec, 2); return 0; }
    if ((v >> 8) == 0x1u) { bs_flush(dec, 2); return 1; }
    if ((v >> 8) == 0x2u) { bs_flush(dec, 2); return 2; }
    if ((v >> 7) == 0x6u) { bs_flush(dec, 3); return 3; }
    if ((v >> 6) == 0xEu) { bs_flush(dec, 4); return 4; }
    if ((v >> 5) == 0x1Eu) { bs_flush(dec, 5); return 5; }
    if ((v >> 4) == 0x3Eu) { bs_flush(dec, 6); return 6; }
    if ((v >> 3) == 0x7Eu) { bs_flush(dec, 7); return 7; }
    if ((v >> 2) == 0xFEu) { bs_flush(dec, 8); return 8; }
    if ((v >> 1) == 0x1FEu) { bs_flush(dec, 9); return 9; }
    if (v == 0x3FEu) { bs_flush(dec, 10); return 10; }
    if (v == 0x3FFu) { bs_flush(dec, 10); return 11; }
    return 0;
}

static int decode_dc_diff(sh4der_mpeg2_dec_t *dec, int size) {
    int diff;
    if (size == 0) {
        return 0;
    }
    diff = (int)bs_get(dec, size);
    if ((diff & (1 << (size - 1))) == 0) {
        diff -= (1 << size) - 1;
    }
    return diff;
}

static int decode_dct_rl(sh4der_mpeg2_dec_t *dec, int first_non_intra,
                         int *run_out, int *level_out) {
    const uint32_t v = bs_peek(dec, 16);
    int i;

    if (first_non_intra && (v >> 15) == 1u) {
        bs_flush(dec, 1);
        *run_out = 0;
        *level_out = bs_get_bit(dec) ? -1 : 1;
        return 1;
    }
    if ((v >> 14) == 0x2u) { /* EOB: 10 */
        bs_flush(dec, 2);
        return 0;
    }
    if ((v >> 10) == 0x01u) { /* Escape: 000001 */
        int run, level;
        bs_flush(dec, 6);
        run = (int)bs_get(dec, 6);
        if (dec->is_mpeg2) {
            level = (int)bs_get(dec, 12);
            if (level & 0x800) level -= 4096;
        } else {
            level = (int)bs_get(dec, 8);
            if (level == 0)         level = (int)bs_get(dec, 8);
            else if (level == 128)  level = (int)bs_get(dec, 8) - 256;
            else if (level & 0x80)  level -= 256;
        }
        *run_out = run;
        *level_out = level;
        return 1;
    }

    /* O(1) lookup for common B.14 codes (length 2..8). */
    {
        const uint32_t b8 = v >> 8;
        if (g_lut_b14[b8].len != 0u) {
            bs_flush(dec, g_lut_b14[b8].len);
            *run_out = g_lut_b14[b8].run;
            *level_out = bs_get_bit(dec) ? -((int)g_lut_b14[b8].level)
                                         : (int)g_lut_b14[b8].level;
            return 1;
        }
    }

    for (i = 23; m2_b14_tbl[i].len != 0; i++) {
        const uint32_t shift = (uint32_t)(16 - m2_b14_tbl[i].len);
        if ((v >> shift) == m2_b14_tbl[i].code) {
            bs_flush(dec, m2_b14_tbl[i].len);
            *run_out = m2_b14_tbl[i].run;
            *level_out = bs_get_bit(dec) ? -((int)m2_b14_tbl[i].level)
                                         : (int)m2_b14_tbl[i].level;
            return 1;
        }
    }
    return 0;
}

static int decode_motion_vec(sh4der_mpeg2_dec_t *dec, int s, int t, int *mv_out) {
    const int f_code = dec->f_code[s][t];
    const int r_size = f_code - 1;
    const int f = 1 << r_size;
    const int high = (16 * f) - 1;
    const int low = -16 * f;
    const int range = 32 * f;
    const int code = bs_decode_mv_fast(dec);
    int delta = 0;
    int mv;

    if (code < 0) {
        return -1;
    }
    if (code != 0) {
        const int sign = bs_get_bit(dec);
        delta = (f == 1) ? code : (((code - 1) << r_size) + (int)bs_get(dec, r_size) + 1);
        if (sign) delta = -delta;
    }
    mv = dec->pmv[0][s][t] + delta;
    if (mv < low)  mv += range;
    if (mv > high) mv -= range;
    dec->pmv[0][s][t] = mv;
    dec->pmv[1][s][t] = mv;
    *mv_out = mv;
    return 0;
}

static int decode_block_ex(sh4der_mpeg2_dec_t *dec, int comp, int is_intra,
                           int skip_mode, int16_t out[64]) {
    /* skip_mode: 0=full, 1=DC-only (skip AC IDCT), 2=parse-only (zero out) */
    int16_t qf[64] __attribute__((aligned(8)));
    const uint8_t *scan = m2_scan[dec->alternate_scan ? 1 : 0];
    const uint8_t *qmat = is_intra ? dec->intra_quant : dec->non_intra_quant;
    const int qscale = dec->quant_scale;
    int idx = 0;
    int ac_nz = 0;
    int sum = 0;
    int i;

    ksma_zero_bytes(qf, sizeof(qf));
    if (is_intra) {
        const int dc_sz = (comp < 4) ? decode_dc_size_lum(dec) : decode_dc_size_chr(dec);
        const int dc_diff = decode_dc_diff(dec, dc_sz);
        const int cc = (comp < 4) ? 0 : (comp == 4 ? 1 : 2);
        const int dc_mult = 1 << (3 - dec->intra_dc_precision);
        dec->dc_pred[cc] += dc_diff;
        qf[0] = (int16_t)(dec->dc_pred[cc] * dc_mult);
        idx = 1;
    }

    for (;;) {
        int run = 0, level = 0;
        if (!decode_dct_rl(dec, (!is_intra && idx == 0), &run, &level)) {
            break;
        }
        idx += run;
        if (idx < 64 && skip_mode == 0) {
            const int pos = scan[idx];
            const int sgn = (level > 0) ? 1 : -1;
            const uint32_t mag = (uint32_t)((level > 0) ? level : -level);
            int val;
            if (is_intra) {
                val = (int)((mag * (uint32_t)qmat[pos] * (uint32_t)qscale) >> 4) * sgn;
            } else {
                val = (int)(((2u * mag + 1u) * (uint32_t)qmat[pos] * (uint32_t)qscale) >> 5) * sgn;
            }
            qf[pos] = (int16_t)ksma_clamp_i32(val, -2048, 2047);
            if (pos != 0) ac_nz = 1;
        }
        idx++;
    }

    if (skip_mode == 2) {
        ksma_zero_bytes(out, 64u * sizeof(int16_t));
        return 0;
    }

    /* Fast path for DC-only intra blocks or Q_FAST non-intra B-frame blocks. */
    if ((is_intra && ac_nz == 0) || skip_mode == 1) {
        const int16_t dc = (int16_t)ksma_clamp_i32((qf[0] + 4) >> 3, -256, 255);
        for (i = 0; i < 64; i++) {
            out[i] = dc;
        }
        return 0;
    }

    /* MPEG-2 mismatch control */
    if (dec->is_mpeg2) {
        for (i = 0; i < 64; i++) {
            sum += qf[i];
        }
        if ((sum & 1) == 0) {
            qf[63] ^= 1;
        }
    }

    ksma_idct8x8(qf, out);
    return 0;
}

/* ======================================================================== */
/* Hybrid GPU B-frame residual atlas packing                                */
/* ======================================================================== */

static void pack_gpu_residual_luma_8x8(sh4der_mpeg2_dec_t *dec,
                                       uint32_t dst_x, uint32_t dst_y,
                                       const int16_t dy[64],
                                       int32_t thresh, bool allow_neg) {
    int32_t max_pos = 0;
    int32_t max_neg = 0;
    uint32_t i;

    for (i = 0u; i < 64u; i++) {
        const int32_t v = dy[i];
        if (v > max_pos) max_pos = v;
        else if (-v > max_neg) max_neg = -v;
    }

    if (max_pos > thresh && dec->pos_blk_count < SH4DER_MPEG2_ATLAS_MAX_BLKS) {
        const uint8_t sh = ksma_block_exp_shift(max_pos);
        const uint32_t idx = dec->pos_blk_count++;
        const uint32_t bx = (idx % SH4DER_MPEG2_ATLAS_COLS) * 8u;
        const uint32_t by = (idx / SH4DER_MPEG2_ATLAS_COLS) * 8u;
        uint32_t y, x;
        for (y = 0u; y < 8u; y++) {
            uint16_t *row = dec->pos_atlas_565 + (by + y) * SH4DER_MPEG2_ATLAS_W + bx;
            for (x = 0u; x < 8u; x++) {
                const int32_t s = dy[y * 8u + x];
                const uint32_t v = (s > 0) ? (uint32_t)ksma_clamp_u8(s << sh) : 0u;
                row[x] = ksma_rgb565_pack(v, v, v);
            }
        }
        dec->pos_blks[idx].dst_x = (uint16_t)dst_x;
        dec->pos_blks[idx].dst_y = (uint16_t)dst_y;
        dec->pos_blks[idx].atlas_idx = (uint16_t)idx;
        dec->pos_blks[idx].exp_shift = sh;
        dec->pos_blks[idx].sign_mask = SH4DER_MPEG2_SIGN_POS;
    }

    if (allow_neg && max_neg > thresh && dec->neg_blk_count < SH4DER_MPEG2_ATLAS_MAX_BLKS) {
        const uint8_t sh = ksma_block_exp_shift(max_neg);
        const uint32_t idx = dec->neg_blk_count++;
        const uint32_t bx = (idx % SH4DER_MPEG2_ATLAS_COLS) * 8u;
        const uint32_t by = (idx / SH4DER_MPEG2_ATLAS_COLS) * 8u;
        uint32_t y, x;
        for (y = 0u; y < 8u; y++) {
            uint16_t *row = dec->neg_atlas_565 + (by + y) * SH4DER_MPEG2_ATLAS_W + bx;
            for (x = 0u; x < 8u; x++) {
                const int32_t s = dy[y * 8u + x];
                const uint32_t v = (s < 0) ? (uint32_t)ksma_clamp_u8((-s) << sh) : 0u;
                row[x] = ksma_rgb565_pack(v, v, v);
            }
        }
        dec->neg_blks[idx].dst_x = (uint16_t)dst_x;
        dec->neg_blks[idx].dst_y = (uint16_t)dst_y;
        dec->neg_blks[idx].atlas_idx = (uint16_t)idx;
        dec->neg_blks[idx].exp_shift = sh;
        dec->neg_blks[idx].sign_mask = SH4DER_MPEG2_SIGN_NEG;
    }
}

static void pack_gpu_residual_8x8(sh4der_mpeg2_dec_t *dec,
                                  uint32_t dst_x, uint32_t dst_y,
                                  const int16_t dr_i[64],
                                  const int16_t dg_i[64],
                                  const int16_t db_i[64],
                                  int32_t thresh, bool allow_neg) {
    int32_t max_pos = 0;
    int32_t max_neg = 0;
    uint32_t i;

    for (i = 0u; i < 64u; i++) {
        if (dr_i[i] > max_pos) max_pos = dr_i[i];
        if (dg_i[i] > max_pos) max_pos = dg_i[i];
        if (db_i[i] > max_pos) max_pos = db_i[i];
        if (-dr_i[i] > max_neg) max_neg = -dr_i[i];
        if (-dg_i[i] > max_neg) max_neg = -dg_i[i];
        if (-db_i[i] > max_neg) max_neg = -db_i[i];
    }

    if (max_pos > thresh && dec->pos_blk_count < SH4DER_MPEG2_ATLAS_MAX_BLKS) {
        const uint8_t sh = ksma_block_exp_shift(max_pos);
        const uint32_t idx = dec->pos_blk_count++;
        uint8_t pr[64], pg[64], pb[64];

        for (i = 0u; i < 64u; i++) {
            pr[i] = dr_i[i] > 0 ? ksma_clamp_u8(dr_i[i] << sh) : 0u;
            pg[i] = dg_i[i] > 0 ? ksma_clamp_u8(dg_i[i] << sh) : 0u;
            pb[i] = db_i[i] > 0 ? ksma_clamp_u8(db_i[i] << sh) : 0u;
        }
        ksma_rgb565_pack_block8x8(dec->pos_atlas_565, SH4DER_MPEG2_ATLAS_W,
                                  SH4DER_MPEG2_ATLAS_COLS, idx, pr, pg, pb);
        dec->pos_blks[idx].dst_x = (uint16_t)dst_x;
        dec->pos_blks[idx].dst_y = (uint16_t)dst_y;
        dec->pos_blks[idx].atlas_idx = (uint16_t)idx;
        dec->pos_blks[idx].exp_shift = sh;
        dec->pos_blks[idx].sign_mask = SH4DER_MPEG2_SIGN_POS;
    }

    if (allow_neg && max_neg > thresh && dec->neg_blk_count < SH4DER_MPEG2_ATLAS_MAX_BLKS) {
        const uint8_t sh = ksma_block_exp_shift(max_neg);
        const uint32_t idx = dec->neg_blk_count++;
        uint8_t nr[64], ng[64], nb[64];

        for (i = 0u; i < 64u; i++) {
            nr[i] = dr_i[i] < 0 ? ksma_clamp_u8((-dr_i[i]) << sh) : 0u;
            ng[i] = dg_i[i] < 0 ? ksma_clamp_u8((-dg_i[i]) << sh) : 0u;
            nb[i] = db_i[i] < 0 ? ksma_clamp_u8((-db_i[i]) << sh) : 0u;
        }
        ksma_rgb565_pack_block8x8(dec->neg_atlas_565, SH4DER_MPEG2_ATLAS_W,
                                  SH4DER_MPEG2_ATLAS_COLS, idx, nr, ng, nb);
        dec->neg_blks[idx].dst_x = (uint16_t)dst_x;
        dec->neg_blks[idx].dst_y = (uint16_t)dst_y;
        dec->neg_blks[idx].atlas_idx = (uint16_t)idx;
        dec->neg_blks[idx].exp_shift = sh;
        dec->neg_blks[idx].sign_mask = SH4DER_MPEG2_SIGN_NEG;
    }
}

/* ======================================================================== */
/* Sequence / Picture header parsing                                        */
/* ======================================================================== */

static int parse_sequence_header(sh4der_mpeg2_dec_t *dec) {
    const uint32_t w = bs_get(dec, 12);
    const uint32_t h = bs_get(dec, 12);
    const uint32_t ar = bs_get(dec, 4);
    const uint32_t frc = bs_get(dec, 4);
    int i;

    (void)ar;
    bs_skip(dec, 18); /* bit_rate_value */
    bs_skip(dec, 1);  /* marker */
    bs_skip(dec, 10); /* vbv_buffer_size */
    bs_skip(dec, 1);  /* constrained_params */

    if (bs_get_bit(dec)) {
        for (i = 0; i < 64; i++) {
            dec->intra_quant[m2_scan[0][i]] = (uint8_t)bs_get(dec, 8);
        }
    } else {
        shz_memcpy8(dec->intra_quant, m2_default_intra_quant, 64u);
    }

    if (bs_get_bit(dec)) {
        for (i = 0; i < 64; i++) {
            dec->non_intra_quant[m2_scan[0][i]] = (uint8_t)bs_get(dec, 8);
        }
    } else {
        ksma_fill_bytes(dec->non_intra_quant, M2_DEFAULT_NON_INTRA_Q, 64u);
    }

    if (w == 0u || h == 0u || w > SH4DER_MPEG2_MAX_W || h > SH4DER_MPEG2_MAX_H) {
        return -1;
    }

    dec->width = w;
    dec->height = h;
    dec->mb_w = (w + 15u) >> 4;
    dec->mb_h = (h + 15u) >> 4;
    dec->coded_w = dec->mb_w * 16u;
    dec->coded_h = dec->mb_h * 16u;
    dec->frame_rate_code = frc & 15u;
    dec->fps = m2_frame_rates[dec->frame_rate_code];
    dec->seq_valid = 1;
    return 0;
}

static void parse_extension_header(sh4der_mpeg2_dec_t *dec) {
    const uint32_t ext_id = bs_get(dec, 4);

    if (ext_id == M2_EXT_SEQ) {
        dec->is_mpeg2 = 1;
        bs_skip(dec, 8);  /* profile_and_level */
        bs_skip(dec, 1);  /* progressive_sequence */
        bs_skip(dec, 2);  /* chroma_format */
        bs_skip(dec, 2);  /* h_size_ext */
        bs_skip(dec, 2);  /* v_size_ext */
        bs_skip(dec, 12); /* bit_rate_ext */
        bs_skip(dec, 1);  /* marker */
        bs_skip(dec, 8);  /* vbv_ext */
        bs_skip(dec, 1);  /* low_delay */
        bs_skip(dec, 2);  /* fr_ext_n */
        bs_skip(dec, 5);  /* fr_ext_d */
    } else if (ext_id == M2_EXT_PIC_CODING) {
        dec->f_code[0][0] = (int)bs_get(dec, 4);
        dec->f_code[0][1] = (int)bs_get(dec, 4);
        dec->f_code[1][0] = (int)bs_get(dec, 4);
        dec->f_code[1][1] = (int)bs_get(dec, 4);
        dec->intra_dc_precision = (int)bs_get(dec, 2);
        dec->picture_structure = (int)bs_get(dec, 2);
        bs_skip(dec, 1); /* top_field_first */
        dec->frame_pred_frame_dct = (int)bs_get(dec, 1);
        dec->concealment_mv = (int)bs_get(dec, 1);
        dec->q_scale_type = (int)bs_get(dec, 1);
        dec->intra_vlc_format = (int)bs_get(dec, 1);
        dec->alternate_scan = (int)bs_get(dec, 1);
        bs_skip(dec, 1); /* repeat_first_field */
        bs_skip(dec, 1); /* chroma_420_type */
        bs_skip(dec, 1); /* progressive_frame */
        bs_skip(dec, 1); /* composite_display */
    }
}

static void parse_picture_header(sh4der_mpeg2_dec_t *dec) {
    bs_skip(dec, 10); /* temporal_reference */
    dec->cur_pic_type = (uint8_t)bs_get(dec, 3);
    bs_skip(dec, 16); /* vbv_delay */
    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_P || dec->cur_pic_type == SH4DER_MPEG2_PIC_B) {
        (void)bs_get_bit(dec); /* full_pel_fwd */
        const int f_code_fwd = (int)bs_get(dec, 3);
        if (!dec->is_mpeg2) {
            dec->f_code[0][0] = f_code_fwd;
            dec->f_code[0][1] = f_code_fwd;
        }
    }
    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_B) {
        (void)bs_get_bit(dec); /* full_pel_bwd */
        const int f_code_bwd = (int)bs_get(dec, 3);
        if (!dec->is_mpeg2) {
            dec->f_code[1][0] = f_code_bwd;
            dec->f_code[1][1] = f_code_bwd;
        }
    }
    while (bs_get_bit(dec)) {
        bs_skip(dec, 8);
    }
}

/* ======================================================================== */
/* Slice & macroblock decoding                                              */
/* ======================================================================== */

static inline void reset_dc_pred(sh4der_mpeg2_dec_t *dec) {
    const int base = 128 << dec->intra_dc_precision;
    dec->dc_pred[0] = base;
    dec->dc_pred[1] = base;
    dec->dc_pred[2] = base;
}

static inline void reset_pmv(sh4der_mpeg2_dec_t *dec) {
    ksma_zero_bytes(dec->pmv, sizeof(dec->pmv));
}

static inline void update_quant_scale(sh4der_mpeg2_dec_t *dec, uint32_t q_code) {
    dec->quant_scale = dec->q_scale_type
        ? (int)m2_non_linear_qscale[q_code]
        : (int)(q_code << 1);
}

static void record_gpu_mb(sh4der_mpeg2_dec_t *dec, uint32_t mb_x, uint32_t mb_y,
                          uint8_t flags) {
    if (dec->mb_count >= SH4DER_MPEG2_MAX_MB) {
        return;
    }
    sh4der_mpeg2_mb_t *m = &dec->mbs[dec->mb_count++];
    m->mb_x = (uint8_t)mb_x;
    m->mb_y = (uint8_t)mb_y;
    m->flags = flags;
    m->pad = 0u;
    m->mv_fwd_x = (int16_t)dec->pmv[0][0][0];
    m->mv_fwd_y = (int16_t)dec->pmv[0][0][1];
    m->mv_bwd_x = (int16_t)dec->pmv[0][1][0];
    m->mv_bwd_y = (int16_t)dec->pmv[0][1][1];
}

static int decode_mba_increment(sh4der_mpeg2_dec_t *dec) {
    int total = 0;

    for (;;) {
        int inc;
        if (bs_peek(dec, 23) == 0u) {
            return -1;
        }
        inc = bs_decode_mba_fast(dec);
        if (inc < 0) {
            return -1;
        }
        if (inc == M2_MBA_STUFFING) {
            continue;
        }
        if (inc == M2_MBA_ESCAPE) {
            total += M2_MBA_ESCAPE_STEP;
            continue;
        }
        return total + inc;
    }
}

static bool advance_mb_cursor(const sh4der_mpeg2_dec_t *dec, int32_t *mb_x, uint32_t *mb_y) {
    (*mb_x)++;
    if (*mb_x >= (int32_t)dec->mb_w) {
        *mb_x = 0;
        (*mb_y)++;
    }
    return *mb_y < dec->mb_h;
}

static void decode_skipped_mb(sh4der_mpeg2_dec_t *dec, const ksma_yuv420_t *dst,
                              uint32_t mb_x, uint32_t mb_y, uint8_t prev_flags,
                              bool gpu_b) {
    reset_dc_pred(dec);

    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_P) {
        reset_pmv(dec);
        if (dec->has_fwd) {
            const ksma_yuv420_t fwd = dec_ref_yuv(dec, dec->fwd_slot);
            ksma_mc_yuv420_mb(dst, &fwd, mb_x, mb_y, 0, 0, false);
        }
        return;
    }

    if (dec->cur_pic_type != SH4DER_MPEG2_PIC_B) {
        return;
    }
    if (gpu_b) {
        record_gpu_mb(dec, mb_x, mb_y, (uint8_t)(prev_flags & SH4DER_MPEG2_MB_BIDIR));
        return;
    }

    {
        bool avg = false;
        if ((prev_flags & SH4DER_MPEG2_MB_FWD) && dec->has_fwd) {
            const ksma_yuv420_t fwd = dec_ref_yuv(dec, dec->fwd_slot);
            ksma_mc_yuv420_mb(dst, &fwd, mb_x, mb_y, dec->pmv[0][0][0], dec->pmv[0][0][1], false);
            avg = true;
        }
        if ((prev_flags & SH4DER_MPEG2_MB_BWD) && dec->has_bwd) {
            const ksma_yuv420_t bwd = dec_ref_yuv(dec, dec->bwd_slot);
            ksma_mc_yuv420_mb(dst, &bwd, mb_x, mb_y, dec->pmv[0][1][0], dec->pmv[0][1][1], avg);
        }
    }
}

static uint8_t decode_mb_mvs(sh4der_mpeg2_dec_t *dec, uint32_t mbt,
                             bool *is_fwd_out, bool *is_bwd_out) {
    const bool is_intra = (mbt & M2_MBT_INTRA) != 0u;
    bool is_fwd = (mbt & M2_MBT_FWD) != 0u;
    bool is_bwd = (mbt & M2_MBT_BWD) != 0u;
    int mvx, mvy;

    if (is_intra) {
        if (dec->concealment_mv) {
            decode_motion_vec(dec, 0, 0, &mvx);
            decode_motion_vec(dec, 0, 1, &mvy);
            bs_flush(dec, 1); /* marker */
        } else {
            reset_pmv(dec);
        }
        *is_fwd_out = false;
        *is_bwd_out = false;
        return SH4DER_MPEG2_MB_INTRA;
    }

    reset_dc_pred(dec);
    if (is_fwd) {
        decode_motion_vec(dec, 0, 0, &mvx);
        decode_motion_vec(dec, 0, 1, &mvy);
    } else if (dec->cur_pic_type == SH4DER_MPEG2_PIC_P) {
        reset_pmv(dec);
        is_fwd = true;
    }
    if (is_bwd) {
        decode_motion_vec(dec, 1, 0, &mvx);
        decode_motion_vec(dec, 1, 1, &mvy);
    }

    *is_fwd_out = is_fwd;
    *is_bwd_out = is_bwd;
    return (uint8_t)((is_fwd ? SH4DER_MPEG2_MB_FWD : 0u) |
                     (is_bwd ? SH4DER_MPEG2_MB_BWD : 0u));
}

static void emit_mb_gpu_b(sh4der_mpeg2_dec_t *dec, uint32_t mb_x, uint32_t mb_y,
                          uint8_t flags, bool is_intra, int cbp,
                          const int16_t blocks[6][64]) {
    uint32_t yb;

    record_gpu_mb(dec, mb_x, mb_y,
                  (uint8_t)(flags | (cbp ? SH4DER_MPEG2_MB_CODED : 0u)));

    if (is_intra) {
        for (yb = 0u; yb < 4u; yb++) {
            uint8_t r8[64], g8[64], b8[64];
            uint32_t aidx;
            if (dec->intra_blk_count >= SH4DER_MPEG2_INTRA_MAX_BLKS) break;
            ksma_yuv420_intra_to_rgb8_8x8(blocks[yb], blocks[4], blocks[5], yb, r8, g8, b8);
            aidx = dec->intra_blk_count++;
            ksma_rgb565_pack_block8x8(dec->intra_atlas_565, SH4DER_MPEG2_INTRA_W,
                                      SH4DER_MPEG2_INTRA_COLS, aidx, r8, g8, b8);
            dec->intra_blks[aidx].dst_x = (uint16_t)(mb_x * 16u + (yb & 1u) * 8u);
            dec->intra_blks[aidx].dst_y = (uint16_t)(mb_y * 16u + (yb >> 1) * 8u);
            dec->intra_blks[aidx].atlas_idx = (uint16_t)aidx;
            dec->intra_blks[aidx].exp_shift = 0u;
            dec->intra_blks[aidx].sign_mask = 0u;
        }
        return;
    }

    if (cbp == 0) {
        return;
    }
    const int32_t res_thresh = (dec->b_quality == SH4DER_MPEG2_Q_MED) ? 8 :
                               (dec->b_quality >= SH4DER_MPEG2_Q_FAST) ? 16 : 0;
    const bool allow_neg = (dec->b_quality < SH4DER_MPEG2_Q_FAST);
    for (yb = 0u; yb < 4u; yb++) {
        const bool coded_y = (cbp & (1 << (5 - (int)yb))) != 0;
        const bool coded_u = (cbp & M2_CBP_U) != 0;
        const bool coded_v = (cbp & M2_CBP_V) != 0;

        if (!coded_y && !coded_u && !coded_v) continue;
        if (!coded_u && !coded_v) {
            pack_gpu_residual_luma_8x8(dec, mb_x * 16u + (yb & 1u) * 8u,
                                       mb_y * 16u + (yb >> 1) * 8u,
                                       blocks[yb], res_thresh, allow_neg);
        } else {
            int16_t dr[64], dg[64], db[64];
            ksma_yuv420_res_to_rgb_i16_8x8(blocks[yb], blocks[4], blocks[5], yb,
                                            coded_y, coded_u, coded_v, dr, dg, db);
            pack_gpu_residual_8x8(dec, mb_x * 16u + (yb & 1u) * 8u,
                                  mb_y * 16u + (yb >> 1) * 8u,
                                  dr, dg, db, res_thresh, allow_neg);
        }
    }
}

static void emit_mb_sw_yuv(sh4der_mpeg2_dec_t *dec, const ksma_yuv420_t *dst,
                           uint32_t mb_x, uint32_t mb_y,
                           bool is_intra, bool is_fwd, bool is_bwd, int cbp,
                           const int16_t blocks[6][64]) {
    const int lx = (int)mb_x * 16;
    const int ly = (int)mb_y * 16;
    const int cx = (int)mb_x * 8;
    const int cy = (int)mb_y * 8;
    bool avg = false;

    if (is_intra) {
        ksma_block8x8_store_u8(&dst->y,  lx,     ly,     blocks[0]);
        ksma_block8x8_store_u8(&dst->y,  lx + 8, ly,     blocks[1]);
        ksma_block8x8_store_u8(&dst->y,  lx,     ly + 8, blocks[2]);
        ksma_block8x8_store_u8(&dst->y,  lx + 8, ly + 8, blocks[3]);
        ksma_block8x8_store_u8(&dst->cb, cx,     cy,     blocks[4]);
        ksma_block8x8_store_u8(&dst->cr, cx,     cy,     blocks[5]);
        return;
    }

    if (is_fwd && dec->has_fwd) {
        const ksma_yuv420_t fwd = dec_ref_yuv(dec, dec->fwd_slot);
        ksma_mc_yuv420_mb(dst, &fwd, mb_x, mb_y, dec->pmv[0][0][0], dec->pmv[0][0][1], false);
        avg = true;
    }
    if (is_bwd && dec->has_bwd) {
        const ksma_yuv420_t bwd = dec_ref_yuv(dec, dec->bwd_slot);
        ksma_mc_yuv420_mb(dst, &bwd, mb_x, mb_y, dec->pmv[0][1][0], dec->pmv[0][1][1], avg);
    }

    if (cbp & 0x20) ksma_block8x8_add_u8(&dst->y,  lx,     ly,     blocks[0]);
    if (cbp & 0x10) ksma_block8x8_add_u8(&dst->y,  lx + 8, ly,     blocks[1]);
    if (cbp & 0x08) ksma_block8x8_add_u8(&dst->y,  lx,     ly + 8, blocks[2]);
    if (cbp & 0x04) ksma_block8x8_add_u8(&dst->y,  lx + 8, ly + 8, blocks[3]);
    if (cbp & 0x02) ksma_block8x8_add_u8(&dst->cb, cx,     cy,     blocks[4]);
    if (cbp & 0x01) ksma_block8x8_add_u8(&dst->cr, cx,     cy,     blocks[5]);
}

static void decode_slice(sh4der_mpeg2_dec_t *dec, uint8_t start_code,
                         const ksma_yuv420_t *dst, bool gpu_b) {
    uint32_t mb_y = (uint32_t)(start_code - 1u);
    int32_t mb_x = -1;
    uint8_t prev_flags = 0u;
    bool first_mb = true;

    update_quant_scale(dec, bs_get(dec, 5));
    while (bs_get_bit(dec)) {
        bs_skip(dec, 8);
    }
    reset_dc_pred(dec);
    reset_pmv(dec);

    while (!dec->eof && mb_y < dec->mb_h) {
        int mba_inc = decode_mba_increment(dec);
        int mbt, cbp = 0, b;
        bool is_intra, is_fwd, is_bwd, has_pat, has_quant;
        int16_t blocks[6][64];

        if (mba_inc <= 0) {
            return;
        }
        if (first_mb) {
            mb_x = mba_inc - 2;
            first_mb = false;
        } else {
            int s;
            for (s = 1; s < mba_inc; s++) {
                if (!advance_mb_cursor(dec, &mb_x, &mb_y)) return;
                decode_skipped_mb(dec, dst, (uint32_t)mb_x, mb_y, prev_flags, gpu_b);
            }
        }
        if (!advance_mb_cursor(dec, &mb_x, &mb_y)) {
            return;
        }
        if (mb_x < 0 || (uint32_t)mb_x >= dec->mb_w || mb_y >= dec->mb_h) {
            return;
        }

        mbt = decode_mb_type(dec);
        if (mbt < 0) {
            return;
        }
        is_intra  = ((uint32_t)mbt & M2_MBT_INTRA) != 0u;
        has_pat   = ((uint32_t)mbt & M2_MBT_PAT) != 0u;
        has_quant = ((uint32_t)mbt & M2_MBT_QUANT) != 0u;

        if (((uint32_t)mbt & (M2_MBT_FWD | M2_MBT_BWD)) != 0u && !dec->frame_pred_frame_dct) {
            bs_flush(dec, 2); /* motion_type */
        }
        if ((is_intra || has_pat) && !dec->frame_pred_frame_dct) {
            bs_flush(dec, 1); /* dct_type */
        }
        if (has_quant) {
            update_quant_scale(dec, bs_get(dec, 5));
        }

        prev_flags = decode_mb_mvs(dec, (uint32_t)mbt, &is_fwd, &is_bwd);
        if (is_intra) {
            cbp = M2_CBP_ALL;
        } else if (has_pat) {
            cbp = bs_decode_cbp_fast(dec);
            if (cbp < 0) cbp = 0;
        }

        for (b = 0; b < 6; b++) {
            if (cbp & (1 << (5 - b))) {
                int skip_mode = 0;
                if (dec->cur_pic_type == SH4DER_MPEG2_PIC_B && !is_intra) {
                    if (b >= 4 && dec->b_quality >= SH4DER_MPEG2_Q_MED) skip_mode = 2;
                    else if (dec->b_quality >= SH4DER_MPEG2_Q_FAST) skip_mode = 1;
                }
                decode_block_ex(dec, b, is_intra ? 1 : 0, skip_mode, blocks[b]);
                if (skip_mode == 2) {
                    cbp &= ~(1 << (5 - b));
                }
            }
        }

        if (gpu_b) {
            emit_mb_gpu_b(dec, (uint32_t)mb_x, mb_y, prev_flags, is_intra, cbp, blocks);
        } else {
            emit_mb_sw_yuv(dec, dst, (uint32_t)mb_x, mb_y, is_intra, is_fwd, is_bwd, cbp, blocks);
        }
    }
}

/* ======================================================================== */
/* Public Decoder API                                                       */
/* ======================================================================== */

int sh4der_mpeg2_init(sh4der_mpeg2_dec_t *dec) {
    const size_t luma_sz  = (size_t)SH4DER_MPEG2_MAX_W * SH4DER_MPEG2_MAX_H;
    const size_t chr_sz   = luma_sz >> 2;
    const size_t atlas_sz = (size_t)SH4DER_MPEG2_ATLAS_W * SH4DER_MPEG2_ATLAS_H * 2u;
    const size_t intra_sz = (size_t)SH4DER_MPEG2_INTRA_W * SH4DER_MPEG2_INTRA_H * 2u;
    int i;

    init_vlc_luts();
    KSMA_ZERO_OBJECT(dec);
    for (i = 0; i < 2; i++) {
        dec->ref_y[i]  = (uint8_t *)m2_alloc_aligned32(luma_sz);
        dec->ref_cb[i] = (uint8_t *)m2_alloc_aligned32(chr_sz);
        dec->ref_cr[i] = (uint8_t *)m2_alloc_aligned32(chr_sz);
        if (!dec->ref_y[i] || !dec->ref_cb[i] || !dec->ref_cr[i]) {
            sh4der_mpeg2_free(dec);
            return -1;
        }
        shz_memset8(dec->ref_y[i], 0u, luma_sz);
        shz_memset8(dec->ref_cb[i], 0u, chr_sz);
        shz_memset8(dec->ref_cr[i], 0u, chr_sz);
    }

    dec->b_y  = (uint8_t *)m2_alloc_aligned32(luma_sz);
    dec->b_cb = (uint8_t *)m2_alloc_aligned32(chr_sz);
    dec->b_cr = (uint8_t *)m2_alloc_aligned32(chr_sz);
    dec->pos_atlas_565   = (uint16_t *)m2_alloc_aligned32(atlas_sz);
    dec->neg_atlas_565   = (uint16_t *)m2_alloc_aligned32(atlas_sz);
    dec->intra_atlas_565 = (uint16_t *)m2_alloc_aligned32(intra_sz);

    if (!dec->b_y || !dec->b_cb || !dec->b_cr ||
        !dec->pos_atlas_565 || !dec->neg_atlas_565 || !dec->intra_atlas_565) {
        sh4der_mpeg2_free(dec);
        return -1;
    }

    dec->fps = 25.0f;
    dec->allocated = 1;
    return 0;
}

void sh4der_mpeg2_close(sh4der_mpeg2_dec_t *dec) {
    if (dec->fp) {
        fclose(dec->fp);
        dec->fp = NULL;
    }
    dec->mem = NULL;
    dec->mem_size = 0u;
    dec->mem_pos = 0u;
    dec->bs_len = 0u;
    dec->bs_pos = 0u;
    dec->bit_buf = 0u;
    dec->bit_cnt = 0;
    dec->eof = 0;
    dec->has_fwd = 0u;
    dec->has_bwd = 0u;
    dec->pending_ref = 0u;
    dec->flushed_eof = 0u;
    dec->display_index = 0u;
    dec->decode_index = 0u;
}

void sh4der_mpeg2_free(sh4der_mpeg2_dec_t *dec) {
    int i;
    sh4der_mpeg2_close(dec);
    for (i = 0; i < 2; i++) {
        m2_free_aligned32(dec->ref_y[i]);
        m2_free_aligned32(dec->ref_cb[i]);
        m2_free_aligned32(dec->ref_cr[i]);
        dec->ref_y[i] = dec->ref_cb[i] = dec->ref_cr[i] = NULL;
    }
    m2_free_aligned32(dec->b_y);
    m2_free_aligned32(dec->b_cb);
    m2_free_aligned32(dec->b_cr);
    m2_free_aligned32(dec->pos_atlas_565);
    m2_free_aligned32(dec->neg_atlas_565);
    m2_free_aligned32(dec->intra_atlas_565);
    dec->b_y = dec->b_cb = dec->b_cr = NULL;
    dec->pos_atlas_565 = dec->neg_atlas_565 = dec->intra_atlas_565 = NULL;
    dec->allocated = 0;
}

int sh4der_mpeg2_open_file(sh4der_mpeg2_dec_t *dec, const char *path) {
    long sz;
    sh4der_mpeg2_close(dec);
    dec->fp = fopen(path, "rb");
    if (!dec->fp) {
        return -1;
    }
    setvbuf(dec->fp, NULL, _IONBF, 0u);
    fseek(dec->fp, 0, SEEK_END);
    sz = ftell(dec->fp);
    fseek(dec->fp, 0, SEEK_SET);
    dec->file_size = (sz > 0) ? (uint64_t)sz : 0u;
    dec->seq_valid = 0;
    dec->ref_uid[0] = 0u;
    dec->ref_uid[1] = 0u;
    return 0;
}

int sh4der_mpeg2_open_mem(sh4der_mpeg2_dec_t *dec, const uint8_t *data, size_t size) {
    sh4der_mpeg2_close(dec);
    if (!data || size == 0u) {
        return -1;
    }
    dec->mem = data;
    dec->mem_size = size;
    dec->file_size = (uint64_t)size;
    dec->seq_valid = 0;
    dec->ref_uid[0] = 0u;
    dec->ref_uid[1] = 0u;
    return 0;
}

uint64_t sh4der_mpeg2_tell_byte(const sh4der_mpeg2_dec_t *dec) {
    const uint64_t buffered = (uint64_t)(dec->bit_cnt >> 3);
    const uint64_t pos = dec->buf_file_off + (uint64_t)dec->bs_pos;
    return (pos > buffered) ? (pos - buffered) : 0u;
}

int sh4der_mpeg2_seek_byte(sh4der_mpeg2_dec_t *dec, uint64_t byte_offset) {
    if (dec->mem) {
        if (byte_offset >= dec->mem_size) byte_offset = 0u;
        dec->mem_pos = (size_t)byte_offset;
    } else if (dec->fp) {
        if (dec->file_size > 0u && byte_offset >= dec->file_size) byte_offset = 0u;
        byte_offset &= ~(uint64_t)2047u; /* 2048-byte CD sector alignment */
        fseek(dec->fp, (long)byte_offset, SEEK_SET);
        dec->buf_file_off = byte_offset;
    } else {
        return -1;
    }
    dec->bs_len = 0u;
    dec->bs_pos = 0u;
    dec->bit_buf = 0u;
    dec->bit_cnt = 0;
    dec->eof = 0;
    dec->has_fwd = 0u;
    dec->has_bwd = 0u;
    dec->pending_ref = 0u;
    dec->flushed_eof = 0u;
    dec->ref_uid[0] = 0u;
    dec->ref_uid[1] = 0u;
    return 0;
}

static void fill_ref_frame_out(const sh4der_mpeg2_dec_t *dec, uint8_t slot,
                               uint8_t ptype, uint32_t dec_us,
                               sh4der_mpeg2_frame_t *out) {
    KSMA_ZERO_OBJECT(out);
    out->width = dec->width;
    out->height = dec->height;
    out->mb_w = dec->mb_w;
    out->mb_h = dec->mb_h;
    out->pic_type = ptype;
    out->ref_slot = slot;
    out->ref_uid = dec->ref_uid[slot];
    out->stream_byte_off = sh4der_mpeg2_tell_byte(dec);
    out->y = dec->ref_y[slot];
    out->cb = dec->ref_cb[slot];
    out->cr = dec->ref_cr[slot];
    out->decode_us = dec_us;
}

static void fill_b_frame_out(sh4der_mpeg2_dec_t *dec, bool use_gpu_b,
                             uint32_t dec_us, sh4der_mpeg2_frame_t *out) {
    KSMA_ZERO_OBJECT(out);
    out->width = dec->width;
    out->height = dec->height;
    out->mb_w = dec->mb_w;
    out->mb_h = dec->mb_h;
    out->pic_type = SH4DER_MPEG2_PIC_B;
    out->frame_index = dec->display_index++;
    out->decode_us = dec_us;
    out->stream_byte_off = sh4der_mpeg2_tell_byte(dec);

    if (!use_gpu_b) {
        out->y = dec->b_y;
        out->cb = dec->b_cb;
        out->cr = dec->b_cr;
        return;
    }

    out->is_gpu_bframe = 1u;
    out->fwd_slot = dec->fwd_slot;
    out->bwd_slot = dec->bwd_slot;
    out->fwd_ref_uid = dec->ref_uid[dec->fwd_slot];
    out->bwd_ref_uid = dec->ref_uid[dec->bwd_slot];
    out->mb_count = dec->mb_count;
    out->mbs = dec->mbs;
    out->pos_blk_count = dec->pos_blk_count;
    out->neg_blk_count = dec->neg_blk_count;
    out->pos_blks = dec->pos_blks;
    out->neg_blks = dec->neg_blks;
    out->pos_atlas_565 = dec->pos_atlas_565;
    out->neg_atlas_565 = dec->neg_atlas_565;
    out->intra_blk_count = dec->intra_blk_count;
    out->intra_blks = dec->intra_blks;
    out->intra_atlas_565 = dec->intra_atlas_565;
}

static int flush_pending_ref(sh4der_mpeg2_dec_t *dec, uint32_t t0,
                             sh4der_mpeg2_frame_t *out_frame) {
    if (!dec->pending_ref || dec->flushed_eof) {
        return 0;
    }
    dec->flushed_eof = 1u;
    fill_ref_frame_out(dec, dec->pending_ref_slot, dec->pending_ref_type,
                       m2_now_us() - t0, out_frame);
    out_frame->frame_index = dec->display_index++;
    return 1;
}

static ksma_yuv420_t prepare_picture_target(sh4der_mpeg2_dec_t *dec,
                                            bool is_ref, bool use_gpu_b,
                                            bool *emit_pending,
                                            uint8_t *emit_slot,
                                            uint8_t *emit_type) {
    if (!is_ref) {
        if (use_gpu_b) {
            dec->mb_count = 0u;
            dec->pos_blk_count = 0u;
            dec->neg_blk_count = 0u;
            dec->intra_blk_count = 0u;
        }
        return dec_b_yuv(dec);
    }

    uint8_t target_slot;
    if (dec->pending_ref) {
        *emit_pending = true;
        *emit_slot = dec->pending_ref_slot;
        *emit_type = dec->pending_ref_type;
    }
    if (!dec->has_bwd) {
        target_slot = 0u;
        dec->fwd_slot = 0u;
        dec->bwd_slot = 0u;
        dec->has_fwd = 0u;
        dec->has_bwd = 1u;
    } else {
        target_slot = (uint8_t)(dec->bwd_slot ^ 1u);
        dec->fwd_slot = dec->bwd_slot;
        dec->bwd_slot = target_slot;
        dec->has_fwd = 1u;
    }
    dec->pending_ref = 1u;
    dec->pending_ref_slot = target_slot;
    dec->pending_ref_type = dec->cur_pic_type;
    return dec_ref_yuv(dec, target_slot);
}

int sh4der_mpeg2_decode_next(sh4der_mpeg2_dec_t *dec,
                             bool gpu_bframe_mode,
                             sh4der_mpeg2_frame_t *out_frame) {
    const uint32_t t0 = m2_now_us();

    for (;;) {
        const int code = bs_next_start_code(dec);
        if (code < 0 || code == M2_SC_END) {
            return flush_pending_ref(dec, t0, out_frame);
        }
        if (code == M2_SC_SEQ) {
            if (parse_sequence_header(dec) != 0) return -1;
            continue;
        }
        if (code == M2_SC_EXT) {
            parse_extension_header(dec);
            continue;
        }
        if (code == M2_SC_GOP) {
            bs_skip(dec, M2_GOP_HEADER_BITS);
            continue;
        }
        if (code != M2_SC_PIC || !dec->seq_valid) {
            continue;
        }

        parse_picture_header(dec);
        if (dec->cur_pic_type == SH4DER_MPEG2_PIC_B &&
            dec->b_quality >= SH4DER_MPEG2_Q_SKIP_B) {
            dec->display_index++;
            continue;
        }
        int slice_code = bs_next_start_code(dec);
        while (slice_code == M2_SC_EXT || slice_code == M2_SC_USER) {
            if (slice_code == M2_SC_EXT) {
                parse_extension_header(dec);
            }
            slice_code = bs_next_start_code(dec);
        }
        if (slice_code < 0) {
            return 0;
        }

        {
            const bool is_ref = (dec->cur_pic_type == SH4DER_MPEG2_PIC_I ||
                                 dec->cur_pic_type == SH4DER_MPEG2_PIC_P);
            const bool use_gpu_b = (dec->cur_pic_type == SH4DER_MPEG2_PIC_B && gpu_bframe_mode);
            bool emit_pending = false;
            uint8_t emit_slot = 0u;
            uint8_t emit_type = 0u;
            const ksma_yuv420_t dst = prepare_picture_target(
                dec, is_ref, use_gpu_b, &emit_pending, &emit_slot, &emit_type);

            while (slice_code >= M2_SC_SLICE_MIN && slice_code <= M2_SC_SLICE_MAX) {
                decode_slice(dec, (uint8_t)slice_code, &dst, use_gpu_b);
                slice_code = peek_next_slice_code(dec);
            }
            dec->decode_index++;
            if (is_ref) {
                dec->ref_gen[dec->bwd_slot]++;
                dec->next_ref_uid++;
                if (dec->next_ref_uid == 0u) {
                    dec->next_ref_uid = 1u;
                }
                dec->ref_uid[dec->bwd_slot] = dec->next_ref_uid;
            }

            if (!is_ref) {
                fill_b_frame_out(dec, use_gpu_b, m2_now_us() - t0, out_frame);
                return 1;
            }
            if (emit_pending) {
                fill_ref_frame_out(dec, emit_slot, emit_type, m2_now_us() - t0, out_frame);
                out_frame->frame_index = dec->display_index++;
                return 1;
            }
        }
    }
}

/* ======================================================================== */
/* YUV420 macroblock packing for Holly PVR_TA_YUV_CONV                      */
/* ======================================================================== */

void sh4der_mpeg2_pack_yuv420_mb_row(uint8_t *dst_mb,
                                     uint32_t dst_mb_w,
                                     const uint8_t *y_plane,
                                     const uint8_t *cb_plane,
                                     const uint8_t *cr_plane,
                                     uint32_t mb_w,
                                     uint32_t mb_h,
                                     uint32_t mb_y) {
    const ksma_yuv420_t src = ksma_yuv420_make((uint8_t *)y_plane,
                                               (uint8_t *)cb_plane,
                                               (uint8_t *)cr_plane,
                                               mb_w * 16u, mb_h * 16u);
    ksma_yuv420_pack_pvr_mb_row(dst_mb, dst_mb_w, &src, mb_w, mb_y);
}

/* ======================================================================== */
/* Portable HACC B-frame reference model (host verification)                */
/* ======================================================================== */

static void hacc_sample_yuv_rgb(const ksma_yuv420_t *img, int x, int y,
                                uint32_t *r_o, uint32_t *g_o, uint32_t *b_o) {
    const int cx = ksma_clamp_i32(x, 0, (int)img->y.width - 1);
    const int cy = ksma_clamp_i32(y, 0, (int)img->y.height - 1);
    const uint8_t yv = img->y.data[(uint32_t)cy * img->y.stride + (uint32_t)cx];
    const int8_t u_s = (int8_t)((int32_t)img->cb.data[(uint32_t)(cy >> 1) * img->cb.stride + (uint32_t)(cx >> 1)] - HACC_YUV_CHROMA_ZERO);
    const int8_t v_s = (int8_t)((int32_t)img->cr.data[(uint32_t)(cy >> 1) * img->cr.stride + (uint32_t)(cx >> 1)] - HACC_YUV_CHROMA_ZERO);
    uint8_t r, g, b;

    hacc_yuv_ref_rgb(yv, u_s, v_s, &r, &g, &b);
    *r_o = r;
    *g_o = g;
    *b_o = b;
}

static void hacc_sample_ref_halfpel(const ksma_yuv420_t *img, int x0, int y0,
                                    int mv_x, int mv_y,
                                    uint32_t *r_o, uint32_t *g_o, uint32_t *b_o) {
    const int ix = x0 + (mv_x >> 1);
    const int iy = y0 + (mv_y >> 1);
    const int hx = mv_x & 1;
    const int hy = mv_y & 1;
    uint32_t r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;

    hacc_sample_yuv_rgb(img, ix, iy, &r00, &g00, &b00);
    if (!hx && !hy) {
        *r_o = r00; *g_o = g00; *b_o = b00;
        return;
    }
    hacc_sample_yuv_rgb(img, ix + hx, iy,      &r10, &g10, &b10);
    hacc_sample_yuv_rgb(img, ix,      iy + hy, &r01, &g01, &b01);
    hacc_sample_yuv_rgb(img, ix + hx, iy + hy, &r11, &g11, &b11);
    *r_o = (r00 + r10 + r01 + r11 + 2u) >> 2;
    *g_o = (g00 + g10 + g01 + g11 + 2u) >> 2;
    *b_o = (b00 + b10 + b01 + b11 + 2u) >> 2;
}

static void hacc_ref_draw_base_mbs(const sh4der_mpeg2_dec_t *dec,
                                   const sh4der_mpeg2_frame_t *frame,
                                   uint8_t *out_rgb) {
    const ksma_yuv420_t fwd = ksma_yuv420_make(
        (uint8_t *)(frame->fwd_y ? frame->fwd_y : dec->ref_y[frame->fwd_slot]),
        (uint8_t *)(frame->fwd_cb ? frame->fwd_cb : dec->ref_cb[frame->fwd_slot]),
        (uint8_t *)(frame->fwd_cr ? frame->fwd_cr : dec->ref_cr[frame->fwd_slot]),
        dec->coded_w, dec->coded_h);
    const ksma_yuv420_t bwd = ksma_yuv420_make(
        (uint8_t *)(frame->bwd_y ? frame->bwd_y : dec->ref_y[frame->bwd_slot]),
        (uint8_t *)(frame->bwd_cb ? frame->bwd_cb : dec->ref_cb[frame->bwd_slot]),
        (uint8_t *)(frame->bwd_cr ? frame->bwd_cr : dec->ref_cr[frame->bwd_slot]),
        dec->coded_w, dec->coded_h);
    const uint32_t w = frame->width;
    const uint32_t h = frame->height;
    uint32_t i, y, x;

    for (i = 0u; i < frame->mb_count; i++) {
        const sh4der_mpeg2_mb_t *m = &frame->mbs[i];
        const bool is_fwd = (m->flags & SH4DER_MPEG2_MB_FWD) != 0u;
        const bool is_bwd = (m->flags & SH4DER_MPEG2_MB_BWD) != 0u;
        const bool bidir = is_fwd && is_bwd;
        const uint32_t bx = (uint32_t)m->mb_x * 16u;
        const uint32_t by = (uint32_t)m->mb_y * 16u;

        for (y = 0u; y < 16u && by + y < h; y++) {
            const uint32_t py = by + y;
            for (x = 0u; x < 16u && bx + x < w; x++) {
                const uint32_t px = bx + x;
                uint32_t r = 0u, g = 0u, b = 0u;
                uint8_t *dst = out_rgb + (py * w + px) * 3u;

                if (is_fwd) {
                    uint32_t fr, fg, fb;
                    hacc_sample_ref_halfpel(&fwd, (int)px, (int)py, m->mv_fwd_x, m->mv_fwd_y, &fr, &fg, &fb);
                    r = bidir ? ((fr * 128u) >> 8) : fr;
                    g = bidir ? ((fg * 128u) >> 8) : fg;
                    b = bidir ? ((fb * 128u) >> 8) : fb;
                }
                if (is_bwd) {
                    uint32_t br, bg, bb;
                    hacc_sample_ref_halfpel(&bwd, (int)px, (int)py, m->mv_bwd_x, m->mv_bwd_y, &br, &bg, &bb);
                    r = bidir ? hacc_clamp255(r + ((br * 128u) >> 8)) : br;
                    g = bidir ? hacc_clamp255(g + ((bg * 128u) >> 8)) : bg;
                    b = bidir ? hacc_clamp255(b + ((bb * 128u) >> 8)) : bb;
                }
                dst[0] = (uint8_t)r;
                dst[1] = (uint8_t)g;
                dst[2] = (uint8_t)b;
            }
        }
    }
}

static void hacc_ref_draw_intra_blks(const sh4der_mpeg2_frame_t *frame, uint8_t *out_rgb) {
    const uint32_t w = frame->width;
    const uint32_t h = frame->height;
    uint32_t i, y, x;

    for (i = 0u; i < frame->intra_blk_count; i++) {
        const sh4der_mpeg2_res_blk_t *blk = &frame->intra_blks[i];
        const uint32_t ax = (blk->atlas_idx % SH4DER_MPEG2_INTRA_COLS) * 8u;
        const uint32_t ay = (blk->atlas_idx / SH4DER_MPEG2_INTRA_COLS) * 8u;

        for (y = 0u; y < 8u && blk->dst_y + y < h; y++) {
            for (x = 0u; x < 8u && blk->dst_x + x < w; x++) {
                uint32_t rr, gg, bb;
                uint8_t *dst = out_rgb + ((blk->dst_y + y) * w + (blk->dst_x + x)) * 3u;
                ksma_rgb565_unpack(frame->intra_atlas_565[(ay + y) * SH4DER_MPEG2_INTRA_W + (ax + x)],
                                   &rr, &gg, &bb);
                dst[0] = (uint8_t)rr;
                dst[1] = (uint8_t)gg;
                dst[2] = (uint8_t)bb;
            }
        }
    }
}

static void hacc_ref_accum_atlas(const sh4der_mpeg2_res_blk_t *blks, uint32_t count,
                                 const uint16_t *atlas, uint32_t w, uint32_t h,
                                 uint8_t *out_rgb) {
    static const uint32_t mod_mul[4] = { 256u, 128u, 64u, 32u };
    uint32_t i, y, x;

    for (i = 0u; i < count; i++) {
        const sh4der_mpeg2_res_blk_t *blk = &blks[i];
        const uint32_t ax = (blk->atlas_idx % SH4DER_MPEG2_ATLAS_COLS) * 8u;
        const uint32_t ay = (blk->atlas_idx / SH4DER_MPEG2_ATLAS_COLS) * 8u;
        const uint32_t mul = mod_mul[blk->exp_shift & 3u];

        for (y = 0u; y < 8u && blk->dst_y + y < h; y++) {
            for (x = 0u; x < 8u && blk->dst_x + x < w; x++) {
                uint32_t rr, gg, bb;
                uint8_t *dst = out_rgb + ((blk->dst_y + y) * w + (blk->dst_x + x)) * 3u;
                ksma_rgb565_unpack(atlas[(ay + y) * SH4DER_MPEG2_ATLAS_W + (ax + x)],
                                   &rr, &gg, &bb);
                dst[0] = (uint8_t)hacc_clamp255((uint32_t)dst[0] + ((rr * mul) >> 8));
                dst[1] = (uint8_t)hacc_clamp255((uint32_t)dst[1] + ((gg * mul) >> 8));
                dst[2] = (uint8_t)hacc_clamp255((uint32_t)dst[2] + ((bb * mul) >> 8));
            }
        }
    }
}

void sh4der_mpeg2_hacc_bframe_ref_rgb(const sh4der_mpeg2_dec_t *dec,
                                      const sh4der_mpeg2_frame_t *frame,
                                      uint8_t *out_rgb) {
    hacc_ref_draw_base_mbs(dec, frame, out_rgb);
    hacc_ref_draw_intra_blks(frame, out_rgb);
    hacc_ref_accum_atlas(frame->pos_blks, frame->pos_blk_count,
                         frame->pos_atlas_565, frame->width, frame->height, out_rgb);

    if (frame->neg_blk_count > 0u) {
        const size_t total = (size_t)frame->width * frame->height * 3u;
        size_t k;
        for (k = 0u; k < total; k++) out_rgb[k] = (uint8_t)(255u - out_rgb[k]);
        hacc_ref_accum_atlas(frame->neg_blks, frame->neg_blk_count,
                             frame->neg_atlas_565, frame->width, frame->height, out_rgb);
        for (k = 0u; k < total; k++) out_rgb[k] = (uint8_t)(255u - out_rgb[k]);
    }
}

/* ======================================================================== */
/* Playlist Manifest Parser                                                 */
/* ======================================================================== */

void sh4der_mpeg2_set_b_quality(sh4der_mpeg2_dec_t *dec, uint8_t level) {
    if (!dec) {
        return;
    }
    dec->b_quality = (level > SH4DER_MPEG2_Q_SKIP_B) ? SH4DER_MPEG2_Q_SKIP_B : level;
}

void sh4der_mpeg2_playlist_init_default(sh4der_mpeg2_playlist_t *pl) {
    sh4der_mpeg2_entry_t *e;
    KSMA_ZERO_OBJECT(pl);
    e = &pl->items[0];
    m2_str_copy(e->title, sizeof(e->title), "DBZ - Linkin Park: Somewhere I Belong");
    m2_str_copy(e->m2v_path, sizeof(e->m2v_path), "/cd/VIDEOS/DBZ_LP.M2V");
    m2_str_copy(e->wav_path, sizeof(e->wav_path), "/cd/VIDEOS/DBZ_LP.WAV");
    e->width = 320u;
    e->height = 240u;
    e->fps = 25u;
    e->duration_sec = 213u;
    pl->count = 1u;
}

static uint32_t m2_parse_u32(const char *s) {
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

static void m2_join_path(char *out, size_t cap, const char *base_dir, const char *rel) {
    size_t bl, i = 0u, j = 0u;
    if (!base_dir || base_dir[0] == '\0' || rel[0] == '/') {
        m2_str_copy(out, cap, rel);
        return;
    }
    bl = m2_strlen(base_dir);
    while (i + 1u < cap && i < bl) {
        out[i] = base_dir[i];
        i++;
    }
    if (i > 0u && out[i - 1u] != '/' && i + 1u < cap) {
        out[i++] = '/';
    }
    while (i + 1u < cap && rel[j] != '\0') {
        out[i++] = rel[j++];
    }
    out[i] = '\0';
}

uint32_t sh4der_mpeg2_playlist_parse_buffer(sh4der_mpeg2_playlist_t *pl,
                                            const char *text,
                                            const char *base_dir) {
    const char *p = text;
    KSMA_ZERO_OBJECT(pl);

    while (*p != '\0' && pl->count < SH4DER_MPEG2_PLAYLIST_MAX) {
        char line[512];
        size_t len = 0u, i;
        char *fields[7];
        int nf = 0;

        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '\0') break;
        while (*p != '\0' && *p != '\n' && *p != '\r' && len + 1u < sizeof(line)) {
            line[len++] = *p++;
        }
        line[len] = '\0';
        if (len == 0u || line[0] == '#') continue;

        fields[nf++] = line;
        for (i = 0u; i < len && nf < 7; i++) {
            if (line[i] == '|') {
                line[i] = '\0';
                fields[nf++] = line + i + 1u;
            }
        }
        if (nf >= 2) {
            sh4der_mpeg2_entry_t *e = &pl->items[pl->count++];
            m2_str_copy(e->title, sizeof(e->title), fields[0]);
            m2_join_path(e->m2v_path, sizeof(e->m2v_path), base_dir, fields[1]);
            if (nf >= 3 && fields[2][0] != '\0') {
                m2_join_path(e->wav_path, sizeof(e->wav_path), base_dir, fields[2]);
            }
            e->width = (nf >= 4) ? m2_parse_u32(fields[3]) : 320u;
            e->height = (nf >= 5) ? m2_parse_u32(fields[4]) : 240u;
            e->fps = (nf >= 6) ? m2_parse_u32(fields[5]) : 25u;
            e->duration_sec = (nf >= 7) ? m2_parse_u32(fields[6]) : 0u;
        }
    }
    return pl->count;
}

int sh4der_mpeg2_playlist_load_file(sh4der_mpeg2_playlist_t *pl,
                                    const char *manifest_path) {
    FILE *f = fopen(manifest_path, "rb");
    char buf[4096];
    char dir[SH4DER_MPEG2_PATH_MAX];
    size_t n, slash = 0u, i;

    if (!f) {
        return -1;
    }
    n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';

    for (i = 0u; manifest_path[i] != '\0'; i++) {
        if (manifest_path[i] == '/') slash = i;
    }
    if (slash > 0u && slash < sizeof(dir)) {
        shz_memcpy(dir, manifest_path, slash);
        dir[slash] = '\0';
    } else {
        dir[0] = '\0';
    }
    return (sh4der_mpeg2_playlist_parse_buffer(pl, buf, dir) > 0u) ? 0 : -1;
}
