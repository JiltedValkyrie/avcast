!!
!  AVCast: Hand-Written SuperH SH-4 Assembly Kernels for H.264 Baseline
!
!  sh4_h264_asm.S
!  Copyright (c) 2026 Jilted Valkyrie
!  See LICENSE.
!
!  Target: Renesas/Hitachi SH-4 (Dreamcast, little-endian, -m4-single)
!  ABI:    Args in r4..r7, stack args at @(0,r15)+, callee-saved r8..r14.
!  Note:   Every branch delay slot is explicitly filled and documented.
!!

! ============================================================================
! 1. void sh4_h264_idct4x4_add_asm(uint8_t *dst, int stride, int16_t *block)
!    r4 = dst, r5 = stride, r6 = block (int16_t[16], modified in-place)
! ============================================================================
    .section .text._sh4_h264_idct4x4_add_asm, "ax", %progbits
    .globl _sh4_h264_idct4x4_add_asm
    .align 5
_sh4_h264_idct4x4_add_asm:
    mov.l   r8,  @-r15
    mov.l   r9,  @-r15
    mov.l   r10, @-r15
    mov.l   r11, @-r15
    mov.l   r12, @-r15
    mov.l   r13, @-r15
    mov.l   r14, @-r15

    ! --- Pass 1: 4 rows in-place on block[0..15] ---
    mov     r6, r7              ! r7 = row ptr
    mov     #4, r14             ! r14 = row counter
.Lidct_row:
    mov.w   @r7+, r0            ! c0
    mov.w   @r7+, r1            ! c1
    mov.w   @r7+, r2            ! c2
    mov.w   @r7+, r3            ! c3

    mov     r0, r8
    add     r2, r8              ! z0 = c0 + c2
    mov     r0, r9
    sub     r2, r9              ! z1 = c0 - c2

    mov     r1, r10
    shar    r10                 ! c1 >> 1
    sub     r3, r10             ! z2 = (c1 >> 1) - c3

    mov     r3, r11
    shar    r11                 ! c3 >> 1
    add     r1, r11             ! z3 = c1 + (c3 >> 1)

    mov     r8, r0
    add     r11, r0             ! o0 = z0 + z3
    mov     r9, r1
    add     r10, r1             ! o1 = z1 + z2
    mov     r9, r2
    sub     r10, r2             ! o2 = z1 - z2
    mov     r8, r3
    sub     r11, r3             ! o3 = z0 - z3

    ! Store back into r7-8..r7-2
    mov.w   r3, @-r7
    mov.w   r2, @-r7
    mov.w   r1, @-r7
    mov.w   r0, @-r7
    dt      r14
    bf.s    .Lidct_row
    add     #8, r7              ! delay: advance to next row (4 * int16)

    ! --- Pass 2: 4 columns + add to dst + clamp [0, 255] ---
    mov     #-6, r14            ! shift amount for shad (>> 6)
    mov     #4, r13             ! column counter
    mov     #-1, r12
    extu.b  r12, r12            ! r12 = 255 (unsigned)
.Lidct_col:
    mov     r6, r7
    mov.w   @r7, r0             ! c0 = block[0 + col]
    add     #8, r7
    mov.w   @r7, r1             ! c1 = block[4 + col]
    add     #8, r7
    mov.w   @r7, r2             ! c2 = block[8 + col]
    add     #8, r7
    mov.w   @r7, r3             ! c3 = block[12 + col]

    mov     r0, r8
    add     r2, r8              ! z0 = c0 + c2
    mov     r0, r9
    sub     r2, r9              ! z1 = c0 - c2

    mov     r1, r10
    shar    r10
    sub     r3, r10             ! z2 = (c1 >> 1) - c3

    mov     r3, r11
    shar    r11
    add     r1, r11             ! z3 = c1 + (c3 >> 1)

    mov     r4, r7              ! r7 = dst + col

    ! Row 0: dst[0*stride + col] += (z0 + z3 + 32) >> 6
    mov     r8, r0
    add     r11, r0
    add     #32, r0
    shad    r14, r0
    mov.b   @r7, r1
    extu.b  r1, r1
    add     r1, r0
    cmp/pz  r0
    bt      1f
    mov     #0, r0
