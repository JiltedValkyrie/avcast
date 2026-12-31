/*
   AVCast: Minimal MP4 / MOV Demuxer (avc1 + mp4a)

   dcv_mp4.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

#include "dcv_mp4.h"
#include "../codecs/dcv_codec_internal.h"

#include <ksma_fill.h>
#include <sh4zam/shz_sh4zam.h>
#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

static uint64_t mp4_now_us(void) {
#ifdef _arch_dreamcast
    return timer_us_gettime64();
#else
    return 0ull;
#endif
}

static uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static uint64_t rd_be64(const uint8_t *p) {
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

#define FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

static size_t file_read_cb(void *ctx, uint64_t off, uint8_t *dst, size_t bytes) {
    FILE *const fp = ctx;
    if (off > 0x7fffffffu || fseek(fp, (long)off, SEEK_SET) != 0) return 0u;
    return fread(dst, 1u, bytes, fp);
}

/* All parser and packet reads share the same bounds and short-read handling. */
static int input_read_at(dcv_mp4_t *m, uint64_t off, void *dst, size_t bytes) {
    const uint64_t started = mp4_now_us();
    size_t total = 0u;
    if (off > m->file_size || bytes > m->file_size - off) {
        m->input_error = 1u;
        return -1;
    }
    while (total < bytes) {
        const size_t want = bytes - total;
        const size_t got = m->read_at(m->read_ctx, off + total, (uint8_t *)dst + total, want);
        if (got == 0u || got > want) {
            m->input_error = 1u;
            dcv_prof_add_io(mp4_now_us() - started, total);
            return -1;
        }
        total += got;
        dcv_codec_heartbeat();
    }
    dcv_prof_add_io(mp4_now_us() - started, total);
    return 0;
}

static void track_free(dcv_mp4_track_t *t) {
    free(t->sample_sizes);
    free(t->chunk_offsets);
    free(t->stsc);
    free(t->stts);
    free(t->stss);
    KSMA_ZERO_OBJECT(t);
}

static void track_reset_cursor(dcv_mp4_track_t *t) {
    t->cur_sample    = 0u;
    t->cur_chunk     = 0u;
    t->cur_in_chunk  = 0u;
    t->cur_stsc_idx  = 0u;
    t->cur_byte_off  = (t->chunk_count > 0u) ? t->chunk_offsets[0] : 0ull;
    t->cur_stts_idx  = 0u;
    t->cur_stts_rem  = (t->stts_count > 0u) ? t->stts[0].count : 0u;
    t->cur_pts_ticks = 0ull;
}

static uint32_t track_sample_size(const dcv_mp4_track_t *t, uint32_t idx) {
    if (t->const_sample_size > 0u) return t->const_sample_size;
    if (t->sample_sizes && idx < t->sample_count) return t->sample_sizes[idx];
    return 0u;
}

static void track_advance(dcv_mp4_track_t *t) {
    uint32_t spc = 1u;
    uint32_t sz = track_sample_size(t, t->cur_sample);

    if (t->stts_count > 0u && t->cur_stts_idx < t->stts_count) {
        t->cur_pts_ticks += (uint64_t)t->stts[t->cur_stts_idx].delta;
        if (t->cur_stts_rem > 0u) t->cur_stts_rem--;
        while (t->cur_stts_rem == 0u && (t->cur_stts_idx + 1u) < t->stts_count) {
            t->cur_stts_idx++;
            t->cur_stts_rem = t->stts[t->cur_stts_idx].count;
        }
    }

    t->cur_sample++;
    if (t->cur_sample >= t->sample_count) return;

    if (t->stsc_count > 0u) {
        while ((t->cur_stsc_idx + 1u) < t->stsc_count &&
               (t->cur_chunk + 1u) >= t->stsc[t->cur_stsc_idx + 1u].first_chunk) {
            t->cur_stsc_idx++;
        }
        spc = t->stsc[t->cur_stsc_idx].samples_per_chunk;
        if (spc == 0u) spc = 1u;
    }

    t->cur_in_chunk++;
    if (t->cur_in_chunk < spc) {
        t->cur_byte_off += (uint64_t)sz;
    } else {
        t->cur_chunk++;
        t->cur_in_chunk = 0u;
        if (t->cur_chunk < t->chunk_count) {
            t->cur_byte_off = t->chunk_offsets[t->cur_chunk];
        }
    }
}

