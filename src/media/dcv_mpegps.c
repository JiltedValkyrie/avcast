/*
   AVCast: Native MPEG-1/MPEG-2 Program Stream (.mpg) Demuxer

   dcv_mpegps.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_mpegps.h"
#include "dcv_codec.h"

#include <ksma_fill.h>
#include <ksma_pcm.h>
#include <sh4zam/shz_sh4zam.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

static int ps_refill(dcv_mpegps_t *ps) {
    uint64_t t0 = 0ull;
    if (!ps->fp || ps->eof) return 0;
    dcv_codec_heartbeat();
#ifdef _arch_dreamcast
    t0 = timer_us_gettime64();
#endif
    ps->io_len = fread(ps->io_buf, 1u, sizeof(ps->io_buf), ps->fp);
#ifdef _arch_dreamcast
    dcv_prof_add_io(timer_us_gettime64() - t0, ps->io_len);
#else
    dcv_prof_add_io(0ull, ps->io_len);
    (void)t0;
#endif
    ps->io_pos = 0u;
    if (ps->io_len == 0u) {
        ps->eof = 1u;
        return 0;
    }
    ps->file_pos += (uint64_t)ps->io_len;
    return 1;
}

static int ps_get_u8(dcv_mpegps_t *ps) {
    if (ps->io_pos >= ps->io_len) {
        if (!ps_refill(ps)) return -1;
    }
    return (int)ps->io_buf[ps->io_pos++];
}

static void ps_skip(dcv_mpegps_t *ps, uint32_t n) {
    while (n > 0u) {
        size_t avail = ps->io_len - ps->io_pos;
        if (avail == 0u) {
            if (!ps_refill(ps)) return;
            avail = ps->io_len;
        }
        {
            uint32_t take = (n < avail) ? n : (uint32_t)avail;
            ps->io_pos += take;
            n -= take;
        }
    }
}

static uint32_t ps_read_bytes(dcv_mpegps_t *ps, uint8_t *dst, uint32_t n) {
    uint32_t got = 0u;
    while (got < n) {
        size_t avail = ps->io_len - ps->io_pos;
        if (avail == 0u) {
            if (!ps_refill(ps)) break;
            avail = ps->io_len;
        }
        {
            uint32_t take = ((n - got) < avail) ? (n - got) : (uint32_t)avail;
            if (dst) shz_memcpy(dst + got, ps->io_buf + ps->io_pos, take);
            ps->io_pos += take;
            got += take;
        }
    }
    return got;
}

static void ps_aud_push(dcv_mpegps_t *ps, const uint8_t *src, uint32_t n) {
    size_t head = (size_t)ps->aud_head;
    size_t tail = (size_t)ps->aud_tail;
    size_t count = (size_t)ps->aud_count;
    ksma_ring_push(ps->aud_ring, DCV_PS_AUD_RING_BYTES, &head, &tail, &count, src, (size_t)n);
    ps->aud_head = (uint32_t)head;
    ps->aud_tail = (uint32_t)tail;
    ps->aud_count = (uint32_t)count;
}

static uint64_t ps_parse_pts(dcv_mpegps_t *ps, int first_byte) {
    int b1 = ps_get_u8(ps);
    int b2 = ps_get_u8(ps);
    int b3 = ps_get_u8(ps);
    int b4 = ps_get_u8(ps);
    if (b1 < 0 || b2 < 0 || b3 < 0 || b4 < 0) return 0u;
    return ((((uint64_t)first_byte >> 1) & 0x07u) << 30) |
           ((uint64_t)b1 << 22) |
           (((uint64_t)b2 >> 1) << 15) |
           ((uint64_t)b3 << 7) |
           ((uint64_t)b4 >> 1);
}

static int ps_next_start_code(dcv_mpegps_t *ps) {
    uint32_t zeros = 0u;
    for (;;) {
        int b = ps_get_u8(ps);
        if (b < 0) return -1;
        if (b == 0) {
            zeros++;
        } else if (b == 1 && zeros >= 2u) {
            int code = ps_get_u8(ps);
            return code;
        } else {
            zeros = 0u;
        }
    }
}

static int ps_advance_to_next_pes(dcv_mpegps_t *ps) {
    for (;;) {
        int code = ps_next_start_code(ps);
        if (code < 0) return -1;

        if (code == 0xba) { /* Pack header */
            int b = ps_get_u8(ps);
            if (b < 0) return -1;
            if ((b & 0xc0) == 0x40) {
                /* MPEG-2 pack header: 13 more bytes + stuffing len */
                int st;
                ps_skip(ps, 8u);
                st = ps_get_u8(ps);
                if (st >= 0) ps_skip(ps, (uint32_t)(st & 0x07));
            } else {
                /* MPEG-1 pack header: 7 more bytes */
                ps_skip(ps, 7u);
            }
            continue;
        }
        if (code == 0xb9) { /* Program end */
            ps->eof = 1u;
            return -1;
        }
        if (code == 0xbb || code == 0xbc || code == 0xbd || code == 0xbe || code == 0xbf) {
            int h = ps_get_u8(ps), l = ps_get_u8(ps);
            if (h < 0 || l < 0) return -1;
            ps_skip(ps, (uint32_t)((h << 8) | l));
            continue;
        }
        if ((code >= 0xc0 && code <= 0xdf) || (code >= 0xe0 && code <= 0xef)) {
            int h = ps_get_u8(ps), l = ps_get_u8(ps);
            uint32_t len, hdr_consumed = 0u;
            uint64_t pts = 0u;
            int has_pts = 0;
            int b;

            if (h < 0 || l < 0) return -1;
            len = (uint32_t)((h << 8) | l);
            if (len == 0u) continue;

            /* Skip PES stuffing & parse PTS (handles both MPEG-1 and MPEG-2 PES) */
            b = ps_get_u8(ps);
            if (b < 0) return -1;
            hdr_consumed++;

            if ((b & 0xc0) == 0x80) {
                /* MPEG-2 PES header */
                int flags = ps_get_u8(ps);
                int hlen = ps_get_u8(ps);
                if (flags < 0 || hlen < 0) return -1;
                hdr_consumed += 2u;
                if ((flags & 0x80) && hlen >= 5) {
                    int pb = ps_get_u8(ps);
                    pts = ps_parse_pts(ps, pb);
                    has_pts = 1;
                    if (hlen > 5) ps_skip(ps, (uint32_t)(hlen - 5));
                } else if (hlen > 0) {
                    ps_skip(ps, (uint32_t)hlen);
                }
                hdr_consumed += (uint32_t)hlen;
            } else {
                /* MPEG-1 PES header */
                while (b == 0xff && hdr_consumed < len) {
                    b = ps_get_u8(ps);
                    if (b < 0) return -1;
                    hdr_consumed++;
                }
                if ((b & 0xc0) == 0x40 && hdr_consumed + 2u <= len) {
                    ps_skip(ps, 1u);
                    b = ps_get_u8(ps);
                    hdr_consumed += 2u;
                }
                if ((b & 0xf0) == 0x20 && hdr_consumed + 4u <= len) {
                    pts = ps_parse_pts(ps, b);
                    has_pts = 1;
                    hdr_consumed += 4u;
                } else if ((b & 0xf0) == 0x30 && hdr_consumed + 9u <= len) {
                    pts = ps_parse_pts(ps, b);
                    has_pts = 1;
                    ps_skip(ps, 5u);
                    hdr_consumed += 9u;
                }
            }

            if (hdr_consumed >= len) continue;
            ps->pes_rem = len - hdr_consumed;
            ps->pes_is_video = (uint8_t)(code >= 0xe0 && code <= 0xef);
            ps->pes_is_audio = (uint8_t)(code >= 0xc0 && code <= 0xdf);
            if (has_pts) {
                if (!ps->has_first_pts) {
                    ps->first_pts90 = pts;
                    ps->has_first_pts = 1u;
                }
                if (ps->pes_is_video) ps->last_v_pts90 = pts;
            }
            return 1;
        }
    }
}

