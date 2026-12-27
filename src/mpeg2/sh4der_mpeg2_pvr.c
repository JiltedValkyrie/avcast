/*
   SH4DER-PVR: sh4der_mpeg2 - SH-4 / PVR2 Video Delivery Backend

   sh4der_mpeg2_pvr.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    sh4der_mpeg2_pvr.c
    \brief   Dreamcast PowerVR2 backend for AVCast video delivery.
             Streams planar YUV420 through Holly's PVR_TA_YUV_CONV hardware
             converter using shz_sq_memcpy32() (with sq_lock/sq_unlock) into a
             multi-slot X32_STRIDE VRAM YUV422 ring, drawn as a single OP_POLY
             quad (4 vertices) with optional viewport-scoped ACC2 post pass.
             Never uses PVR-DMA/CH0, sq_cpy, or pvr_prim.
*/

#include "sh4der_mpeg2.h"

#ifdef _arch_dreamcast

#include <kos.h>
#include <dc/asic.h>
#include <dc/sq.h>
#include <arch/irq.h>
#include <arch/timer.h>
#include <stdio.h>
#include <stdlib.h>

#include "sh4der_pvrx.h"

/* Hardware YUV converter and scene render-done ownership tracking. */
static asic_evt_handler_entry_t g_yuv_prev_hdl;
static volatile uint32_t        g_yuv_done_seq;
static int                      g_yuv_hooked;

static asic_evt_handler_entry_t g_rd_prev_hdl;
static volatile uint32_t        g_scene_done_seq;
static volatile uint32_t        g_scene_submitted_seq;
static int                      g_rd_hooked;

static void pvr_yuv_done_isr(uint32_t code, void *data) {
    (void)data;
    if (g_yuv_prev_hdl.hdl) {
        g_yuv_prev_hdl.hdl(code, g_yuv_prev_hdl.data);
    }
    g_yuv_done_seq++;
}

static void pvr_render_done_isr(uint32_t code, void *data) {
    (void)data;
    if (g_rd_prev_hdl.hdl) {
        g_rd_prev_hdl.hdl(code, g_rd_prev_hdl.data);
    }
    if (++g_scene_done_seq == 0u) {
        g_scene_done_seq = 1u;
    }
}

static void pvr_on_scene_finish(void) {
    if (++g_scene_submitted_seq == 0u) {
        g_scene_submitted_seq = 1u;
    }
}

static inline uint32_t pvr_cur_scene_id(void) {
    uint32_t s = g_scene_submitted_seq + 1u;
    return (s == 0u) ? 1u : s;
}

static void pvr_wait_yuv_done(sh4der_mpeg2_pvr_t *p) {
    uint64_t t0;
    if (!p->yuv_in_flight) {
        return;
    }
    if ((int32_t)(g_yuv_done_seq - p->yuv_submit_seq) >= 0) {
        p->yuv_in_flight = 0u;
        p->yuv_slot = 0xffu;
        return;
    }
    t0 = timer_us_gettime64();
    while ((int32_t)(g_yuv_done_seq - p->yuv_submit_seq) < 0) {
        if ((timer_us_gettime64() - t0) > 50000ull) {
            p->prof_yuv_timeouts++;
            break;
        }
    }
    p->prof_yuv_wait_us += (timer_us_gettime64() - t0);
    p->yuv_in_flight = 0u;
    p->yuv_slot = 0xffu;
}

static inline int pvr_scene_pending(uint32_t scene_id) {
    return (scene_id != 0u) && ((int32_t)(g_scene_done_seq - scene_id) < 0);
}

static void pvr_wait_scene_done(sh4der_mpeg2_pvr_t *p, uint32_t target_scene) {
    uint64_t t0;
    if (!pvr_scene_pending(target_scene)) {
        return;
    }
    t0 = timer_us_gettime64();
    while (pvr_scene_pending(target_scene)) {
        if ((timer_us_gettime64() - t0) > 100000ull) {
            p->prof_scene_timeouts++;
            break;
        }
        thd_pass();
    }
    p->prof_scene_wait_us += (timer_us_gettime64() - t0);
}