static uint64_t track_cur_pts_us(const dcv_mp4_track_t *t) {
    if (t->timescale == 0u) return 0ull;
    return (t->cur_pts_ticks * 1000000ull) / (uint64_t)t->timescale;
}

/* Parse esds box to extract AAC AudioSpecificConfig (tag 0x05). */
static void parse_esds(dcv_mp4_track_t *t, const uint8_t *buf, size_t len) {
    size_t pos = 4u; /* version + flags */
    while (pos + 2u < len) {
        uint8_t tag = buf[pos++];
        uint32_t sz = 0u;
        int k;
        for (k = 0; k < 4 && pos < len; k++) {
            uint8_t b = buf[pos++];
            sz = (sz << 7) | (uint32_t)(b & 0x7fu);
            if ((b & 0x80u) == 0u) break;
        }
        if (tag == 0x03u) {
            /* ES_Descriptor: skip ES_ID(2) + flags(1) + optional fields */
            if (pos + 3u > len) break;
            {
                uint8_t fl = buf[pos + 2u];
                pos += 3u;
                if (fl & 0x80u) pos += 2u;
                if (fl & 0x40u && pos < len) pos += 1u + buf[pos];
                if (fl & 0x20u) pos += 2u;
            }
        } else if (tag == 0x04u) {
            /* DecoderConfigDescriptor: skip 13-byte header, descend to 0x05 */
            pos += 13u;
        } else if (tag == 0x05u) {
            /* DecoderSpecificInfo = AAC AudioSpecificConfig */
            if (sz > DCV_MP4_MAX_EXTRADATA) sz = DCV_MP4_MAX_EXTRADATA;
            if (pos + sz <= len && sz > 0u) {
                shz_memcpy(t->extradata, buf + pos, sz);
                t->extradata_size = sz;
            }
            return;
        } else {
            pos += sz;
        }
    }
}

static void parse_stsd(dcv_mp4_track_t *t, const uint8_t *buf, size_t len) {
    uint32_t entry_sz, fourcc;
    size_t pos;
    if (len < 16u) return;
    /* version(4) + entry_count(4) */
    pos = 8u;
    entry_sz = rd_be32(buf + pos);
    fourcc = rd_be32(buf + pos + 4u);
    if (entry_sz < 16u || entry_sz > len - pos) entry_sz = (uint32_t)(len - pos);

    if (fourcc == FOURCC('a', 'v', 'c', '1') || fourcc == FOURCC('a', 'v', 'c', '3')) {
        size_t sub = pos + 86u; /* VisualSampleEntry header = 86 bytes */
        const size_t entry_end = pos + entry_sz;
        if (pos + 36u <= len) {
            t->width  = rd_be16(buf + pos + 32u);
            t->height = rd_be16(buf + pos + 34u);
        }
        t->kind = DCV_MP4_STREAM_VIDEO;
        while (sub + 8u <= entry_end) {
            uint32_t bsz = rd_be32(buf + sub);
            uint32_t bcc = rd_be32(buf + sub + 4u);
            if (bsz < 8u || bsz > entry_end - sub) break;
            if (bcc == FOURCC('a', 'v', 'c', 'C')) {
                uint32_t pay = bsz - 8u;
                if (pay > DCV_MP4_MAX_EXTRADATA) pay = DCV_MP4_MAX_EXTRADATA;
                shz_memcpy(t->extradata, buf + sub + 8u, pay);
                t->extradata_size = pay;
                break;
            }
            sub += bsz;
        }
    } else if (fourcc == FOURCC('m', 'p', '4', 'a')) {
        size_t sub = pos + 36u; /* AudioSampleEntry v0 = 36 bytes */
        const size_t entry_end = pos + entry_sz;
        if (pos + 36u <= len) {
            uint16_t ver = rd_be16(buf + pos + 16u);
            t->channels    = rd_be16(buf + pos + 24u);
            t->sample_rate = rd_be32(buf + pos + 32u) >> 16;
            if (ver == 1u) sub += 16u;
            else if (ver == 2u) sub += 36u;
        }
        t->kind = DCV_MP4_STREAM_AUDIO;
        while (sub + 8u <= entry_end) {
            uint32_t bsz = rd_be32(buf + sub);
            uint32_t bcc = rd_be32(buf + sub + 4u);
            if (bsz < 8u || bsz > entry_end - sub) break;
            if (bcc == FOURCC('e', 's', 'd', 's')) {
                parse_esds(t, buf + sub + 8u, bsz - 8u);
                break;
            }
            sub += bsz;
        }
    }
}

