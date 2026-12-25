/*
   SH4DER-PVR: sh4der_mpeg2 - Hybrid SH-4 / PVR2 + HACC MPEG-2 Video Layer

   sh4der_mpeg2.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM
*/

/** \file    sh4der_mpeg2.h
    \brief   Hybrid SH-4 + PVR2/HACC progressive MPEG-2 (ISO/IEC 13818-2) video
             decoder, playlist manifest loader, and Dreamcast renderer.

    I-frames and P-frames decode in full 8-bit YUV420 on the SH-4 (IDCT through
    SH4ZAM shz_xmtrx_* / FTRV) and upload through Holly's hardware YUV420->YUV422
    FIFO using shz_sq_memcpy32() (never sq_cpy). B-frames optionally run in
    hybrid GPU mode: Holly samples the VRAM-resident forward/backward YUV422
    reference frames with hardware bilinear half-pel filtering, adds block-exponent
    scaled RGB565 residuals, and subtracts negative residuals with HACC's 2-quad
    INV -> ADD -> INV identity.

    No forbidden calls: zero sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#ifndef SH4DER_MPEG2_H
#define SH4DER_MPEG2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <sh4zam/shz_sh4zam.h>
#include <ksma_fill.h>
#include <ksma_idct8x8.h>
#include <ksma_block2d.h>

#include "hacc/math/blend_alu.h"
#include "hacc/math/yuv_signed.h"

#ifdef _arch_dreamcast
#include <kos.h>
#include "hacc/core/sq.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** \name Dimension and capacity limits
    @{ */
#define SH4DER_MPEG2_MAX_W          640u
#define SH4DER_MPEG2_MAX_H          480u
#define SH4DER_MPEG2_MAX_MB_W       40u
#define SH4DER_MPEG2_MAX_MB_H       30u
#define SH4DER_MPEG2_MAX_MB         (SH4DER_MPEG2_MAX_MB_W * SH4DER_MPEG2_MAX_MB_H)

#define SH4DER_MPEG2_ATLAS_W        512u
#define SH4DER_MPEG2_ATLAS_H        256u
#define SH4DER_MPEG2_ATLAS_COLS     64u
#define SH4DER_MPEG2_ATLAS_MAX_BLKS 2048u

#define SH4DER_MPEG2_INTRA_W        256u
#define SH4DER_MPEG2_INTRA_H        256u
#define SH4DER_MPEG2_INTRA_COLS     32u
#define SH4DER_MPEG2_INTRA_MAX_BLKS 1024u

#define SH4DER_MPEG2_BS_BUF_BYTES   131072u

#define SH4DER_MPEG2_Q_HIGH         0u /* Full precision I/P/B decode */
#define SH4DER_MPEG2_Q_MED          1u /* B-frames: skip chroma IDCT, HACC res thresh 8 */
#define SH4DER_MPEG2_Q_FAST         2u /* B-frames: DC-only SW / HACC pos-only thresh 16 */
#define SH4DER_MPEG2_Q_SKIP_B       3u /* Skip B-frames cleanly (I/P intact) */

#define SH4DER_MPEG2_PLAYLIST_MAX   32u
#define SH4DER_MPEG2_PATH_MAX       128u
#define SH4DER_MPEG2_TITLE_MAX      64u