void sh4der_mpeg2_pvr_prof_take(sh4der_mpeg2_pvr_t *p, sh4der_mpeg2_pvr_prof_t *out) {
    if (!out) return;
    KSMA_ZERO_OBJECT(out);
    if (!p) return;
    out->pack_us        = p->prof_pack_us;
    out->sq_us          = p->prof_sq_us;
    out->yuv_wait_us    = p->prof_yuv_wait_us;
    out->scene_wait_us  = p->prof_scene_wait_us;
    out->yuv_uploads    = p->prof_yuv_uploads;
    out->yuv_timeouts   = p->prof_yuv_timeouts;
    out->scene_timeouts = p->prof_scene_timeouts;
    p->prof_pack_us        = 0ull;
    p->prof_sq_us          = 0ull;
    p->prof_yuv_wait_us    = 0ull;
    p->prof_scene_wait_us  = 0ull;
    p->prof_yuv_uploads    = 0u;
    p->prof_yuv_timeouts   = 0u;
    p->prof_scene_timeouts = 0u;
}

static uint32_t next_pow2_u32(uint32_t v, uint32_t min_v) {
    uint32_t p = min_v;
    while (p < v && p < 1024u) {
        p <<= 1;
    }
    return p;
}

static void compile_yuv_op_hdr(pvr_poly_hdr_t *hdr, int fmt, int tw, int th, pvr_ptr_t tex) {
    pvr_poly_cxt_t cxt;

    pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, fmt, tw, th, tex, PVR_FILTER_BILINEAR);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.alpha = PVR_ALPHA_ENABLE;
    cxt.txr.env = PVR_TXRENV_MODULATE;
    cxt.txr.uv_clamp = PVR_UVCLAMP_UV;
    pvr_poly_compile(hdr, &cxt);
}

int sh4der_mpeg2_pvr_init(sh4der_mpeg2_pvr_t *p, uint32_t video_w, uint32_t video_h) {
    int fmt_yuv;
    uint32_t stride_px;
    size_t yuv_bytes, avail;
    uint32_t want, k;

    if (!p || video_w == 0u || video_h == 0u) {
        return -1;
    }

    pvr_wait_ready();
    pvr_wait_render_done();

    if (!g_yuv_hooked) {
        g_yuv_prev_hdl = asic_evt_set_handler(ASIC_EVT_PVR_YUV_DONE, pvr_yuv_done_isr, NULL);
        asic_evt_enable(ASIC_EVT_PVR_YUV_DONE, ASIC_IRQ_DEFAULT);
        g_yuv_hooked = 1;
    }
    if (!g_rd_hooked) {
        g_scene_submitted_seq = 0u;
        g_scene_done_seq = 0u;
        g_rd_prev_hdl = asic_evt_set_handler(ASIC_EVT_PVR_RENDERDONE_TSP, pvr_render_done_isr, NULL);
        sh4der_pvrx_scene_watch(NULL, pvr_on_scene_finish);
        g_rd_hooked = 1;
    }

    KSMA_ZERO_OBJECT(p);
    p->yuv_submit_seq = g_yuv_done_seq;
    p->yuv_in_flight = 0u;
    p->yuv_slot = 0xffu;

    p->video_w = video_w;
    p->video_h = video_h;
    p->mb_w = (video_w + 15u) >> 4;
    p->mb_h = (video_h + 15u) >> 4;
    p->tex_w = next_pow2_u32(video_w, 256u);
    p->tex_h = next_pow2_u32(video_h, 256u);
    p->inv_tex_w = 1.0f / (float)p->tex_w;
    p->inv_tex_h = 1.0f / (float)p->tex_h;

    stride_px = (video_w + 31u) & ~31u;
    if (stride_px < p->tex_w && stride_px <= 992u) {
        p->use_stride = 1u;
        p->stride_px = stride_px;
        p->pitch_mb_w = stride_px >> 4;
        fmt_yuv = PVR_TXRFMT_YUV422 | PVR_TXRFMT_NONTWIDDLED | PVR_TXRFMT_X32_STRIDE;
        yuv_bytes = ((size_t)p->stride_px * (p->mb_h * 16u + 2u) * 2u + 31u) & ~(size_t)31u;
        pvr_txr_set_stride(p->stride_px);
    } else {
        p->use_stride = 0u;
        p->stride_px = p->tex_w;
        p->pitch_mb_w = p->tex_w >> 4;
        fmt_yuv = PVR_TXRFMT_YUV422 | PVR_TXRFMT_NONTWIDDLED;
        yuv_bytes = (size_t)p->tex_w * p->tex_h * 2u;
    }

    /* Auto-size the VRAM YUV422 streaming ring, keeping 512 KB headroom. */
    avail = pvr_mem_available();
    want = (avail > 524288u) ? (uint32_t)((avail - 524288u) / yuv_bytes) : 3u;
    if (want < 3u) want = 3u;
    if (want > SH4DER_MPEG2_PVR_MAX_SLOTS) want = SH4DER_MPEG2_PVR_MAX_SLOTS;

    for (k = 0u; k < want; k++) {
        p->vram_tex[k] = pvr_mem_malloc(yuv_bytes);
        if (!p->vram_tex[k]) {
            break;
        }
        compile_yuv_op_hdr(&p->hdr_vram_op[k], fmt_yuv,
                           (int)p->tex_w, (int)p->tex_h, p->vram_tex[k]);
        p->vram_cap++;
    }
    if (p->vram_cap < 3u) {
        sh4der_mpeg2_pvr_free(p);
        return -1;
    }

    p->mb_stage_bytes = ((size_t)p->pitch_mb_w * KSMA_PVR_YUV_MB_BYTES + 31u) & ~(size_t)31u;
    if (posix_memalign((void **)&p->mb_stage, 32u, p->mb_stage_bytes) != 0) {
        sh4der_mpeg2_pvr_free(p);
        return -1;
    }

    hacc_alu_init(&p->alu);

    /* Black-preserving contrast pop pass: out = dst + src_col * dst = (1 + k) * dst */
    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
        cxt.blend.src = PVR_BLEND_DESTCOLOR;
        cxt.blend.dst = PVR_BLEND_ONE;
        cxt.blend.src_enable = false;
        cxt.blend.dst_enable = false;
        pvr_poly_compile(&p->hdr_post_acc2_load, &cxt);
    }

    p->initialized = 1;
    printf("dcv: pvr vram ring %lu slots (%lu KB, stride=%lu%s)\n",
           (unsigned long)p->vram_cap,
           (unsigned long)((p->vram_cap * yuv_bytes) / 1024u),
           (unsigned long)p->stride_px,
           p->use_stride ? " X32" : "");
    fflush(stdout);
    return 0;
}