1:  cmp/hi  r12, r0
    bf      2f
    mov     r12, r0
2:  mov.b   r0, @r7
    add     r5, r7

    ! Row 1: dst[1*stride + col] += (z1 + z2 + 32) >> 6
    mov     r9, r0
    add     r10, r0
    add     #32, r0
    shad    r14, r0
    mov.b   @r7, r1
    extu.b  r1, r1
    add     r1, r0
    cmp/pz  r0
    bt      3f
    mov     #0, r0
3:  cmp/hi  r12, r0
    bf      4f
    mov     r12, r0
4:  mov.b   r0, @r7
    add     r5, r7

    ! Row 2: dst[2*stride + col] += (z1 - z2 + 32) >> 6
    mov     r9, r0
    sub     r10, r0
    add     #32, r0
    shad    r14, r0
    mov.b   @r7, r1
    extu.b  r1, r1
    add     r1, r0
    cmp/pz  r0
    bt      5f
    mov     #0, r0
5:  cmp/hi  r12, r0
    bf      6f
    mov     r12, r0
6:  mov.b   r0, @r7
    add     r5, r7

    ! Row 3: dst[3*stride + col] += (z0 - z3 + 32) >> 6
    mov     r8, r0
    sub     r11, r0
    add     #32, r0
    shad    r14, r0
    mov.b   @r7, r1
    extu.b  r1, r1
    add     r1, r0
    cmp/pz  r0
    bt      7f
    mov     #0, r0
7:  cmp/hi  r12, r0
    bf      8f
    mov     r12, r0
8:  mov.b   r0, @r7

    add     #2, r6              ! next column in block (int16)
    dt      r13
    bf.s    .Lidct_col
    add     #1, r4              ! delay: next column in dst

    mov.l   @r15+, r14
    mov.l   @r15+, r13
    mov.l   @r15+, r12
    mov.l   @r15+, r11
    mov.l   @r15+, r10
    mov.l   @r15+, r9
    rts
    mov.l   @r15+, r8           ! delay: restore r8


! ============================================================================
! 2. void sh4_h264_idct4x4_dc_add_asm(uint8_t *dst, int stride, int32_t dc_val)
!    r4 = dst, r5 = stride, r6 = dc_val
! ============================================================================
    .section .text._sh4_h264_idct4x4_dc_add_asm, "ax", %progbits
    .globl _sh4_h264_idct4x4_dc_add_asm
    .align 5
_sh4_h264_idct4x4_dc_add_asm:
    add     #32, r6
    mov     #-6, r0
    shad    r0, r6              ! r6 = (dc_val + 32) >> 6
    mov     #-1, r3
    extu.b  r3, r3              ! r3 = 255
    mov     #4, r7              ! 4 rows
.Ldc_row:
    mov     #4, r2              ! 4 pixels
    mov     r4, r1
.Ldc_px:
    mov.b   @r1, r0
    extu.b  r0, r0
    add     r6, r0
    cmp/pz  r0
    bt      1f
    mov     #0, r0
1:  cmp/hi  r3, r0
    bf      2f
    mov     r3, r0
2:  mov.b   r0, @r1
    dt      r2
    bf.s    .Ldc_px
    add     #1, r1              ! delay: next pixel

    dt      r7
    bf.s    .Ldc_row
    add     r5, r4              ! delay: next row

    rts
    nop


! ============================================================================
! 3. void sh4_h264_mc_copy_asm(uint8_t *dst, const uint8_t *src,
!                              int dst_stride, int src_stride, int w, int h)
!    r4 = dst, r5 = src, r6 = dst_stride, r7 = src_stride
!    @(0,r15) = w (even >= 2), @(4,r15) = h (>= 2)
! ============================================================================
    .section .text._sh4_h264_mc_copy_asm, "ax", %progbits
    .globl _sh4_h264_mc_copy_asm
    .align 5