/* ========================================================================
   Optional RAM-Budgeted Look-Ahead Ring Buffer (Tuning Guide)
   ------------------------------------------------------------------------
   The look-ahead buffer is STRICTLY OPTIONAL. Callers that want zero extra
   RAM usage or zero pre-roll latency can skip sh4der_mpeg2_ring_init() and
   keep calling sh4der_mpeg2_decode_next() directly frame-by-frame.

   Why RAM-budgeted instead of seconds-based?
   Not all videos have the same memory cost per frame:
     - 320x240 YUV420:  112.5 KB / frame  (5.6 MB ~= 50 frames / 2.0s @ 25fps)
     - 352x288 YUV420:  148.5 KB / frame  (5.6 MB ~= 38 frames / 1.5s @ 25fps)
     - 640x480 YUV420:  450.0 KB / frame  (5.6 MB ~= 12 frames / 0.5s @ 25fps)
   Hybrid HACC GPU B-frames store only used MBs + used residual atlas rows,
   sharing ref-counted I/P snapshots across the GOP for even more headroom.

   Recommended RAM budgets (cfg.ram_budget_bytes):
     - 0 B          : Disabled / direct 1-frame decode (lowest RAM).
     - 1.5 - 2.5 MB : Embedded cutscenes inside a memory-tight DC game.
     - 5.0 - 8.0 MB : Dedicated video player on stock 16 MB Dreamcast
                      (or pass sh4der_mpeg2_ring_query_ram_budget(3MB, 8MB)).
     - > 8.0 MB     : Auto-scales on 32 MB modded Dreamcasts when max_budget=0.

   Fine-tuning knobs:
     - preroll_pct      (35 - 60): % of ring to fill on Play/Seek before audio
                        starts. Lower = faster start, higher = safer cushion.
     - decode_budget_us (10000 - 16000): max CPU time per loop tick spent
                        decoding ahead while Holly renders the previous frame.
   ======================================================================== */
#define SH4DER_MPEG2_RING_MAX_SLOTS           256u
#define SH4DER_MPEG2_RING_MAX_ALLOCS          512u
#define SH4DER_MPEG2_RING_DEFAULT_RESERVE     (3u * 1024u * 1024u)
#define SH4DER_MPEG2_RING_DEFAULT_HOST_BUDGET (6u * 1024u * 1024u)
#define SH4DER_MPEG2_RING_DEFAULT_PREROLL_PCT 45u
#define SH4DER_MPEG2_RING_DEFAULT_AHEAD_US    14000u
/** @} */

/** \name Macroblock flag bits
    @{ */
#define SH4DER_MPEG2_MB_INTRA       0x01u
#define SH4DER_MPEG2_MB_FWD         0x02u
#define SH4DER_MPEG2_MB_BWD         0x04u
#define SH4DER_MPEG2_MB_CODED       0x08u
#define SH4DER_MPEG2_MB_BIDIR       (SH4DER_MPEG2_MB_FWD | SH4DER_MPEG2_MB_BWD)
/** @} */

/** \name Residual sign mask bits
    @{ */
#define SH4DER_MPEG2_SIGN_POS       0x01u
#define SH4DER_MPEG2_SIGN_NEG       0x02u
/** @} */

/** \brief MPEG-2 picture coding type. */
typedef enum sh4der_mpeg2_pic_type {
    SH4DER_MPEG2_PIC_I = 1,
    SH4DER_MPEG2_PIC_P = 2,
    SH4DER_MPEG2_PIC_B = 3
} sh4der_mpeg2_pic_type_t;

/** \brief Active render / decode pipeline mode (live-switchable). */
typedef enum sh4der_mpeg2_mode {
    SH4DER_MPEG2_MODE_HYBRID_HACC = 0,
    SH4DER_MPEG2_MODE_HYBRID_HACC_POST = 1,
    SH4DER_MPEG2_MODE_SH4_YUV = 2,
    SH4DER_MPEG2_MODE_COUNT = 3
} sh4der_mpeg2_mode_t;

/** \brief Playlist loop mode. */
typedef enum sh4der_mpeg2_loop {
    SH4DER_MPEG2_LOOP_OFF = 0,
    SH4DER_MPEG2_LOOP_ONE = 1,
    SH4DER_MPEG2_LOOP_ALL = 2,
    SH4DER_MPEG2_LOOP_COUNT = 3
} sh4der_mpeg2_loop_t;

/** \brief Per-macroblock motion/prediction record for GPU B-frame submission. */
typedef struct sh4der_mpeg2_mb {
    uint8_t mb_x;
    uint8_t mb_y;
    uint8_t flags;
    uint8_t pad;
    int16_t mv_fwd_x;
    int16_t mv_fwd_y;
    int16_t mv_bwd_x;
    int16_t mv_bwd_y;
} sh4der_mpeg2_mb_t;

/** \brief Compact descriptor for one coded 8x8 block in a residual or intra atlas. */
typedef struct sh4der_mpeg2_res_blk {
    uint16_t dst_x;
    uint16_t dst_y;
    uint16_t atlas_idx;
    uint8_t  exp_shift;
    uint8_t  sign_mask;
} sh4der_mpeg2_res_blk_t;