int sh4der_mpeg2_pvr_init_vq(sh4der_mpeg2_pvr_t *p, uint32_t video_w, uint32_t video_h,
                             uint32_t tex_dim, uint32_t tiles_x, uint32_t tiles_y) {
    const int fmt_vq = PVR_TXRFMT_RGB565 | PVR_TXRFMT_VQ_ENABLE | PVR_TXRFMT_TWIDDLED;
    uint32_t tile_count;
    size_t tile_bytes, vq_bytes, avail;
    uint32_t want, k, t;

    if (tiles_x == 0u) tiles_x = 1u;
    if (tiles_y == 0u) tiles_y = 1u;
    tile_count = tiles_x * tiles_y;
    if (!p || video_w == 0u || video_h == 0u ||
        tile_count == 0u || tile_count > SH4DER_MPEG2_PVR_MAX_VQ_TILES ||
        (tex_dim != 256u && tex_dim != 512u && tex_dim != 1024u)) {
        return -1;
    }

    pvr_wait_ready();
    pvr_wait_render_done();

    if (!g_rd_hooked) {
        g_scene_submitted_seq = 0u;
        g_scene_done_seq = 0u;
        g_rd_prev_hdl = asic_evt_set_handler(ASIC_EVT_PVR_RENDERDONE_TSP, pvr_render_done_isr, NULL);
        sh4der_pvrx_scene_watch(NULL, pvr_on_scene_finish);
        g_rd_hooked = 1;
    }

    KSMA_ZERO_OBJECT(p);
    p->is_vq = 1u;
    p->vq_tiles_x = (uint8_t)tiles_x;
    p->vq_tiles_y = (uint8_t)tiles_y;
    p->video_w = video_w;
    p->video_h = video_h;
    p->mb_w = (video_w + 15u) >> 4;
    p->mb_h = (video_h + 15u) >> 4;
    p->tex_w = tex_dim;
    p->tex_h = tex_dim;
    p->inv_tex_w = 1.0f / (float)tex_dim;
    p->inv_tex_h = 1.0f / (float)tex_dim;

    tile_bytes = 2048u + (size_t)(tex_dim >> 1) * (size_t)(tex_dim >> 1);
    vq_bytes = tile_bytes * (size_t)tile_count;
    p->vq_tile_bytes = tile_bytes;
    p->vq_bytes = vq_bytes;

    avail = pvr_mem_available();
    want = (avail > 524288u) ? (uint32_t)((avail - 524288u) / vq_bytes) : 3u;
    if (want < 3u) want = 3u;
    if (want > SH4DER_MPEG2_PVR_MAX_SLOTS) want = SH4DER_MPEG2_PVR_MAX_SLOTS;

    for (k = 0u; k < want; k++) {
        p->vram_tex[k] = pvr_mem_malloc(vq_bytes);
        if (!p->vram_tex[k]) {
            break;
        }
        compile_yuv_op_hdr(&p->hdr_vram_op[k], fmt_vq,
                           (int)tex_dim, (int)tex_dim, p->vram_tex[k]);
        for (t = 0u; t < tile_count; t++) {
            pvr_ptr_t tptr = (pvr_ptr_t)((uintptr_t)p->vram_tex[k] + (size_t)t * tile_bytes);
            compile_yuv_op_hdr(&p->hdr_vq_tile[k][t], fmt_vq,
                               (int)tex_dim, (int)tex_dim, tptr);
        }
        p->vram_cap++;
    }
    if (p->vram_cap < 3u) {
        sh4der_mpeg2_pvr_free(p);
        return -1;
    }

    hacc_alu_init(&p->alu);
    {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, PVR_LIST_TR_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
        cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
        cxt.blend.src = PVR_BLEND_DESTCOLOR;
        cxt.blend.dst = PVR_BLEND_ONE;
        cxt.blend.src_enable = false;
        cxt.blend.dst_enable = false;
        pvr_poly_compile(&p->hdr_post_acc2_load, &cxt);
    }

    p->initialized = 1;
    printf("dcv: pvr VQ vram ring %lu slots (%lu KB, %lux%lu tiles of %lux%lu)\n",
           (unsigned long)p->vram_cap,
           (unsigned long)((p->vram_cap * vq_bytes) / 1024u),
           (unsigned long)tiles_x, (unsigned long)tiles_y,
           (unsigned long)tex_dim, (unsigned long)tex_dim);
    fflush(stdout);
    return 0;
}