static int parse_stbl(dcv_mp4_t *m, uint64_t start, uint64_t end, dcv_mp4_track_t *t) {
    uint64_t pos = start;
    while (pos <= end && end - pos >= 8u) {
        uint8_t hdr[16];
        uint64_t bsz, pay_off, pay_len;
        uint32_t bcc;
        dcv_codec_heartbeat();
        if (input_read_at(m, pos, hdr, 8u) != 0) return -1;
        bsz = rd_be32(hdr);
        bcc = rd_be32(hdr + 4u);
        pay_off = pos + 8u;
        if (bsz == 1u && end - pos >= 16u) {
            if (input_read_at(m, pos + 8u, hdr + 8u, 8u) != 0) return -1;
            bsz = rd_be64(hdr + 8u);
            pay_off = pos + 16u;
        } else if (bsz == 0u) {
            bsz = end - pos;
        }
        if (bsz < (pay_off - pos) || bsz > end - pos) break;
        pay_len = pos + bsz - pay_off;

        if (bcc == FOURCC('s', 't', 's', 'd') && pay_len >= 16u && pay_len <= 65536u) {
            uint8_t *tmp = (uint8_t *)malloc((size_t)pay_len);
            if (tmp) {
                if (input_read_at(m, pay_off, tmp, (size_t)pay_len) == 0) {
                    parse_stsd(t, tmp, (size_t)pay_len);
                }
                free(tmp);
            }
        } else if (bcc == FOURCC('s', 't', 't', 's') && pay_len >= 8u) {
            uint8_t h8[8];
            if (input_read_at(m, pay_off, h8, 8u) == 0) {
                uint32_t cnt = rd_be32(h8 + 4u);
                if (cnt > 0u && (uint64_t)cnt * 8u + 8u <= pay_len) {
                    uint8_t *raw = (uint8_t *)malloc((size_t)cnt * 8u);
                    free(t->stts);
                    t->stts_count = 0u;
                    t->stts = (dcv_mp4_stts_entry_t *)malloc((size_t)cnt * sizeof(dcv_mp4_stts_entry_t));
                    if (raw && t->stts &&
                        input_read_at(m, pay_off + 8u, raw, (size_t)cnt * 8u) == 0) {
                        uint32_t i;
                        t->stts_count = cnt;
                        for (i = 0u; i < cnt; i++) {
                            t->stts[i].count = rd_be32(raw + (size_t)i * 8u);
                            t->stts[i].delta = rd_be32(raw + (size_t)i * 8u + 4u);
                        }
                    }
                    free(raw);
                }
            }
        } else if (bcc == FOURCC('s', 't', 's', 'c') && pay_len >= 8u) {
            uint8_t h8[8];
            if (input_read_at(m, pay_off, h8, 8u) == 0) {
                uint32_t cnt = rd_be32(h8 + 4u);
                if (cnt > 0u && (uint64_t)cnt * 12u + 8u <= pay_len) {
                    uint8_t *raw = (uint8_t *)malloc((size_t)cnt * 12u);
                    free(t->stsc);
                    t->stsc_count = 0u;
                    t->stsc = (dcv_mp4_stsc_entry_t *)malloc((size_t)cnt * sizeof(dcv_mp4_stsc_entry_t));
                    if (raw && t->stsc &&
                        input_read_at(m, pay_off + 8u, raw, (size_t)cnt * 12u) == 0) {
                        uint32_t i;
                        t->stsc_count = cnt;
                        for (i = 0u; i < cnt; i++) {
                            t->stsc[i].first_chunk       = rd_be32(raw + (size_t)i * 12u);
                            t->stsc[i].samples_per_chunk = rd_be32(raw + (size_t)i * 12u + 4u);
                            t->stsc[i].sample_desc_idx   = rd_be32(raw + (size_t)i * 12u + 8u);
                        }
                    }
                    free(raw);
                }
            }
        } else if (bcc == FOURCC('s', 't', 's', 'z') && pay_len >= 12u) {
            uint8_t h12[12];
            if (input_read_at(m, pay_off, h12, 12u) == 0) {
                const uint32_t csz = rd_be32(h12 + 4u);
                const uint32_t cnt = rd_be32(h12 + 8u);
                free(t->sample_sizes);
                t->sample_sizes = NULL;
                t->const_sample_size = csz;
                t->sample_count = 0u;
                if (csz > 0u) {
                    t->sample_count = cnt;
                } else if (cnt > 0u && (uint64_t)cnt * 4u + 12u <= pay_len) {
                    uint8_t *raw = (uint8_t *)malloc((size_t)cnt * 4u);
                    t->sample_sizes = (uint32_t *)malloc((size_t)cnt * sizeof(uint32_t));
                    if (raw && t->sample_sizes &&
                        input_read_at(m, pay_off + 12u, raw, (size_t)cnt * 4u) == 0) {
                        uint32_t i;
                        t->sample_count = cnt;
                        for (i = 0u; i < cnt; i++) {
                            t->sample_sizes[i] = rd_be32(raw + (size_t)i * 4u);
                        }
                    } else {
                        free(t->sample_sizes);
                        t->sample_sizes = NULL;
                    }
                    free(raw);
                }
            }
        } else if ((bcc == FOURCC('s', 't', 'c', 'o') || bcc == FOURCC('c', 'o', '6', '4')) &&
                   pay_len >= 8u) {
            uint8_t h8[8];
            const size_t esz = (bcc == FOURCC('c', 'o', '6', '4')) ? 8u : 4u;
            if (input_read_at(m, pay_off, h8, 8u) == 0) {
                uint32_t cnt = rd_be32(h8 + 4u);
                if (cnt > 0u && (uint64_t)cnt * esz + 8u <= pay_len) {
                    uint8_t *raw = (uint8_t *)malloc((size_t)cnt * esz);
                    free(t->chunk_offsets);
                    t->chunk_count = 0u;
                    t->chunk_offsets = (uint64_t *)malloc((size_t)cnt * sizeof(uint64_t));
                    if (raw && t->chunk_offsets &&
                        input_read_at(m, pay_off + 8u, raw, (size_t)cnt * esz) == 0) {
                        uint32_t i;
                        t->chunk_count = cnt;
                        for (i = 0u; i < cnt; i++) {
                            t->chunk_offsets[i] = (esz == 8u)
                                ? rd_be64(raw + (size_t)i * 8u)
                                : (uint64_t)rd_be32(raw + (size_t)i * 4u);
                        }
                    }
                    free(raw);
                }
            }
        } else if (bcc == FOURCC('s', 't', 's', 's') && pay_len >= 8u) {
            uint8_t h8[8];
            if (input_read_at(m, pay_off, h8, 8u) == 0) {
                uint32_t cnt = rd_be32(h8 + 4u);
                if (cnt > 0u && (uint64_t)cnt * 4u + 8u <= pay_len) {
                    uint8_t *raw = (uint8_t *)malloc((size_t)cnt * 4u);
                    free(t->stss);
                    t->stss_count = 0u;
                    t->stss = (uint32_t *)malloc((size_t)cnt * sizeof(uint32_t));
                    if (raw && t->stss &&
                        input_read_at(m, pay_off + 8u, raw, (size_t)cnt * 4u) == 0) {
                        uint32_t i;
                        t->stss_count = cnt;
                        for (i = 0u; i < cnt; i++) {
                            t->stss[i] = rd_be32(raw + (size_t)i * 4u);
                        }
                    }
                    free(raw);
                }
            }
        }
        pos += bsz;
    }
    return 0;
}