/** \brief One decoded video frame in display order. */
typedef struct sh4der_mpeg2_frame {
    uint32_t width;
    uint32_t height;
    uint32_t mb_w;
    uint32_t mb_h;
    uint8_t  pic_type;
    uint8_t  is_gpu_bframe;
    uint8_t  ref_slot;
    uint8_t  fwd_slot;
    uint8_t  bwd_slot;
    uint8_t  pad[3];
    uint32_t frame_index;
    uint32_t decode_us;
    uint32_t ref_uid;
    uint32_t fwd_ref_uid;
    uint32_t bwd_ref_uid;
    uint64_t stream_byte_off;

    /* Valid when !is_gpu_bframe (I/P frames or SH-4 B-frame mode). */
    const uint8_t *y;
    const uint8_t *cb;
    const uint8_t *cr;

    /* Optional buffered reference plane pointers (valid for queued GPU B-frames). */
    const uint8_t *fwd_y;
    const uint8_t *fwd_cb;
    const uint8_t *fwd_cr;
    const uint8_t *bwd_y;
    const uint8_t *bwd_cb;
    const uint8_t *bwd_cr;

    /* Valid when is_gpu_bframe (hybrid GPU B-frame mode). */
    uint32_t mb_count;
    const sh4der_mpeg2_mb_t *mbs;
    uint32_t pos_blk_count;
    uint32_t neg_blk_count;
    const sh4der_mpeg2_res_blk_t *pos_blks;
    const sh4der_mpeg2_res_blk_t *neg_blks;
    const uint16_t *pos_atlas_565;
    const uint16_t *neg_atlas_565;
    uint32_t intra_blk_count;
    const sh4der_mpeg2_res_blk_t *intra_blks;
    const uint16_t *intra_atlas_565;
} sh4der_mpeg2_frame_t;

/** \brief Decoder instance state. Allocate statically or on the heap. */
typedef struct sh4der_mpeg2_dec {
    /* Bitstream input source (file or memory). */
    FILE          *fp;
    const uint8_t *mem;
    size_t         mem_size;
    size_t         mem_pos;
    uint64_t       file_size;
    uint64_t       buf_file_off;
    uint8_t        bs_buf[SH4DER_MPEG2_BS_BUF_BYTES] __attribute__((aligned(32)));
    size_t         bs_len;
    size_t         bs_pos;
    uint64_t       bit_buf;
    int            bit_cnt;
    int            eof;

    /* Sequence & picture headers. */
    int      seq_valid;
    int      is_mpeg2;
    uint32_t width;
    uint32_t height;
    uint32_t mb_w;
    uint32_t mb_h;
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t frame_rate_code;
    float    fps;
    uint8_t  intra_quant[64] __attribute__((aligned(8)));
    uint8_t  non_intra_quant[64] __attribute__((aligned(8)));

    /* Picture coding extension. */
    int f_code[2][2];
    int intra_dc_precision;
    int picture_structure;
    int frame_pred_frame_dct;
    int concealment_mv;
    int q_scale_type;
    int intra_vlc_format;
    int alternate_scan;

    /* Current picture state. */
    uint8_t cur_pic_type;
    uint8_t fwd_slot;
    uint8_t bwd_slot;
    uint8_t has_fwd;
    uint8_t has_bwd;
    uint8_t pending_ref;
    uint8_t pending_ref_slot;
    uint8_t pending_ref_type;
    uint8_t flushed_eof;
    uint8_t b_quality;
    uint8_t ref_gen[2];
    uint32_t ref_uid[2];
    uint32_t next_ref_uid;
    int     quant_scale;
    int     dc_pred[3];
    int     pmv[2][2][2];

    uint32_t display_index;
    uint32_t decode_index;

    /* 32-byte aligned YUV420 reference & B-frame scratch planes. */
    uint8_t *ref_y[2];
    uint8_t *ref_cb[2];
    uint8_t *ref_cr[2];
    uint8_t *b_y;
    uint8_t *b_cb;
    uint8_t *b_cr;

    /* Hybrid GPU B-frame tables and compact RGB565 atlases. */
    sh4der_mpeg2_mb_t      mbs[SH4DER_MPEG2_MAX_MB];
    uint32_t               mb_count;
    sh4der_mpeg2_res_blk_t pos_blks[SH4DER_MPEG2_ATLAS_MAX_BLKS];
    sh4der_mpeg2_res_blk_t neg_blks[SH4DER_MPEG2_ATLAS_MAX_BLKS];
    uint32_t               pos_blk_count;
    uint32_t               neg_blk_count;
    uint16_t              *pos_atlas_565;
    uint16_t              *neg_atlas_565;
    sh4der_mpeg2_res_blk_t intra_blks[SH4DER_MPEG2_INTRA_MAX_BLKS];
    uint32_t               intra_blk_count;
    uint16_t              *intra_atlas_565;

    int allocated;
} sh4der_mpeg2_dec_t;

