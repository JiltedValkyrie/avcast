/*
   AVCast: Master Video & Audio Codec Registry

   dcv_codec.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    dcv_codec.h
    \brief   Single master entry point for AVCast video and audio codecs.
             Each codec lives in its own file under src/codecs/video/ or
             src/codecs/audio/ and can be individually enabled or disabled at
             compile time to keep Dreamcast resident RAM minimal.

             Feature flags (override with -D...=0 or -D...=1):
               DCV_ENABLE_VCODEC_MPEG2  (default 1)
               DCV_ENABLE_VCODEC_MPEG1  (default 1)
               DCV_ENABLE_VCODEC_MP4    (default 1 if DCV_HAVE_FFMPEG else 0)
               DCV_ENABLE_ACODEC_WAV    (default 1)
               DCV_ENABLE_ACODEC_MP2    (default 1 if DCV_HAVE_FFMPEG else 0)
               DCV_ENABLE_ACODEC_AAC    (default 1 if DCV_HAVE_FFMPEG else 0)
*/

#ifndef DCV_CODEC_H
#define DCV_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sh4der_mpeg2.h"

#ifndef DCV_ENABLE_VCODEC_MPEG2
#define DCV_ENABLE_VCODEC_MPEG2 1
#endif
#ifndef DCV_ENABLE_VCODEC_MPEG1
#define DCV_ENABLE_VCODEC_MPEG1 1
#endif
#ifndef DCV_ENABLE_VCODEC_MP4
#ifdef DCV_HAVE_FFMPEG
#define DCV_ENABLE_VCODEC_MP4 1
#else
#define DCV_ENABLE_VCODEC_MP4 0
#endif
#endif
#ifndef DCV_ENABLE_VCODEC_VQ
#define DCV_ENABLE_VCODEC_VQ 1
#endif

#ifndef DCV_ENABLE_ACODEC_WAV
#define DCV_ENABLE_ACODEC_WAV 1
#endif
#ifndef DCV_ENABLE_ACODEC_MP2
#ifdef DCV_HAVE_FFMPEG
#define DCV_ENABLE_ACODEC_MP2 1
#else
#define DCV_ENABLE_ACODEC_MP2 0
#endif
#endif
#ifndef DCV_ENABLE_ACODEC_AAC
#ifdef DCV_HAVE_FFMPEG
#define DCV_ENABLE_ACODEC_AAC 1
#else
#define DCV_ENABLE_ACODEC_AAC 0
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ======================================================================== */
/* Audio Codec Interface                                                    */
/* ======================================================================== */

typedef enum dcv_acodec_id {
    DCV_ACODEC_NONE = 0,
    DCV_ACODEC_WAV  = 1,
    DCV_ACODEC_MP2  = 2,
    DCV_ACODEC_AAC  = 3
} dcv_acodec_id_t;

typedef struct dcv_acodec_cfg {
    uint32_t       sample_rate;
    uint32_t       channels;
    const uint8_t *extradata;
    uint32_t       extradata_size;
} dcv_acodec_cfg_t;

struct dcv_acodec;

typedef struct dcv_acodec_ops {
    dcv_acodec_id_t id;
    const char     *name;
    bool   (*probe_file)(const char *path);
    int    (*open_file)(struct dcv_acodec *a, const char *path);
    int    (*open_stream)(struct dcv_acodec *a, const dcv_acodec_cfg_t *cfg);
    void   (*close)(struct dcv_acodec *a);
    int    (*feed)(struct dcv_acodec *a, const uint8_t *data, size_t size);
    size_t (*read_pcm)(struct dcv_acodec *a, uint8_t *dst, size_t max_bytes);
    int    (*seek_sec)(struct dcv_acodec *a, float target_sec, float duration_sec);
    void   (*flush)(struct dcv_acodec *a);
} dcv_acodec_ops_t;

typedef struct dcv_acodec {
    const dcv_acodec_ops_t *ops;
    dcv_acodec_id_t         id;
    uint32_t                sample_rate;
    uint32_t                channels;
    uint32_t                data_bytes;
    uint8_t                 eof;
    uint8_t                 pad[3];
    void                   *priv;
} dcv_acodec_t;

int    dcv_acodec_open_file(dcv_acodec_t *a, const char *path);
int    dcv_acodec_open_stream(dcv_acodec_t *a, dcv_acodec_id_t id,
                              const dcv_acodec_cfg_t *cfg);
void   dcv_acodec_close(dcv_acodec_t *a);
int    dcv_acodec_feed(dcv_acodec_t *a, const uint8_t *data, size_t size);
size_t dcv_acodec_read_pcm(dcv_acodec_t *a, uint8_t *dst, size_t max_bytes);
int    dcv_acodec_seek_sec(dcv_acodec_t *a, float target_sec, float duration_sec);
void   dcv_acodec_flush(dcv_acodec_t *a);
const char *dcv_acodec_name(const dcv_acodec_t *a);