static int parse_trak(dcv_mp4_t *m, uint64_t start, uint64_t end, dcv_mp4_track_t *t) {
    uint64_t pos = start;
    while (pos <= end && end - pos >= 8u) {
        uint8_t hdr[16];
        uint64_t bsz, pay_off, pay_len;
        uint32_t bcc;
        if (input_read_at(m, pos, hdr, 8u) != 0) return -1;
        bsz = rd_be32(hdr);
        bcc = rd_be32(hdr + 4u);
        pay_off = pos + 8u;
        if (bsz == 1u && end - pos >= 16u) {
            if (input_read_at(m, pos + 8u, hdr + 8u, 8u) != 0) return -1;
            bsz = rd_be64(hdr + 8u);
            pay_off = pos + 16u;
        } else if (bsz == 0u) {
            bsz = end - pos;
        }
        if (bsz < (pay_off - pos) || bsz > end - pos) break;
        pay_len = pos + bsz - pay_off;

        if (bcc == FOURCC('m', 'd', 'i', 'a') || bcc == FOURCC('m', 'i', 'n', 'f')) {
            parse_trak(m, pay_off, pos + bsz, t);
        } else if (bcc == FOURCC('s', 't', 'b', 'l')) {
            parse_stbl(m, pay_off, pos + bsz, t);
        } else if (bcc == FOURCC('m', 'd', 'h', 'd') && pay_len >= 24u) {
            uint8_t md[32];
            size_t rlen = (pay_len < 32u) ? (size_t)pay_len : 32u;
            if (input_read_at(m, pay_off, md, rlen) == 0) {
                if (md[0] == 1u && rlen >= 32u) {
                    t->timescale = rd_be32(md + 20u);
                    t->duration  = rd_be64(md + 24u);
                } else {
                    t->timescale = rd_be32(md + 12u);
                    t->duration  = (uint64_t)rd_be32(md + 16u);
                }
            }
        }
        pos += bsz;
    }
    return 0;
}

