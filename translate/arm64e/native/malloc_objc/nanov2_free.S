/* Native ARMv8.0 leaf LL/SC free fast paths for libsystem_malloc.dylib nanov2 (24B119). */

.text

.p2align 4
.global _switch_nanov2_free_definite_size
_switch_nanov2_free_definite_size:
    cbz     x1, L_nfds_slow
    lsr     x8, x1, #29
    cmp     x8, #0x380
    b.ne    L_nfds_slow
    sub     x8, x2, #0x101
    cmn     x8, #0x101
    b.ls    L_nfds_slow
    add     x8, x2, #0xf
    lsr     x8, x8, #4
    sub     w6, w8, #1
    lsl     w12, w6, #4
    add     w12, w12, #0x10
    adrp    x8, _dsc_nanov2_zof_disabled@PAGE
    ldr     w8, [x8, _dsc_nanov2_zof_disabled@PAGEOFF]
    cmp     w8, #0
    ccmp    w6, #0, #4, eq
    b.eq    L_nfds_skip_zero
    add     x8, x1, w12, uxtw
    add     x9, x1, #0x10
1:
    stp     xzr, xzr, [x9], #16
    cmp     x9, x8
    b.lo    1b
L_nfds_skip_zero:
    and     x8, x1, #0x7ffc000000
    and     x8, x8, #0xfffffff01fffffff
    ldr     x9, [x0, #0x7010]
    eor     x8, x9, x8
    lsr     x9, x1, #8
    and     x9, x9, #0xfc0
    bfxil   x9, x1, #20, #6
    add     x5, x8, x9, lsl #2
    b       L_nv2_free_to_block_leaf
L_nfds_slow:
    b       _dsc_nanov2_free_definite_size_slow

.p2align 4
.global _switch_nanov2_free_inner
_switch_nanov2_free_inner:
    cbz     x1, L_nfi_slow
    and     x8, x1, #0xffffffffe000000f
    mov     x9, #0x7000000000
    cmp     x8, x9
    b.ne    L_nfi_slow
    ldr     x8, [x0, #0x7038]
    ldr     x9, [x0, #0x7030]
    cmp     x1, x9
    ccmp    x1, x8, #2, hs
    b.hi    L_nfi_slow
    lsr     w8, w1, #14
    ubfx    w9, w1, #14, #12
    mov     w10, #0x7008
    ldr     w10, [x0, x10]
    eor     w9, w9, w10
    lsr     w9, w9, #6
    adrp    x10, _dsc_nanov2_band_sc@PAGE
    add     x10, x10, _dsc_nanov2_band_sc@PAGEOFF
    ldr     w6, [x10, w9, uxtw #2]
    and     x9, x1, #0x7ffc000000
    and     x9, x9, #0xfffffff01fffffff
    ldr     x10, [x0, #0x7010]
    eor     x9, x10, x9
    lsr     w10, w1, #8
    and     w10, w10, #0xfc0
    bfxil   w10, w8, #6, #6
    add     x5, x9, x10, lsl #2
    ldr     w8, [x5]
    and     w9, w8, #0x7ff
    cmp     w9, #0x7fd
    b.gt    L_nfi_check_hi
    cbz     w9, L_nfi_slow
    cmp     w9, #0x7fa
    b.eq    L_nfi_slow
    cmp     w9, #0x7fc
    b.eq    L_nfi_check_align
    b       L_nfi_check_full
L_nfi_check_hi:
    sub     w9, w9, #0x7fe
    cmp     w9, #2
    b.lo    L_nfi_slow
L_nfi_check_full:
    ubfx    w8, w8, #11, #10
    adrp    x9, _dsc_nanov2_slots_per_block@PAGE
    add     x9, x9, _dsc_nanov2_slots_per_block@PAGEOFF
    ldr     w9, [x9, w6, uxtw #2]
    sub     w9, w9, #1
    cmp     w8, w9
    b.eq    L_nfi_slow
L_nfi_check_align:
    lsl     w12, w6, #4
    add     w12, w12, #0x10
    and     w9, w1, #0x3ff0
    udiv    w10, w9, w12
    msub    w8, w10, w12, w9
    cbnz    w8, L_nfi_slow
    ldr     x8, [x1]
    ldr     x9, [x0, #0x7018]
    eor     x8, x9, x8
    cmp     x8, x1
    b.eq    L_nfi_slow
    adrp    x8, _dsc_nanov2_zof_disabled@PAGE
    ldr     w8, [x8, _dsc_nanov2_zof_disabled@PAGEOFF]
    cmp     w12, #0x11
    ccmp    w8, #0, #0, hs
    b.ne    L_nv2_free_to_block_leaf
    add     x8, x1, w12, uxtw
    add     x9, x1, #0x10
1:
    stp     xzr, xzr, [x9], #16
    cmp     x9, x8
    b.lo    1b

L_nv2_free_to_block_leaf:
    adrp    x8, _dsc_nanov2_slots_per_block@PAGE
    add     x8, x8, _dsc_nanov2_slots_per_block@PAGEOFF
    ldr     w8, [x8, w6, uxtw #2]
    ldr     x10, [x0, #0x7018]
    eor     x10, x10, x1
    str     x10, [x1]
    sub     w10, w8, #1
    and     w11, w1, #0x3fff
    udiv    w11, w11, w12
    add     w11, w11, #1
    and     w11, w11, #0x7ff
    mov     w12, #0x7fb
    mov     w13, #0x7fd
    ldr     w9, [x5]
L_nfb_loop:
    and     w15, w9, #0x7ff
    add     w17, w9, #0x800
    and     w14, w17, #0x1ff800
    and     w16, w9, #0x80000000
    add     w4, w9, #0x200, lsl #12
    and     w4, w4, #0x7fe00000
    orr     w16, w4, w16
    cmp     w15, #0x7fc
    b.ne    L_nfb_not_full
    mov     w15, #0x7fb
    b       L_nfb_push
L_nfb_not_full:
    ubfx    w17, w17, #11, #10
    cmp     w17, w10
    b.ne    L_nfb_push
    str     xzr, [x1, #8]
    cmn     w9, #1
    csel    w15, w13, w12, gt
    orr     w14, w15, w14
    orr     w14, w14, w16
    ldxr    w15, [x5]
    cmp     w15, w9
    b.ne    L_nfb_retry_clrex
    stlxr   w4, w14, [x5]
    cbnz    w4, L_nfb_reload
    tbnz    w9, #31, L_nfb_check_exhaust
    adrp    x9, _dsc_nanov2_madvise_policy@PAGE
    ldr     w9, [x9, _dsc_nanov2_madvise_policy@PAGEOFF]
    cbnz    w9, L_nfb_check_exhaust
    mov     x1, x5
    mov     w2, w6
    mov     w3, #0x7fd
    b       _dsc_nanov2_madvise_block
L_nfb_push:
    orr     w14, w14, w16
    orr     w14, w14, w11
    mov     w15, w15
    str     x15, [x1, #8]
    ldxr    w15, [x5]
    cmp     w15, w9
    b.ne    L_nfb_retry_clrex
    stlxr   w4, w14, [x5]
    cbnz    w4, L_nfb_reload
L_nfb_check_exhaust:
    tbnz    w14, #31, L_nfb_ret
    mov     w9, #1
    lsl     w9, w9, w6
    add     x2, x0, #0x7, lsl #12
    ldrh    w10, [x2]
    tst     w9, w10
    b.eq    L_nfb_ret
    ubfx    w10, w14, #11, #10
    lsl     w10, w10, #2
    add     w11, w8, w8, lsl #1
    cmp     w10, w11
    b.lo    L_nfb_ret
1:
    ldxrh   w10, [x2]
    bic     w11, w10, w9
    stxrh   w12, w11, [x2]
    cbnz    w12, 1b
L_nfb_ret:
    ret
L_nfb_retry_clrex:
    clrex
    mov     w9, w15
    b       L_nfb_loop
L_nfb_reload:
    ldr     w9, [x5]
    b       L_nfb_loop
L_nfi_slow:
    b       _dsc_nanov2_free_inner_slow