_sh4_h264_mc_copy_asm:
    mov.l   @(0, r15), r2       ! r2 = w
    mov.l   @(4, r15), r3       ! r3 = h
    sub     r2, r6              ! r6 = dst_stride - w
    sub     r2, r7              ! r7 = src_stride - w
    shlr    r2                  ! r2 = w / 2 (copy 2 bytes per iter)
.Lcp_row:
    mov     r2, r1
.Lcp_px:
    mov.b   @r5+, r0
    mov.b   r0, @r4
    mov.b   @r5+, r0
    mov.b   r0, @(1, r4)
    dt      r1
    bf.s    .Lcp_px
    add     #2, r4              ! delay: dst += 2

    add     r6, r4              ! dst += dst_stride - w
    dt      r3
    bf.s    .Lcp_row
    add     r7, r5              ! delay: src += src_stride - w

    rts
    nop


! ============================================================================
! 4. void sh4_h264_qpel_h_asm(uint8_t *dst, const uint8_t *src,
!                             int dst_stride, int src_stride, int w, int h)
!    6-register sliding window, multiplier-free shift-add 6-tap filter:
!      t = ((s2 + s3) << 2) - (s1 + s4)
!      out = clip_u8((t + (t << 2) + s0 + s5 + 16) >> 5)
! ============================================================================
    .section .text._sh4_h264_qpel_h_asm, "ax", %progbits
    .globl _sh4_h264_qpel_h_asm
    .align 5
_sh4_h264_qpel_h_asm:
    mov.l   r8,  @-r15
    mov.l   r9,  @-r15
    mov.l   r10, @-r15
    mov.l   r11, @-r15
    mov.l   r12, @-r15
    mov.l   r13, @-r15
    mov.l   r14, @-r15          ! 7 regs pushed = 28 bytes

    mov.l   @(28, r15), r14     ! r14 = w
    mov.l   @(32, r15), r3      ! r3  = h
    mov.l   r14, @-r15          ! save w at @(0, r15)
    mov.l   r3,  @-r15          ! save h at @(4, r15) -> actually h at @(0,r15), w at @(4,r15)
    ! Stack: @(0,r15) = h, @(4,r15) = w

    sub     r14, r6             ! r6 = dst_stride - w
    ! src advances by (w + 5) per row when reading [-2 .. w+2], so step = src_stride - (w + 5)
    add     #5, r14
    sub     r14, r7             ! r7 = src_stride - (w + 5)
    add     #-2, r5             ! r5 = src - 2

    mov     #-1, r14
    extu.b  r14, r14            ! r14 = 255
.Lqh_row:
    ! Prime 5 samples: s1=src[-2], s2=src[-1], s3=src[0], s4=src[1], s5=src[2]
    mov.b   @r5+, r9
    extu.b  r9, r9
    mov.b   @r5+, r10
    extu.b  r10, r10
    mov.b   @r5+, r11
    extu.b  r11, r11
    mov.b   @r5+, r12
    extu.b  r12, r12
    mov.b   @r5+, r13
    extu.b  r13, r13

    mov.l   @(4, r15), r3       ! r3 = w (pixel loop counter)
.Lqh_px:
    ! Slide window: s0=s1, s1=s2, s2=s3, s3=s4, s4=s5, s5=*src++
    mov     r9,  r8             ! s0
    mov     r10, r9             ! s1
    mov     r11, r10            ! s2
    mov     r12, r11            ! s3
    mov     r13, r12            ! s4
    mov.b   @r5+, r13
    extu.b  r13, r13            ! s5

    ! t = ((s2 + s3) << 2) - (s1 + s4)
    mov     r10, r0
    add     r11, r0
    shll2   r0
    mov     r9, r1
    add     r12, r1
    sub     r1, r0              ! r0 = t

    ! res = t + (t << 2) + s0 + s5 + 16
    mov     r0, r1
    shll2   r1
    add     r1, r0
    add     r8, r0
    add     r13, r0
    add     #16, r0
    mov     #-5, r2
    shad    r2, r0              ! r0 >>= 5 (signed)

    cmp/pz  r0
    bt      1f
    mov     #0, r0
