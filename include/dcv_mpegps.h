/*
   AVCast: Native MPEG-1/MPEG-2 Program Stream (.mpg) Demuxer

   dcv_mpegps.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#ifndef DCV_MPEGPS_H
#define DCV_MPEGPS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCV_PS_IO_BUF_BYTES    65536u
#define DCV_PS_AUD_RING_BYTES  131072u

typedef struct dcv_mpegps {
    FILE     *fp;
    uint64_t  file_size;
    uint64_t  file_pos;

    uint8_t   io_buf[DCV_PS_IO_BUF_BYTES] __attribute__((aligned(32)));
    size_t    io_len;
    size_t    io_pos;

    /* Current PES packet remaining bytes for video (0xE0..EF) or audio (0xC0..DF) */
    uint32_t  pes_rem;
    uint8_t   pes_is_video;
    uint8_t   pes_is_audio;
    uint8_t   eof;
    uint8_t   pad;

    /* Latest 90 kHz video PTS seen */
    uint64_t  last_v_pts90;
    uint64_t  first_pts90;
    uint8_t   has_first_pts;

    /* Audio ES ring buffer (fed to MP2 decoder) */
    uint8_t   aud_ring[DCV_PS_AUD_RING_BYTES];
    uint32_t  aud_head;
    uint32_t  aud_tail;
    uint32_t  aud_count;
} dcv_mpegps_t;

int dcv_mpegps_open(dcv_mpegps_t *ps, const char *path);
void dcv_mpegps_close(dcv_mpegps_t *ps);
int dcv_mpegps_seek_byte(dcv_mpegps_t *ps, uint64_t byte_off);
size_t dcv_mpegps_read_video(void *ctx, uint8_t *dst, size_t max_bytes);
size_t dcv_mpegps_read_audio(dcv_mpegps_t *ps, uint8_t *dst, size_t max_bytes);
float dcv_mpegps_video_pts_sec(const dcv_mpegps_t *ps);

#ifdef __cplusplus
}
#endif

#endif /* DCV_MPEGPS_H */