static int parse_moov(dcv_mp4_t *m, uint64_t start, uint64_t end) {
    uint64_t pos = start;
    while (pos <= end && end - pos >= 8u) {
        uint8_t hdr[16];
        uint64_t bsz, pay_off;
        uint32_t bcc;
        if (input_read_at(m, pos, hdr, 8u) != 0) return -1;
        bsz = rd_be32(hdr);
        bcc = rd_be32(hdr + 4u);
        pay_off = pos + 8u;
        if (bsz == 1u && end - pos >= 16u) {
            if (input_read_at(m, pos + 8u, hdr + 8u, 8u) != 0) return -1;
            bsz = rd_be64(hdr + 8u);
            pay_off = pos + 16u;
        } else if (bsz == 0u) {
            bsz = end - pos;
        }
        if (bsz < (pay_off - pos) || bsz > end - pos) break;

        if (bcc == FOURCC('t', 'r', 'a', 'k')) {
            dcv_mp4_track_t tmp;
            KSMA_ZERO_OBJECT(&tmp);
            parse_trak(m, pay_off, pos + bsz, &tmp);
            if (tmp.kind == DCV_MP4_STREAM_VIDEO && tmp.sample_count > 0u &&
                tmp.chunk_count > 0u && !m->video.valid) {
                tmp.valid = 1u;
                track_reset_cursor(&tmp);
                shz_memcpy(&m->video, &tmp, sizeof(tmp));
            } else if (tmp.kind == DCV_MP4_STREAM_AUDIO && tmp.sample_count > 0u &&
                       tmp.chunk_count > 0u && !m->audio.valid) {
                tmp.valid = 1u;
                track_reset_cursor(&tmp);
                shz_memcpy(&m->audio, &tmp, sizeof(tmp));
            } else {
                track_free(&tmp);
            }
        }
        pos += bsz;
    }
    return 0;
}

