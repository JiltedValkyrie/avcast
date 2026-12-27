!!
!  AVCast: Hand-Written SuperH SH-4 Assembly Kernels for MPEG-1 / MPEG-2
!
!  sh4_mpeg2_asm.S
!  Copyright (c) 2026 Jilted Valkyrie
!  See LICENSE.
!
!  Target: Renesas/Hitachi SH-4 (Dreamcast, little-endian, -m4-single)
!  ABI:    Args in r4..r7, stack args at @(0,r15)+, callee-saved r8..r14.
!!

! ============================================================================
! 1. void sh4_m2_block8x8_store_u8_asm(uint8_t *dst, int stride, const int16_t *blk)
!    r4 = dst (at lx, ly), r5 = stride, r6 = blk (int16_t[64])
!    Clamps each int16 to [0..255] and stores 8x8 bytes.
! ============================================================================
    .section .text._sh4_m2_block8x8_store_u8_asm, "ax", %progbits
    .globl _sh4_m2_block8x8_store_u8_asm
    .align 5
_sh4_m2_block8x8_store_u8_asm:
    mov     #-1, r3
    extu.b  r3, r3              ! r3 = 255
    add     #-8, r5             ! r5 = stride - 8
    mov     #8, r7              ! 8 rows
.Lm2s_row:
    mov     #8, r2              ! 8 pixels
.Lm2s_px:
    mov.w   @r6+, r0
    cmp/pz  r0
    bt      1f
    mov     #0, r0
1:  cmp/hi  r3, r0
    bf      2f
    mov     r3, r0
2:  mov.b   r0, @r4
    dt      r2
    bf.s    .Lm2s_px
    add     #1, r4              ! delay: dst++

    dt      r7
    bf.s    .Lm2s_row
    add     r5, r4              ! delay: dst += stride - 8

    rts
    nop


! ============================================================================
! 2. void sh4_m2_block8x8_add_u8_asm(uint8_t *dst, int stride, const int16_t *blk)
!    r4 = dst (at lx, ly), r5 = stride, r6 = blk (int16_t[64])
!    Adds residual int16 to uint8 dst, clamps to [0..255], stores 8x8 bytes.
! ============================================================================
    .section .text._sh4_m2_block8x8_add_u8_asm, "ax", %progbits
    .globl _sh4_m2_block8x8_add_u8_asm
    .align 5
_sh4_m2_block8x8_add_u8_asm:
    mov     #-1, r3
    extu.b  r3, r3              ! r3 = 255
    add     #-8, r5             ! r5 = stride - 8
    mov     #8, r7              ! 8 rows
.Lm2a_row:
    mov     #8, r2              ! 8 pixels
.Lm2a_px:
    mov.b   @r4, r1
    extu.b  r1, r1
    mov.w   @r6+, r0
    add     r1, r0
    cmp/pz  r0
    bt      1f
    mov     #0, r0
1:  cmp/hi  r3, r0
    bf      2f
    mov     r3, r0
2:  mov.b   r0, @r4
    dt      r2
    bf.s    .Lm2a_px
    add     #1, r4              ! delay: dst++

    dt      r7
    bf.s    .Lm2a_row
    add     r5, r4              ! delay: dst += stride - 8

    rts
    nop


! ============================================================================
! 3. void sh4_m2_pack_yuv420_mb_row_asm(uint8_t *dst_mb,
!                                       const uint8_t *y_row,
!                                       const uint8_t *cb_row,
!                                       const uint8_t *cr_row,
!                                       uint32_t y_stride,
!                                       uint32_t c_stride,
!                                       uint32_t mb_w)
!    r4 = dst_mb (32-byte aligned, 384 bytes/MB: 64B Cb, 64B Cr, 4x64B Y)
!    r5 = y_row  (y_plane + mb_y * 16 * y_stride, 4-byte aligned)
!    r6 = cb_row (cb_plane + mb_y * 8 * c_stride, 4-byte aligned)
!    r7 = cr_row (cr_plane + mb_y * 8 * c_stride, 4-byte aligned)
!    @(0,r15) = y_stride (multiple of 16)
!    @(4,r15) = c_stride (multiple of 8)
!    @(8,r15) = mb_w
!
!    Uses 32-bit mov.l pairs (8 bytes/iter) with pref cache prefetching.
! ============================================================================
    .section .text._sh4_m2_pack_yuv420_mb_row_asm, "ax", %progbits
    .globl _sh4_m2_pack_yuv420_mb_row_asm
    .align 5
