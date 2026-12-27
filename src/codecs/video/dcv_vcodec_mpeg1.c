/*
   AVCast: MPEG-1 Program Stream Video Codec (.mpg / .mpeg)
           Uses kosmaths 1/4-scale kernels (1080p -> 480x270) & MP2 audio codec.

   dcv_vcodec_mpeg1.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    dcv_vcodec_mpeg1.c
    \brief   Native MPEG-1 Program Stream decoder plugin wired into dcv_codec.c.
             Delegates 2x2 IDCT and 4x4/2x2 motion compensation to kosmaths.
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_VCODEC_MPEG1

#include "dcv_mpegps.h"
#include <ksma_block2d.h>
#include <sh4zam/shz_sh4zam.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

/* ======================================================================== */
/* MPEG-1 1/4-scale hooks (1920x1080 -> 480x270) via kosmaths               */
/* ======================================================================== */

static inline ksma_yuv420_t m1_ref_yuv(const sh4der_mpeg2_dec_t *dec, uint8_t slot) {
    const uint32_t w = dec->out_coded_w ? dec->out_coded_w : dec->coded_w;
    const uint32_t h = dec->out_coded_h ? dec->out_coded_h : dec->coded_h;
    return ksma_yuv420_make(dec->ref_y[slot], dec->ref_cb[slot], dec->ref_cr[slot], w, h);
}

static void mpeg1_skip_mb_q4(sh4der_mpeg2_dec_t *dec, const ksma_yuv420_t *dst,
                             uint32_t mb_x, uint32_t mb_y, uint8_t prev_flags) {
    const ksma_yuv420_t fwd = m1_ref_yuv(dec, dec->fwd_slot);

    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_P) {
        ksma_zero_bytes(dec->pmv, sizeof(dec->pmv));
        if (dec->has_fwd) {
            ksma_q4_copy_p_skip_mb(dst, &fwd, mb_x, mb_y);
        }
        return;
    }
    if (dec->cur_pic_type == SH4DER_MPEG2_PIC_B) {
        const ksma_yuv420_t bwd = m1_ref_yuv(dec, dec->bwd_slot);
        ksma_q4_mc_mb(dst, &fwd, &bwd, mb_x, mb_y,
                      (prev_flags & SH4DER_MPEG2_MB_FWD) != 0u && dec->has_fwd,
                      (prev_flags & SH4DER_MPEG2_MB_BWD) != 0u && dec->has_bwd,
                      dec->pmv[0][0][0] * (dec->full_pel_fwd ? 2 : 1),
                      dec->pmv[0][0][1] * (dec->full_pel_fwd ? 2 : 1),
                      dec->pmv[0][1][0] * (dec->full_pel_bwd ? 2 : 1),
                      dec->pmv[0][1][1] * (dec->full_pel_bwd ? 2 : 1),
                      0, NULL);
    }
}

static void mpeg1_emit_mb_q4(sh4der_mpeg2_dec_t *dec, const ksma_yuv420_t *dst,
                             uint32_t mb_x, uint32_t mb_y,
                             bool is_intra, bool is_fwd, bool is_bwd, int cbp,
                             const int16_t blocks[6][64]) {
    if (is_intra) {
        ksma_q4_store_intra_mb(dst, mb_x, mb_y, blocks);
        return;
    }
    {
        const ksma_yuv420_t fwd = m1_ref_yuv(dec, dec->fwd_slot);
        const ksma_yuv420_t bwd = m1_ref_yuv(dec, dec->bwd_slot);
        ksma_q4_mc_mb(dst, &fwd, &bwd, mb_x, mb_y,
                      is_fwd && dec->has_fwd,
                      is_bwd && dec->has_bwd,
                      dec->pmv[0][0][0] * (dec->full_pel_fwd ? 2 : 1),
                      dec->pmv[0][0][1] * (dec->full_pel_fwd ? 2 : 1),
                      dec->pmv[0][1][0] * (dec->full_pel_bwd ? 2 : 1),
                      dec->pmv[0][1][1] * (dec->full_pel_bwd ? 2 : 1),
                      cbp, blocks);
    }
}