static int open_input(dcv_mp4_t *m) {
    uint64_t pos = 0ull;

    while (pos <= m->file_size && m->file_size - pos >= 8u) {
        uint8_t hdr[16];
        uint64_t bsz, pay_off;
        uint32_t bcc;
        if (input_read_at(m, pos, hdr, 8u) != 0) break;
        bsz = rd_be32(hdr);
        bcc = rd_be32(hdr + 4u);
        pay_off = pos + 8u;
        if (bsz == 1u && m->file_size - pos >= 16u) {
            if (input_read_at(m, pos + 8u, hdr + 8u, 8u) != 0) break;
            bsz = rd_be64(hdr + 8u);
            pay_off = pos + 16u;
        } else if (bsz == 0u) {
            bsz = m->file_size - pos;
        }
        if (bsz < (pay_off - pos) || bsz > m->file_size - pos) break;

        if (bcc == FOURCC('m', 'o', 'o', 'v')) {
            parse_moov(m, pay_off, pos + bsz);
            break;
        }
        pos += bsz;
    }

    if (!m->video.valid || m->input_error) {
        dcv_mp4_close(m);
        return -1;
    }

    if (m->video.timescale > 0u && m->video.duration > 0u) {
        m->fps = (float)((double)m->video.sample_count * (double)m->video.timescale /
                         (double)m->video.duration);
    } else if (m->video.stts_count > 0u && m->video.stts[0].delta > 0u && m->video.timescale > 0u) {
        m->fps = (float)m->video.timescale / (float)m->video.stts[0].delta;
    } else {
        m->fps = 24.0f;
    }

    m->pkt_cap = 65536u;
    m->pkt_buf = (uint8_t *)malloc(m->pkt_cap);
    if (!m->pkt_buf) {
        dcv_mp4_close(m);
        return -1;
    }
    return 0;
}

int dcv_mp4_open_cb(dcv_mp4_t *m, dcv_mp4_read_at_fn read_at, void *ctx, uint64_t file_size) {
    if (!m || !read_at || file_size <= 16u) return -1;
    KSMA_ZERO_OBJECT(m);
    m->read_at = read_at;
    m->read_ctx = ctx;
    m->file_size = file_size;
    return open_input(m);
}

int dcv_mp4_open(dcv_mp4_t *m, const char *path) {
    long size;
    if (!m || !path) return -1;
    KSMA_ZERO_OBJECT(m);
    m->fp = fopen(path, "rb");
    if (!m->fp) return -1;
    if (fseek(m->fp, 0L, SEEK_END) != 0) {
        dcv_mp4_close(m);
        return -1;
    }
    size = ftell(m->fp);
    if (size <= 16 || fseek(m->fp, 0L, SEEK_SET) != 0) {
        dcv_mp4_close(m);
        return -1;
    }
    m->read_at = file_read_cb;
    m->read_ctx = m->fp;
    m->file_size = (uint64_t)size;
    return open_input(m);
}

void dcv_mp4_close(dcv_mp4_t *m) {
    if (!m) return;
    track_free(&m->video);
    track_free(&m->audio);
    free(m->pkt_buf);
    if (m->fp) fclose(m->fp);
    KSMA_ZERO_OBJECT(m);
}

int dcv_mp4_read_next(dcv_mp4_t *m, dcv_mp4_packet_t *out) {
    dcv_mp4_track_t *sel = NULL;
    uint32_t sz;
    if (!m || !out || !m->read_at) return -1;

    {
        const int v_ok = m->video.valid && (m->video.cur_sample < m->video.sample_count);
        const int a_ok = m->audio.valid && (m->audio.cur_sample < m->audio.sample_count);
        if (!v_ok && !a_ok) return 0;
        if (v_ok && a_ok) {
            sel = (m->video.cur_byte_off <= m->audio.cur_byte_off) ? &m->video : &m->audio;
        } else {
            sel = v_ok ? &m->video : &m->audio;
        }
    }

    sz = track_sample_size(sel, sel->cur_sample);
    if (sz > 0x04000000u) return -1;
    if ((size_t)sz + 16u > m->pkt_cap) {
        size_t ncap = (size_t)sz + 16384u;
        uint8_t *nbuf = (uint8_t *)realloc(m->pkt_buf, ncap);
        if (!nbuf) return -1;
        m->pkt_buf = nbuf;
        m->pkt_cap = ncap;
    }

    dcv_codec_heartbeat();
    if (sz > 0u && input_read_at(m, sel->cur_byte_off, m->pkt_buf, sz) != 0) {
        return -1;
    }
    ksma_zero_bytes(m->pkt_buf + sz, 16u);

    out->stream_kind = sel->kind;
    out->sample_idx  = sel->cur_sample;
    out->size        = sz;
    out->pts_us      = track_cur_pts_us(sel);
    out->file_off    = sel->cur_byte_off;
    out->data        = m->pkt_buf;

    track_advance(sel);
    return 1;
}

