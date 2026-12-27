/*
   AVCast: Native Constrained Baseline H.264 Decoder (SH-4 Assembly Accelerated)

   dcv_h264.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#ifndef DCV_H264_H
#define DCV_H264_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCV_H264_MAX_DPB     5u   /* up to 4 reference frames + 1 current */
#define DCV_H264_PAD_Y       24u  /* edge padding for exact branchless 6-tap MC */
#define DCV_H264_PAD_C       12u

typedef struct dcv_h264_frame {
    uint32_t       width;
    uint32_t       height;
    uint32_t       y_stride;
    uint32_t       c_stride;
    const uint8_t *y;
    const uint8_t *cb;
    const uint8_t *cr;
    uint32_t       frame_index;
    uint32_t       decode_us;
} dcv_h264_frame_t;

typedef struct dcv_h264_dec dcv_h264_dec_t;

dcv_h264_dec_t *dcv_h264_create(void);
void            dcv_h264_destroy(dcv_h264_dec_t *dec);
void            dcv_h264_flush(dcv_h264_dec_t *dec);
void            dcv_h264_set_quality(dcv_h264_dec_t *dec, uint8_t q_level);

/* Parse MP4 avcC extradata (SPS + PPS + NAL length size). Returns 0 on OK. */
int  dcv_h264_parse_avcc(dcv_h264_dec_t *dec, const uint8_t *avcc, size_t len);

/* Decode one MP4 access unit (length-prefixed NALs).
   Returns 1 if a frame was produced, 0 if no picture NAL, <0 on error. */
int  dcv_h264_decode_au(dcv_h264_dec_t *dec, const uint8_t *au, size_t len,
                        dcv_h264_frame_t *out);

uint32_t dcv_h264_width(const dcv_h264_dec_t *dec);
uint32_t dcv_h264_height(const dcv_h264_dec_t *dec);

#ifdef __cplusplus
}
#endif

#endif /* DCV_H264_H */
