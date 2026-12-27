/*
   SH4DER-PVR: sh4der_mpeg2 - Optional RAM-Budgeted Look-Ahead Ring Buffer

   sh4der_mpeg2_ring.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths
*/

/** \file    sh4der_mpeg2_ring.c
    \brief   Single-arena circular allocator for optional planar YUV420
             look-ahead buffering on Dreamcast and host.

    Zero forbidden calls: no sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#include "sh4der_mpeg2.h"

#include <stdlib.h>

#ifdef _arch_dreamcast
#include <arch/arch.h>
#include <arch/timer.h>
#include <kos/mm.h>
#include <malloc.h>
#endif

static inline size_t ring_align32(size_t n) {
    return (n + 31u) & ~(size_t)31u;
}

static inline size_t ring_floor32(size_t n) {
    return n & ~(size_t)31u;
}

static void *ring_alloc_aligned32(size_t bytes) {
    const size_t rounded = ring_align32(bytes);
#if defined(_WIN32)
    return _aligned_malloc(rounded, 32u);
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, 32u, rounded) != 0) {
        return NULL;
    }
    return ptr;
#endif
}

static void ring_free_aligned32(void *ptr) {
    if (!ptr) {
        return;
    }
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

static uint64_t ring_now_us(void) {
#ifdef _arch_dreamcast
    return timer_us_gettime64();
#else
    return 0u;
#endif
}

/* ======================================================================== */
/* RAM budget discovery                                                     */
/* ======================================================================== */

size_t sh4der_mpeg2_ring_query_ram_budget(size_t reserve_bytes, size_t max_budget_bytes) {
#ifdef _arch_dreamcast
    const uintptr_t cur_brk = (uintptr_t)mm_sbrk(0);
    const uintptr_t top = (uintptr_t)_arch_mem_top;
    const size_t unmapped = (top > cur_brk) ? (size_t)(top - cur_brk) : 0u;
    const struct mallinfo mi = mallinfo();
    const size_t heap_free = (mi.fordblks > 0) ? (size_t)mi.fordblks : 0u;
    const size_t total_free = unmapped + heap_free;
    size_t budget = (total_free > reserve_bytes) ? (total_free - reserve_bytes) : 0u;

    if (max_budget_bytes > 0u && budget > max_budget_bytes) {
        budget = max_budget_bytes;
    }
    return ring_floor32(budget);
#else
    (void)reserve_bytes;
    return ring_floor32(max_budget_bytes > 0u ? max_budget_bytes
                                              : SH4DER_MPEG2_RING_DEFAULT_HOST_BUDGET);
#endif
}

/* ======================================================================== */
/* Single-arena circular allocator                                          */
/* ======================================================================== */

static size_t ring_free_contiguous(const sh4der_mpeg2_ring_t *r) {
    if (!r->arena || r->arena_bytes == 0u) {
        return 0u;
    }
    if (r->alloc_count == 0u) {
        return ring_floor32(r->arena_bytes);
    }
    if (r->arena_head >= r->arena_tail) {
        const size_t end_room = ring_floor32(r->arena_bytes - r->arena_head);
        const size_t front_room = (r->arena_tail > 32u)
                                      ? ring_floor32(r->arena_tail - 32u)
                                      : 0u;
        return (end_room >= front_room) ? end_room : front_room;
    }
    return (r->arena_tail > r->arena_head + 32u)
               ? ring_floor32(r->arena_tail - r->arena_head - 32u)
               : 0u;
}

