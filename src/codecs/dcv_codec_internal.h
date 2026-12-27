/*
   AVCast: Internal helpers shared by individual codec modules.

   dcv_codec_internal.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
*/

#ifndef DCV_CODEC_INTERNAL_H
#define DCV_CODEC_INTERNAL_H

#include "dcv_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Case-insensitive ASCII file extension check (e.g. ext=".mp4"). */
bool dcv_codec_has_ext(const char *path, const char *ext);

/* 32-byte aligned zeroed heap allocation for SH-4/SQ/SIMD codec state. */
void *dcv_aligned_zalloc32(size_t bytes);
void  dcv_aligned_free(void *ptr);

/* Dynamically allocated power-of-two stereo i16 PCM ring buffer. */
typedef struct dcv_pcm_ring {
    uint8_t *buf;
    size_t   cap;
    size_t   head;
    size_t   tail;
    size_t   count;
} dcv_pcm_ring_t;

dcv_pcm_ring_t *dcv_pcm_ring_create(size_t pow2_bytes);
void   dcv_pcm_ring_free(dcv_pcm_ring_t *r);
void   dcv_pcm_ring_clear(dcv_pcm_ring_t *r);
void   dcv_pcm_ring_push_i16(dcv_pcm_ring_t *r, const int16_t *lr, uint32_t stereo_frames);
size_t dcv_pcm_ring_pop(dcv_pcm_ring_t *r, uint8_t *dst, size_t max_bytes);

#if defined(DCV_HAVE_FFMPEG) && (DCV_ENABLE_ACODEC_MP2 || DCV_ENABLE_ACODEC_AAC)
/* Convert FFmpeg AVFrame (FLTP, S16P, or interleaved S16 stereo) into PCM ring. */
void dcv_ff_push_aframe(dcv_pcm_ring_t *ring, const void *avframe_ptr, int16_t *scratch_2048);
#endif

/** \brief Populate a generic dcv_codec_frame_t from a decoded native MPEG-1/2 frame. */
void dcv_codec_fill_m2_frame(dcv_vcodec_t *v, const sh4der_mpeg2_dec_t *dec,
                             float pts_sec, dcv_codec_frame_t *out);

/* Enabled video codec descriptors (linked only when enabled). */
#if DCV_ENABLE_VCODEC_MPEG2
extern const dcv_vcodec_ops_t dcv_vcodec_mpeg2_ops;
#endif
#if DCV_ENABLE_VCODEC_MPEG1
extern const dcv_vcodec_ops_t dcv_vcodec_mpeg1_ops;
#endif
#if DCV_ENABLE_VCODEC_MP4
extern const dcv_vcodec_ops_t dcv_vcodec_mp4_ops;
#endif
#if DCV_ENABLE_VCODEC_VQ
extern const dcv_vcodec_ops_t dcv_vcodec_vq_ops;
#endif

/* Enabled audio codec descriptors (linked only when enabled). */
#if DCV_ENABLE_ACODEC_WAV
extern const dcv_acodec_ops_t dcv_acodec_wav_ops;
#endif
#if DCV_ENABLE_ACODEC_MP2 && defined(DCV_HAVE_FFMPEG)
extern const dcv_acodec_ops_t dcv_acodec_mp2_ops;
#endif
#if DCV_ENABLE_ACODEC_AAC && defined(DCV_HAVE_FFMPEG)
extern const dcv_acodec_ops_t dcv_acodec_aac_ops;
#endif

#ifdef __cplusplus
}
#endif

#endif /* DCV_CODEC_INTERNAL_H */