1:  cmp/hi  r14, r0
    bf      2f
    mov     r14, r0
2:  mov.b   r0, @r4
    dt      r3
    bf.s    .Lqh_px
    add     #1, r4              ! delay: dst++

    add     r6, r4              ! dst += dst_stride - w
    add     r7, r5              ! src += src_stride - (w + 5)
    mov.l   @(0, r15), r3
    dt      r3
    bf.s    .Lqh_row
    mov.l   r3, @(0, r15)       ! delay: store remaining h

    add     #8, r15             ! pop saved h, w
    mov.l   @r15+, r14
    mov.l   @r15+, r13
    mov.l   @r15+, r12
    mov.l   @r15+, r11
    mov.l   @r15+, r10
    mov.l   @r15+, r9
    rts
    mov.l   @r15+, r8           ! delay: restore r8


! ============================================================================
! 5. void sh4_h264_qpel_v_asm(uint8_t *dst, const uint8_t *src,
!                             int dst_stride, int src_stride, int w, int h)
!    Column-major 6-register sliding window: loads 1 byte/pixel (6x fewer loads!)
! ============================================================================
    .section .text._sh4_h264_qpel_v_asm, "ax", %progbits
    .globl _sh4_h264_qpel_v_asm
    .align 5
_sh4_h264_qpel_v_asm:
    mov.l   r8,  @-r15
    mov.l   r9,  @-r15
    mov.l   r10, @-r15
    mov.l   r11, @-r15
    mov.l   r12, @-r15
    mov.l   r13, @-r15
    mov.l   r14, @-r15          ! 7 regs pushed = 28 bytes

    mov.l   @(28, r15), r0      ! w
    mov.l   @(32, r15), r1      ! h
    ! Adjust src to src - 2*src_stride
    sub     r7, r5
    sub     r7, r5
    ! Local stack frame (16 bytes):
    ! @(0,r15) = col_rem (w), @(4,r15) = h, @(8,r15) = dst_base, @(12,r15) = src_base
    mov.l   r5, @-r15
    mov.l   r4, @-r15
    mov.l   r1, @-r15
    mov.l   r0, @-r15

    mov     #-1, r14
    extu.b  r14, r14            ! r14 = 255
.Lqv_col:
    mov.l   @(8, r15),  r4      ! dst col ptr
    mov.l   @(12, r15), r5      ! src col ptr

    ! Prime 5 vertical samples: s1..s5
    mov.b   @r5, r9
    extu.b  r9, r9
    add     r7, r5
    mov.b   @r5, r10
    extu.b  r10, r10
    add     r7, r5
    mov.b   @r5, r11
    extu.b  r11, r11
    add     r7, r5
    mov.b   @r5, r12
    extu.b  r12, r12
    add     r7, r5
    mov.b   @r5, r13
    extu.b  r13, r13
    add     r7, r5

    mov.l   @(4, r15), r3       ! r3 = h (row loop counter)
.Lqv_px:
    mov     r9,  r8             ! s0
    mov     r10, r9             ! s1
    mov     r11, r10            ! s2
    mov     r12, r11            ! s3
    mov     r13, r12            ! s4
    mov.b   @r5, r13
    extu.b  r13, r13            ! s5
    add     r7, r5              ! src += src_stride

    ! t = ((s2 + s3) << 2) - (s1 + s4)
    mov     r10, r0
    add     r11, r0
    shll2   r0
    mov     r9, r1
    add     r12, r1
    sub     r1, r0              ! r0 = t

    ! res = t + (t << 2) + s0 + s5 + 16
    mov     r0, r1
    shll2   r1
    add     r1, r0
    add     r8, r0
    add     r13, r0
    add     #16, r0
    mov     #-5, r2
    shad    r2, r0

    cmp/pz  r0
    bt      1f
    mov     #0, r0
1:  cmp/hi  r14, r0
    bf      2f
    mov     r14, r0
