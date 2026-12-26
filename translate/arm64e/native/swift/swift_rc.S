/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libswiftCore.dylib refcounting (24B119).
 *
 * _swift_retain and _swift_release are aliased to the preserve_most variants:
 * they must only clobber {x0, x1, x2, x3, x8, x16, x17} (x4..x7, x9..x15, x19..x28 preserved).
 *
 * HeapObject.refCounts (+0x08):
 *   bit 0:      IsPureSwiftDealloc
 *   bits 1..31: UnownedRefCount
 *   bit 32:     IsDeiniting
 *   bits 33..62: StrongExtraRefCount (step = 1 << 33)
 *   bit 63:     UseSlowRC (with low 32 bits == 0xffffffff => immortal; else side-table ptr >> 3)
 */

.text

.p2align 4
.global _switch_swift_retain
_switch_swift_retain:
    adrp    x8, _dsc_swift_swizzle_flag@PAGE
    ldrb    w8, [x8, _dsc_swift_swizzle_flag@PAGEOFF]
    cmp     w8, #1
    b.eq    L_sr_swizzle
    cmp     x0, #1
    b.lt    L_sr_ret
    and     x16, x0, #0x0ffffffffffffff8
    add     x8, x16, #8
    mov     x17, #0x200000000
1:
    ldxr    x1, [x8]
    adds    x3, x1, x17
    b.mi    L_sr_slow
    stxr    w2, x3, [x8]
    cbnz    w2, 1b
L_sr_ret:
    ret
L_sr_slow:
    clrex
    cmn     w1, #1
    b.eq    L_sr_immortal
    mov     x0, x8
    mov     w2, #1
    b       _dsc_swift_increment_slow
L_sr_immortal:
    mov     x0, x16
    ret
L_sr_swizzle:
    adrp    x8, _dsc_swift_retain_adapter@PAGE
    ldr     x1, [x8, _dsc_swift_retain_adapter@PAGEOFF]
    br      x1

.p2align 4
.global _switch_swift_release
_switch_swift_release:
    adrp    x8, _dsc_swift_swizzle_flag@PAGE
    ldrb    w8, [x8, _dsc_swift_swizzle_flag@PAGEOFF]
    cmp     w8, #1
    b.eq    L_srel_swizzle
    cmp     x0, #1
    b.lt    L_srel_ret
    add     x0, x0, #8
    mov     x8, #0xfffffffe00000000
1:
    ldxr    x1, [x0]
    adds    x17, x1, x8
    b.mi    L_srel_slow
    stlxr   w16, x17, [x0]
    cbnz    w16, 1b
L_srel_ret:
    ret
L_srel_slow:
    clrex
    cmn     w1, #1
    b.eq    L_srel_ret
    mov     w2, #1
    b       _dsc_swift_do_decrement_slow
L_srel_swizzle:
    b       _dsc_swift_release_adapter

.p2align 4
.global _switch_swift_retain_n
_switch_swift_retain_n:
    adrp    x8, _dsc_swift_swizzle_flag@PAGE
    ldrb    w8, [x8, _dsc_swift_swizzle_flag@PAGEOFF]
    cmp     w8, #1
    b.eq    L_srn_swizzle
    cmp     x0, #1
    b.lt    L_srn_ret
    mov     w2, w1
    and     x16, x0, #0x0ffffffffffffff8
    add     x8, x16, #8
    lsl     x10, x2, #33
1:
    ldxr    x9, [x8]
    tbnz    x9, #63, L_srn_slow
    adds    x11, x9, x10
    b.mi    L_srn_slow
    stxr    w12, x11, [x8]
    cbnz    w12, 1b
L_srn_ret:
    ret
L_srn_slow:
    clrex
    cmn     w9, #1
    b.eq    L_srn_ret
    mov     x0, x8
    mov     x1, x9
    b       _dsc_swift_increment_slow
L_srn_swizzle:
    adrp    x3, _dsc_swift_retain_n_hook@PAGE
    ldr     x4, [x3, _dsc_swift_retain_n_hook@PAGEOFF]
    br      x4

.p2align 4
.global _switch_swift_release_n
_switch_swift_release_n:
    adrp    x8, _dsc_swift_swizzle_flag@PAGE
    ldrb    w8, [x8, _dsc_swift_swizzle_flag@PAGEOFF]
    cmp     w8, #1
    b.eq    L_sreln_swizzle
    cmp     x0, #1
    b.lt    L_sreln_ret
    mov     w2, w1
    add     x0, x0, #8
    lsl     x9, x2, #33
1:
    ldxr    x8, [x0]
    tbnz    x8, #63, L_sreln_slow
    subs    x10, x8, x9
    b.mi    L_sreln_slow
    stlxr   w11, x10, [x0]
    cbnz    w11, 1b
L_sreln_ret:
    ret
L_sreln_slow:
    clrex
    cmn     w8, #1
    b.eq    L_sreln_ret
    mov     x1, x8
    b       _dsc_swift_do_decrement_slow
L_sreln_swizzle:
    adrp    x3, _dsc_swift_release_n_hook@PAGE
    ldr     x4, [x3, _dsc_swift_release_n_hook@PAGEOFF]
    br      x4

.macro SWIFT_RC_REG fn, reg, target
.p2align 2
.global \fn
\fn:
    mov     x0, \reg
    b       \target
.endm

.irp r, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,19,20,21,22,23,24,25,26,27,28
SWIFT_RC_REG _switch_swift_retain_x\r, x\r, _switch_swift_retain
SWIFT_RC_REG _switch_swift_release_x\r, x\r, _switch_swift_release
.endr