int dcv_mp4_read_video(dcv_mp4_t *m, dcv_mp4_packet_t *out) {
    dcv_mp4_track_t *sel;
    uint32_t sz;
    if (!m || !out || !m->read_at) return -1;
    sel = &m->video;
    if (!sel->valid || sel->cur_sample >= sel->sample_count) return 0;

    sz = track_sample_size(sel, sel->cur_sample);
    if (sz > 0x04000000u) return -1;
    if ((size_t)sz + 16u > m->pkt_cap) {
        size_t ncap = (size_t)sz + 16384u;
        uint8_t *nbuf = (uint8_t *)realloc(m->pkt_buf, ncap);
        if (!nbuf) return -1;
        m->pkt_buf = nbuf;
        m->pkt_cap = ncap;
    }

    dcv_codec_heartbeat();
    if (sz > 0u && input_read_at(m, sel->cur_byte_off, m->pkt_buf, sz) != 0) {
        return -1;
    }
    ksma_zero_bytes(m->pkt_buf + sz, 16u);

    out->stream_kind = sel->kind;
    out->sample_idx  = sel->cur_sample;
    out->size        = sz;
    out->pts_us      = track_cur_pts_us(sel);
    out->file_off    = sel->cur_byte_off;
    out->data        = m->pkt_buf;

    track_advance(sel);
    return 1;
}

int dcv_mp4_read_audio(dcv_mp4_t *m, uint8_t *dst, size_t dst_cap, dcv_mp4_packet_t *out) {
    dcv_mp4_track_t *sel;
    uint32_t sz;
    if (!m || !dst || !out || !m->read_at) return -1;
    sel = &m->audio;
    if (!sel->valid || sel->cur_sample >= sel->sample_count) return 0;

    sz = track_sample_size(sel, sel->cur_sample);
    if (sz > dst_cap) {
        /* Skip oversized/corrupt audio packet cleanly. */
        track_advance(sel);
        return -1;
    }
    if (sz > 0u && input_read_at(m, sel->cur_byte_off, dst, sz) != 0) {
        return -1;
    }

    out->stream_kind = sel->kind;
    out->sample_idx  = sel->cur_sample;
    out->size        = sz;
    out->pts_us      = track_cur_pts_us(sel);
    out->file_off    = sel->cur_byte_off;
    out->data        = dst;

    track_advance(sel);
    return 1;
}

int dcv_mp4_seek_sec(dcv_mp4_t *m, float target_sec) {
    uint64_t target_us;
    uint32_t target_v = 0u;
    if (!m || !m->video.valid) return -1;
    if (target_sec < 0.0f) target_sec = 0.0f;
    target_us = (uint64_t)(target_sec * 1000000.0f);

    /* Advance video cursor to find sample at target_us, then snap back to sync sample. */
    track_reset_cursor(&m->video);
    while (m->video.cur_sample + 1u < m->video.sample_count &&
           track_cur_pts_us(&m->video) < target_us) {
        track_advance(&m->video);
    }
    target_v = m->video.cur_sample;
    if (m->video.stss_count > 0u) {
        uint32_t i, best = 0u;
        for (i = 0u; i < m->video.stss_count; i++) {
            uint32_t s0 = (m->video.stss[i] > 0u) ? (m->video.stss[i] - 1u) : 0u;
            if (s0 <= target_v) best = s0;
            else break;
        }
        target_v = best;
    }
    track_reset_cursor(&m->video);
    while (m->video.cur_sample < target_v) {
        track_advance(&m->video);
    }

    if (m->audio.valid) {
        uint64_t v_us = track_cur_pts_us(&m->video);
        track_reset_cursor(&m->audio);
        while (m->audio.cur_sample + 1u < m->audio.sample_count &&
               track_cur_pts_us(&m->audio) < v_us) {
            track_advance(&m->audio);
        }
    }
    return 0;
}
