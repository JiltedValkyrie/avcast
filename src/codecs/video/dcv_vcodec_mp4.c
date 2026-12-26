/*
   AVCast: MP4 / MOV (H.264 + AAC) Video Codec via minimal static FFmpeg

   dcv_vcodec_mp4.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, minimal FFmpeg (mov/h264)
*/

#include "../dcv_codec_internal.h"

#if DCV_ENABLE_VCODEC_MP4 && defined(DCV_HAVE_FFMPEG)

#include <stdio.h>
#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/timer.h>
#endif

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/mathematics.h>

#define MP4_AVIO_BUF_BYTES 65536u

typedef struct mp4_priv {
    FILE            *fp;
    uint8_t         *avio_buf;
    AVIOContext     *avio;
    AVFormatContext *fmt;
    AVCodecContext  *vctx;
    AVPacket        *pkt;
    AVFrame         *vframe;
    int              vidx;
    int              aidx;
    AVRational       v_time_base;
    dcv_acodec_t     acodec;
    uint8_t          has_audio;
    uint8_t          draining;
} mp4_priv_t;

static uint64_t mp4_now_us64(void) {
#ifdef _arch_dreamcast
    return timer_us_gettime64();
#else
    return 0ull;
#endif
}

static int mp4_avio_read(void *opaque, uint8_t *buf, int buf_size) {
    mp4_priv_t *p = (mp4_priv_t *)opaque;
    uint64_t t0;
    size_t n;
    dcv_codec_heartbeat();
    if (!p || !p->fp || buf_size <= 0) return AVERROR_EOF;
    t0 = mp4_now_us64();
    n = fread(buf, 1u, (size_t)buf_size, p->fp);
    dcv_prof_add_io(mp4_now_us64() - t0, n);
    return (n > 0u) ? (int)n : AVERROR_EOF;
}

static int64_t mp4_avio_seek(void *opaque, int64_t offset, int whence) {
    mp4_priv_t *p = (mp4_priv_t *)opaque;
    dcv_codec_heartbeat();
    if (!p || !p->fp) return -1;
    if (whence == AVSEEK_SIZE) {
        long cur = ftell(p->fp);
        long end;
        fseek(p->fp, 0, SEEK_END);
        end = ftell(p->fp);
        fseek(p->fp, cur, SEEK_SET);
        return (int64_t)end;
    }
    if (fseek(p->fp, (long)offset, whence) != 0) return -1;
    return (int64_t)ftell(p->fp);
}

static void mp4_free_priv(mp4_priv_t *p) {
    if (!p) return;
    if (p->has_audio) {
        dcv_acodec_close(&p->acodec);
        p->has_audio = 0u;
    }
    if (p->vctx)   avcodec_free_context(&p->vctx);
    if (p->fmt)    avformat_close_input(&p->fmt);
    if (p->avio) {
        av_freep(&p->avio->buffer);
        avio_context_free(&p->avio);
    }
    if (p->pkt)    av_packet_free(&p->pkt);
    if (p->vframe) av_frame_free(&p->vframe);
    if (p->fp)     fclose(p->fp);
    free(p);
}

static bool mp4_probe(const char *path) {
    return dcv_codec_has_ext(path, ".mp4") || dcv_codec_has_ext(path, ".mov");
}

