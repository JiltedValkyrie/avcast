/*
   AVCast: MPEG-1/2 Layer II (MP2) Audio Codec via minimal static FFmpeg

   dcv_acodec_mp2.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, minimal FFmpeg (mp2 decoder + mpegaudio parser)
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_ACODEC_MP2 && defined(DCV_HAVE_FFMPEG)

#include <stdlib.h>

#include <libavcodec/avcodec.h>

#define MP2_PCM_RING_BYTES 131072u /* 128 KB heap-allocated ring (freed on close) */

typedef struct mp2_priv {
    AVCodecContext       *actx;
    AVCodecParserContext *parser;
    AVPacket             *pkt;
    AVFrame              *aframe;
    dcv_pcm_ring_t       *ring;
    int16_t               scratch[2048];
} mp2_priv_t;

static void mp2_close(dcv_acodec_t *a) {
    mp2_priv_t *p = (mp2_priv_t *)a->priv;
    if (!p) return;
    if (p->parser) av_parser_close(p->parser);
    if (p->actx)   avcodec_free_context(&p->actx);
    if (p->pkt)    av_packet_free(&p->pkt);
    if (p->aframe) av_frame_free(&p->aframe);
    dcv_pcm_ring_free(p->ring);
    free(p);
    a->priv = NULL;
}

static int mp2_open_stream(dcv_acodec_t *a, const dcv_acodec_cfg_t *cfg) {
    const AVCodec *ac = avcodec_find_decoder(AV_CODEC_ID_MP2);
    mp2_priv_t *p;
    if (!ac) return -1;
    p = (mp2_priv_t *)calloc(1u, sizeof(mp2_priv_t));
    if (!p) return -1;
    p->actx = avcodec_alloc_context3(ac);
    p->parser = av_parser_init(AV_CODEC_ID_MP2);
    p->pkt = av_packet_alloc();
    p->aframe = av_frame_alloc();
    p->ring = dcv_pcm_ring_create(MP2_PCM_RING_BYTES);
    if (!p->actx || !p->parser || !p->pkt || !p->aframe || !p->ring ||
        avcodec_open2(p->actx, ac, NULL) < 0) {
        a->priv = p;
        mp2_close(a);
        return -1;
    }
    a->sample_rate = (cfg && cfg->sample_rate > 0u) ? cfg->sample_rate : 48000u;
    a->channels = 2u;
    a->priv = p;
    return 0;
}

static int mp2_feed(dcv_acodec_t *a, const uint8_t *data, size_t size) {
    mp2_priv_t *p = (mp2_priv_t *)a->priv;
    const uint8_t *ptr = data;
    int rem = (int)size;
    if (!p || !data || size == 0u) return 0;

    while (rem > 0) {
        uint8_t *out_p = NULL;
        int out_sz = 0;
        int used = av_parser_parse2(p->parser, p->actx, &out_p, &out_sz,
                                    ptr, rem, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (used < 0) break;
        ptr += used;
        rem -= used;
        if (out_sz > 0) {
            p->pkt->data = out_p;
            p->pkt->size = out_sz;
            if (avcodec_send_packet(p->actx, p->pkt) == 0) {
                while (avcodec_receive_frame(p->actx, p->aframe) == 0) {
                    if (p->aframe->sample_rate > 0) {
                        a->sample_rate = (uint32_t)p->aframe->sample_rate;
                    }
                    dcv_ff_push_aframe(p->ring, p->aframe, p->scratch);
                }
            }
        }
    }
    return 0;
}

static size_t mp2_read_pcm(dcv_acodec_t *a, uint8_t *dst, size_t max_bytes) {
    mp2_priv_t *p = (mp2_priv_t *)a->priv;
    return p ? dcv_pcm_ring_pop(p->ring, dst, max_bytes) : 0u;
}

static void mp2_flush(dcv_acodec_t *a) {
    mp2_priv_t *p = (mp2_priv_t *)a->priv;
    if (!p) return;
    if (p->actx) avcodec_flush_buffers(p->actx);
    dcv_pcm_ring_clear(p->ring);
}

const dcv_acodec_ops_t dcv_acodec_mp2_ops = {
    .id          = DCV_ACODEC_MP2,
    .name        = "MP2",
    .probe_file  = NULL,
    .open_file   = NULL,
    .open_stream = mp2_open_stream,
    .close       = mp2_close,
    .feed        = mp2_feed,
    .read_pcm    = mp2_read_pcm,
    .seek_sec    = NULL,
    .flush       = mp2_flush
};

#endif /* DCV_ENABLE_ACODEC_MP2 && defined(DCV_HAVE_FFMPEG) */
