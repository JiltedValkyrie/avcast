/*
   AVCast: Master Codec Registry (Video & Audio)

   dcv_codec.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_codec_internal.h"

#include <ksma_fill.h>
#include <ksma_pcm.h>
#include <stdlib.h>
#ifdef _WIN32
#include <malloc.h>
#endif

#if defined(DCV_HAVE_FFMPEG) && (DCV_ENABLE_ACODEC_MP2 || DCV_ENABLE_ACODEC_AAC)
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
#endif

/* ======================================================================== */
/* Master Codec Tables (only enabled codecs are referenced & linked)        */
/* ======================================================================== */

static const dcv_vcodec_ops_t *const g_vcodecs[] = {
#if DCV_ENABLE_VCODEC_MPEG2
    &dcv_vcodec_mpeg2_ops,
#endif
#if DCV_ENABLE_VCODEC_MPEG1
    &dcv_vcodec_mpeg1_ops,
#endif
#if DCV_ENABLE_VCODEC_MP4
    &dcv_vcodec_mp4_ops,
#endif
#if DCV_ENABLE_VCODEC_VQ
    &dcv_vcodec_vq_ops,
#endif
    NULL
};

static const dcv_acodec_ops_t *const g_acodecs[] = {
#if DCV_ENABLE_ACODEC_WAV
    &dcv_acodec_wav_ops,
#endif
#if DCV_ENABLE_ACODEC_MP2 && defined(DCV_HAVE_FFMPEG)
    &dcv_acodec_mp2_ops,
#endif
#if DCV_ENABLE_ACODEC_AAC && defined(DCV_HAVE_FFMPEG)
    &dcv_acodec_aac_ops,
#endif
    NULL
};

/* ======================================================================== */
/* Shared Helpers                                                           */
/* ======================================================================== */

static uint8_t dcv_ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32u) : c;
}

bool dcv_codec_has_ext(const char *path, const char *ext) {
    size_t plen = 0u, elen = 0u, i;
    if (!path || !ext) return false;
    while (path[plen] != '\0') plen++;
    while (ext[elen] != '\0') elen++;
    if (plen < elen) return false;
    for (i = 0u; i < elen; i++) {
        if (dcv_ascii_lower((uint8_t)path[plen - elen + i]) !=
            dcv_ascii_lower((uint8_t)ext[i])) {
            return false;
        }
    }
    return true;
}

void *dcv_aligned_zalloc32(size_t bytes) {
    void *ptr = NULL;
    if (bytes == 0u) return NULL;
#ifdef _WIN32
    ptr = _aligned_malloc(bytes, 32u);
#else
    if (posix_memalign(&ptr, 32u, bytes) != 0) ptr = NULL;
#endif
    if (ptr) {
        ksma_zero_bytes(ptr, bytes);
    }
    return ptr;
}

