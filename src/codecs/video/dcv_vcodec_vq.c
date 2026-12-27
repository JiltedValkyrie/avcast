/*
   AVCast: Native Dreamcast PowerVR2 VQ Video Codec (.vqv — VQV1 & VQV2 Tiled)

   dcv_vcodec_vq.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    dcv_vcodec_vq.c
    \brief   Zero-IDCT PowerVR2 Vector-Quantized (.vqv) video decoder plugin.
             Supports both VQV1 (single square VQ texture) and VQV2 (multi-tile
             multi-codebook VQ, e.g. 3x2 256x256 tiles = 1,536 2x2 RGB565 blocks
             per frame with 2.4x less VRAM than a single 1024x1024 texture).
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_VCODEC_VQ

#include <ksma_fill.h>
#include <sh4zam/shz_sh4zam.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

#define VQV_HEADER_BYTES   32u
#define VQV_CODEBOOK_BYTES 2048u
#define VQV_PKT_HDR_BYTES  8u
#define VQV_IO_BUF_BYTES   65536u
#define VQV_MAX_TILES      8u

typedef struct vq_priv {
    FILE     *fp;
    uint64_t  file_size;
    uint32_t  width;
    uint32_t  height;
    uint16_t  tex_dim;
    uint16_t  fps_num;
    uint16_t  fps_den;
    uint8_t   version;     /* 1 = VQV1 single, 2 = VQV2 tiled multi-codebook */
    uint8_t   tiles_x;
    uint8_t   tiles_y;
    uint8_t   tile_count;
    uint32_t  frame_count;
    uint32_t  tile_idx_bytes;
    uint32_t  tile_total_bytes;
    uint32_t  vq_total_bytes;

    /* 32-byte aligned contiguous VQ buffer: tile_count x [2048B CB][tile_idx_bytes]. */
    uint8_t  *vq_buf;
    uint8_t  *pkt_buf;
    size_t    pkt_cap;

    uint8_t   io_buf[VQV_IO_BUF_BYTES] __attribute__((aligned(32)));
    size_t    io_len;
    size_t    io_pos;
    uint64_t  stream_off;
} vq_priv_t;

static inline uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static size_t vq_read_exact(vq_priv_t *p, uint8_t *dst, size_t n) {
    size_t got = 0u;
    while (got < n) {
        size_t avail = p->io_len - p->io_pos;
        if (avail == 0u) {
            uint64_t t0 = 0ull;
            dcv_codec_heartbeat();
#ifdef _arch_dreamcast
            t0 = timer_us_gettime64();
#endif
            p->io_len = fread(p->io_buf, 1u, sizeof(p->io_buf), p->fp);
#ifdef _arch_dreamcast
            dcv_prof_add_io(timer_us_gettime64() - t0, p->io_len);
#else
            dcv_prof_add_io(0ull, p->io_len);
            (void)t0;
#endif
            p->io_pos = 0u;
            if (p->io_len == 0u) break;
            avail = p->io_len;
        }
        {
            const size_t take = ((n - got) < avail) ? (n - got) : avail;
            if (dst) {
                shz_memcpy(dst + got, p->io_buf + p->io_pos, take);
            }
            p->io_pos += take;
            p->stream_off += (uint64_t)take;
            got += take;
        }
    }
    return got;
}

static void vq_apply_delta(uint8_t *idx_dst, uint32_t idx_bytes,
                           const uint8_t *src, const uint8_t *end) {
    uint32_t pos = 0u;
    while ((size_t)(end - src) >= 4u) {
        const uint32_t skip = (uint32_t)rd_u16le(src);
        const uint32_t run  = (uint32_t)rd_u16le(src + 2);
        src += 4;
        if (skip > idx_bytes - pos) break;
        pos += skip;
        if (run > 0u) {
            if ((size_t)(end - src) < run || run > idx_bytes - pos) break;
            shz_memcpy(idx_dst + pos, src, run);
            src += run;
            pos += run;
        }
    }
}

