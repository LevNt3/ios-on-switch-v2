/* Native ARMv8.0 zero-PAC class-name lookup fast paths for libobjc.A.dylib (24B119). */

.text

.macro MIX64 a, b, c
    sub     \a, \a, \b
    sub     \a, \a, \c
    eor     \a, \a, \c, lsr #43
    sub     \b, \b, \c
    sub     \b, \b, \a
    eor     \b, \b, \a, lsl #9
    sub     \c, \c, \a
    sub     \c, \c, \b
    eor     \c, \c, \b, lsr #8
    sub     \a, \a, \b
    sub     \a, \a, \c
    eor     \a, \a, \c, lsr #38
    sub     \b, \b, \c
    sub     \b, \b, \a
    eor     \b, \b, \a, lsl #23
    sub     \c, \c, \a
    sub     \c, \c, \b
    eor     \c, \c, \b, lsr #5
    sub     \a, \a, \b
    sub     \a, \a, \c
    eor     \a, \a, \c, lsr #35
    sub     \b, \b, \c
    sub     \b, \b, \a
    eor     \b, \b, \a, lsl #49
    sub     \c, \c, \a
    sub     \c, \c, \b
    eor     \c, \c, \b, lsr #11
    sub     \a, \a, \b
    sub     \a, \a, \c
    eor     \a, \a, \c, lsr #12
    sub     \b, \b, \c
    sub     \b, \b, \a
    eor     \b, \b, \a, lsl #18
    sub     \c, \c, \a
    sub     \c, \c, \b
    eor     \c, \c, \b, lsr #22
.endm

// Page-safe aligned SWAR strlen: x0 = non-null C string -> x1 = length.
// Preserves x0, x8..x30.
.p2align 4
L_cstr_len:
    and     x2, x0, #0xfffffffffffffff8
    and     x3, x0, #7
    ldr     x4, [x2]
    mov     x6, #0x0101010101010101
    mov     x7, #0x8080808080808080
    cbz     x3, L_len_check
    lsl     x3, x3, #3
    mov     x5, #-1
    lsl     x5, x5, x3
    mvn     x5, x5
    orr     x4, x4, x5
L_len_check:
    sub     x5, x4, x6
    bic     x5, x5, x4
    ands    x5, x5, x7
    b.ne    L_len_found