2:  mov.b   r0, @r4
    dt      r3
    bf.s    .Lqv_px
    add     r6, r4              ! delay: dst += dst_stride

    ! Advance dst_base and src_base by +1 column
    mov.l   @(8, r15), r0
    add     #1, r0
    mov.l   r0, @(8, r15)
    mov.l   @(12, r15), r1
    add     #1, r1
    mov.l   r1, @(12, r15)

    mov.l   @(0, r15), r3
    dt      r3
    bf.s    .Lqv_col
    mov.l   r3, @(0, r15)       ! delay: store remaining cols

    add     #16, r15
    mov.l   @r15+, r14
    mov.l   @r15+, r13
    mov.l   @r15+, r12
    mov.l   @r15+, r11
    mov.l   @r15+, r10
    mov.l   @r15+, r9
    rts
    mov.l   @r15+, r8           ! delay: restore r8


! ============================================================================
! 6. void sh4_h264_chroma_mc_asm(uint8_t *dst, const uint8_t *src,
!                                int dst_stride, int src_stride,
!                                int w, int h, uint32_t abcd)
!    abcd = (A << 24) | (B << 16) | (C << 8) | D, A+B+C+D == 64
!    out = (A*s00 + B*s01 + C*s10 + D*s11 + 32) >> 6
! ============================================================================
    .section .text._sh4_h264_chroma_mc_asm, "ax", %progbits
    .globl _sh4_h264_chroma_mc_asm
    .align 5
_sh4_h264_chroma_mc_asm:
    mov.l   r8,  @-r15
    mov.l   r9,  @-r15
    mov.l   r10, @-r15
    mov.l   r11, @-r15
    mov.l   r12, @-r15
    mov.l   r13, @-r15
    mov.l   r14, @-r15          ! 7 regs pushed = 28 bytes

    mov.l   @(28, r15), r13     ! r13 = w
    mov.l   @(32, r15), r14     ! r14 = h
    mov.l   @(36, r15), r0      ! r0  = abcd

    ! Unpack A, B, C, D into r8, r9, r10, r11
    extu.b  r0, r11             ! D
    shlr8   r0
    extu.b  r0, r10             ! C
    shlr8   r0
    extu.b  r0, r9              ! B
    shlr8   r0
    extu.b  r0, r8              ! A

    mov     r5, r12
    add     r7, r12             ! r12 = src_row1 = src + src_stride
    sub     r13, r6             ! r6  = dst_stride - w
    sub     r13, r7             ! r7  = src_stride - w
.Lcm_row:
    mov     r13, r3             ! r3 = w
.Lcm_px:
    mov.b   @r5+, r0            ! s00
    extu.b  r0, r0
    mulu.w  r0, r8              ! macl = A * s00
    mov.b   @r5, r1             ! s01 (already at next x!)
    extu.b  r1, r1
    sts     macl, r2            ! r2 = A * s00

    mulu.w  r1, r9              ! macl = B * s01
    mov.b   @r12+, r0           ! s10
    extu.b  r0, r0
    sts     macl, r1
    add     r1, r2              ! r2 += B * s01

    mulu.w  r0, r10             ! macl = C * s10
    mov.b   @r12, r1            ! s11
    extu.b  r1, r1
    sts     macl, r0
    add     r0, r2              ! r2 += C * s10

    mulu.w  r1, r11             ! macl = D * s11
    add     #32, r2
    sts     macl, r0
    add     r0, r2              ! r2 += D * s11 + 32

    shlr2   r2
    shlr2   r2
    shlr2   r2                  ! r2 >>= 6 (unsigned 0..255)
    mov.b   r2, @r4
    dt      r3
    bf.s    .Lcm_px
    add     #1, r4              ! delay: dst++

    add     r6, r4              ! dst += dst_stride - w
    add     r7, r5              ! src0 += src_stride - w
    dt      r14
    bf.s    .Lcm_row
    add     r7, r12             ! delay: src1 += src_stride - w

    mov.l   @r15+, r14
    mov.l   @r15+, r13
    mov.l   @r15+, r12
    mov.l   @r15+, r11
    mov.l   @r15+, r10
    mov.l   @r15+, r9
    rts
    mov.l   @r15+, r8           ! delay: restore r8