/* ======================================================================== */
/* Video Codec Interface                                                    */
/* ======================================================================== */

typedef enum dcv_vcodec_id {
    DCV_VCODEC_NONE  = 0,
    DCV_VCODEC_MPEG2 = 1,
    DCV_VCODEC_MPEG1 = 2,
    DCV_VCODEC_MP4   = 3,
    DCV_VCODEC_VQ    = 4
} dcv_vcodec_id_t;

typedef struct dcv_codec_frame {
    uint32_t       width;
    uint32_t       height;
    uint32_t       y_stride;
    uint32_t       c_stride;
    const uint8_t *y;
    const uint8_t *cb;
    const uint8_t *cr;
    const uint8_t *vq_data;
    uint32_t       vq_bytes;
    uint16_t       vq_tex_dim;
    uint8_t        is_vq;
    uint8_t        vq_tiles_x;
    uint8_t        vq_tiles_y;
    uint8_t        pad_vq[3];
    float          pts_sec;
    uint64_t       pts_us;
    uint8_t        has_pts;
    uint8_t        pad_pts[7];
    uint32_t       frame_index;
    uint32_t       decode_us;
    uint64_t       stream_byte_off;
    uint8_t        is_native_m2;
    uint8_t        pad[3];
    sh4der_mpeg2_frame_t native_frame;
} dcv_codec_frame_t;

typedef struct dcv_codec_prof {
    uint64_t io_us;
    uint64_t io_bytes;
    uint64_t vdec_us;
    uint64_t adec_us;
    uint32_t io_calls;
    uint32_t vframes;
    uint32_t aframes;
} dcv_codec_prof_t;

void     dcv_prof_add_io(uint64_t us, size_t bytes);
void     dcv_prof_add_vdec(uint64_t us);
void     dcv_prof_add_adec(uint64_t us);
uint64_t dcv_prof_get_io_us(void);
uint64_t dcv_prof_get_adec_us(void);
void     dcv_prof_take(dcv_codec_prof_t *out);

struct dcv_vcodec;

typedef struct dcv_vcodec_ops {
    dcv_vcodec_id_t id;
    const char     *name;
    bool   (*probe)(const char *path);
    int    (*open)(struct dcv_vcodec *v, const char *path,
                   uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps);
    void   (*close)(struct dcv_vcodec *v);
    void   (*set_quality)(struct dcv_vcodec *v, uint8_t q_level);
    int    (*decode_video)(struct dcv_vcodec *v, dcv_codec_frame_t *out);
    size_t (*read_audio_pcm)(struct dcv_vcodec *v, uint8_t *dst, size_t max_bytes);
    int    (*seek_sec)(struct dcv_vcodec *v, float target_sec, float duration_sec);
    sh4der_mpeg2_dec_t *(*get_m2_dec)(struct dcv_vcodec *v);
} dcv_vcodec_ops_t;

typedef struct dcv_vcodec {
    const dcv_vcodec_ops_t *ops;
    dcv_vcodec_id_t         id;
    uint32_t                width;
    uint32_t                height;
    float                   fps;
    uint32_t                audio_rate;
    uint32_t                audio_ch;
    uint64_t                file_size;
    uint32_t                frame_index;
    uint8_t                 eof;
    uint8_t                 has_embedded_audio;
    uint8_t                 quality;
    uint8_t                 pad;
    void                   *priv;
} dcv_vcodec_t;

/** \brief Optional progress callback invoked during long reads/decodes
    (e.g. Dreamcast fault-catcher watchdog beat + AICA audio poll). */
typedef void (*dcv_codec_heartbeat_fn)(void *ctx);

/** \brief Register or clear the global codec progress heartbeat callback. */
void dcv_codec_set_heartbeat(dcv_codec_heartbeat_fn fn, void *ctx);

/** \brief Invoke the registered codec progress heartbeat callback if set. */
void dcv_codec_heartbeat(void);

dcv_vcodec_id_t dcv_vcodec_detect(const char *path);
int    dcv_vcodec_open(dcv_vcodec_t *v, const char *path,
                       uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps);
void   dcv_vcodec_close(dcv_vcodec_t *v);
void   dcv_vcodec_set_quality(dcv_vcodec_t *v, uint8_t q_level);
int    dcv_vcodec_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out);
size_t dcv_vcodec_read_audio_pcm(dcv_vcodec_t *v, uint8_t *dst, size_t max_bytes);
int    dcv_vcodec_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec);
const char *dcv_vcodec_name(const dcv_vcodec_t *v);
sh4der_mpeg2_dec_t *dcv_vcodec_get_m2_dec(dcv_vcodec_t *v);

#ifdef __cplusplus
}
#endif

#endif /* DCV_CODEC_H */
