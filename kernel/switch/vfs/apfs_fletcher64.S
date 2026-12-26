/*
 * Cortex-A57 (ARMv8.0-A) 8-lane NEON APFS Fletcher-64.
 *
 * For K iterations of 8 u32 words (8*K words), maintaining 8 unsigned 64-bit
 * lanes S1[0..7] and pre-update S2_pre[0..7] yields:
 *   delta_s1 = sum_{j=0..7} S1[j]
 *   delta_s2 = 8 * sum_{j=0..7} S2_pre[j] + sum_{j=0..7} (8 - j) * S1[j]
 * With K <= 2048 (64 KiB per chunk), max accumulated value is < 2^59 << 2^64
 * even for all-0xFFFFFFFF inputs, so mod 0xFFFFFFFF reduction runs once per
 * chunk with zero risk of 64-bit overflow.
 *
 * Leaf routine: clobbers only caller-saved GPRs (x0-x16) and caller-saved NEON
 * registers (v0-v7, v16-v19). Never touches x18, callee-saved d8-d15, or FPSR.
 * Safe in XNU EL1 (start.s enables CPACR_EL1.FPEN; exception vectors spill q0-q31).
 */

/* Exact unsigned 64-bit x % 0xFFFFFFFF -> [0, 0xFFFFFFFE] for all uint64_t x. */
.macro REDUCE_MOD_FFFFFFFF reg, wreg, tmp, wtmp
    lsr     \tmp, \reg, #32
    mov     \wreg, \wreg
    add     \reg, \reg, \tmp
    add     \reg, \reg, \reg, lsr #32
    adds    \wtmp, \wreg, #1
    csel    \wreg, wzr, \wreg, eq
.endmacro

    .text

    .globl  _switch_apfs_obj_checksum
    .p2align 4
_switch_apfs_obj_checksum:
    subs    x1, x1, #8
    csel    x1, xzr, x1, lo
    add     x0, x0, #8
    mov     x2, xzr
    b       L_fletcher64_check

    .globl  _switch_apfs_fletcher64_0
    .p2align 4
_switch_apfs_fletcher64_0:
    mov     x2, xzr
    b       L_fletcher64_check

    .globl  _switch_apfs_fletcher64_raw
    .p2align 4
_switch_apfs_fletcher64_raw:
    mov     w8, #1
    b       L_fletcher64_common

    .globl  _switch_apfs_fletcher64
    .p2align 4
_switch_apfs_fletcher64:
L_fletcher64_check:
    mov     w8, #0

L_fletcher64_common:
    lsr     x3, x1, #2

    /* Unpack init into reduced 32-bit s1 (x1) and s2 (x2) in [0, 0xFFFFFFFE]. */
    mov     w1, w2
    lsr     x2, x2, #32
    adds    w6, w1, #1
    csel    w1, wzr, w1, eq
    adds    w6, w2, #1
    csel    w2, wzr, w2, eq

    cmp     x3, #8
    b.lo    L_scalar_tail

    /* Peel 1..7 words to 32-byte alignment when ptr is 4-byte aligned.
     * For APFS 4/8/16/64 KiB blocks (ptr = block + 8), this peels 6 words,
     * keeping every ldp q16, q17 within one 64-byte cache line with 0 tail words. */
    cmp     x3, #16
    b.lo    L_neon_chunks
    tst     x0, #3
    b.ne    L_neon_chunks
    and     x4, x0, #31
    cbz     x4, L_neon_chunks
    mov     x5, #32
    sub     x4, x5, x4
    lsr     x4, x4, #2
    sub     x3, x3, x4

L_peel_loop:
    ldr     w6, [x0], #4
    add     x1, x1, x6
    add     x2, x2, x1
    subs    x4, x4, #1
    b.ne    L_peel_loop

    REDUCE_MOD_FFFFFFFF x1, w1, x6, w6
    REDUCE_MOD_FFFFFFFF x2, w2, x6, w6

L_neon_chunks:
    lsr     x4, x3, #3
    mov     x5, #2048
    cmp     x4, x5
    csel    x4, x5, x4, hi
    mov     x5, x4
    sub     x3, x3, x4, lsl #3

    movi    v0.2d, #0
    movi    v1.2d, #0
    movi    v2.2d, #0
    movi    v3.2d, #0
    movi    v4.2d, #0
    movi    v5.2d, #0
    movi    v6.2d, #0
    movi    v7.2d, #0

    .p2align 4
L_vec8_loop:
    ldp     q16, q17, [x0], #32
    add     v4.2d, v4.2d, v0.2d
    add     v5.2d, v5.2d, v1.2d
    add     v6.2d, v6.2d, v2.2d
    add     v7.2d, v7.2d, v3.2d
    uaddw   v0.2d, v0.2d, v16.2s
    uaddw2  v1.2d, v1.2d, v16.4s
    uaddw   v2.2d, v2.2d, v17.2s
    uaddw2  v3.2d, v3.2d, v17.4s
    subs    x4, x4, #1
    b.ne    L_vec8_loop

    /* Horizontal sum of S2_pre[0..7] -> x6. */
    add     v4.2d, v4.2d, v5.2d
    add     v6.2d, v6.2d, v7.2d
    add     v4.2d, v4.2d, v6.2d
    addp    d4, v4.2d
    fmov    x6, d4

    /* Weighted S1 lane sum without multiplies:
     *   p_k = S1[2k] + S1[2k+1], e = S1[0] + S1[2] + S1[4] + S1[6]
     *   delta_s1 = p0 + p1 + p2 + p3
     *   sum_{j=0..7} (8 - j) * S1[j] = delta_s1 + e + 2 * (3*p0 + 2*p1 + p2) */
    addp    v16.2d, v0.2d, v1.2d
    addp    v17.2d, v2.2d, v3.2d
    add     v18.2d, v0.2d, v1.2d
    add     v19.2d, v2.2d, v3.2d
    add     v18.2d, v18.2d, v19.2d
    fmov    x9, d16
    umov    x10, v16.d[1]
    fmov    x11, d17
    umov    x12, v17.d[1]
    fmov    x13, d18

    add     x14, x9, x10
    add     x15, x14, x11
    add     x16, x15, x12
    add     x9, x9, x14
    add     x9, x9, x15
    add     x13, x13, x16
    add     x13, x13, x9, lsl #1

    lsl     x5, x5, #3
    madd    x2, x5, x1, x2
    add     x2, x2, x13
    add     x2, x2, x6, lsl #3
    add     x1, x1, x16

    REDUCE_MOD_FFFFFFFF x1, w1, x6, w6
    REDUCE_MOD_FFFFFFFF x2, w2, x6, w6

    cmp     x3, #8
    b.hs    L_neon_chunks

L_scalar_tail:
    cbz     x3, L_finalize
L_tail_loop:
    ldr     w6, [x0], #4
    add     x1, x1, x6
    add     x2, x2, x1
    subs    x3, x3, #1
    b.ne    L_tail_loop

    REDUCE_MOD_FFFFFFFF x1, w1, x6, w6
    REDUCE_MOD_FFFFFFFF x2, w2, x6, w6

L_finalize:
    cbnz    x8, L_return_raw

    mov     w7, #0xFFFFFFFF
    add     x4, x1, x2
    subs    x5, x4, x7
    csel    x4, x5, x4, hs
    sub     x4, x7, x4

    add     x5, x1, x4
    subs    x6, x5, x7
    csel    x5, x6, x5, hs
    sub     x5, x7, x5

    orr     x0, x4, x5, lsl #32
    ret

L_return_raw:
    orr     x0, x1, x2, lsl #32
    ret