static int32_t ring_arena_alloc(sh4der_mpeg2_ring_t *r, size_t bytes, uint32_t ref_uid) {
    const size_t need = ring_align32(bytes);
    size_t off = 0u;
    uint32_t idx;

    if (need == 0u || r->alloc_count >= SH4DER_MPEG2_RING_MAX_ALLOCS) {
        return -1;
    }

    if (r->alloc_count == 0u) {
        if (need > r->arena_bytes) {
            return -1;
        }
        r->arena_head = 0u;
        r->arena_tail = 0u;
        off = 0u;
    } else if (r->arena_head >= r->arena_tail) {
        if (r->arena_bytes - r->arena_head >= need) {
            off = r->arena_head;
        } else if (r->arena_tail >= need + 32u) {
            off = 0u;
        } else {
            return -1;
        }
    } else {
        if (r->arena_tail >= r->arena_head + need + 32u) {
            off = r->arena_head;
        } else {
            return -1;
        }
    }

    idx = r->alloc_head;
    r->allocs[idx].off = off;
    r->allocs[idx].len = need;
    r->allocs[idx].ref_uid = ref_uid;
    r->allocs[idx].refcount = 1u;
    r->allocs[idx].pad = 0u;

    r->alloc_head = (r->alloc_head + 1u) & (SH4DER_MPEG2_RING_MAX_ALLOCS - 1u);
    r->alloc_count++;
    r->arena_head = off + need;
    return (int32_t)idx;
}

static void ring_arena_reclaim(sh4der_mpeg2_ring_t *r) {
    while (r->alloc_count > 0u && r->allocs[r->alloc_tail].refcount == 0u) {
        r->alloc_tail = (r->alloc_tail + 1u) & (SH4DER_MPEG2_RING_MAX_ALLOCS - 1u);
        r->alloc_count--;
    }
    if (r->alloc_count == 0u) {
        r->arena_head = 0u;
        r->arena_tail = 0u;
    } else {
        r->arena_tail = r->allocs[r->alloc_tail].off;
    }
}

static void ring_arena_release(sh4der_mpeg2_ring_t *r, int32_t alloc_idx) {
    if (alloc_idx < 0 || (uint32_t)alloc_idx >= SH4DER_MPEG2_RING_MAX_ALLOCS) {
        return;
    }
    if (r->allocs[alloc_idx].refcount > 0u) {
        r->allocs[alloc_idx].refcount--;
    }
    ring_arena_reclaim(r);
}

/* ======================================================================== */
/* Lifecycle                                                                */
/* ======================================================================== */

void sh4der_mpeg2_ring_reset(sh4der_mpeg2_ring_t *r) {
    uint32_t i;
    if (!r) {
        return;
    }
    r->arena_head = 0u;
    r->arena_tail = 0u;
    r->alloc_head = 0u;
    r->alloc_tail = 0u;
    r->alloc_count = 0u;
    r->q_head = 0u;
    r->q_tail = 0u;
    r->q_count = 0u;
    r->eof = 0u;
    for (i = 0u; i < SH4DER_MPEG2_RING_MAX_SLOTS; i++) {
        r->slots[i].in_use = 0u;
        r->slots[i].payload_alloc = -1;
    }
}

int sh4der_mpeg2_ring_init(sh4der_mpeg2_ring_t *r, const sh4der_mpeg2_ring_cfg_t *cfg) {
    size_t try_bytes;
    int attempt;

    if (!r) {
        return -1;
    }
    KSMA_ZERO_OBJECT(r);

    if (!cfg || cfg->ram_budget_bytes == 0u) {
        return 0; /* Clean opt-out: zero extra RAM. */
    }

    try_bytes = ring_floor32(cfg->ram_budget_bytes);
    for (attempt = 0; attempt < 3; attempt++) {
        if (attempt == 1) {
            try_bytes = ring_floor32((cfg->ram_budget_bytes * 3u) >> 2);
        } else if (attempt == 2) {
            try_bytes = ring_floor32(cfg->ram_budget_bytes >> 1);
        }
        if (try_bytes < (512u * 1024u)) {
            break;
        }
        r->arena = (uint8_t *)ring_alloc_aligned32(try_bytes);
        if (r->arena) {
            r->arena_bytes = try_bytes;
            r->allocated = 1u;
            r->enabled = 1u;
            break;
        }
    }

    if (!r->allocated) {
        return -1;
    }

    r->max_frames = cfg->max_frames;
    r->preroll_pct = (cfg->preroll_pct > 100u) ? 100u : cfg->preroll_pct;
    r->decode_budget_us = (cfg->decode_budget_us > 0u)
                              ? cfg->decode_budget_us
                              : SH4DER_MPEG2_RING_DEFAULT_AHEAD_US;
    sh4der_mpeg2_ring_reset(r);
    return 0;
}

