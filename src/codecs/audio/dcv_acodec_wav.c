/*
   AVCast: WAV PCM16 Sidecar Audio Codec (.wav)

   dcv_acodec_wav.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_ACODEC_WAV

#include <sh4zam/shz_sh4zam.h>
#include <stdio.h>
#include <stdlib.h>

#define WAV_CACHE_BYTES 65536u /* 64 KB read-ahead cache (allocated on open only) */

typedef struct wav_priv {
    FILE     *fp;
    uint32_t  data_off;
    uint32_t  data_size;
    uint32_t  bytes_left;
    uint8_t  *cache;
    size_t    cache_pos;
    size_t    cache_len;
} wav_priv_t;

static uint32_t wav_read_u32_le(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* Extensible PCM keeps the same sample layout but carries its PCM GUID after fmt fields. */
static bool wav_pcm16_format(FILE *fp, const uint8_t *fmt, uint32_t bytes,
                            uint32_t *consumed) {
    if (fmt[14] != 16u || fmt[15] != 0u) return false;
    *consumed = 16u;
    if (fmt[0] == 1u && fmt[1] == 0u) return true;
    if (fmt[0] == 0xfeu && fmt[1] == 0xffu && bytes >= 40u) {
        uint8_t extra[24];
        if (fread(extra, 1u, sizeof(extra), fp) != sizeof(extra)) return false;
        const uint32_t extension = (uint32_t)extra[0] | ((uint32_t)extra[1] << 8u);
        const uint32_t valid_bits = (uint32_t)extra[2] | ((uint32_t)extra[3] << 8u);
        *consumed = 40u;
        return extension >= 22u && extension <= bytes - 18u && valid_bits <= 16u
               && wav_read_u32_le(extra + 8u) == 1u
               && wav_read_u32_le(extra + 12u) == 0x00100000u
               && wav_read_u32_le(extra + 16u) == 0xaa000080u
               && wav_read_u32_le(extra + 20u) == 0x719b3800u;
    }
    return false;
}

static bool wav_probe_file(const char *path) {
    return dcv_codec_has_ext(path, ".wav");
}

static void wav_close(dcv_acodec_t *a) {
    wav_priv_t *p = (wav_priv_t *)a->priv;
    if (!p) return;
    if (p->fp) fclose(p->fp);
    free(p->cache);
    free(p);
    a->priv = NULL;
}

static int wav_open_file(dcv_acodec_t *a, const char *path) {
    wav_priv_t *p;
    uint8_t hdr[12];
    int found_fmt = 0, found_data = 0;

    p = (wav_priv_t *)calloc(1u, sizeof(wav_priv_t));
    if (!p) return -1;
    p->fp = fopen(path, "rb");
    if (!p->fp) {
        free(p);
        return -1;
    }
    setvbuf(p->fp, NULL, _IONBF, 0u);
    if (fread(hdr, 1u, 12u, p->fp) != 12u ||
        hdr[0] != 'R' || hdr[1] != 'I' || hdr[2] != 'F' || hdr[3] != 'F' ||
        hdr[8] != 'W' || hdr[9] != 'A' || hdr[10] != 'V' || hdr[11] != 'E') {
        fclose(p->fp);
        free(p);
        return -1;
    }

    for (;;) {
        uint8_t chdr[8];
        uint32_t csz;
        if (fread(chdr, 1u, 8u, p->fp) != 8u) break;
        csz = wav_read_u32_le(chdr + 4);
        if (chdr[0] == 'f' && chdr[1] == 'm' && chdr[2] == 't' && chdr[3] == ' ') {
            uint8_t fbuf[16];
            if (csz < 16u || fread(fbuf, 1u, 16u, p->fp) != 16u) {
                fclose(p->fp);
                free(p);
                return -1;
            }
            a->channels = (uint32_t)fbuf[2] | ((uint32_t)fbuf[3] << 8);
            a->sample_rate = wav_read_u32_le(fbuf + 4);
            uint32_t format_bytes = 0u;
            /* read_pcm emits PCM16 only. Compressed and float WAVE require other backends. */
            if (!wav_pcm16_format(p->fp, fbuf, csz, &format_bytes)
                || a->channels == 0u || a->channels > 2u
                || ((uint32_t)fbuf[12] | ((uint32_t)fbuf[13] << 8)) != a->channels * 2u) {
                fclose(p->fp);
                free(p);
                return -1;
            }
            if (csz > format_bytes) {
                fseek(p->fp, (long)((csz - format_bytes + 1u) & ~1u), SEEK_CUR);
            }
            found_fmt = 1;
        } else if (chdr[0] == 'd' && chdr[1] == 'a' && chdr[2] == 't' && chdr[3] == 'a') {
            long pos = ftell(p->fp);
            p->data_off = (pos > 0) ? (uint32_t)pos : 44u;
            p->data_size = csz;
            found_data = 1;
            break;
        } else {
            fseek(p->fp, (long)((csz + 1u) & ~1u), SEEK_CUR);
        }
    }

    if (!found_fmt || !found_data || a->channels == 0u || a->sample_rate == 0u) {
        fclose(p->fp);
        free(p);
        return -1;
    }

    p->cache = (uint8_t *)malloc(WAV_CACHE_BYTES);
    if (!p->cache) {
        fclose(p->fp);
        free(p);
        return -1;
    }
    p->bytes_left = p->data_size;
    a->data_bytes = p->data_size;
    a->priv = p;
    return 0;
}

static size_t wav_read_pcm(dcv_acodec_t *a, uint8_t *dst, size_t max_bytes) {
    wav_priv_t *p = (wav_priv_t *)a->priv;
    size_t got = 0u;
    if (!p || !p->fp || !p->cache) return 0u;

    while (got < max_bytes) {
        size_t avail = p->cache_len - p->cache_pos;
        if (avail == 0u) {
            size_t to_read = WAV_CACHE_BYTES;
            if (p->bytes_left == 0u) {
                a->eof = 1u;
                break;
            }
            if ((uint32_t)to_read > p->bytes_left) {
                to_read = (size_t)p->bytes_left;
            }
            p->cache_len = fread(p->cache, 1u, to_read, p->fp);
            p->cache_pos = 0u;
            if (p->cache_len == 0u) {
                p->bytes_left = 0u;
                a->eof = 1u;
                break;
            }
            p->bytes_left -= (uint32_t)p->cache_len;
            avail = p->cache_len;
        }
        {
            size_t chunk = max_bytes - got;
            if (chunk > avail) chunk = avail;
            shz_memcpy(dst + got, p->cache + p->cache_pos, chunk);
            p->cache_pos += chunk;
            got += chunk;
        }
    }
    return got;
}

static int wav_seek_sec(dcv_acodec_t *a, float target_sec, float duration_sec) {
    wav_priv_t *p = (wav_priv_t *)a->priv;
    float ratio = 0.0f;
    uint32_t off;
    if (!p || !p->fp || p->data_size == 0u) return -1;
    if (duration_sec > 0.0f) {
        ratio = shz_clampf(target_sec * shz_invf_fsrra(duration_sec), 0.0f, 1.0f);
    }
    off = (uint32_t)(ratio * (float)p->data_size) & ~3u;
    fseek(p->fp, (long)(p->data_off + off), SEEK_SET);
    p->cache_pos = 0u;
    p->cache_len = 0u;
    p->bytes_left = (off < p->data_size) ? (p->data_size - off) : 0u;
    a->eof = 0u;
    return 0;
}

static void wav_flush(dcv_acodec_t *a) {
    wav_priv_t *p = (wav_priv_t *)a->priv;
    if (!p) return;
    p->cache_pos = 0u;
    p->cache_len = 0u;
}

const dcv_acodec_ops_t dcv_acodec_wav_ops = {
    .id          = DCV_ACODEC_WAV,
    .name        = "WAV PCM16",
    .probe_file  = wav_probe_file,
    .open_file   = wav_open_file,
    .open_stream = NULL,
    .close       = wav_close,
    .feed        = NULL,
    .read_pcm    = wav_read_pcm,
    .seek_sec    = wav_seek_sec,
    .flush       = wav_flush
};

#endif /* DCV_ENABLE_ACODEC_WAV */