void sh4der_mpeg2_pvr_free(sh4der_mpeg2_pvr_t *p) {
    uint32_t k;
    if (!p) {
        return;
    }
    pvr_wait_yuv_done(p);
    if (p->initialized || g_rd_hooked || g_yuv_hooked) {
        pvr_wait_render_done();
    }
    if (g_yuv_hooked) {
        if (!g_yuv_prev_hdl.hdl) {
            asic_evt_disable(ASIC_EVT_PVR_YUV_DONE, ASIC_IRQ_DEFAULT);
        }
        asic_evt_set_handler(ASIC_EVT_PVR_YUV_DONE, g_yuv_prev_hdl.hdl, g_yuv_prev_hdl.data);
        g_yuv_hooked = 0;
    }
    if (g_rd_hooked) {
        sh4der_pvrx_scene_watch(NULL, NULL);
        asic_evt_set_handler(ASIC_EVT_PVR_RENDERDONE_TSP, g_rd_prev_hdl.hdl, g_rd_prev_hdl.data);
        g_rd_hooked = 0;
    }
    for (k = 0u; k < SH4DER_MPEG2_PVR_MAX_SLOTS; k++) {
        if (p->vram_tex[k]) { pvr_mem_free(p->vram_tex[k]); p->vram_tex[k] = NULL; }
    }
    if (p->mb_stage) { free(p->mb_stage); p->mb_stage = NULL; }
    p->vram_cap = 0u;
    p->initialized = 0;
}

void sh4der_mpeg2_pvr_ring_reset(sh4der_mpeg2_pvr_t *p) {
    uint32_t k;
    if (!p) return;
    p->vq_head = 0u;
    p->vq_tail = 0u;
    p->vq_count = 0u;
    for (k = 0u; k < SH4DER_MPEG2_PVR_MAX_SLOTS; k++) {
        p->slot_queued[k] = 0u;
    }
}

bool sh4der_mpeg2_pvr_ring_has_space(const sh4der_mpeg2_pvr_t *p) {
    if (!p || !p->initialized || p->vram_cap < 4u) return false;
    /* Keep 3 slots protected: displayed, previous CORE frame, and next write. */
    return (uint32_t)p->vq_count + 3u < p->vram_cap;
}