void sh4der_mpeg2_ring_free(sh4der_mpeg2_ring_t *r) {
    if (!r) {
        return;
    }
    if (r->arena) {
        ring_free_aligned32(r->arena);
        r->arena = NULL;
    }
    KSMA_ZERO_OBJECT(r);
}

/* ======================================================================== */
/* Geometry & capacity estimation                                           */
/* ======================================================================== */

static void ring_sync_geom(sh4der_mpeg2_ring_t *r, uint32_t coded_w, uint32_t coded_h) {
    if (coded_w == 0u || coded_h == 0u) {
        return;
    }
    if (r->coded_w != coded_w || r->coded_h != coded_h) {
        r->coded_w = coded_w;
        r->coded_h = coded_h;
        r->y_bytes = ring_align32((size_t)coded_w * coded_h);
        r->c_bytes = ring_align32((size_t)(coded_w >> 1) * (coded_h >> 1));
        r->yuv_bytes = r->y_bytes + 2u * r->c_bytes;
    }
}

bool sh4der_mpeg2_ring_can_accept_dims(const sh4der_mpeg2_ring_t *r,
                                       uint32_t width, uint32_t height) {
    uint32_t cw, ch;
    size_t yuv_b, worst_need;

    if (!r || !r->enabled || r->eof || width == 0u || height == 0u) {
        return false;
    }
    if (r->q_count >= (SH4DER_MPEG2_RING_MAX_SLOTS - 2u)) {
        return false;
    }
    if (r->max_frames > 0u && r->q_count >= r->max_frames) {
        return false;
    }
    if (r->alloc_count > (SH4DER_MPEG2_RING_MAX_ALLOCS - 4u)) {
        return false;
    }

    cw = (width + 15u) & ~15u;
    ch = (height + 15u) & ~15u;
    yuv_b = ring_align32((size_t)cw * ch) +
            2u * ring_align32((size_t)(cw >> 1) * (ch >> 1));
    worst_need = yuv_b + 32u;

    return ring_free_contiguous(r) >= worst_need;
}

bool sh4der_mpeg2_ring_can_accept(const sh4der_mpeg2_ring_t *r,
                                  const sh4der_mpeg2_dec_t *dec) {
    uint32_t cw, ch;
    size_t yuv_b, worst_need;

    if (!r || !r->enabled || r->eof) {
        return false;
    }
    if (r->q_count >= (SH4DER_MPEG2_RING_MAX_SLOTS - 2u)) {
        return false;
    }
    if (r->max_frames > 0u && r->q_count >= r->max_frames) {
        return false;
    }
    if (r->alloc_count > (SH4DER_MPEG2_RING_MAX_ALLOCS - 4u)) {
        return false;
    }

    if (dec && dec->seq_valid) {
        cw = dec->out_coded_w ? dec->out_coded_w : dec->coded_w;
        ch = dec->out_coded_h ? dec->out_coded_h : dec->coded_h;
        if (cw == 0u || ch == 0u) {
            cw = SH4DER_MPEG2_MAX_W;
            ch = SH4DER_MPEG2_MAX_H;
        }
    } else if (r->coded_w > 0u && r->coded_h > 0u) {
        cw = r->coded_w;
        ch = r->coded_h;
    } else {
        cw = SH4DER_MPEG2_MAX_W;
        ch = SH4DER_MPEG2_MAX_H;
    }

    yuv_b = ring_align32((size_t)cw * ch) +
            2u * ring_align32((size_t)(cw >> 1) * (ch >> 1));
    worst_need = yuv_b + 32u;

    return ring_free_contiguous(r) >= worst_need;
}

/* ======================================================================== */
/* Frame push / pop / release                                               */
/* ======================================================================== */

static int32_t ring_find_free_slot(const sh4der_mpeg2_ring_t *r) {
    uint32_t i;
    for (i = 0u; i < SH4DER_MPEG2_RING_MAX_SLOTS; i++) {
        if (!r->slots[i].in_use) {
            return (int32_t)i;
        }
    }
    return -1;
}