void dcv_aligned_free(void *ptr) {
    if (!ptr) return;
#ifdef _WIN32
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

dcv_pcm_ring_t *dcv_pcm_ring_create(size_t pow2_bytes) {
    dcv_pcm_ring_t *r = (dcv_pcm_ring_t *)calloc(1u, sizeof(dcv_pcm_ring_t));
    if (!r) return NULL;
    r->buf = (uint8_t *)malloc(pow2_bytes);
    if (!r->buf) {
        free(r);
        return NULL;
    }
    r->cap = pow2_bytes;
    return r;
}

void dcv_pcm_ring_free(dcv_pcm_ring_t *r) {
    if (!r) return;
    free(r->buf);
    free(r);
}

void dcv_pcm_ring_clear(dcv_pcm_ring_t *r) {
    if (!r) return;
    r->head = r->tail = r->count = 0u;
}

void dcv_pcm_ring_push_i16(dcv_pcm_ring_t *r, const int16_t *lr, uint32_t stereo_frames) {
    if (!r || !lr || stereo_frames == 0u) return;
    ksma_ring_push(r->buf, r->cap, &r->head, &r->tail, &r->count,
                   (const uint8_t *)(const void *)lr, (size_t)stereo_frames * 4u);
}

size_t dcv_pcm_ring_pop(dcv_pcm_ring_t *r, uint8_t *dst, size_t max_bytes) {
    if (!r) return 0u;
    return ksma_ring_pop(r->buf, r->cap, &r->tail, &r->count, dst, max_bytes);
}

void dcv_codec_fill_m2_frame(dcv_vcodec_t *v, const sh4der_mpeg2_dec_t *dec,
                             float pts_sec, dcv_codec_frame_t *out) {
    v->width = out->native_frame.width;
    v->height = out->native_frame.height;
    if (dec->fps > 1.0f) v->fps = dec->fps;
    out->width = out->native_frame.width;
    out->height = out->native_frame.height;
    out->y_stride = out->native_frame.mb_w * 16u;
    out->c_stride = out->native_frame.mb_w * 8u;
    out->y = out->native_frame.y;
    out->cb = out->native_frame.cb;
    out->cr = out->native_frame.cr;
    out->frame_index = out->native_frame.frame_index;
    out->decode_us = out->native_frame.decode_us;
    out->stream_byte_off = out->native_frame.stream_byte_off;
    out->pts_sec = pts_sec;
    out->is_native_m2 = 1u;
    v->frame_index = out->frame_index + 1u;
}

#if defined(DCV_HAVE_FFMPEG) && (DCV_ENABLE_ACODEC_MP2 || DCV_ENABLE_ACODEC_AAC)
void dcv_ff_push_aframe(dcv_pcm_ring_t *ring, const void *avframe_ptr, int16_t *scratch_2048) {
    const AVFrame *af = (const AVFrame *)avframe_ptr;
    const int ns = af->nb_samples;
    const int ch = af->ch_layout.nb_channels;
    int pos = 0;

    if (!ring || !af || !scratch_2048 || ns <= 0 || ch <= 0) return;

    while (pos < ns) {
        int chunk = ns - pos;
        if (chunk > 1024) chunk = 1024;
        if (af->format == AV_SAMPLE_FMT_FLTP) {
            const float *l = (const float *)(const void *)af->data[0];
            const float *r = (ch >= 2 && af->data[1]) ? (const float *)(const void *)af->data[1] : l;
            ksma_pcm_fltp_to_s16(scratch_2048, l + pos, r + pos, (size_t)chunk);
        } else if (af->format == AV_SAMPLE_FMT_S16P) {
            const int16_t *l = (const int16_t *)(const void *)af->data[0];
            const int16_t *r = (ch >= 2 && af->data[1]) ? (const int16_t *)(const void *)af->data[1] : l;
            ksma_pcm_s16p_to_s16(scratch_2048, l + pos, r + pos, (size_t)chunk);
        } else if (af->format == AV_SAMPLE_FMT_S16 && ch == 2) {
            dcv_pcm_ring_push_i16(ring, (const int16_t *)(const void *)af->data[0] + pos * 2,
                                  (uint32_t)chunk);
            pos += chunk;
            continue;
        } else {
            return;
        }
        dcv_pcm_ring_push_i16(ring, scratch_2048, (uint32_t)chunk);
        pos += chunk;
    }
}
#endif

/* ======================================================================== */
/* Master Audio Codec Dispatch                                              */
/* ======================================================================== */

int dcv_acodec_open_file(dcv_acodec_t *a, const char *path) {
    size_t i;
    if (!a || !path || path[0] == '\0') return -1;
    dcv_acodec_close(a);
    for (i = 0u; g_acodecs[i] != NULL; i++) {
        const dcv_acodec_ops_t *ops = g_acodecs[i];
        if (ops->probe_file && ops->open_file && ops->probe_file(path)) {
            a->ops = ops;
            a->id = ops->id;
            if (ops->open_file(a, path) == 0) {
                return 0;
            }
            KSMA_ZERO_OBJECT(a);
            return -1;
        }
    }
    return -1;
}

int dcv_acodec_open_stream(dcv_acodec_t *a, dcv_acodec_id_t id,
                           const dcv_acodec_cfg_t *cfg) {
    size_t i;
    if (!a || !cfg) return -1;
    dcv_acodec_close(a);
    for (i = 0u; g_acodecs[i] != NULL; i++) {
        const dcv_acodec_ops_t *ops = g_acodecs[i];
        if (ops->id == id && ops->open_stream) {
            a->ops = ops;
            a->id = ops->id;
            if (ops->open_stream(a, cfg) == 0) {
                return 0;
            }
            KSMA_ZERO_OBJECT(a);
            return -1;
        }
    }
    return -1;
}

void dcv_acodec_close(dcv_acodec_t *a) {
    if (!a) return;
    if (a->ops && a->ops->close) {
        a->ops->close(a);
    }
    KSMA_ZERO_OBJECT(a);
}

int dcv_acodec_feed(dcv_acodec_t *a, const uint8_t *data, size_t size) {
    if (!a || !a->ops || !a->ops->feed) return -1;
    return a->ops->feed(a, data, size);
}

size_t dcv_acodec_read_pcm(dcv_acodec_t *a, uint8_t *dst, size_t max_bytes) {
    if (!a || !a->ops || !a->ops->read_pcm || !dst || max_bytes == 0u) return 0u;
    return a->ops->read_pcm(a, dst, max_bytes);
}

int dcv_acodec_seek_sec(dcv_acodec_t *a, float target_sec, float duration_sec) {
    if (!a || !a->ops || !a->ops->seek_sec) return -1;
    return a->ops->seek_sec(a, target_sec, duration_sec);
}

void dcv_acodec_flush(dcv_acodec_t *a) {
    if (!a || !a->ops || !a->ops->flush) return;
    a->ops->flush(a);
}

const char *dcv_acodec_name(const dcv_acodec_t *a) {
    return (a && a->ops && a->ops->name) ? a->ops->name : "None";
}

/* ======================================================================== */
/* Progress Heartbeat Callback (watchdog / AICA audio keep-alive)           */
/* ======================================================================== */

static dcv_codec_heartbeat_fn g_hb_fn;
static void                  *g_hb_ctx;

void dcv_codec_set_heartbeat(dcv_codec_heartbeat_fn fn, void *ctx) {
    g_hb_fn = fn;
    g_hb_ctx = ctx;
}

void dcv_codec_heartbeat(void) {
    if (g_hb_fn) {
        g_hb_fn(g_hb_ctx);
    }
}

/* ======================================================================== */
/* Per-Stage Profiling Counters                                             */
/* ======================================================================== */

static dcv_codec_prof_t g_codec_prof;

void dcv_prof_add_io(uint64_t us, size_t bytes) {
    g_codec_prof.io_us += us;
    g_codec_prof.io_bytes += (uint64_t)bytes;
    g_codec_prof.io_calls++;
}

void dcv_prof_add_vdec(uint64_t us) {
    g_codec_prof.vdec_us += us;
    g_codec_prof.vframes++;
}

void dcv_prof_add_adec(uint64_t us) {
    g_codec_prof.adec_us += us;
    g_codec_prof.aframes++;
}

uint64_t dcv_prof_get_io_us(void) {
    return g_codec_prof.io_us;
}

uint64_t dcv_prof_get_adec_us(void) {
    return g_codec_prof.adec_us;
}

void dcv_prof_take(dcv_codec_prof_t *out) {
    if (out) {
        *out = g_codec_prof;
    }
    KSMA_ZERO_OBJECT(&g_codec_prof);
}

/* ======================================================================== */
/* Master Video Codec Dispatch                                              */
/* ======================================================================== */

dcv_vcodec_id_t dcv_vcodec_detect(const char *path) {
    size_t i;
    if (!path) return DCV_VCODEC_NONE;
    for (i = 0u; g_vcodecs[i] != NULL; i++) {
        if (g_vcodecs[i]->probe && g_vcodecs[i]->probe(path)) {
            return g_vcodecs[i]->id;
        }
    }
    return DCV_VCODEC_NONE;
}

int dcv_vcodec_open(dcv_vcodec_t *v, const char *path,
                    uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps) {
    size_t i;
    if (!v || !path) return -1;
    dcv_vcodec_close(v);
    for (i = 0u; g_vcodecs[i] != NULL; i++) {
        const dcv_vcodec_ops_t *ops = g_vcodecs[i];
        if (ops->probe && ops->open && ops->probe(path)) {
            v->ops = ops;
            v->id = ops->id;
            v->width = hint_w;
            v->height = hint_h;
            v->fps = (hint_fps > 0u) ? (float)hint_fps : 25.0f;
            if (ops->open(v, path, hint_w, hint_h, hint_fps) == 0) {
                return 0;
            }
            KSMA_ZERO_OBJECT(v);
            return -1;
        }
    }
    return -1;
}

void dcv_vcodec_close(dcv_vcodec_t *v) {
    if (!v) return;
    if (v->ops && v->ops->close) {
        v->ops->close(v);
    }
    KSMA_ZERO_OBJECT(v);
}

void dcv_vcodec_set_quality(dcv_vcodec_t *v, uint8_t q_level) {
    if (!v) return;
    v->quality = q_level;
    if (v->ops && v->ops->set_quality) {
        v->ops->set_quality(v, q_level);
    }
}

int dcv_vcodec_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out) {
    if (!v || !v->ops || !v->ops->decode_video || !out) return -1;
    KSMA_ZERO_OBJECT(out);
    return v->ops->decode_video(v, out);
}

size_t dcv_vcodec_read_audio_pcm(dcv_vcodec_t *v, uint8_t *dst, size_t max_bytes) {
    if (!v || !v->ops || !v->ops->read_audio_pcm || !v->has_embedded_audio) return 0u;
    return v->ops->read_audio_pcm(v, dst, max_bytes);
}

int dcv_vcodec_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec) {
    if (!v || !v->ops || !v->ops->seek_sec) return -1;
    return v->ops->seek_sec(v, target_sec, duration_sec);
}

const char *dcv_vcodec_name(const dcv_vcodec_t *v) {
    return (v && v->ops && v->ops->name) ? v->ops->name : "None";
}

sh4der_mpeg2_dec_t *dcv_vcodec_get_m2_dec(dcv_vcodec_t *v) {
    if (!v || !v->ops || !v->ops->get_m2_dec) return NULL;
    return v->ops->get_m2_dec(v);
}