L_len_loop:
    ldr     x4, [x2, #8]!
    sub     x5, x4, x6
    bic     x5, x5, x4
    ands    x5, x5, x7
    b.eq    L_len_loop
L_len_found:
    rbit    x5, x5
    clz     x5, x5
    add     x2, x2, x5, lsr #3
    sub     x1, x2, x0
    ret

// Exact bit-for-bit match for a64x-lowered namedClassTableHash(x0, x1 = strlen):
// mixes len+1 bytes (including NUL) in 8/4/2/1-byte zero-extended chunks via crc32x.
// Returns w2 = 32-bit hash (upper 32 bits clear). Preserves x0, x1, x6..x30.
.p2align 4
L_named_class_hash_len:
    mov     x3, x0
    add     x4, x1, #1
    mov     w2, #0
    cmp     x4, #8
    b.lo    L_nch_tail4
L_nch_loop8:
    ldr     x5, [x3], #8
    crc32x  w2, w2, x5
    sub     x4, x4, #8
    cmp     x4, #8
    b.hs    L_nch_loop8
L_nch_tail4:
    tbz     x4, #2, L_nch_tail2
    ldr     w5, [x3], #4
    crc32x  w2, w2, x5
L_nch_tail2:
    tbz     x4, #1, L_nch_tail1
    ldrh    w5, [x3], #2
    crc32x  w2, w2, x5
L_nch_tail1:
    tbz     x4, #0, L_nch_done
    ldrb    w5, [x3]
    crc32x  w2, w2, x5
L_nch_done:
    ret

.p2align 4
.global _switch_namedClassTableHash
_switch_namedClassTableHash:
    cbz     x0, L_nch_ret_null
    mov     x9, x30
    bl      L_cstr_len
    bl      L_named_class_hash_len
    mov     x0, x2
    ret     x9
L_nch_ret_null:
    ret

// Open-addressed probe of gdb_objc_realized_classes (caller must hold runtimeLock).
// Inputs: x0 = non-null name, x1 = strlen(name), w2 = namedClassTableHash(name).
// Output: x8 = Class or 0. Preserves x0, x1, x13..x30.
.p2align 4
L_probe_named_table:
    adrp    x8, _dsc_gdb_objc_realized_classes@PAGE
    ldr     x8, [x8, _dsc_gdb_objc_realized_classes@PAGEOFF]
    cbz     x8, L_pnt_miss
    ldr     w3, [x8, #0x0c]
    ldr     x7, [x8, #0x10]
    cbz     x7, L_pnt_miss
    and     w4, w2, w3
    mov     w5, w4
    ldrb    w6, [x0]
L_pnt_probe:
    add     x8, x7, w4, uxtw #4
    ldr     x9, [x8]
    cmn     x9, #1
    b.eq    L_pnt_miss
    cmp     x9, x0
    b.eq    L_pnt_hit
    cbz     x9, L_pnt_null_key
    ldrb    w10, [x9]
    cmp     w10, w6
    b.ne    L_pnt_next
    cbz     w6, L_pnt_hit
    mov     x11, #1
L_pnt_cmp:
    ldrb    w10, [x9, x11]
    ldrb    w12, [x0, x11]
    cmp     w10, w12
    b.ne    L_pnt_next
    add     x11, x11, #1
    cbnz    w10, L_pnt_cmp
    b       L_pnt_hit
L_pnt_null_key:
    cbz     w6, L_pnt_hit
L_pnt_next:
    add     w4, w4, #1
    and     w4, w4, w3
    cmp     w4, w5
    b.ne    L_pnt_probe
L_pnt_miss:
    mov     x8, #0
    ret
L_pnt_hit:
    ldr     x8, [x8, #8]
    ret

.p2align 4
.global _switch_getClassFromNamedClassTable
_switch_getClassFromNamedClassTable:
    cbz     x0, L_gcnct_slow
    mov     x13, x30
    bl      L_cstr_len
    bl      L_named_class_hash_len
    bl      L_probe_named_table
    mov     x0, x8
    ret     x13
L_gcnct_slow:
    b       _dsc_getClassFromNamedClassTable_slow

// Jenkins lookup8(k [x0], len [x1], salt [x2]) -> hash [x8]. Preserves x0, x1, x14..x30.
.p2align 4
L_lookup8:
    mov     x3, x0
    mov     x4, x1
    mov     x6, x2
    mov     x7, x2
    mov     x8, #0x7c13
    movk    x8, #0x7f4a, lsl #16
    movk    x8, #0x79b9, lsl #32
    movk    x8, #0x9e37, lsl #48
    cmp     x4, #24
    b.lo    L_l8_tail
L_l8_loop24:
    ldp     x9, x10, [x3]
    ldr     x11, [x3, #16]
    add     x3, x3, #24
    add     x6, x6, x9
    add     x7, x7, x10
    add     x8, x8, x11
    MIX64   x6, x7, x8
    sub     x4, x4, #24
    cmp     x4, #24
    b.hs    L_l8_loop24
L_l8_tail:
    add     x8, x8, x1
    cbz     x4, L_l8_final
    cmp     x4, #16
    b.hs    L_l8_ge16
    cmp     x4, #8
    b.hs    L_l8_ge8
    mov     x9, #0
1:
    sub     x4, x4, #1
    ldrb    w10, [x3, x4]
    orr     x9, x10, x9, lsl #8
    cbnz    x4, 1b
    add     x6, x6, x9
    b       L_l8_final
L_l8_ge8:
    ldr     x9, [x3], #8
    add     x6, x6, x9
    subs    x4, x4, #8
    b.eq    L_l8_final
    mov     x9, #0
2:
    sub     x4, x4, #1
    ldrb    w10, [x3, x4]
    orr     x9, x10, x9, lsl #8
    cbnz    x4, 2b
    add     x7, x7, x9
    b       L_l8_final
L_l8_ge16:
    ldp     x9, x10, [x3], #16
    add     x6, x6, x9
    add     x7, x7, x10
    subs    x4, x4, #16
    b.eq    L_l8_final
    mov     x9, #0
3:
    sub     x4, x4, #1
    ldrb    w10, [x3, x4]
    orr     x9, x10, x9, lsl #8
    cbnz    x4, 3b
    // Low byte of c holds total length; remaining bytes 16..22 shift left by 8 bits.
    add     x8, x8, x9, lsl #8
L_l8_final:
    MIX64   x6, x7, x8
    ret

// Direct probe of the DSC objc::ObjectHashTable (x0 = non-null name, x1 = strlen(name)).
// Returns x8 = unique loaded Class (>0), 0 (preopt disabled or definite miss), or -1 (bail to dyld).
// Preserves x0, x1, x13, x19..x29.
.p2align 4
L_probe_dsc_class_table:
    mov     x17, x30
    adrp    x8, _dsc_disable_preopt@PAGE
    ldr     w8, [x8, _dsc_disable_preopt@PAGEOFF]
    cbnz    w8, L_pdct_miss
    adrp    x8, _dsc_preopt_enabled@PAGE
    ldrb    w8, [x8, _dsc_preopt_enabled@PAGEOFF]
    cmp     w8, #1
    b.ne    L_pdct_miss
    adrp    x8, _dsc_dyld_apis@PAGE
    ldr     x8, [x8, _dsc_dyld_apis@PAGEOFF]
    cbz     x8, L_pdct_bail
    ldr     x9, [x8, #0x8]
    cbz     x9, L_pdct_bail
    ldrb    w10, [x9, #0x184]
    cmp     w10, #1
    b.eq    L_pdct_bail
    // App closure prebuilt_objc map takes precedence over DSC; bail if present and non-empty.
    ldr     x10, [x8, #0x448]
    cbz     x10, L_pdct_no_app_map
    ldr     x10, [x8, #0x248]
    cbnz    x10, L_pdct_bail
L_pdct_no_app_map:
    ldr     x14, [x9, #0x1f8]
    cbz     x14, L_pdct_miss
    ldr     x15, [x9, #0x1b0]
    ldr     x16, [x9, #0x1e8]
    cbz     x16, L_pdct_bail
    ldr     x2, [x14, #0x18]
    bl      L_lookup8
    ldp     w9, w10, [x14, #0x0c]
    lsr     x11, x8, x9
    cmp     w9, #64
    csel    w9, wzr, w11, eq
    add     x11, x14, #0x20
    add     x12, x14, #0x420
    and     x2, x8, x10
    ldrb    w2, [x12, x2]
    ldr     w11, [x11, x2, lsl #2]
    eor     w9, w9, w11
    add     w10, w10, #1
    add     x12, x12, x10
    ldrb    w10, [x12, w9, uxtw]
    ldrb    w11, [x0]
    mov     w2, w1
    bfi     w2, w11, #5, #27
    cmp     w10, w2, uxtb
    b.ne    L_pdct_miss
    ldr     w10, [x14, #0x04]
    add     x12, x12, x10
    ldrsw   x2, [x12, w9, uxtw #2]
    cbz     w2, L_pdct_miss
    add     x2, x14, x2
    mov     x3, #0
L_pdct_cmp:
    ldrb    w4, [x0, x3]
    ldrb    w5, [x2, x3]
    cmp     w4, w5
    b.ne    L_pdct_miss
    add     x3, x3, #1
    cbnz    w4, L_pdct_cmp
    add     x12, x12, x10, lsl #2
    ldr     x8, [x12, w9, uxtw #3]
    tbnz    w8, #0, L_pdct_bail
    ubfx    x2, x8, #1, #47
    lsr     x3, x8, #48
    ldr     w4, [x16]
    cmp     w4, w3
    b.ls    L_pdct_miss
    ldr     w5, [x16, #4]
    mul     w5, w5, w3
    add     x4, x16, w5, uxtw
    ldrb    w4, [x4, #8]
    tbz     w4, #0, L_pdct_miss
    add     x8, x15, x2
    ret     x17
L_pdct_miss:
    mov     x8, #0
    ret     x17
L_pdct_bail:
    mov     x8, #-1
    ret     x17

.p2align 4
.global _switch_getPreoptimizedClass
_switch_getPreoptimizedClass:
    cbz     x0, L_gpc_null
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    bl      L_cstr_len
    bl      L_probe_dsc_class_table
    ldp     x29, x30, [sp], #16
    cmn     x8, #1
    b.eq    L_gpc_slow
    mov     x0, x8
    ret
L_gpc_null:
    mov     x0, #0
    ret
L_gpc_slow:
    b       _dsc_getPreoptimizedClass_slow

.p2align 4
.global _switch_look_up_class
_switch_look_up_class:
    cbz     x0, L_luc_null
    mov     x13, x30
    bl      L_cstr_len
    bl      L_named_class_hash_len
    adrp    x10, _dsc_runtimeLock@PAGE
    add     x10, x10, _dsc_runtimeLock@PAGEOFF
    mrs     x11, TPIDRRO_EL0
    ldr     w11, [x11, #0x18]
1:
    ldaxr   w12, [x10]
    cbnz    w12, L_luc_contended
    stxr    w14, w11, [x10]
    cbnz    w14, 1b

    stp     x22, x21, [sp, #-48]!
    stp     x20, x19, [sp, #16]
    stp     x29, x13, [sp, #32]
    add     x29, sp, #32
    mov     x19, x10
    mov     w20, w11
    mov     x21, x0

    bl      L_probe_named_table
    cbnz    x8, L_luc_check_realized
    bl      L_probe_dsc_class_table
    cmn     x8, #1
    b.eq    L_luc_unlock_slow
    cbz     x8, L_luc_unlock_slow

L_luc_check_realized:
    ldr     x9, [x8]
    sub     x9, x9, #1
    cmp     x9, #15
    b.lo    L_luc_unlock_slow
    ldr     x9, [x8, #0x20]
    tbz     x9, #63, L_luc_unlock_slow

    mov     x22, x8
2:
    ldxr    w2, [x19]
    stlxr   w13, wzr, [x19]
    cbnz    w13, 2b
    cmp     w2, w20
    b.eq    L_luc_ret
    mov     x0, x19
    mov     w1, w20
    adrp    x16, _dsc_os_unfair_lock_unlock_slow@PAGE
    add     x16, x16, _dsc_os_unfair_lock_unlock_slow@PAGEOFF
    blr     x16
L_luc_ret:
    mov     x0, x22
    ldp     x29, x30, [sp, #32]
    ldp     x20, x19, [sp, #16]
    ldp     x22, x21, [sp], #48
    ret

L_luc_unlock_slow:
3:
    ldxr    w2, [x19]
    stlxr   w13, wzr, [x19]
    cbnz    w13, 3b
    cmp     w2, w20
    b.eq    L_luc_tail_slow
    mov     x0, x19
    mov     w1, w20
    adrp    x16, _dsc_os_unfair_lock_unlock_slow@PAGE
    add     x16, x16, _dsc_os_unfair_lock_unlock_slow@PAGEOFF
    blr     x16
L_luc_tail_slow:
    mov     x0, x21
    ldp     x29, x30, [sp, #32]
    ldp     x20, x19, [sp, #16]
    ldp     x22, x21, [sp], #48
    b       _dsc_look_up_class_slow

L_luc_contended:
    clrex
    mov     x30, x13
    b       _dsc_look_up_class_slow
L_luc_null:
    ret