int sh4der_mpeg2_ring_decode_one(sh4der_mpeg2_ring_t *r,
                                 sh4der_mpeg2_dec_t *dec) {
    sh4der_mpeg2_frame_t raw;
    sh4der_mpeg2_ring_slot_t *slot;
    int32_t slot_idx, pa;
    uint32_t cw, ch;
    size_t y_raw, c_raw;
    uint8_t *dst;
    int rc;

    if (!r || !r->enabled || !dec) {
        return 0;
    }
    if (!sh4der_mpeg2_ring_can_accept(r, dec)) {
        return 0;
    }

    rc = sh4der_mpeg2_decode_next(dec, &raw);
    if (rc == 0) {
        r->eof = 1u;
        return 0;
    }
    if (rc < 0) {
        return rc;
    }

    cw = dec->out_coded_w ? dec->out_coded_w : dec->coded_w;
    ch = dec->out_coded_h ? dec->out_coded_h : dec->coded_h;
    ring_sync_geom(r, cw, ch);
    slot_idx = ring_find_free_slot(r);
    if (slot_idx < 0) {
        return 0;
    }

    y_raw = (size_t)r->coded_w * r->coded_h;
    c_raw = (size_t)(r->coded_w >> 1) * (r->coded_h >> 1);
    pa = ring_arena_alloc(r, r->yuv_bytes, raw.ref_uid);
    if (pa < 0) {
        return 0;
    }

    dst = r->arena + r->allocs[pa].off;
    shz_memcpy(dst, raw.y, y_raw);
    shz_memcpy(dst + r->y_bytes, raw.cb, c_raw);
    shz_memcpy(dst + r->y_bytes + r->c_bytes, raw.cr, c_raw);

    slot = &r->slots[slot_idx];
    KSMA_ZERO_OBJECT(slot);
    slot->frame = raw;
    slot->payload_alloc = pa;
    slot->frame.y = dst;
    slot->frame.cb = dst + r->y_bytes;
    slot->frame.cr = dst + r->y_bytes + r->c_bytes;
    slot->in_use = 1u;

    r->queue[r->q_tail] = (uint16_t)slot_idx;
    r->q_tail = (r->q_tail + 1u) & (SH4DER_MPEG2_RING_MAX_SLOTS - 1u);
    r->q_count++;
    return 1;
}

int sh4der_mpeg2_ring_push_yuv_strided(sh4der_mpeg2_ring_t *r,
                                       const uint8_t *y_p, uint32_t y_stride,
                                       const uint8_t *cb_p, const uint8_t *cr_p,
                                       uint32_t c_stride,
                                       uint32_t width, uint32_t height,
                                       uint32_t frame_index, uint32_t decode_us,
                                       uint64_t stream_byte_off) {
    sh4der_mpeg2_ring_slot_t *slot;
    int32_t slot_idx, pa;
    uint32_t cw, ch, half_w, half_h, row;
    uint8_t *dst_y, *dst_cb, *dst_cr;

    if (!r || !r->enabled || !y_p || !cb_p || !cr_p || width == 0u || height == 0u) {
        return 0;
    }
    if (!sh4der_mpeg2_ring_can_accept_dims(r, width, height)) {
        return 0;
    }

    cw = (width + 15u) & ~15u;
    ch = (height + 15u) & ~15u;
    half_w = cw >> 1;
    half_h = ch >> 1;
    if (y_stride < cw || c_stride < half_w) {
        return 0;
    }

    ring_sync_geom(r, cw, ch);
    slot_idx = ring_find_free_slot(r);
    if (slot_idx < 0) {
        return 0;
    }

    pa = ring_arena_alloc(r, r->yuv_bytes, 0u);
    if (pa < 0) {
        return 0;
    }

    dst_y  = r->arena + r->allocs[pa].off;
    dst_cb = dst_y + r->y_bytes;
    dst_cr = dst_cb + r->c_bytes;
    for (row = 0u; row < ch; row++) {
        shz_memcpy(dst_y + (size_t)row * cw, y_p + (size_t)row * y_stride, cw);
    }
    for (row = 0u; row < half_h; row++) {
        shz_memcpy(dst_cb + (size_t)row * half_w, cb_p + (size_t)row * c_stride, half_w);
        shz_memcpy(dst_cr + (size_t)row * half_w, cr_p + (size_t)row * c_stride, half_w);
    }

    slot = &r->slots[slot_idx];
    KSMA_ZERO_OBJECT(slot);
    slot->payload_alloc = pa;
    slot->frame.width = width;
    slot->frame.height = height;
    slot->frame.mb_w = cw >> 4;
    slot->frame.mb_h = ch >> 4;
    slot->frame.pic_type = SH4DER_MPEG2_PIC_I;
    slot->frame.frame_index = frame_index;
    slot->frame.decode_us = decode_us;
    slot->frame.stream_byte_off = stream_byte_off;
    slot->frame.y = dst_y;
    slot->frame.cb = dst_cb;
    slot->frame.cr = dst_cr;
    slot->in_use = 1u;

    r->queue[r->q_tail] = (uint16_t)slot_idx;
    r->q_tail = (r->q_tail + 1u) & (SH4DER_MPEG2_RING_MAX_SLOTS - 1u);
    r->q_count++;
    return 1;
}

