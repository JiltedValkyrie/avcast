/*
   AVCast: MPEG-2 Elementary Stream Video Codec (.m2v)

   dcv_vcodec_mpeg2.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_VCODEC_MPEG2

#include <sh4zam/shz_sh4zam.h>

typedef struct mpeg2_priv {
    sh4der_mpeg2_dec_t dec;
} mpeg2_priv_t;

static bool mpeg2_probe(const char *path) {
    return dcv_codec_has_ext(path, ".m2v");
}

static int mpeg2_open(dcv_vcodec_t *v, const char *path,
                      uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps) {
    mpeg2_priv_t *p = (mpeg2_priv_t *)dcv_aligned_zalloc32(sizeof(mpeg2_priv_t));
    (void)hint_w; (void)hint_h; (void)hint_fps;
    if (!p) return -1;
    if (sh4der_mpeg2_init(&p->dec) != 0) {
        dcv_aligned_free(p);
        return -1;
    }
    if (sh4der_mpeg2_open_file(&p->dec, path) != 0) {
        sh4der_mpeg2_free(&p->dec);
        dcv_aligned_free(p);
        return -1;
    }
    v->priv = p;
    v->file_size = p->dec.file_size;
    v->has_embedded_audio = 0u;
    return 0;
}

static void mpeg2_close(dcv_vcodec_t *v) {
    mpeg2_priv_t *p = (mpeg2_priv_t *)v->priv;
    if (!p) return;
    sh4der_mpeg2_free(&p->dec);
    dcv_aligned_free(p);
    v->priv = NULL;
}

static void mpeg2_set_quality(dcv_vcodec_t *v, uint8_t q_level) {
    mpeg2_priv_t *p = (mpeg2_priv_t *)v->priv;
    if (p) sh4der_mpeg2_set_b_quality(&p->dec, q_level);
}

static int mpeg2_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out) {
    mpeg2_priv_t *p = (mpeg2_priv_t *)v->priv;
    uint64_t io0, io_dt;
    int rc;
    if (!p) return -1;
    io0 = p->dec.prof_io_us;
    rc = sh4der_mpeg2_decode_next(&p->dec, &out->native_frame);
    io_dt = (p->dec.prof_io_us >= io0) ? (p->dec.prof_io_us - io0) : 0ull;
    if (p->dec.prof_io_bytes > 0u || p->dec.prof_io_us > 0u) {
        dcv_prof_add_io(p->dec.prof_io_us, (size_t)p->dec.prof_io_bytes);
        p->dec.prof_io_us = 0ull;
        p->dec.prof_io_bytes = 0ull;
    }
    if (rc <= 0) {
        if (rc == 0) v->eof = 1u;
        return rc;
    }
    {
        const uint64_t dec_us = (uint64_t)out->native_frame.decode_us;
        dcv_prof_add_vdec((dec_us > io_dt) ? (dec_us - io_dt) : 0ull);
    }
    dcv_codec_fill_m2_frame(v, &p->dec,
                            (float)out->native_frame.frame_index / (p->dec.fps > 1.0f ? p->dec.fps : 25.0f),
                            out);
    return 1;
}

static int mpeg2_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec) {
    mpeg2_priv_t *p = (mpeg2_priv_t *)v->priv;
    float ratio = 0.0f;
    if (!p) return -1;
    if (duration_sec > 0.0f) {
        ratio = shz_clampf(target_sec * shz_invf_fsrra(duration_sec), 0.0f, 0.99f);
    }
    v->eof = 0u;
    return sh4der_mpeg2_seek_byte(&p->dec, (uint64_t)(ratio * (float)v->file_size));
}

static sh4der_mpeg2_dec_t *mpeg2_get_m2_dec(dcv_vcodec_t *v) {
    mpeg2_priv_t *p = (mpeg2_priv_t *)v->priv;
    return p ? &p->dec : NULL;
}

const dcv_vcodec_ops_t dcv_vcodec_mpeg2_ops = {
    .id             = DCV_VCODEC_MPEG2,
    .name           = "MPEG-2",
    .probe          = mpeg2_probe,
    .open           = mpeg2_open,
    .close          = mpeg2_close,
    .set_quality    = mpeg2_set_quality,
    .decode_video   = mpeg2_decode_video,
    .read_audio_pcm = NULL,
    .seek_sec       = mpeg2_seek_sec,
    .get_m2_dec     = mpeg2_get_m2_dec
};

#endif /* DCV_ENABLE_VCODEC_MPEG2 */
