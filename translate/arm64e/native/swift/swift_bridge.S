/*
 * Cortex-A57 ARMv8.0 fast paths for libswiftCore.dylib bridge, unknown-object,
 * and uniqueness checks (24B119).
 *
 * Eliminates arm64e AUTDA/XPACD/BRK ISA authentication dances and LSE CASP
 * side-table reads (a single aligned 64-bit load of SideTableRefCountBits.bits
 * at [side + 0x10] is atomic and avoids exclusive cache-line ownership).
 */

.text

.p2align 4
.global _switch_swift_bridgeObjectRetain
_switch_swift_bridgeObjectRetain:
    tbnz    x0, #63, L_bor_ret
    tbz     x0, #62, L_bor_native
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    and     x0, x0, #0x0ffffffffffffff8
    bl      _dsc_objc_retain
    mov     x0, x19
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
L_bor_ret:
    ret
L_bor_native:
    b       _switch_swift_retain

.p2align 4
.global _switch_swift_bridgeObjectRelease
_switch_swift_bridgeObjectRelease:
    tbnz    x0, #63, L_borel_ret
    tbnz    x0, #62, L_borel_objc
    and     x0, x0, #0x0ffffffffffffff8
    b       _switch_swift_release
L_borel_objc:
    and     x0, x0, #0x0ffffffffffffff8
    b       _dsc_objc_release
L_borel_ret:
    ret

.p2align 4
.global _switch_swift_bridgeObjectRetain_n
_switch_swift_bridgeObjectRetain_n:
    tbnz    x0, #63, L_born_ret
    tbz     x0, #62, L_born_native
    cmp     w1, #1
    b.lt    L_born_ret
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    mov     w20, w1
1:
    and     x0, x19, #0x0ffffffffffffff8
    bl      _dsc_objc_retain
    subs    w20, w20, #1
    b.ne    1b
    mov     x0, x19
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
L_born_ret:
    ret
L_born_native:
    b       _switch_swift_retain_n

.p2align 4
.global _switch_swift_bridgeObjectRelease_n
_switch_swift_bridgeObjectRelease_n:
    tbnz    x0, #63, L_boreln_ret
    tbnz    x0, #62, L_boreln_objc
    and     x0, x0, #0x0ffffffffffffff8
    b       _switch_swift_release_n
L_boreln_objc:
    cmp     w1, #1
    b.lt    L_boreln_ret
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    and     x19, x0, #0x0ffffffffffffff8
    mov     w20, w1
1:
    mov     x0, x19
    bl      _dsc_objc_release
    subs    w20, w20, #1
    b.ne    1b
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
L_boreln_ret:
    ret

.macro SWIFT_BRIDGE_REG fn, reg, target
.p2align 2
.global \fn
\fn:
    mov     x0, \reg
    b       \target
.endm

.irp r, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,19,20,21,22,23,24,25,26,27,28
SWIFT_BRIDGE_REG _switch_swift_bridgeObjectRetain_x\r, x\r, _switch_swift_bridgeObjectRetain
SWIFT_BRIDGE_REG _switch_swift_bridgeObjectRelease_x\r, x\r, _switch_swift_bridgeObjectRelease
.endr

