/*
   AVCast: Native MP4 / MOV (SH-4 Assembly H.264 Baseline + AAC) Video Codec

   dcv_vcodec_mp4.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths (optional AAC audio codec)
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_VCODEC_MP4

#include "dcv_mp4.h"
#include "dcv_h264.h"
#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

typedef struct mp4_priv {
    dcv_mp4_t       mp4;
    dcv_h264_dec_t *h264;
    dcv_acodec_t    acodec;
    uint8_t         has_audio;
} mp4_priv_t;

static uint64_t mp4_now_us64(void) {
#ifdef _arch_dreamcast
    return timer_us_gettime64();
#else
    return 0ull;
#endif
}

static void mp4_free_priv(mp4_priv_t *p) {
    if (!p) return;
    if (p->has_audio) {
        dcv_acodec_close(&p->acodec);
        p->has_audio = 0u;
    }
    if (p->h264) {
        dcv_h264_destroy(p->h264);
        p->h264 = NULL;
    }
    dcv_mp4_close(&p->mp4);
    free(p);
}

static bool mp4_probe(const char *path) {
    return dcv_codec_has_ext(path, ".mp4") || dcv_codec_has_ext(path, ".mov");
}

static int mp4_open(dcv_vcodec_t *v, const char *path,
                    uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps) {
    mp4_priv_t *p = (mp4_priv_t *)calloc(1u, sizeof(mp4_priv_t));
    (void)hint_w; (void)hint_h; (void)hint_fps;
    if (!p) return -1;

    if (dcv_mp4_open(&p->mp4, path) != 0) {
        mp4_free_priv(p);
        return -1;
    }
    p->h264 = dcv_h264_create();
    if (!p->h264 ||
        dcv_h264_parse_avcc(p->h264, p->mp4.video.extradata,
                            p->mp4.video.extradata_size) != 0) {
        mp4_free_priv(p);
        return -1;
    }

    v->file_size = p->mp4.file_size;
    v->width     = dcv_h264_width(p->h264);
    v->height    = dcv_h264_height(p->h264);
    v->fps       = (p->mp4.fps > 1.0f) ? p->mp4.fps : 24.0f;

    if (p->mp4.audio.valid) {
        dcv_acodec_cfg_t acfg;
        acfg.sample_rate = (p->mp4.audio.sample_rate > 0u) ? p->mp4.audio.sample_rate : 44100u;
        acfg.channels = (p->mp4.audio.channels > 0u) ? p->mp4.audio.channels : 2u;
        acfg.extradata = p->mp4.audio.extradata;
        acfg.extradata_size = p->mp4.audio.extradata_size;
        if (dcv_acodec_open_stream(&p->acodec, DCV_ACODEC_AAC, &acfg) == 0) {
            p->has_audio = 1u;
            v->audio_rate = p->acodec.sample_rate;
            v->audio_ch = p->acodec.channels;
            v->has_embedded_audio = 1u;
        }
    }

    v->priv = p;
    return 0;
}

static void mp4_close(dcv_vcodec_t *v) {
    mp4_free_priv((mp4_priv_t *)v->priv);
    v->priv = NULL;
}

static void mp4_set_quality(dcv_vcodec_t *v, uint8_t q_level) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    if (p && p->h264) {
        dcv_h264_set_quality(p->h264, q_level);
    }
}

static int mp4_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    dcv_mp4_packet_t pkt;
    if (!p || !p->h264) return -1;

    for (;;) {
        int rc = dcv_mp4_read_video(&p->mp4, &pkt);
        if (rc <= 0) {
            if (rc == 0) v->eof = 1u;
            return rc;
        }
        if (pkt.size > 0u) {
            dcv_h264_frame_t fr;
            const uint64_t vt0 = mp4_now_us64();
            int drc = dcv_h264_decode_au(p->h264, pkt.data, pkt.size, &fr);
            const uint64_t vdt = mp4_now_us64() - vt0;
            if (drc < 0) return -1;
            if (drc == 0) continue;

            out->width           = fr.width;
            out->height          = fr.height;
            out->y_stride        = fr.y_stride;
            out->c_stride        = fr.c_stride;
            out->y               = fr.y;
            out->cb              = fr.cb;
            out->cr              = fr.cr;
            out->pts_us          = pkt.pts_us;
            out->has_pts         = 1u;
            out->pts_sec         = (float)((double)pkt.pts_us * 1e-6);
            out->frame_index     = v->frame_index++;
            out->decode_us       = (uint32_t)vdt;
            out->stream_byte_off = pkt.file_off;
            out->is_native_m2    = 0u;
            dcv_prof_add_vdec(vdt);
            return 1;
        }
    }
}

static size_t mp4_read_audio_pcm(dcv_vcodec_t *v, uint8_t *dst, size_t max_bytes) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    uint8_t aac_buf[4096];
    size_t got;
    int guard = 0;
    if (!p || !p->has_audio || max_bytes == 0u) return 0u;

    /* Drain decoded PCM first, then pull AAC samples strictly on demand so
       video look-ahead never overflows the AAC PCM ring and seeks never starve. */
    got = dcv_acodec_read_pcm(&p->acodec, dst, max_bytes);
    while (got < max_bytes && guard++ < 32) {
        dcv_mp4_packet_t apkt;
        int rc = dcv_mp4_read_audio(&p->mp4, aac_buf, sizeof(aac_buf), &apkt);
        if (rc <= 0) break;
        if (apkt.size > 0u) {
            const uint64_t at0 = mp4_now_us64();
            dcv_acodec_feed(&p->acodec, apkt.data, apkt.size);
            dcv_prof_add_adec(mp4_now_us64() - at0);
            if (p->acodec.sample_rate > 0u) {
                v->audio_rate = p->acodec.sample_rate;
            }
        }
        got += dcv_acodec_read_pcm(&p->acodec, dst + got, max_bytes - got);
    }
    return got;
}

static int mp4_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    (void)duration_sec;
    if (!p) return -1;
    v->eof = 0u;
    if (dcv_mp4_seek_sec(&p->mp4, target_sec) != 0) return -1;
    if (p->h264) dcv_h264_flush(p->h264);
    if (p->has_audio) dcv_acodec_flush(&p->acodec);
    return 0;
}

const dcv_vcodec_ops_t dcv_vcodec_mp4_ops = {
    .id             = DCV_VCODEC_MP4,
    .name           = "SH4-H264",
    .probe          = mp4_probe,
    .open           = mp4_open,
    .close          = mp4_close,
    .set_quality    = mp4_set_quality,
    .decode_video   = mp4_decode_video,
    .read_audio_pcm = mp4_read_audio_pcm,
    .seek_sec       = mp4_seek_sec,
    .get_m2_dec     = NULL
};

#endif /* DCV_ENABLE_VCODEC_MP4 */
