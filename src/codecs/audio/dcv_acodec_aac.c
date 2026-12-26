/*
   AVCast: AAC-LC Audio Codec via minimal static FFmpeg

   dcv_acodec_aac.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, minimal FFmpeg (aac decoder)
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_ACODEC_AAC && defined(DCV_HAVE_FFMPEG)

#include <sh4zam/shz_sh4zam.h>
#include <stdlib.h>

#include <libavcodec/avcodec.h>

#define AAC_PCM_RING_BYTES 262144u /* 256 KB heap-allocated ring (~1.36 s @ 48 kHz stereo) */

typedef struct aac_priv {
    AVCodecContext *actx;
    AVPacket       *pkt;
    AVFrame        *aframe;
    dcv_pcm_ring_t *ring;
    int16_t         scratch[2048];
} aac_priv_t;

static void aac_close(dcv_acodec_t *a) {
    aac_priv_t *p = (aac_priv_t *)a->priv;
    if (!p) return;
    if (p->actx)   avcodec_free_context(&p->actx);
    if (p->pkt)    av_packet_free(&p->pkt);
    if (p->aframe) av_frame_free(&p->aframe);
    dcv_pcm_ring_free(p->ring);
    free(p);
    a->priv = NULL;
}

static int aac_open_stream(dcv_acodec_t *a, const dcv_acodec_cfg_t *cfg) {
    const AVCodec *ac = avcodec_find_decoder(AV_CODEC_ID_AAC);
    aac_priv_t *p;
    if (!ac) return -1;
    p = (aac_priv_t *)calloc(1u, sizeof(aac_priv_t));
    if (!p) return -1;
    p->actx = avcodec_alloc_context3(ac);
    p->pkt = av_packet_alloc();
    p->aframe = av_frame_alloc();
    p->ring = dcv_pcm_ring_create(AAC_PCM_RING_BYTES);
    if (!p->actx || !p->pkt || !p->aframe || !p->ring) {
        a->priv = p;
        aac_close(a);
        return -1;
    }
    if (cfg && cfg->sample_rate > 0u) {
        p->actx->sample_rate = (int)cfg->sample_rate;
    }
    if (cfg && cfg->extradata && cfg->extradata_size > 0u) {
        p->actx->extradata = (uint8_t *)av_mallocz(
            (size_t)cfg->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (p->actx->extradata) {
            shz_memcpy(p->actx->extradata, cfg->extradata, cfg->extradata_size);
            p->actx->extradata_size = (int)cfg->extradata_size;
        }
    }
    if (avcodec_open2(p->actx, ac, NULL) < 0) {
        a->priv = p;
        aac_close(a);
        return -1;
    }
    a->sample_rate = (cfg && cfg->sample_rate > 0u) ? cfg->sample_rate : 48000u;
    a->channels = 2u;
    a->priv = p;
    return 0;
}

static int aac_feed(dcv_acodec_t *a, const uint8_t *data, size_t size) {
    aac_priv_t *p = (aac_priv_t *)a->priv;
    if (!p || !data || size == 0u) return 0;
    p->pkt->data = (uint8_t *)data;
    p->pkt->size = (int)size;
    if (avcodec_send_packet(p->actx, p->pkt) == 0) {
        while (avcodec_receive_frame(p->actx, p->aframe) == 0) {
            if (p->aframe->sample_rate > 0) {
                a->sample_rate = (uint32_t)p->aframe->sample_rate;
            }
            dcv_ff_push_aframe(p->ring, p->aframe, p->scratch);
        }
    }
    return 0;
}

static size_t aac_read_pcm(dcv_acodec_t *a, uint8_t *dst, size_t max_bytes) {
    aac_priv_t *p = (aac_priv_t *)a->priv;
    return p ? dcv_pcm_ring_pop(p->ring, dst, max_bytes) : 0u;
}

static void aac_flush(dcv_acodec_t *a) {
    aac_priv_t *p = (aac_priv_t *)a->priv;
    if (!p) return;
    if (p->actx) avcodec_flush_buffers(p->actx);
    dcv_pcm_ring_clear(p->ring);
}

const dcv_acodec_ops_t dcv_acodec_aac_ops = {
    .id          = DCV_ACODEC_AAC,
    .name        = "AAC-LC",
    .probe_file  = NULL,
    .open_file   = NULL,
    .open_stream = aac_open_stream,
    .close       = aac_close,
    .feed        = aac_feed,
    .read_pcm    = aac_read_pcm,
    .seek_sec    = NULL,
    .flush       = aac_flush
};

#endif /* DCV_ENABLE_ACODEC_AAC && defined(DCV_HAVE_FFMPEG) */