uint32_t sh4der_mpeg2_pvr_ring_queued(const sh4der_mpeg2_pvr_t *p) {
    return (p && p->initialized) ? (uint32_t)p->vq_count : 0u;
}

static uint8_t pvr_pick_free_slot(sh4der_mpeg2_pvr_t *p) {
    uint32_t tries;
    uint8_t best = 0xffu;
    uint32_t best_scene = 0u;

    /* Pass 1: completely idle slot (not queued, not displayed/prev, not pending render or YUV). */
    for (tries = 0u; tries < p->vram_cap; tries++) {
        const uint8_t s = p->vram_write_next;
        p->vram_write_next = (uint8_t)((s + 1u) % p->vram_cap);
        if (p->slot_queued[s]) continue;
        if (s == p->disp_vram_slot || s == p->prev_disp_vram_slot) continue;
        if (pvr_scene_pending(p->slot_last_scene[s])) continue;
        if (p->yuv_in_flight && s == p->yuv_slot) continue;
        return s;
    }

    /* Pass 2: allow previous display slot if no render or YUV conversion is still reading/writing it. */
    for (tries = 0u; tries < p->vram_cap; tries++) {
        const uint8_t s = p->vram_write_next;
        p->vram_write_next = (uint8_t)((s + 1u) % p->vram_cap);
        if (p->slot_queued[s] || s == p->disp_vram_slot) continue;
        if (pvr_scene_pending(p->slot_last_scene[s])) continue;
        if (p->yuv_in_flight && s == p->yuv_slot) continue;
        return s;
    }

    /* Pass 3: all candidate slots are busy; wait for the oldest pending scene on one. */
    for (tries = 0u; tries < p->vram_cap; tries++) {
        const uint8_t s = (uint8_t)((p->vram_write_next + tries) % p->vram_cap);
        if (p->slot_queued[s] || s == p->disp_vram_slot) continue;
        if (best == 0xffu || (int32_t)(p->slot_last_scene[s] - best_scene) < 0) {
            best = s;
            best_scene = p->slot_last_scene[s];
        }
    }
    if (best == 0xffu) {
        best = (uint8_t)((p->disp_vram_slot + 1u) % p->vram_cap);
    }
    p->vram_write_next = (uint8_t)((best + 1u) % p->vram_cap);
    pvr_wait_scene_done(p, p->slot_last_scene[best]);
    if (p->yuv_in_flight && best == p->yuv_slot) {
        pvr_wait_yuv_done(p);
    }
    return best;
}

static void upload_yuv420_slot(sh4der_mpeg2_pvr_t *p, uint8_t slot,
                               const uint8_t *y_p, uint32_t y_stride,
                               const uint8_t *cb_p, const uint8_t *cr_p,
                               uint32_t c_stride, uint32_t mb_w, uint32_t mb_h,
                               bool strided) {
    const size_t row_bytes = (size_t)p->pitch_mb_w * KSMA_PVR_YUV_MB_BYTES;
    const size_t rounded_row = (row_bytes + 31u) & ~(size_t)31u;
    uint64_t pack_acc = 0ull, sq_acc = 0ull, t0;
    uint32_t irq, my;
    void *sq_base;

    pvr_wait_yuv_done(p);
    /* TA-only sync (<0.5 ms) so PVR_TA_YUV_CONV never collides with an in-flight
       polygon list in Holly's TA FIFO (eliminates half-drawn YUV frame glitches). */
    pvr_wait_ready();
    irq = irq_disable();
    p->yuv_submit_seq = g_yuv_done_seq + 1u;
    p->yuv_in_flight = 1u;
    p->yuv_slot = slot;
    irq_restore(irq);

    PVR_SET(PVR_YUV_ADDR, ((uint32_t)(uintptr_t)p->vram_tex[slot]) & 0x00ffffffu);
    PVR_SET(PVR_YUV_CFG, (0x00u << 24) | ((mb_h - 1u) << 8) | (p->pitch_mb_w - 1u));
    (void)PVR_GET(PVR_YUV_CFG);

    sq_base = sq_lock((void *)PVR_TA_YUV_CONV);
    t0 = timer_us_gettime64();
    for (my = 0u; my < mb_h; my++) {
        uint64_t t1, t2;
        if (strided) {
            ksma_yuv420_pack_pvr_mb_row_clamped(p->mb_stage, p->pitch_mb_w,
                                                y_p, y_stride, cb_p, cr_p, c_stride,
                                                p->video_w, p->video_h, my);
        } else {
            sh4der_mpeg2_pack_yuv420_mb_row(p->mb_stage, p->pitch_mb_w,
                                            y_p, cb_p, cr_p, mb_w, mb_h, my);
        }
        t1 = timer_us_gettime64();
        shz_sq_memcpy32(sq_base, p->mb_stage, rounded_row);
        t2 = timer_us_gettime64();
        pack_acc += (t1 - t0);
        sq_acc += (t2 - t1);
        t0 = t2;
    }
    sq_unlock();

    p->prof_pack_us += pack_acc;
    p->prof_sq_us += sq_acc;
    p->prof_yuv_uploads++;
}