/** \brief One video entry in a playlist manifest. */
typedef struct sh4der_mpeg2_entry {
    char     title[SH4DER_MPEG2_TITLE_MAX];
    char     m2v_path[SH4DER_MPEG2_PATH_MAX];
    char     wav_path[SH4DER_MPEG2_PATH_MAX];
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t duration_sec;
} sh4der_mpeg2_entry_t;

/** \brief Loaded playlist of videos. */
typedef struct sh4der_mpeg2_playlist {
    sh4der_mpeg2_entry_t items[SH4DER_MPEG2_PLAYLIST_MAX];
    uint32_t             count;
} sh4der_mpeg2_playlist_t;

/* ------------------------------------------------------------------------ */
/* Core decoder API (host + Dreamcast)                                      */
/* ------------------------------------------------------------------------ */

/** \brief Allocate decoder frame planes and atlases (32-byte aligned). Returns 0 on success. */
int sh4der_mpeg2_init(sh4der_mpeg2_dec_t *dec);

/** \brief Free decoder buffers and close any open file. */
void sh4der_mpeg2_free(sh4der_mpeg2_dec_t *dec);

/** \brief Open an MPEG-2 elementary video file (.m2v) for streaming decode. */
int sh4der_mpeg2_open_file(sh4der_mpeg2_dec_t *dec, const char *path);

/** \brief Open an MPEG-2 elementary video stream from an in-memory buffer. */
int sh4der_mpeg2_open_mem(sh4der_mpeg2_dec_t *dec, const uint8_t *data, size_t size);

/** \brief Close the currently open stream without freeing reusable buffers. */
void sh4der_mpeg2_close(sh4der_mpeg2_dec_t *dec);

/** \brief Seek to byte_offset and snap forward to the next sequence/GOP/I-frame header. */
int sh4der_mpeg2_seek_byte(sh4der_mpeg2_dec_t *dec, uint64_t byte_offset);

/** \brief Current approximate byte offset in the input stream. */
uint64_t sh4der_mpeg2_tell_byte(const sh4der_mpeg2_dec_t *dec);

/** \brief Decode the next display-order frame. Returns 1 on frame, 0 on EOF, <0 on error. */
int sh4der_mpeg2_decode_next(sh4der_mpeg2_dec_t *dec,
                             bool gpu_bframe_mode,
                             sh4der_mpeg2_frame_t *out_frame);

/** \brief 8x8 2D IDCT using SH4ZAM XMTRX / FTRV (even/odd matrix split). */
void sh4der_mpeg2_idct_8x8(const int16_t in[64], int16_t out[64]);

/** \brief Pack one row of 16x16 macroblocks from planar YUV420 into Holly's
    384-byte MB format (64B U + 64B V + 256B Y), padded to dst_mb_w columns. */
void sh4der_mpeg2_pack_yuv420_mb_row(uint8_t *dst_mb,
                                     uint32_t dst_mb_w,
                                     const uint8_t *y_plane,
                                     const uint8_t *cb_plane,
                                     const uint8_t *cr_plane,
                                     uint32_t mb_w,
                                     uint32_t mb_h,
                                     uint32_t mb_y);