static int mp4_open(dcv_vcodec_t *v, const char *path,
                    uint32_t hint_w, uint32_t hint_h, uint32_t hint_fps) {
    mp4_priv_t *p = (mp4_priv_t *)calloc(1u, sizeof(mp4_priv_t));
    long sz;
    int i;
    (void)hint_w; (void)hint_h; (void)hint_fps;
    if (!p) return -1;
    p->vidx = -1;
    p->aidx = -1;
    p->fp = fopen(path, "rb");
    if (!p->fp) { free(p); return -1; }
    setvbuf(p->fp, NULL, _IONBF, 0u);
    fseek(p->fp, 0, SEEK_END);
    sz = ftell(p->fp);
    fseek(p->fp, 0, SEEK_SET);
    v->file_size = (sz > 0) ? (uint64_t)sz : 0u;

    p->avio_buf = (uint8_t *)av_malloc(MP4_AVIO_BUF_BYTES);
    p->pkt = av_packet_alloc();
    p->vframe = av_frame_alloc();
    if (!p->avio_buf || !p->pkt || !p->vframe) {
        mp4_free_priv(p);
        return -1;
    }

    p->avio = avio_alloc_context(p->avio_buf, MP4_AVIO_BUF_BYTES, 0,
                                 p, mp4_avio_read, NULL, mp4_avio_seek);
    p->fmt = avformat_alloc_context();
    if (!p->avio || !p->fmt) {
        mp4_free_priv(p);
        return -1;
    }
    p->fmt->pb = p->avio;
    p->fmt->probesize = 65536;
    p->fmt->max_analyze_duration = 500000;
    p->fmt->fps_probe_size = 2;
    p->fmt->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_FAST_SEEK;

    if (avformat_open_input(&p->fmt, NULL, av_find_input_format("mov"), NULL) < 0) {
        mp4_free_priv(p);
        return -1;
    }

    {
        int need_probe = 1;
        for (i = 0; i < (int)p->fmt->nb_streams; i++) {
            AVCodecParameters *par = p->fmt->streams[i]->codecpar;
            if (par->codec_type == AVMEDIA_TYPE_VIDEO &&
                par->codec_id != AV_CODEC_ID_NONE &&
                par->width > 0 && par->height > 0) {
                need_probe = 0;
                break;
            }
        }
        if (need_probe && avformat_find_stream_info(p->fmt, NULL) < 0) {
            mp4_free_priv(p);
            return -1;
        }
    }

    for (i = 0; i < (int)p->fmt->nb_streams; i++) {
        AVCodecParameters *par = p->fmt->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO && p->vidx < 0) p->vidx = i;
        else if (par->codec_type == AVMEDIA_TYPE_AUDIO && p->aidx < 0) p->aidx = i;
    }
    if (p->vidx < 0) {
        mp4_free_priv(p);
        return -1;
    }

    {
        AVStream *vs = p->fmt->streams[p->vidx];
        const AVCodec *vc = avcodec_find_decoder(vs->codecpar->codec_id);
        if (!vc) { mp4_free_priv(p); return -1; }
        p->vctx = avcodec_alloc_context3(vc);
        if (!p->vctx || avcodec_parameters_to_context(p->vctx, vs->codecpar) < 0) {
            mp4_free_priv(p);
            return -1;
        }
        p->vctx->flags2 |= AV_CODEC_FLAG2_FAST;
#ifdef _arch_dreamcast
        p->vctx->skip_loop_filter = AVDISCARD_ALL;
#else
        p->vctx->skip_loop_filter = AVDISCARD_NONREF;
#endif
        if (avcodec_open2(p->vctx, vc, NULL) < 0) {
            mp4_free_priv(p);
            return -1;
        }
        p->v_time_base = vs->time_base;
        v->width = (uint32_t)vs->codecpar->width;
        v->height = (uint32_t)vs->codecpar->height;
        if (vs->avg_frame_rate.num > 0 && vs->avg_frame_rate.den > 0) {
            v->fps = (float)vs->avg_frame_rate.num / (float)vs->avg_frame_rate.den;
        } else if (vs->r_frame_rate.num > 0 && vs->r_frame_rate.den > 0) {
            v->fps = (float)vs->r_frame_rate.num / (float)vs->r_frame_rate.den;
        }
    }

    if (p->aidx >= 0) {
        AVStream *as = p->fmt->streams[p->aidx];
        dcv_acodec_cfg_t acfg;
        acfg.sample_rate = (as->codecpar->sample_rate > 0)
                               ? (uint32_t)as->codecpar->sample_rate
                               : 48000u;
        acfg.channels = 2u;
        acfg.extradata = as->codecpar->extradata;
        acfg.extradata_size = (uint32_t)as->codecpar->extradata_size;
        if (dcv_acodec_open_stream(&p->acodec, DCV_ACODEC_AAC, &acfg) == 0) {
            p->has_audio = 1u;
            v->audio_rate = p->acodec.sample_rate;
            v->audio_ch = p->acodec.channels;
            v->has_embedded_audio = 1u;
        }
    }

    v->priv = p;
    return 0;
}

static void mp4_close(dcv_vcodec_t *v) {
    mp4_free_priv((mp4_priv_t *)v->priv);
    v->priv = NULL;
}

static void mp4_set_quality(dcv_vcodec_t *v, uint8_t q_level) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    if (!p || !p->vctx) return;
    p->vctx->skip_loop_filter = AVDISCARD_ALL;
    if (q_level == SH4DER_MPEG2_Q_HIGH) {
        p->vctx->skip_idct = AVDISCARD_DEFAULT;
        p->vctx->skip_frame = AVDISCARD_DEFAULT;
    } else if (q_level == SH4DER_MPEG2_Q_MED) {
        p->vctx->skip_idct = AVDISCARD_NONREF;
        p->vctx->skip_frame = AVDISCARD_DEFAULT;
    } else if (q_level == SH4DER_MPEG2_Q_FAST) {
        p->vctx->skip_idct = AVDISCARD_BIDIR;
        p->vctx->skip_frame = AVDISCARD_BIDIR;
    } else {
        p->vctx->skip_idct = AVDISCARD_NONREF;
        p->vctx->skip_frame = AVDISCARD_NONREF;
    }
}