static inline void pvr_vq_enqueue(sh4der_mpeg2_pvr_t *p, uint8_t slot,
                                  uint8_t pic_type, uint8_t ref_slot,
                                  uint32_t frame_index, uint32_t decode_us,
                                  uint32_t ref_uid, uint64_t stream_byte_off) {
    sh4der_mpeg2_pvr_qitem_t *it = &p->vq[p->vq_tail];
    it->vram_slot = slot;
    it->pic_type = pic_type;
    it->ref_slot = ref_slot;
    it->pad = 0u;
    it->frame_index = frame_index;
    it->decode_us = decode_us;
    it->ref_uid = ref_uid;
    it->stream_byte_off = stream_byte_off;
    p->vq_tail = (uint8_t)((p->vq_tail + 1u) % SH4DER_MPEG2_PVR_MAX_SLOTS);
    p->vq_count++;
    p->slot_queued[slot] = 1u;
}

int sh4der_mpeg2_pvr_ring_push_yuv(sh4der_mpeg2_pvr_t *p, const sh4der_mpeg2_frame_t *frame) {
    uint8_t s;

    if (!p || !frame || !sh4der_mpeg2_pvr_ring_has_space(p)) {
        return 0;
    }
    s = pvr_pick_free_slot(p);
    upload_yuv420_slot(p, s, frame->y, 0u, frame->cb, frame->cr, 0u,
                       frame->mb_w, frame->mb_h, false);
    pvr_vq_enqueue(p, s, frame->pic_type, frame->ref_slot,
                   frame->frame_index, frame->decode_us,
                   frame->ref_uid, frame->stream_byte_off);
    return 1;
}

int sh4der_mpeg2_pvr_upload_yuv_strided(sh4der_mpeg2_pvr_t *p,
                                        const uint8_t *y_p, uint32_t y_stride,
                                        const uint8_t *cb_p, const uint8_t *cr_p,
                                        uint32_t c_stride,
                                        uint32_t frame_index, uint32_t decode_us,
                                        uint64_t stream_byte_off,
                                        sh4der_mpeg2_frame_t *out_frame) {
    uint8_t s;

    if (!p || !p->initialized || !y_p || !cb_p || !cr_p || p->vram_cap == 0u) {
        return 0;
    }
    s = pvr_pick_free_slot(p);
    upload_yuv420_slot(p, s, y_p, y_stride, cb_p, cr_p, c_stride,
                       p->mb_w, p->mb_h, true);

    p->slot_queued[s] = 0u;
    p->prev_disp_vram_slot = p->disp_vram_slot;
    p->disp_vram_slot = s;

    if (out_frame) {
        KSMA_ZERO_OBJECT(out_frame);
        out_frame->width = p->video_w;
        out_frame->height = p->video_h;
        out_frame->mb_w = p->mb_w;
        out_frame->mb_h = p->mb_h;
        out_frame->pic_type = SH4DER_MPEG2_PIC_I;
        out_frame->frame_index = frame_index;
        out_frame->decode_us = decode_us;
        out_frame->stream_byte_off = stream_byte_off;
    }
    return 1;
}

int sh4der_mpeg2_pvr_ring_push_yuv_strided(sh4der_mpeg2_pvr_t *p,
                                           const uint8_t *y_p, uint32_t y_stride,
                                           const uint8_t *cb_p, const uint8_t *cr_p,
                                           uint32_t c_stride,
                                           uint32_t frame_index, uint32_t decode_us,
                                           uint64_t stream_byte_off) {
    uint8_t s;

    if (!p || !y_p || !cb_p || !cr_p || !sh4der_mpeg2_pvr_ring_has_space(p)) {
        return 0;
    }
    s = pvr_pick_free_slot(p);
    upload_yuv420_slot(p, s, y_p, y_stride, cb_p, cr_p, c_stride,
                       p->mb_w, p->mb_h, true);
    pvr_vq_enqueue(p, s, SH4DER_MPEG2_PIC_I, 0u,
                   frame_index, decode_us, 0u, stream_byte_off);
    return 1;
}