static bool vq_probe(const char *path) {
    return dcv_codec_has_ext(path, ".vqv");
}

static void vq_close(dcv_vcodec_t *v) {
    vq_priv_t *p = (vq_priv_t *)v->priv;
    if (!p) return;
    if (p->fp) {
        fclose(p->fp);
        p->fp = NULL;
    }
    dcv_aligned_free(p->vq_buf);
    free(p->pkt_buf);
    dcv_aligned_free(p);
    v->priv = NULL;
}

static int vq_open(dcv_vcodec_t *v, const char *path,
                   uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps) {
    vq_priv_t *p;
    uint8_t hdr[VQV_HEADER_BYTES];
    long fsz;
    (void)hint_w; (void)hint_h; (void)hint_fps;

    p = (vq_priv_t *)dcv_aligned_zalloc32(sizeof(vq_priv_t));
    if (!p) return -1;

    p->fp = fopen(path, "rb");
    if (!p->fp) {
        dcv_aligned_free(p);
        return -1;
    }
    fseek(p->fp, 0, SEEK_END);
    fsz = ftell(p->fp);
    fseek(p->fp, 0, SEEK_SET);
    p->file_size = (fsz > 0) ? (uint64_t)fsz : 0ull;

    if (vq_read_exact(p, hdr, VQV_HEADER_BYTES) != VQV_HEADER_BYTES ||
        hdr[0] != 'V' || hdr[1] != 'Q' || hdr[2] != 'V' ||
        (hdr[3] != '1' && hdr[3] != '2')) {
        v->priv = p;
        vq_close(v);
        return -1;
    }

    p->version        = (uint8_t)(hdr[3] - '0');
    p->width          = rd_u16le(hdr + 4);
    p->height         = rd_u16le(hdr + 6);
    p->tex_dim        = rd_u16le(hdr + 8);
    p->fps_num        = rd_u16le(hdr + 10);
    p->fps_den        = rd_u16le(hdr + 12);
    p->frame_count    = rd_u32le(hdr + 16);
    p->tile_idx_bytes = rd_u32le(hdr + 20);
    if (p->version == 2u) {
        p->tiles_x = (uint8_t)rd_u16le(hdr + 24);
        p->tiles_y = (uint8_t)rd_u16le(hdr + 26);
    } else {
        p->tiles_x = 1u;
        p->tiles_y = 1u;
    }
    p->tile_count = (uint8_t)(p->tiles_x * p->tiles_y);

    if (p->width == 0u || p->height == 0u ||
        p->tiles_x == 0u || p->tiles_y == 0u || p->tile_count > VQV_MAX_TILES ||
        (p->tex_dim != 256u && p->tex_dim != 512u && p->tex_dim != 1024u) ||
        p->tile_idx_bytes != (uint32_t)((p->tex_dim >> 1) * (p->tex_dim >> 1))) {
        v->priv = p;
        vq_close(v);
        return -1;
    }

    p->tile_total_bytes = VQV_CODEBOOK_BYTES + p->tile_idx_bytes;
    p->vq_total_bytes   = p->tile_total_bytes * (uint32_t)p->tile_count;
    p->vq_buf = (uint8_t *)dcv_aligned_zalloc32(p->vq_total_bytes);
    p->pkt_cap = (size_t)p->vq_total_bytes + 4096u;
    p->pkt_buf = (uint8_t *)malloc(p->pkt_cap);
    if (!p->vq_buf || !p->pkt_buf) {
        v->priv = p;
        vq_close(v);
        return -1;
    }

    v->priv = p;
    v->width = p->width;
    v->height = p->height;
    v->fps = (p->fps_num > 0u && p->fps_den > 0u)
                 ? ((float)p->fps_num / (float)p->fps_den)
                 : 24.0f;
    v->file_size = p->file_size;
    v->has_embedded_audio = 0u;
    return 0;
}