static int mp4_decode_video(dcv_vcodec_t *v, dcv_codec_frame_t *out) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    const uint64_t t0 = mp4_now_us64();
    const uint64_t io0 = dcv_prof_get_io_us();
    const uint64_t ad0 = dcv_prof_get_adec_us();
    if (!p) return -1;

    for (;;) {
        int rret;
        dcv_codec_heartbeat();
        rret = avcodec_receive_frame(p->vctx, p->vframe);
        if (rret == 0) {
            const AVFrame *vf = p->vframe;
            const uint64_t total_us = mp4_now_us64() - t0;
            const uint64_t io_dt = dcv_prof_get_io_us() - io0;
            const uint64_t ad_dt = dcv_prof_get_adec_us() - ad0;
            const uint64_t vdec_dt = (total_us > (io_dt + ad_dt)) ? (total_us - io_dt - ad_dt) : 0ull;

            out->width = (uint32_t)vf->width;
            out->height = (uint32_t)vf->height;
            out->y_stride = (uint32_t)vf->linesize[0];
            out->c_stride = (uint32_t)vf->linesize[1];
            out->y = vf->data[0];
            out->cb = vf->data[1];
            out->cr = vf->data[2];
            if (vf->best_effort_timestamp != AV_NOPTS_VALUE &&
                p->v_time_base.den > 0) {
                const AVRational us_tb = { 1, 1000000 };
                int64_t us = av_rescale_q(vf->best_effort_timestamp, p->v_time_base, us_tb);
                out->pts_us = (us > 0) ? (uint64_t)us : 0ull;
                out->has_pts = 1u;
                out->pts_sec = (float)((double)out->pts_us * 1e-6);
            } else {
                out->has_pts = 0u;
                out->pts_us = 0ull;
                out->pts_sec = (float)v->frame_index / (v->fps > 1.0f ? v->fps : 24.0f);
            }
            out->frame_index = v->frame_index++;
            out->decode_us = (uint32_t)vdec_dt;
            out->stream_byte_off = p->fp ? (uint64_t)ftell(p->fp) : 0u;
            out->is_native_m2 = 0u;
            dcv_prof_add_vdec(vdec_dt);
            return 1;
        }
        if (p->draining) {
            v->eof = 1u;
            return 0;
        }
        if (av_read_frame(p->fmt, p->pkt) < 0) {
            p->draining = 1u;
            avcodec_send_packet(p->vctx, NULL);
            continue;
        }
        if (p->pkt->stream_index == p->vidx) {
            avcodec_send_packet(p->vctx, p->pkt);
        } else if (p->pkt->stream_index == p->aidx && p->has_audio) {
            const uint64_t at0 = mp4_now_us64();
            dcv_acodec_feed(&p->acodec, p->pkt->data, (size_t)p->pkt->size);
            dcv_prof_add_adec(mp4_now_us64() - at0);
            if (p->acodec.sample_rate > 0u) {
                v->audio_rate = p->acodec.sample_rate;
            }
        }
        av_packet_unref(p->pkt);
    }
}

static size_t mp4_read_audio_pcm(dcv_vcodec_t *v, uint8_t *dst, size_t max_bytes) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    if (!p || !p->has_audio) return 0u;
    return dcv_acodec_read_pcm(&p->acodec, dst, max_bytes);
}

static int mp4_seek_sec(dcv_vcodec_t *v, float target_sec, float duration_sec) {
    mp4_priv_t *p = (mp4_priv_t *)v->priv;
    int64_t ts;
    (void)duration_sec;
    if (!p) return -1;
    v->eof = 0u;
    p->draining = 0u;
    ts = (int64_t)(target_sec * (float)AV_TIME_BASE);
    av_seek_frame(p->fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
    if (p->vctx) avcodec_flush_buffers(p->vctx);
    if (p->has_audio) dcv_acodec_flush(&p->acodec);
    return 0;
}

const dcv_vcodec_ops_t dcv_vcodec_mp4_ops = {
    .id             = DCV_VCODEC_MP4,
    .name           = "H.264/AAC",
    .probe          = mp4_probe,
    .open           = mp4_open,
    .close          = mp4_close,
    .set_quality    = mp4_set_quality,
    .decode_video   = mp4_decode_video,
    .read_audio_pcm = mp4_read_audio_pcm,
    .seek_sec       = mp4_seek_sec,
    .get_m2_dec     = NULL
};

#endif /* DCV_ENABLE_VCODEC_MP4 && defined(DCV_HAVE_FFMPEG) */