static void upload_vq_slot(sh4der_mpeg2_pvr_t *p, uint8_t slot,
                           const uint8_t *vq_data, size_t vq_bytes) {
    const uint64_t t0 = timer_us_gettime64();
    const size_t n = (vq_bytes <= p->vq_bytes) ? vq_bytes : p->vq_bytes;
    void *dst = (void *)(((uintptr_t)p->vram_tex[slot] & 0x00ffffffu) | PVR_TA_TEX_MEM);
    void *sq_dst;
    pvr_wait_ready();
    sq_dst = sq_lock(dst);
    shz_sq_memcpy32(sq_dst, vq_data, n & ~(size_t)31u);
    sq_unlock();
    p->prof_sq_us += (timer_us_gettime64() - t0);
    p->prof_yuv_uploads++;
}

int sh4der_mpeg2_pvr_upload_vq(sh4der_mpeg2_pvr_t *p,
                               const uint8_t *vq_data, size_t vq_bytes,
                               uint32_t frame_index, uint32_t decode_us,
                               uint64_t stream_byte_off,
                               sh4der_mpeg2_frame_t *out_frame) {
    uint8_t s;
    if (!p || !p->initialized || !p->is_vq || !vq_data || vq_bytes == 0u || p->vram_cap == 0u) {
        return 0;
    }
    s = pvr_pick_free_slot(p);
    upload_vq_slot(p, s, vq_data, vq_bytes);
    p->slot_queued[s] = 0u;
    p->prev_disp_vram_slot = p->disp_vram_slot;
    p->disp_vram_slot = s;
    if (out_frame) {
        KSMA_ZERO_OBJECT(out_frame);
        out_frame->width = p->video_w;
        out_frame->height = p->video_h;
        out_frame->mb_w = p->mb_w;
        out_frame->mb_h = p->mb_h;
        out_frame->pic_type = SH4DER_MPEG2_PIC_I;
        out_frame->frame_index = frame_index;
        out_frame->decode_us = decode_us;
        out_frame->stream_byte_off = stream_byte_off;
    }
    return 1;
}

int sh4der_mpeg2_pvr_ring_push_vq(sh4der_mpeg2_pvr_t *p,
                                  const uint8_t *vq_data, size_t vq_bytes,
                                  uint32_t frame_index, uint32_t decode_us,
                                  uint64_t stream_byte_off) {
    uint8_t s;
    if (!p || !p->is_vq || !vq_data || vq_bytes == 0u || !sh4der_mpeg2_pvr_ring_has_space(p)) {
        return 0;
    }
    s = pvr_pick_free_slot(p);
    upload_vq_slot(p, s, vq_data, vq_bytes);
    pvr_vq_enqueue(p, s, SH4DER_MPEG2_PIC_I, 0u,
                   frame_index, decode_us, 0u, stream_byte_off);
    return 1;
}

int sh4der_mpeg2_pvr_ring_pop(sh4der_mpeg2_pvr_t *p, sh4der_mpeg2_frame_t *out_frame) {
    const sh4der_mpeg2_pvr_qitem_t *it;
    if (!p || !out_frame || p->vq_count == 0u) {
        return 0;
    }
    it = &p->vq[p->vq_head];
    p->vq_head = (uint8_t)((p->vq_head + 1u) % SH4DER_MPEG2_PVR_MAX_SLOTS);
    p->vq_count--;

    p->prev_disp_vram_slot = p->disp_vram_slot;
    p->disp_vram_slot = it->vram_slot;
    p->slot_queued[it->vram_slot] = 0u;

    KSMA_ZERO_OBJECT(out_frame);
    out_frame->width = p->video_w;
    out_frame->height = p->video_h;
    out_frame->mb_w = p->mb_w;
    out_frame->mb_h = p->mb_h;
    out_frame->pic_type = it->pic_type;
    out_frame->ref_slot = it->ref_slot;
    out_frame->frame_index = it->frame_index;
    out_frame->decode_us = it->decode_us;
    out_frame->ref_uid = it->ref_uid;
    out_frame->stream_byte_off = it->stream_byte_off;
    return 1;
}

