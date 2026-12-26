/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libswiftCore.dylib tryRetain,
 * unowned refcounting, and object allocation (24B119).
 */

.text

.p2align 4
.global _switch_swift_tryRetain
_switch_swift_tryRetain:
    adrp    x8, _dsc_swift_swizzle_flag@PAGE
    ldrb    w8, [x8, _dsc_swift_swizzle_flag@PAGEOFF]
    cmp     w8, #1
    b.eq    L_str_swizzle
    cmp     x0, #1
    b.lt    L_str_fail
    add     x8, x0, #8
    mov     x10, #0x200000000
1:
    ldxr    x1, [x8]
    tbnz    x1, #63, L_str_slow_or_immortal
    tbnz    x1, #32, L_str_deiniting
    adds    x12, x1, x10
    b.mi    L_str_slow
    stxr    w11, x12, [x8]
    cbnz    w11, 1b
    ret
L_str_deiniting:
    clrex
L_str_fail:
    mov     x0, #0
    ret
L_str_slow_or_immortal:
    clrex
    cmn     w1, #1
    b.ne    L_str_slow_tail
    tbz     x1, #32, L_str_ret
    b       L_str_fail
L_str_slow:
    clrex
L_str_slow_tail:
    b       _dsc_swift_tryRetain_slow
L_str_ret:
    ret
L_str_swizzle:
    adrp    x1, _dsc_swift_tryRetain_hook@PAGE
    ldr     x2, [x1, _dsc_swift_tryRetain_hook@PAGEOFF]
    br      x2

.p2align 4
.global _switch_swift_unownedRetain
_switch_swift_unownedRetain:
    cmp     x0, #1
    b.lt    L_sur_ret
    add     x8, x0, #8
1:
    ldxr    x10, [x8]
    tbnz    x10, #63, L_sur_slow
    /* Reject unowned >= 0x7ffffffe (low32 >= 0xfffffffc) so +1 cannot hit the 0x7fffffff sentinel. */
    cmn     w10, #4
    b.hs    L_sur_overflow
    add     x11, x10, #2
    stxr    w12, x11, [x8]
    cbnz    w12, 1b
L_sur_ret:
    ret
L_sur_slow:
    clrex
    cmn     w10, #1
    b.eq    L_sur_ret
    b       _dsc_swift_unownedRetain_slow
L_sur_overflow:
    clrex
    b       _dsc_swift_unownedRetain_slow

.p2align 4
.global _switch_swift_unownedRelease
_switch_swift_unownedRelease:
    cmp     x0, #1
    b.lt    L_surel_ret
    add     x8, x0, #8
1:
    ldxr    x10, [x8]
    tbnz    x10, #63, L_surel_slow
    /* Unowned <= 1 (low32 < 4) requires object deallocation on the slow path. */
    cmp     w10, #4
    b.lo    L_surel_dealloc
    sub     x11, x10, #2
    stxr    w12, x11, [x8]
    cbnz    w12, 1b
L_surel_ret:
    ret
L_surel_slow:
    clrex
    cmn     w10, #1
    b.eq    L_surel_ret
    b       _dsc_swift_unownedRelease_slow
L_surel_dealloc:
    clrex
    b       _dsc_swift_unownedRelease_slow

.p2align 4
.global _switch_swift_unownedRetainStrong
_switch_swift_unownedRetainStrong:
    cmp     x0, #1
    b.lt    L_surs_ret
    add     x8, x0, #8
    mov     x10, #0x200000000
1:
    ldxr    x1, [x8]
    tbnz    x1, #63, L_surs_slow
    tbnz    x1, #32, L_surs_tail
    adds    x12, x1, x10
    b.mi    L_surs_tail
    stxr    w11, x12, [x8]
    cbnz    w11, 1b
L_surs_ret:
    ret
L_surs_slow:
    clrex
    cmn     w1, #1
    b.ne    L_surs_tail_nc
    tbz     x1, #32, L_surs_ret
    b       L_surs_tail_nc
L_surs_tail:
    clrex
L_surs_tail_nc:
    b       _dsc_swift_unownedRetainStrong_slow