_sh4_m2_pack_yuv420_mb_row_asm:
    mov.l   r8,  @-r15
    mov.l   r9,  @-r15
    mov.l   r10, @-r15
    mov.l   r11, @-r15
    mov.l   r12, @-r15          ! 5 regs pushed = 20 bytes

    mov.l   @(20, r15), r8      ! y_stride
    mov.l   @(24, r15), r9      ! c_stride
    mov.l   @(28, r15), r10     ! mb_w (loop counter)

    ! r11 = 8 * y_stride (offset to bottom two 8x8 Y sub-blocks)
    mov     r8, r11
    shll2   r11
    shll    r11                 ! r11 = y_stride * 8

.Lm2p_mb:
    pref    @r5                 ! prefetch Y row
    ! --- 1. 8x8 Cb -> dst[0..63] ---
    mov     r6, r12
    mov     #8, r3
.Lm2p_cb:
    mov.l   @r12, r0
    mov.l   @(4, r12), r1
    mov.l   r0, @r4
    mov.l   r1, @(4, r4)
    add     #8, r4
    dt      r3
    bf.s    .Lm2p_cb
    add     r9, r12             ! delay: cb += c_stride

    ! --- 2. 8x8 Cr -> dst[64..127] ---
    mov     r7, r12
    mov     #8, r3
.Lm2p_cr:
    mov.l   @r12, r0
    mov.l   @(4, r12), r1
    mov.l   r0, @r4
    mov.l   r1, @(4, r4)
    add     #8, r4
    dt      r3
    bf.s    .Lm2p_cr
    add     r9, r12             ! delay: cr += c_stride

    ! --- 3. Y top-left 8x8 -> dst[128..191] ---
    mov     r5, r12
    mov     #8, r3
.Lm2p_y0:
    mov.l   @r12, r0
    mov.l   @(4, r12), r1
    mov.l   r0, @r4
    mov.l   r1, @(4, r4)
    add     #8, r4
    dt      r3
    bf.s    .Lm2p_y0
    add     r8, r12             ! delay: y += y_stride

    ! --- 4. Y top-right 8x8 -> dst[192..255] ---
    mov     r5, r12
    add     #8, r12
    mov     #8, r3
.Lm2p_y1:
    mov.l   @r12, r0
    mov.l   @(4, r12), r1
    mov.l   r0, @r4
    mov.l   r1, @(4, r4)
    add     #8, r4
    dt      r3
    bf.s    .Lm2p_y1
    add     r8, r12             ! delay: y += y_stride

    ! --- 5. Y bottom-left 8x8 -> dst[256..319] ---
    mov     r5, r12
    add     r11, r12
    mov     #8, r3
.Lm2p_y2:
    mov.l   @r12, r0
    mov.l   @(4, r12), r1
    mov.l   r0, @r4
    mov.l   r1, @(4, r4)
    add     #8, r4
    dt      r3
    bf.s    .Lm2p_y2
    add     r8, r12             ! delay: y += y_stride

    ! --- 6. Y bottom-right 8x8 -> dst[320..383] ---
    mov     r5, r12
    add     r11, r12
    add     #8, r12
    mov     #8, r3
.Lm2p_y3:
    mov.l   @r12, r0
    mov.l   @(4, r12), r1
    mov.l   r0, @r4
    mov.l   r1, @(4, r4)
    add     #8, r4
    dt      r3
    bf.s    .Lm2p_y3
    add     r8, r12             ! delay: y += y_stride

    add     #16, r5             ! next MB Y (+16 px)
    add     #8,  r6             ! next MB Cb (+8 px)
    dt      r10
    bf.s    .Lm2p_mb
    add     #8,  r7             ! delay: next MB Cr (+8 px)

    mov.l   @r15+, r12
    mov.l   @r15+, r11
    mov.l   @r15+, r10
    mov.l   @r15+, r9
    rts
    mov.l   @r15+, r8           ! delay: restore r8
