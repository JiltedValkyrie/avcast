/*
   AVCast: Minimal MP4 / MOV Demuxer (avc1 + mp4a)

   dcv_mp4.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#ifndef DCV_MP4_H
#define DCV_MP4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCV_MP4_MAX_EXTRADATA 512u
#define DCV_MP4_STREAM_VIDEO  1u
#define DCV_MP4_STREAM_AUDIO  2u

typedef struct dcv_mp4_stts_entry {
    uint32_t count;
    uint32_t delta;
} dcv_mp4_stts_entry_t;

typedef struct dcv_mp4_stsc_entry {
    uint32_t first_chunk;
    uint32_t samples_per_chunk;
    uint32_t sample_desc_idx;
} dcv_mp4_stsc_entry_t;

typedef struct dcv_mp4_track {
    uint8_t               valid;
    uint8_t               kind;          /* DCV_MP4_STREAM_VIDEO or _AUDIO */
    uint32_t              timescale;
    uint64_t              duration;
    uint32_t              width;
    uint32_t              height;
    uint32_t              sample_rate;
    uint32_t              channels;

    uint8_t               extradata[DCV_MP4_MAX_EXTRADATA];
    uint32_t              extradata_size;

    uint32_t              sample_count;
    uint32_t              const_sample_size;
    uint32_t             *sample_sizes;  /* NULL if const_sample_size > 0 */

    uint32_t              chunk_count;
    uint64_t             *chunk_offsets;

    uint32_t              stsc_count;
    dcv_mp4_stsc_entry_t *stsc;

    uint32_t              stts_count;
    dcv_mp4_stts_entry_t *stts;

    uint32_t              stss_count;
    uint32_t             *stss;          /* 1-based sync (keyframe) sample numbers */

    /* Streaming cursor (O(1) per sample) */
    uint32_t              cur_sample;
    uint32_t              cur_chunk;       /* 0-based chunk index */
    uint32_t              cur_in_chunk;    /* sample index within cur_chunk */
    uint32_t              cur_stsc_idx;
    uint64_t              cur_byte_off;    /* file offset of cur_sample */
    uint32_t              cur_stts_idx;
    uint32_t              cur_stts_rem;
    uint64_t              cur_pts_ticks;
} dcv_mp4_track_t;

typedef struct dcv_mp4_packet {
    uint8_t  stream_kind;  /* DCV_MP4_STREAM_VIDEO or DCV_MP4_STREAM_AUDIO */
    uint32_t sample_idx;
    uint32_t size;
    uint64_t pts_us;
    uint64_t file_off;
    uint8_t *data;         /* points into demuxer's reusable packet buffer */
} dcv_mp4_packet_t;

/* Read up to bytes at an absolute offset. Short reads are retried until complete.
   Return zero on failure/EOF and never return more than bytes. Destination alignment
   is arbitrary. The caller retains ownership of ctx and any associated file handle. */
typedef size_t (*dcv_mp4_read_at_fn)(void *ctx, uint64_t offset, uint8_t *dst, size_t bytes);

typedef struct dcv_mp4 {
    FILE            *fp;
    uint64_t         file_size;
    dcv_mp4_track_t  video;
    dcv_mp4_track_t  audio;
    uint8_t         *pkt_buf;
    size_t           pkt_cap;
    float            fps;
    dcv_mp4_read_at_fn read_at;
    void             *read_ctx;
    uint8_t           input_error; /* Latched read failure used to reject incomplete metadata. */
} dcv_mp4_t;

int  dcv_mp4_open(dcv_mp4_t *m, const char *path);
/* Open borrowed input using an absolute-offset callback and known byte length.
   Close the previous demuxer before opening again. close() releases demuxer allocations
   but does not close or free the borrowed input. Keep ctx alive through close(). */
int  dcv_mp4_open_cb(dcv_mp4_t *m, dcv_mp4_read_at_fn read_at, void *ctx, uint64_t file_size);
void dcv_mp4_close(dcv_mp4_t *m);

/* Returns 1 on packet read, 0 on EOF, <0 on error. */
int  dcv_mp4_read_next(dcv_mp4_t *m, dcv_mp4_packet_t *out);
int  dcv_mp4_read_video(dcv_mp4_t *m, dcv_mp4_packet_t *out);
int  dcv_mp4_read_audio(dcv_mp4_t *m, uint8_t *dst, size_t dst_cap, dcv_mp4_packet_t *out);

/* Seek video to nearest keyframe <= target_sec, and align audio to same time. */
int  dcv_mp4_seek_sec(dcv_mp4_t *m, float target_sec);

#ifdef __cplusplus
}
#endif

#endif /* DCV_MP4_H */