.p2align 4
.global _switch_swift_allocObject
_switch_swift_allocObject:
    adrp    x9, _dsc_swift_allocObject_hook@PAGE
    ldr     x3, [x9, _dsc_swift_allocObject_hook@PAGEOFF]
    adrp    x10, _dsc_swift_allocObject_default@PAGE
    add     x10, x10, _dsc_swift_allocObject_default@PAGEOFF
    cmp     x3, x10
    b.ne    L_sao_hooked
    sub     sp, sp, #64
    stp     x22, x21, [sp, #16]
    stp     x20, x19, [sp, #32]
    stp     fp, lr, [sp, #48]
    add     fp, sp, #48
    mov     x19, x0
    mov     x21, x2
    mov     w8, #1
    cmp     x1, #0
    csel    x20, x1, x8, ne
    /* Compute typed-malloc descriptor matching 24B119 _swift_allocObject. */
    ldr     x9, [x19]
    cmp     x9, #0x7ff
    csel    w10, wzr, w9, hi
    mov     x9, x19
    cbz     w10, L_sao_chk_flags
    cmp     w10, #0x305
    b.ne    L_sao_type_8
    ldr     x9, [x19, #8]
    cbz     x9, L_sao_type_8
L_sao_chk_flags:
    ldrb    w9, [x9, #0x20]
    tbnz    w9, #1, L_sao_type_8
    mov     x9, #0x40000000000
    b       L_sao_type_mix
L_sao_type_8:
    mov     x9, #0x80000000000
L_sao_type_mix:
    mov     w10, w19
    eor     x10, x10, x19, lsr #32
    orr     x3, x9, x10
    cmp     x21, #15
    b.hi    L_sao_aligned
    mov     x0, x20
    mov     x1, x3
    bl      _dsc_malloc_type_malloc
    cbz     x0, L_sao_oom
L_sao_init:
    mov     w8, #3
    stp     x19, x8, [x0]
    ldp     fp, lr, [sp, #48]
    ldp     x20, x19, [sp, #32]
    ldp     x22, x21, [sp, #16]
    add     sp, sp, #64
    ret
L_sao_aligned:
    str     xzr, [sp, #8]
    adds    x8, x21, #1
    mov     w9, #16
    csel    x1, x9, x8, cs
    add     x0, sp, #8
    mov     x2, x20
    bl      _dsc_malloc_type_posix_memalign
    cbnz    w0, L_sao_oom
    ldr     x0, [sp, #8]
    cbnz    x0, L_sao_init
L_sao_oom:
    mov     x0, x20
    mov     x1, x21
    bl      _dsc_swift_alloc_oom
L_sao_hooked:
    b       _dsc_swift_allocObject_slow

.p2align 4
.global _switch_swift_slowAlloc
_switch_swift_slowAlloc:
    sub     sp, sp, #48
    stp     x20, x19, [sp, #16]
    stp     fp, lr, [sp, #32]
    add     fp, sp, #32
    mov     x19, x1
    mov     w8, #1
    cmp     x0, #0
    csel    x20, x0, x8, ne
    cmp     x19, #15
    b.hi    L_ssa_aligned
    mov     x0, x20
    mov     w1, #0x5dd9
    movk    w1, #0x1d4d, lsl #16
    bl      _dsc_malloc_type_malloc
    cbz     x0, L_ssa_oom
L_ssa_done:
    ldp     fp, lr, [sp, #32]
    ldp     x20, x19, [sp, #16]
    add     sp, sp, #48
    ret
L_ssa_aligned:
    str     xzr, [sp, #8]
    adds    x8, x19, #1
    mov     w9, #16
    csel    x1, x9, x8, cs
    add     x0, sp, #8
    mov     x2, x20
    mov     w3, #0xf575
    movk    w3, #0xdda1, lsl #16
    bl      _dsc_malloc_type_posix_memalign
    cbnz    w0, L_ssa_oom
    ldr     x0, [sp, #8]
    cbnz    x0, L_ssa_done
L_ssa_oom:
    mov     x0, x20
    mov     x1, x19
    bl      _dsc_swift_alloc_oom