static const sh4der_mpeg2_q4_ops_t g_mpeg1_q4_ops = {
    .skip_mb  = mpeg1_skip_mb_q4,
    .emit_mb  = mpeg1_emit_mb_q4
};

/* ======================================================================== */
/* Codec Implementation                                                     */
/* ======================================================================== */

typedef struct mpeg1_priv {
    sh4der_mpeg2_dec_t dec;
    dcv_mpegps_t       ps;
    dcv_acodec_t       acodec;
    uint8_t            mp2_in[4096];
    uint8_t            has_audio;
    uint8_t            rate_detected;
} mpeg1_priv_t;

static size_t mpeg1_pump_one(mpeg1_priv_t *p, dcv_vcodec_t *v, size_t max_in) {
    size_t n;
    if (!p->has_audio) return 0u;
    if (max_in > sizeof(p->mp2_in)) max_in = sizeof(p->mp2_in);
    n = dcv_mpegps_read_audio(&p->ps, p->mp2_in, max_in);
    if (n == 0u) return 0u;
#ifdef _arch_dreamcast
    {
        const uint64_t t0 = timer_us_gettime64();
        dcv_acodec_feed(&p->acodec, p->mp2_in, n);
        dcv_prof_add_adec(timer_us_gettime64() - t0);
    }
#else
    dcv_acodec_feed(&p->acodec, p->mp2_in, n);
#endif
    if (p->acodec.sample_rate > 0u) {
        v->audio_rate = p->acodec.sample_rate;
        p->rate_detected = 1u;
    }
    return n;
}

static bool mpeg1_probe(const char *path) {
    return dcv_codec_has_ext(path, ".mpg") || dcv_codec_has_ext(path, ".mpeg");
}

static int mpeg1_open(dcv_vcodec_t *v, const char *path,
                      uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)dcv_aligned_zalloc32(sizeof(mpeg1_priv_t));
    dcv_acodec_cfg_t acfg;
    (void)hint_w; (void)hint_h; (void)hint_fps;
    if (!p) return -1;
    if (sh4der_mpeg2_init(&p->dec) != 0) {
        dcv_aligned_free(p);
        return -1;
    }
    if (dcv_mpegps_open(&p->ps, path) != 0) {
        sh4der_mpeg2_free(&p->dec);
        dcv_aligned_free(p);
        return -1;
    }
    p->dec.q4_ops = &g_mpeg1_q4_ops;
    sh4der_mpeg2_open_cb(&p->dec, dcv_mpegps_read_video, &p->ps, p->ps.file_size);

    acfg.sample_rate = 0u;
    acfg.channels = 2u;
    acfg.extradata = NULL;
    acfg.extradata_size = 0u;
    if (dcv_acodec_open_stream(&p->acodec, DCV_ACODEC_MP2, &acfg) == 0) {
        p->has_audio = 1u;
        v->audio_rate = 44100u; /* Default until first MP2 frame reports true rate */
        v->audio_ch = p->acodec.channels;
        v->has_embedded_audio = 1u;
    }

    v->priv = p;
    v->file_size = p->ps.file_size;
    return 0;
}

static void mpeg1_close(dcv_vcodec_t *v) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)v->priv;
    if (!p) return;
    if (p->has_audio) {
        dcv_acodec_close(&p->acodec);
        p->has_audio = 0u;
    }
    dcv_mpegps_close(&p->ps);
    sh4der_mpeg2_free(&p->dec);
    dcv_aligned_free(p);
    v->priv = NULL;
}

static void mpeg1_set_quality(dcv_vcodec_t *v, uint8_t q_level) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)v->priv;
    if (p) sh4der_mpeg2_set_b_quality(&p->dec, q_level);
}