int dcv_mpegps_open(dcv_mpegps_t *ps, const char *path) {
    long sz;
    KSMA_ZERO_OBJECT(ps);
    ps->fp = fopen(path, "rb");
    if (!ps->fp) return -1;
    setvbuf(ps->fp, NULL, _IONBF, 0u);
    fseek(ps->fp, 0, SEEK_END);
    sz = ftell(ps->fp);
    fseek(ps->fp, 0, SEEK_SET);
    ps->file_size = (sz > 0) ? (uint64_t)sz : 0u;
    return 0;
}

void dcv_mpegps_close(dcv_mpegps_t *ps) {
    if (!ps) return;
    if (ps->fp) {
        fclose(ps->fp);
        ps->fp = NULL;
    }
    KSMA_ZERO_OBJECT(ps);
}

int dcv_mpegps_seek_byte(dcv_mpegps_t *ps, uint64_t byte_off) {
    if (!ps || !ps->fp) return -1;
    if (ps->file_size > 0u && byte_off >= ps->file_size) byte_off = 0u;
    byte_off &= ~(uint64_t)2047u;
    fseek(ps->fp, (long)byte_off, SEEK_SET);
    ps->file_pos = byte_off;
    ps->io_len = 0u;
    ps->io_pos = 0u;
    ps->pes_rem = 0u;
    ps->pes_is_video = 0u;
    ps->pes_is_audio = 0u;
    ps->aud_head = 0u;
    ps->aud_tail = 0u;
    ps->aud_count = 0u;
    ps->eof = 0u;
    return 0;
}