.p2align 4
.global _switch_swift_unknownObjectRetain
_switch_swift_unknownObjectRetain:
    cmp     x0, #1
    b.lt    L_uor_ret
    ldr     x8, [x0]
    and     x16, x8, #0x007ffffffffffff8
    ldrb    w8, [x16, #0x20]
    tbz     w8, #1, L_uor_objc
    ldrb    w8, [x16, #0x28]
    tbnz    w8, #1, L_uor_native
L_uor_objc:
    b       _dsc_objc_retain
L_uor_native:
    b       _switch_swift_retain
L_uor_ret:
    ret

.p2align 4
.global _switch_swift_unknownObjectRelease
_switch_swift_unknownObjectRelease:
    cmp     x0, #1
    b.lt    L_uorel_ret
    ldr     x8, [x0]
    and     x16, x8, #0x007ffffffffffff8
    ldrb    w8, [x16, #0x20]
    tbz     w8, #1, L_uorel_objc
    ldrb    w8, [x16, #0x28]
    tbnz    w8, #1, L_uorel_native
L_uorel_objc:
    b       _dsc_objc_release
L_uorel_native:
    b       _switch_swift_release
L_uorel_ret:
    ret

.p2align 4
.global _switch_swift_unknownObjectRetain_n
_switch_swift_unknownObjectRetain_n:
    cmp     x0, #1
    b.lt    L_uorn_ret
    ldr     x8, [x0]
    and     x16, x8, #0x007ffffffffffff8
    ldrb    w8, [x16, #0x20]
    tbz     w8, #1, L_uorn_objc
    ldrb    w8, [x16, #0x28]
    tbnz    w8, #1, L_uorn_native
L_uorn_objc:
    cmp     w1, #1
    b.lt    L_uorn_ret
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    mov     w20, w1
1:
    mov     x0, x19
    bl      _dsc_objc_retain
    subs    w20, w20, #1
    b.ne    1b
    mov     x0, x19
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
L_uorn_ret:
    ret
L_uorn_native:
    b       _switch_swift_retain_n

.p2align 4
.global _switch_swift_unknownObjectRelease_n
_switch_swift_unknownObjectRelease_n:
    cmp     x0, #1
    b.lt    L_uoreln_ret
    ldr     x8, [x0]
    and     x16, x8, #0x007ffffffffffff8
    ldrb    w8, [x16, #0x20]
    tbz     w8, #1, L_uoreln_objc
    ldrb    w8, [x16, #0x28]
    tbnz    w8, #1, L_uoreln_native
L_uoreln_objc:
    cmp     w1, #1
    b.lt    L_uoreln_ret
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    mov     w20, w1
1:
    mov     x0, x19
    bl      _dsc_objc_release
    subs    w20, w20, #1
    b.ne    1b
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
L_uoreln_ret:
    ret
L_uoreln_native:
    b       _switch_swift_release_n

.p2align 4
.global _switch_swift_isUniquelyReferenced_nonNull_native
_switch_swift_isUniquelyReferenced_nonNull_native:
    ldr     x8, [x0, #8]
    tbnz    x8, #63, L_uniq_slow
    lsr     x8, x8, #32
    cmp     x8, #0
    cset    w0, eq
    ret
L_uniq_slow:
    cmn     w8, #1
    b.eq    L_uniq_false
    lsl     x8, x8, #3
    ldr     x8, [x8, #0x10]
    lsr     x8, x8, #32
    cmp     x8, #0
    cset    w0, eq
    ret
L_uniq_false:
    mov     w0, #0
    ret

.p2align 4
.global _switch_swift_isUniquelyReferenced_native
_switch_swift_isUniquelyReferenced_native:
    cbz     x0, L_uniq_false
    b       _switch_swift_isUniquelyReferenced_nonNull_native

.p2align 4
.global _switch_swift_isUniquelyReferenced_nonNull_bridgeObject
_switch_swift_isUniquelyReferenced_nonNull_bridgeObject:
    tbnz    x0, #63, L_uniq_false
    mov     x8, x0
    and     x0, x0, #0x0ffffffffffffff8
    tbnz    x8, #62, _switch_swift_isUniquelyReferenced_nonNull
    b       _switch_swift_isUniquelyReferenced_nonNull_native

.p2align 4
.global _switch_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject
_switch_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject:
    tbnz    x0, #63, L_uniq_false
    mov     x8, x0
    and     x0, x0, #0x0ffffffffffffff8
    tbz     x8, #62, _switch_swift_isUniquelyReferenced_nonNull_native
    b       L_uniq_nonobjc_isa

.p2align 4
.global _switch_swift_isUniquelyReferencedNonObjC_nonNull
_switch_swift_isUniquelyReferencedNonObjC_nonNull:
    tbnz    x0, #63, L_uniq_false
L_uniq_nonobjc_isa:
    ldr     x8, [x0]
    and     x16, x8, #0x007ffffffffffff8
    ldrb    w8, [x16, #0x20]
    tbz     w8, #1, L_uniq_false
    ldrb    w8, [x16, #0x28]
    tbz     w8, #1, L_uniq_false
    b       _switch_swift_isUniquelyReferenced_nonNull_native

.p2align 4
.global _switch_swift_isUniquelyReferencedNonObjC
_switch_swift_isUniquelyReferencedNonObjC:
    cmp     x0, #1
    b.lt    L_uniq_false
    b       L_uniq_nonobjc_isa

.p2align 4
.global _switch_swift_isUniquelyReferenced_nonNull
_switch_swift_isUniquelyReferenced_nonNull:
    tbnz    x0, #63, L_uniq_false
    ldr     x8, [x0]
    and     x16, x8, #0x007ffffffffffff8
    ldrb    w8, [x16, #0x20]
    tbz     w8, #1, L_uniq_objc
    ldrb    w8, [x16, #0x28]
    tbnz    w8, #1, _switch_swift_isUniquelyReferenced_nonNull_native
L_uniq_objc:
    b       _dsc_objc_isUniquelyReferenced

.p2align 4
.global _switch_swift_isUniquelyReferenced
_switch_swift_isUniquelyReferenced:
    cbz     x0, L_uniq_false
    b       _switch_swift_isUniquelyReferenced_nonNull