static int mpeg1_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)v->priv;
    const uint64_t io0 = dcv_prof_get_io_us();
    int rc;
    if (!p) return -1;
    rc = sh4der_mpeg2_decode_next(&p->dec, &out->native_frame);
    if (rc <= 0) {
        if (rc == 0) v->eof = 1u;
        return rc;
    }
    {
        const uint64_t io_dt = dcv_prof_get_io_us() - io0;
        const uint64_t dec_us = (uint64_t)out->native_frame.decode_us;
        dcv_prof_add_vdec((dec_us > io_dt) ? (dec_us - io_dt) : 0ull);
    }
    /* Use monotonic display-order frame time rather than read-ahead PES PTS
       (which is buffered ~64 KB ahead in bitstream decode order I/P/B/B). */
    dcv_codec_fill_m2_frame(v, &p->dec,
                            (float)out->native_frame.frame_index /
                                (p->dec.fps > 1.0f ? p->dec.fps : 24.0f),
                            out);
    /* Pump 1 KB chunks on startup until the first MP2 frame reveals the true
       sample rate; subsequent audio stays compressed in ps->aud_ring (128 KB)
       and is decoded on demand in mpeg1_read_audio_pcm() without overflowing. */
    if (!p->rate_detected) {
        int guard = 0;
        while (!p->rate_detected && guard++ < 8) {
            if (mpeg1_pump_one(p, v, 1024u) == 0u) break;
        }
    }
    return 1;
}

static size_t mpeg1_read_audio_pcm(dcv_vcodec_t *v, uint8_t *dst, size_t max_bytes) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)v->priv;
    size_t got;
    int guard = 0;
    if (!p || !p->has_audio || max_bytes == 0u) return 0u;

    /* Drain already-decoded PCM first, then pump 1 KB MP2 chunks strictly on
       demand so the 128 KB PCM ring can never overflow during look-ahead. */
    got = dcv_acodec_read_pcm(&p->acodec, dst, max_bytes);
    while (got < max_bytes && guard++ < 32) {
        if (mpeg1_pump_one(p, v, 1024u) == 0u) break;
        got += dcv_acodec_read_pcm(&p->acodec, dst + got, max_bytes - got);
    }
    return got;
}

static int mpeg1_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)v->priv;
    float ratio = 0.0f;
    if (!p) return -1;
    if (duration_sec > 0.0f) {
        ratio = shz_clampf(target_sec * shz_invf_fsrra(duration_sec), 0.0f, 0.99f);
    }
    v->eof = 0u;
    dcv_mpegps_seek_byte(&p->ps, (uint64_t)(ratio * (float)v->file_size));
    p->dec.q4_ops = &g_mpeg1_q4_ops;
    sh4der_mpeg2_open_cb(&p->dec, dcv_mpegps_read_video, &p->ps, p->ps.file_size);
    if (p->has_audio) {
        dcv_acodec_flush(&p->acodec);
    }
    return 0;
}

static sh4der_mpeg2_dec_t *mpeg1_get_m2_dec(dcv_vcodec_t *v) {
    mpeg1_priv_t *p = (mpeg1_priv_t *)v->priv;
    return p ? &p->dec : NULL;
}

const dcv_vcodec_ops_t dcv_vcodec_mpeg1_ops = {
    .id             = DCV_VCODEC_MPEG1,
    .name           = "MPEG-1 1/4",
    .probe          = mpeg1_probe,
    .open           = mpeg1_open,
    .close          = mpeg1_close,
    .set_quality    = mpeg1_set_quality,
    .decode_video   = mpeg1_decode_video,
    .read_audio_pcm = mpeg1_read_audio_pcm,
    .seek_sec       = mpeg1_seek_sec,
    .get_m2_dec     = mpeg1_get_m2_dec
};

#endif /* DCV_ENABLE_VCODEC_MPEG1 */