/** \brief Portable host reference model for Holly/HACC B-frame reconstruction.
    Simulates YUV422 ref sampling + bilinear half-pel + 0x80 bidir blend +
    block-exponent RGB565 pos add + INV->ADD->INV neg subtraction. */
void sh4der_mpeg2_hacc_bframe_ref_rgb(const sh4der_mpeg2_dec_t *dec,
                                      const sh4der_mpeg2_frame_t *frame,
                                      uint8_t *out_rgb);

/* ------------------------------------------------------------------------ */
/* Playlist manifest API (host + Dreamcast)                                 */
/* ------------------------------------------------------------------------ */

/** \brief Fill playlist with the built-in default video entry. */
void sh4der_mpeg2_playlist_init_default(sh4der_mpeg2_playlist_t *pl);

/** \brief Parse pipe-delimited playlist text into pl. Returns entry count. */
uint32_t sh4der_mpeg2_playlist_parse_buffer(sh4der_mpeg2_playlist_t *pl,
                                            const char *text,
                                            const char *base_dir);

/** \brief Set dynamic B-frame quality level (SH4DER_MPEG2_Q_HIGH..SKIP_B). */
void sh4der_mpeg2_set_b_quality(sh4der_mpeg2_dec_t *dec, uint8_t level);

/** \brief Load playlist manifest from disk. Returns 0 on success, -1 if missing. */
int sh4der_mpeg2_playlist_load_file(sh4der_mpeg2_playlist_t *pl,
                                    const char *manifest_path);

/* ------------------------------------------------------------------------ */
/* Optional RAM-budgeted look-ahead ring buffer API (host + Dreamcast)      */
/* ------------------------------------------------------------------------ */

/** \brief Configuration for the optional look-ahead frame ring buffer. */
typedef struct sh4der_mpeg2_ring_cfg {
    size_t   ram_budget_bytes; /**< 0 = disabled (zero extra RAM). */
    uint32_t max_frames;       /**< 0 = auto (limited only by RAM budget & MAX_SLOTS). */
    uint32_t preroll_pct;      /**< Target fill % on Play/Seek (recommended 35..60). */
    uint32_t decode_budget_us; /**< Max look-ahead decode time per tick (e.g. 14000). */
} sh4der_mpeg2_ring_cfg_t;

typedef struct sh4der_mpeg2_ring_alloc {
    size_t   off;
    size_t   len;
    uint32_t ref_uid;
    uint16_t refcount;
    uint16_t pad;
} sh4der_mpeg2_ring_alloc_t;

typedef struct sh4der_mpeg2_ring_slot {
    sh4der_mpeg2_frame_t frame;
    int32_t              payload_alloc;
    int32_t              fwd_alloc;
    int32_t              bwd_alloc;
    uint8_t              in_use;
    uint8_t              pad[3];
} sh4der_mpeg2_ring_slot_t;

/** \brief Single-arena RAM-budgeted decoded frame ring buffer. */
typedef struct sh4der_mpeg2_ring {
    uint8_t                  *arena;
    size_t                    arena_bytes;
    size_t                    arena_head;
    size_t                    arena_tail;

    sh4der_mpeg2_ring_alloc_t allocs[SH4DER_MPEG2_RING_MAX_ALLOCS];
    uint32_t                  alloc_head;
    uint32_t                  alloc_tail;
    uint32_t                  alloc_count;

    sh4der_mpeg2_ring_slot_t  slots[SH4DER_MPEG2_RING_MAX_SLOTS];
    uint16_t                  queue[SH4DER_MPEG2_RING_MAX_SLOTS];
    uint32_t                  q_head;
    uint32_t                  q_tail;
    uint32_t                  q_count;

    int32_t                   cached_ref_alloc[2];
    uint32_t                  cached_ref_uid[2];

    uint32_t                  coded_w;
    uint32_t                  coded_h;
    size_t                    y_bytes;
    size_t                    c_bytes;
    size_t                    yuv_bytes;

    uint32_t                  max_frames;
    uint32_t                  preroll_pct;
    uint32_t                  decode_budget_us;
    uint64_t                  tail_byte_off;

    uint8_t                   enabled;
    uint8_t                   eof;
    uint8_t                   allocated;
    uint8_t                   pad;
} sh4der_mpeg2_ring_t;