void sh4der_mpeg2_pvr_upload_frame(sh4der_mpeg2_pvr_t *p,
                                   const sh4der_mpeg2_frame_t *frame) {
    uint8_t s;
    if (!p || !p->initialized || !frame || !frame->y || !frame->cb || !frame->cr) {
        return;
    }
    s = pvr_pick_free_slot(p);
    upload_yuv420_slot(p, s, frame->y, 0u, frame->cb, frame->cr, 0u,
                       frame->mb_w, frame->mb_h, false);
    p->prev_disp_vram_slot = p->disp_vram_slot;
    p->disp_vram_slot = s;
}

void sh4der_mpeg2_pvr_draw_op(sh4der_mpeg2_pvr_t *p,
                              const sh4der_mpeg2_frame_t *frame,
                              float x0, float y0, float x1, float y1) {
    const uint32_t cur_scene = pvr_cur_scene_id();
    const uint8_t slot = p->disp_vram_slot;

    if (p->yuv_in_flight && p->yuv_slot == slot) {
        pvr_wait_yuv_done(p);
    }
    p->slot_last_scene[slot] = cur_scene;

    if (p->is_vq && (uint32_t)p->vq_tiles_x * (uint32_t)p->vq_tiles_y > 1u) {
        const float sx = (x1 - x0) / (float)frame->width;
        const float sy = (y1 - y0) / (float)frame->height;
        uint32_t ty, tx, t = 0u;
        for (ty = 0u; ty < (uint32_t)p->vq_tiles_y; ty++) {
            const uint32_t py0 = ty * p->tex_h;
            const uint32_t py1 = ((py0 + p->tex_h) < frame->height) ? (py0 + p->tex_h) : frame->height;
            const uint32_t th  = (py1 > py0) ? (py1 - py0) : 0u;
            const float qy0 = y0 + (float)py0 * sy;
            const float qy1 = y0 + (float)py1 * sy;
            const float v0  = 0.5f * p->inv_tex_h;
            const float v1  = ((float)th - 0.5f) * p->inv_tex_h;
            for (tx = 0u; tx < (uint32_t)p->vq_tiles_x; tx++, t++) {
                const uint32_t px0 = tx * p->tex_w;
                const uint32_t px1 = ((px0 + p->tex_w) < frame->width) ? (px0 + p->tex_w) : frame->width;
                const uint32_t tw  = (px1 > px0) ? (px1 - px0) : 0u;
                if (tw == 0u || th == 0u) continue;
                {
                    const float qx0 = x0 + (float)px0 * sx;
                    const float qx1 = x0 + (float)px1 * sx;
                    const float u0  = 0.5f * p->inv_tex_w;
                    const float u1  = ((float)tw - 0.5f) * p->inv_tex_w;
                    hacc_sq_rect(&p->hdr_vq_tile[slot][t], qx0, qy0, qx1, qy1, 1.0f,
                                 u0, v0, u1, v1, HACC_COL_WHITE, HACC_COL_WHITE);
                }
            }
        }
        return;
    }

    {
        const float u0    = (frame->width  < p->tex_w) ? (0.5f * p->inv_tex_w) : 0.0f;
        const float v0    = (frame->height < p->tex_h) ? (0.5f * p->inv_tex_h) : 0.0f;
        const float u_max = (frame->width  < p->tex_w) ? (((float)frame->width  - 0.5f) * p->inv_tex_w) : 1.0f;
        const float v_max = (frame->height < p->tex_h) ? (((float)frame->height - 0.5f) * p->inv_tex_h) : 1.0f;
        hacc_sq_rect(&p->hdr_vram_op[slot], x0, y0, x1, y1, 1.0f,
                     u0, v0, u_max, v_max, HACC_COL_WHITE, HACC_COL_WHITE);
    }
}

void sh4der_mpeg2_pvr_draw_tr(sh4der_mpeg2_pvr_t *p,
                              sh4der_mpeg2_mode_t mode,
                              float x0, float y0, float x1, float y1) {
    if (mode == SH4DER_MPEG2_MODE_YUV_ACC2) {
        /* Black-preserving +9.4% contrast pop (0 * k = 0, zero black-level wash). */
        hacc_sq_rect(&p->hdr_post_acc2_load, x0, y0, x1, y1, 3.0f,
                     0.0f, 0.0f, 1.0f, 1.0f, 0xff181818u, 0xff181818u);
    }
}

#endif /* _arch_dreamcast */