uint32_t sh4der_mpeg2_ring_preroll(sh4der_mpeg2_ring_t *r,
                                   sh4der_mpeg2_dec_t *dec,
                                   uint32_t max_us) {
    const uint64_t t0 = ring_now_us();
    if (!r || !r->enabled || !dec) {
        return 0u;
    }
    while (!r->eof && sh4der_mpeg2_ring_fill_pct(r) < r->preroll_pct) {
        if (sh4der_mpeg2_ring_decode_one(r, dec) <= 0) {
            break;
        }
        if (max_us > 0u && (ring_now_us() - t0) >= (uint64_t)max_us) {
            break;
        }
    }
    return r->q_count;
}

int sh4der_mpeg2_ring_pop(sh4der_mpeg2_ring_t *r,
                          sh4der_mpeg2_frame_t *out_frame,
                          int32_t *out_slot_handle) {
    uint16_t slot_idx;
    if (!r || !r->enabled || r->q_count == 0u) {
        return 0;
    }
    slot_idx = r->queue[r->q_head];
    r->q_head = (r->q_head + 1u) & (SH4DER_MPEG2_RING_MAX_SLOTS - 1u);
    r->q_count--;

    if (out_frame) {
        *out_frame = r->slots[slot_idx].frame;
    }
    if (out_slot_handle) {
        *out_slot_handle = (int32_t)slot_idx;
    }
    return 1;
}

void sh4der_mpeg2_ring_release(sh4der_mpeg2_ring_t *r, int32_t slot_handle) {
    sh4der_mpeg2_ring_slot_t *slot;
    if (!r || slot_handle < 0 || (uint32_t)slot_handle >= SH4DER_MPEG2_RING_MAX_SLOTS) {
        return;
    }
    slot = &r->slots[slot_handle];
    if (!slot->in_use) {
        return;
    }
    ring_arena_release(r, slot->payload_alloc);
    slot->payload_alloc = -1;
    slot->in_use = 0u;
}

uint32_t sh4der_mpeg2_ring_fill_pct(const sh4der_mpeg2_ring_t *r) {
    size_t used;
    uint32_t pct;
    if (!r || !r->enabled || r->arena_bytes == 0u || r->q_count == 0u) {
        return 0u;
    }
    if (r->alloc_count == 0u) {
        used = 0u;
    } else if (r->arena_head >= r->arena_tail) {
        used = r->arena_head - r->arena_tail;
    } else {
        used = (r->arena_bytes - r->arena_tail) + r->arena_head;
    }
    pct = (uint32_t)((used * 100u) / r->arena_bytes);
    if (r->max_frames > 0u) {
        uint32_t fpct = (r->q_count * 100u) / r->max_frames;
        if (fpct > pct) {
            pct = fpct;
        }
    }
    return (pct > 100u) ? 100u : pct;
}

uint32_t sh4der_mpeg2_ring_queued(const sh4der_mpeg2_ring_t *r) {
    return (r && r->enabled) ? r->q_count : 0u;
}