/** \brief Query available RAM for the ring buffer after reserving reserve_bytes.
    If max_budget_bytes > 0, clamps the result to max_budget_bytes. */
size_t sh4der_mpeg2_ring_query_ram_budget(size_t reserve_bytes, size_t max_budget_bytes);

/** \brief Initialize optional ring buffer. Passing NULL or ram_budget_bytes==0
    cleanly disables buffering and returns 0. */
int sh4der_mpeg2_ring_init(sh4der_mpeg2_ring_t *r, const sh4der_mpeg2_ring_cfg_t *cfg);

/** \brief Free ring buffer arena and reset state. */
void sh4der_mpeg2_ring_free(sh4der_mpeg2_ring_t *r);

/** \brief Flush all queued frames in O(1) without freeing the arena. */
void sh4der_mpeg2_ring_reset(sh4der_mpeg2_ring_t *r);

/** \brief True if the ring has room for at least one worst-case frame + ref. */
bool sh4der_mpeg2_ring_can_accept(const sh4der_mpeg2_ring_t *r,
                                  const sh4der_mpeg2_dec_t *dec,
                                  bool gpu_bframe_mode);

/** \brief Decode one frame ahead into the ring. Returns 1 queued, 0 full/EOF, <0 error. */
int sh4der_mpeg2_ring_decode_one(sh4der_mpeg2_ring_t *r,
                                 sh4der_mpeg2_dec_t *dec,
                                 bool gpu_bframe_mode);

/** \brief Decode ahead until fill_pct >= preroll_pct, full, EOF, or max_us elapsed. */
uint32_t sh4der_mpeg2_ring_preroll(sh4der_mpeg2_ring_t *r,
                                   sh4der_mpeg2_dec_t *dec,
                                   bool gpu_bframe_mode,
                                   uint32_t max_us);

/** \brief Pop oldest queued frame. Call sh4der_mpeg2_ring_release() after upload/replace. */
int sh4der_mpeg2_ring_pop(sh4der_mpeg2_ring_t *r,
                          sh4der_mpeg2_frame_t *out_frame,
                          int32_t *out_slot_handle);

/** \brief Release a previously popped slot handle and reclaim contiguous arena space. */
void sh4der_mpeg2_ring_release(sh4der_mpeg2_ring_t *r, int32_t slot_handle);

/** \brief Return current ring fill percentage (0..100). */
uint32_t sh4der_mpeg2_ring_fill_pct(const sh4der_mpeg2_ring_t *r);

/** \brief Return number of decoded frames currently queued ahead. */
uint32_t sh4der_mpeg2_ring_queued(const sh4der_mpeg2_ring_t *r);

#ifdef _arch_dreamcast
/* ------------------------------------------------------------------------ */
/* Dreamcast PVR2 + HACC backend (multi-slot VRAM streaming ring)           */
/* ------------------------------------------------------------------------ */

#define SH4DER_MPEG2_PVR_MAX_SLOTS  16u

typedef struct sh4der_mpeg2_pvr_qitem {
    uint8_t  vram_slot;
    uint8_t  pic_type;
    uint8_t  ref_slot;
    uint8_t  pad;
    uint32_t frame_index;
    uint32_t decode_us;
    uint32_t ref_uid;
    uint64_t stream_byte_off;
} sh4der_mpeg2_pvr_qitem_t;