size_t dcv_mpegps_read_video(void *ctx, uint8_t *dst, size_t max_bytes) {
    dcv_mpegps_t *ps = (dcv_mpegps_t *)ctx;
    size_t got = 0u;
    uint8_t tmp[1024];

    if (!ps || !ps->fp || max_bytes == 0u) return 0u;

    while (got < max_bytes) {
        if (ps->pes_rem == 0u) {
            if (ps_advance_to_next_pes(ps) <= 0) break;
        }
        if (ps->pes_is_video) {
            uint32_t take = (ps->pes_rem < (uint32_t)(max_bytes - got))
                                ? ps->pes_rem
                                : (uint32_t)(max_bytes - got);
            uint32_t n = ps_read_bytes(ps, dst + got, take);
            ps->pes_rem -= n;
            got += n;
            if (n == 0u) break;
        } else if (ps->pes_is_audio) {
            uint32_t take = (ps->pes_rem < (uint32_t)sizeof(tmp))
                                ? ps->pes_rem
                                : (uint32_t)sizeof(tmp);
            uint32_t n = ps_read_bytes(ps, tmp, take);
            ps->pes_rem -= n;
            if (n > 0u && n <= sizeof(tmp)) ps_aud_push(ps, tmp, n);
            if (n == 0u) break;
        } else {
            ps_skip(ps, ps->pes_rem);
            ps->pes_rem = 0u;
        }
    }
    return got;
}

size_t dcv_mpegps_read_audio(dcv_mpegps_t *ps, uint8_t *dst, size_t max_bytes) {
    size_t tail, count, got;
    if (!ps || !dst) return 0u;
    tail = (size_t)ps->aud_tail;
    count = (size_t)ps->aud_count;
    got = ksma_ring_pop(ps->aud_ring, DCV_PS_AUD_RING_BYTES, &tail, &count, dst, max_bytes);
    ps->aud_tail = (uint32_t)tail;
    ps->aud_count = (uint32_t)count;
    return got;
}

float dcv_mpegps_video_pts_sec(const dcv_mpegps_t *ps) {
    if (!ps || !ps->has_first_pts || ps->last_v_pts90 < ps->first_pts90) {
        return 0.0f;
    }
    return (float)(ps->last_v_pts90 - ps->first_pts90) * (1.0f / 90000.0f);
}