static void vq_set_quality(dcv_vcodec_t *v, uint8_t q_level) {
    (void)v;
    (void)q_level;
}

static int vq_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out) {
    vq_priv_t *p = (vq_priv_t *)v->priv;
    uint8_t phdr[VQV_PKT_HDR_BYTES];
    uint32_t payload_bytes;
    uint8_t frame_type, cb_mask;
    const uint8_t *src, *end;
    uint64_t t0 = 0ull, dt = 0ull;
    uint64_t io0;

    if (!p || !out) return -1;
    if (v->eof) return 0;

    io0 = dcv_prof_get_io_us();
#ifdef _arch_dreamcast
    t0 = timer_us_gettime64();
#endif

    if (vq_read_exact(p, phdr, VQV_PKT_HDR_BYTES) != VQV_PKT_HDR_BYTES) {
        v->eof = 1u;
        return 0;
    }

    payload_bytes = rd_u32le(phdr + 0);
    frame_type    = phdr[4];
    cb_mask       = phdr[5];

    if (payload_bytes > p->pkt_cap) {
        uint8_t *nb = (uint8_t *)realloc(p->pkt_buf, payload_bytes);
        if (!nb) return -1;
        p->pkt_buf = nb;
        p->pkt_cap = payload_bytes;
    }
    if (payload_bytes > 0u &&
        vq_read_exact(p, p->pkt_buf, payload_bytes) != payload_bytes) {
        v->eof = 1u;
        return 0;
    }

    src = p->pkt_buf;
    end = p->pkt_buf + payload_bytes;

    if (p->version == 1u) {
        uint8_t *idx_dst = p->vq_buf + VQV_CODEBOOK_BYTES;
        if (cb_mask) {
            if ((size_t)(end - src) < VQV_CODEBOOK_BYTES) {
                v->eof = 1u;
                return 0;
            }
            shz_memcpy(p->vq_buf, src, VQV_CODEBOOK_BYTES);
            src += VQV_CODEBOOK_BYTES;
        }
        if (frame_type == 0u) {
            const size_t rem = (size_t)(end - src);
            const size_t copy_n = (rem < p->tile_idx_bytes) ? rem : p->tile_idx_bytes;
            if (copy_n > 0u) shz_memcpy(idx_dst, src, copy_n);
        } else {
            vq_apply_delta(idx_dst, p->tile_idx_bytes, src, end);
        }
    } else {
        /* VQV2: per-tile independent 2048B codebook + keyframe/delta indices. */
        uint32_t t;
        for (t = 0u; t < (uint32_t)p->tile_count; t++) {
            uint8_t *tbase = p->vq_buf + (size_t)t * p->tile_total_bytes;
            uint8_t *idx_dst = tbase + VQV_CODEBOOK_BYTES;
            if (cb_mask & (uint8_t)(1u << t)) {
                if ((size_t)(end - src) < VQV_CODEBOOK_BYTES) break;
                shz_memcpy(tbase, src, VQV_CODEBOOK_BYTES);
                src += VQV_CODEBOOK_BYTES;
            }
            if (frame_type == 0u) {
                if ((size_t)(end - src) < p->tile_idx_bytes) break;
                shz_memcpy(idx_dst, src, p->tile_idx_bytes);
                src += p->tile_idx_bytes;
            } else {
                uint32_t dlen;
                if ((size_t)(end - src) < 4u) break;
                dlen = rd_u32le(src);
                src += 4;
                if ((size_t)(end - src) < dlen) break;
                vq_apply_delta(idx_dst, p->tile_idx_bytes, src, src + dlen);
                src += dlen;
            }
        }
    }

#ifdef _arch_dreamcast
    dt = timer_us_gettime64() - t0;
#else
    (void)t0;
#endif
    {
        const uint64_t io_dt = dcv_prof_get_io_us() - io0;
        dcv_prof_add_vdec((dt > io_dt) ? (dt - io_dt) : 0ull);
    }

    KSMA_ZERO_OBJECT(out);
    out->width           = p->width;
    out->height          = p->height;
    out->vq_data         = p->vq_buf;
    out->vq_bytes        = p->vq_total_bytes;
    out->vq_tex_dim      = p->tex_dim;
    out->is_vq           = 1u;
    out->vq_tiles_x      = p->tiles_x;
    out->vq_tiles_y      = p->tiles_y;
    out->frame_index     = v->frame_index++;
    out->decode_us       = (uint32_t)dt;
    out->stream_byte_off = p->stream_off;
    out->pts_sec         = (float)out->frame_index / (v->fps > 1.0f ? v->fps : 24.0f);
    out->pts_us          = (uint64_t)(out->pts_sec * 1000000.0f);
    out->has_pts         = 0u;
    return 1;
}