typedef struct sh4der_mpeg2_pvr {
    uint32_t       tex_w;
    uint32_t       tex_h;
    uint32_t       tex_mb_w;
    uint32_t       video_w;
    uint32_t       video_h;
    uint32_t       mb_w;
    uint32_t       mb_h;

    /* Multi-slot VRAM YUV422 streaming pool (auto-sized from pvr_mem_available()). */
    pvr_ptr_t      vram_tex[SH4DER_MPEG2_PVR_MAX_SLOTS];
    pvr_poly_hdr_t hdr_vram_op[SH4DER_MPEG2_PVR_MAX_SLOTS];
    pvr_poly_hdr_t hdr_vram_bidir_tr[SH4DER_MPEG2_PVR_MAX_SLOTS];
    uint32_t       vram_slot_uid[SH4DER_MPEG2_PVR_MAX_SLOTS];
    uint32_t       vram_cap;
    uint8_t        vram_write_next;
    uint8_t        disp_vram_slot;
    uint8_t        prev_disp_vram_slot;
    uint8_t        ref_vram_slot[2];

    /* Double-buffered Hybrid HACC residual/intra atlases (TA/CORE overlap). */
    pvr_ptr_t      pos_atlas_vram[2];
    pvr_ptr_t      neg_atlas_vram[2];
    pvr_ptr_t      intra_atlas_vram[2];
    pvr_poly_hdr_t hdr_pos_tr[2];
    pvr_poly_hdr_t hdr_neg_tr[2];
    pvr_poly_hdr_t hdr_intra_op[2];
    uint8_t        atlas_bank;

    /* Zero-copy VRAM display queue for SH-4 YUV & I/P streaming. */
    sh4der_mpeg2_pvr_qitem_t vq[SH4DER_MPEG2_PVR_MAX_SLOTS];
    uint8_t        vq_head;
    uint8_t        vq_tail;
    uint8_t        vq_count;
    uint8_t        slot_queued[SH4DER_MPEG2_PVR_MAX_SLOTS];

    pvr_poly_hdr_t hdr_post_acc2_load;
    hacc_alu_t     alu;

    /* 32-byte aligned YUV420 MB staging buffer for shz_sq_memcpy32() upload. */
    uint8_t       *mb_stage;
    size_t         mb_stage_bytes;

    int            initialized;
} sh4der_mpeg2_pvr_t;

/** \brief Allocate VRAM textures, staging buffer, and compile PVR2/HACC headers. */
int sh4der_mpeg2_pvr_init(sh4der_mpeg2_pvr_t *p, uint32_t video_w, uint32_t video_h);

/** \brief Free all VRAM and RAM resources owned by the PVR backend. */
void sh4der_mpeg2_pvr_free(sh4der_mpeg2_pvr_t *p);

/** \brief Reset the VRAM display queue and ref residency tags (O(1)). */
void sh4der_mpeg2_pvr_ring_reset(sh4der_mpeg2_pvr_t *p);

/** \brief True if the VRAM streaming ring has room for another YUV frame. */
bool sh4der_mpeg2_pvr_ring_has_space(const sh4der_mpeg2_pvr_t *p);

/** \brief Stream a decoded YUV420 frame directly into a free VRAM slot and queue it. */
int sh4der_mpeg2_pvr_ring_push_yuv(sh4der_mpeg2_pvr_t *p, const sh4der_mpeg2_frame_t *frame);

/** \brief Zero-copy pop of the oldest VRAM-queued frame for immediate display. */
int sh4der_mpeg2_pvr_ring_pop(sh4der_mpeg2_pvr_t *p, sh4der_mpeg2_frame_t *out_frame);

/** \brief Number of decoded frames currently waiting in VRAM. */
uint32_t sh4der_mpeg2_pvr_ring_queued(const sh4der_mpeg2_pvr_t *p);

/** \brief Upload decoded frame data to VRAM using shz_sq_memcpy32() (never sq_cpy). */
void sh4der_mpeg2_pvr_upload_frame(sh4der_mpeg2_pvr_t *p,
                                   const sh4der_mpeg2_dec_t *dec,
                                   const sh4der_mpeg2_frame_t *frame);

/** \brief Emit opaque list quads (I/P full quad, or B-frame base prediction + intra). */
void sh4der_mpeg2_pvr_draw_op(const sh4der_mpeg2_pvr_t *p,
                              const sh4der_mpeg2_frame_t *frame,
                              float x0, float y0, float x1, float y1);

/** \brief Emit pre-sorted translucent list quads (bidir + pos + INV->neg->INV + ACC2 post). */
void sh4der_mpeg2_pvr_draw_tr(const sh4der_mpeg2_pvr_t *p,
                              const sh4der_mpeg2_frame_t *frame,
                              sh4der_mpeg2_mode_t mode,
                              float x0, float y0, float x1, float y1);
#endif /* _arch_dreamcast */

#ifdef __cplusplus
}
#endif

#endif /* SH4DER_MPEG2_H */