static size_t vq_read_audio_pcm(dcv_vcodec_t *v, uint8_t *dst, size_t max_bytes) {
    (void)v; (void)dst; (void)max_bytes;
    return 0u;
}

static int vq_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec) {
    vq_priv_t *p = (vq_priv_t *)v->priv;
    const float fps = (v->fps > 1.0f) ? v->fps : 24.0f;
    uint32_t target_frame;
    uint32_t idx = 0u, key_idx = 0u;
    uint64_t key_off = VQV_HEADER_BYTES;
    uint64_t cur_off = VQV_HEADER_BYTES;
    uint8_t phdr[VQV_PKT_HDR_BYTES];
    (void)duration_sec;

    if (!p || !p->fp) return -1;
    if (target_sec < 0.0f) target_sec = 0.0f;
    target_frame = (uint32_t)(target_sec * fps + 0.5f);
    if (p->frame_count > 0u && target_frame >= p->frame_count) {
        target_frame = p->frame_count - 1u;
    }

    fseek(p->fp, (long)VQV_HEADER_BYTES, SEEK_SET);
    while (idx <= target_frame) {
        uint32_t plen;
        if (fread(phdr, 1u, VQV_PKT_HDR_BYTES, p->fp) != VQV_PKT_HDR_BYTES) {
            break;
        }
        plen = rd_u32le(phdr + 0);
        if (phdr[4] == 0u && phdr[5] != 0u) {
            key_off = cur_off;
            key_idx = idx;
        }
        cur_off += (uint64_t)VQV_PKT_HDR_BYTES + (uint64_t)plen;
        if (idx == target_frame) break;
        fseek(p->fp, (long)cur_off, SEEK_SET);
        idx++;
        if ((idx & 63u) == 0u) dcv_codec_heartbeat();
    }

    fseek(p->fp, (long)key_off, SEEK_SET);
    p->io_len = 0u;
    p->io_pos = 0u;
    p->stream_off = key_off;
    v->eof = 0u;
    v->frame_index = key_idx;

    while (v->frame_index < target_frame && !v->eof) {
        dcv_codec_frame_t dummy;
        if (vq_decode_video(v, &dummy) <= 0) break;
    }
    return 0;
}

static sh4der_mpeg2_dec_t *vq_get_m2_dec(dcv_vcodec_t *v) {
    (void)v;
    return NULL;
}

const dcv_vcodec_ops_t dcv_vcodec_vq_ops = {
    .id             = DCV_VCODEC_VQ,
    .name           = "PVR VQ",
    .probe          = vq_probe,
    .open           = vq_open,
    .close          = vq_close,
    .set_quality    = vq_set_quality,
    .decode_video   = vq_decode_video,
    .read_audio_pcm = vq_read_audio_pcm,
    .seek_sec       = vq_seek_sec,
    .get_m2_dec     = vq_get_m2_dec
};

#endif /* DCV_ENABLE_VCODEC_VQ */
