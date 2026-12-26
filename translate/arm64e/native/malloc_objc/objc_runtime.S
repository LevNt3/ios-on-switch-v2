/* Native ARMv8.0 zero-PAC / LL/SC fast paths for libobjc.A.dylib (24B119). */

.text

.p2align 4
.global _switch_objc_rootAllocWithZone
_switch_objc_rootAllocWithZone:
    ldr     x8, [x0]
    sub     x8, x8, #1
    cmp     x8, #0xf
    b.lo    L_rawz_slow
    ldr     x8, [x0, #0x20]
    tbz     x8, #63, L_rawz_slow
    ldrh    w9, [x0, #0x1e]
    and     x1, x9, #0xff0
    cbz     w1, L_rawz_slow
    tbnz    w9, #1, L_rawz_slow
    tst     x0, #0xff80000000000007
    b.ne    L_rawz_slow
    stp     x20, x19, [sp, #-0x20]!
    stp     x29, x30, [sp, #0x10]
    add     x29, sp, #0x10
    mov     x19, x0
    mov     w20, w9
    mov     w0, #1
    mov     x2, #0x40000000000
    bl      _dsc_malloc_type_calloc
    cbz     x0, L_rawz_oom
    mov     x9, #1
    movk    x9, #0x100, lsl #48
    orr     x8, x19, x9
    tst     w20, #0x2000
    csel    x8, x19, x8, ne
    str     x8, [x0]
    ldp     x29, x30, [sp, #0x10]
    ldp     x20, x19, [sp], #0x20
    ret
L_rawz_oom:
    mov     x0, x19
    ldp     x29, x30, [sp, #0x10]
    ldp     x20, x19, [sp], #0x20
    b       _dsc_objc_callBadAllocHandler
L_rawz_slow:
    b       _dsc_objc_rootAllocWithZone_slow

.p2align 4
.global _switch_objc_alloc_init
_switch_objc_alloc_init:
    cbz     x0, L_ai_nil
    ldr     x8, [x0]
    and     x8, x8, #0x7fffffffff8
    ldrh    w8, [x8, #0x1e]
    tbz     w8, #14, L_ai_slow
    stp     x29, x30, [sp, #-0x10]!
    mov     x29, sp
    bl      _switch_objc_rootAllocWithZone
    ldp     x29, x30, [sp], #0x10
    adrp    x8, _dsc_sel_init@PAGE
    ldr     x1, [x8, _dsc_sel_init@PAGEOFF]
    adrp    x16, _dsc_objc_msgSend@PAGE
    add     x16, x16, _dsc_objc_msgSend@PAGEOFF
    br      x16
L_ai_nil:
    ret
L_ai_slow:
    b       _dsc_objc_alloc_init_slow

.p2align 4
.global _switch_objc_opt_new
_switch_objc_opt_new:
    cbz     x0, L_on_nil
    ldr     x8, [x0]
    and     x8, x8, #0x7fffffffff8
    ldrsh   w8, [x8, #0x1e]
    tbz     w8, #31, L_on_custom_new
    tbz     w8, #14, L_on_slow
    stp     x29, x30, [sp, #-0x10]!
    mov     x29, sp
    bl      _switch_objc_rootAllocWithZone
    ldp     x29, x30, [sp], #0x10
    adrp    x8, _dsc_sel_init@PAGE
    ldr     x1, [x8, _dsc_sel_init@PAGEOFF]
    adrp    x16, _dsc_objc_msgSend@PAGE
    add     x16, x16, _dsc_objc_msgSend@PAGEOFF
    br      x16
L_on_nil:
    ret
L_on_custom_new:
    adrp    x8, _dsc_sel_new@PAGE
    ldr     x1, [x8, _dsc_sel_new@PAGEOFF]
    adrp    x16, _dsc_objc_msgSend@PAGE
    add     x16, x16, _dsc_objc_msgSend@PAGEOFF
    br      x16
L_on_slow:
    b       _dsc_objc_opt_new_slow

.p2align 4
.global _switch_objc_opt_class
_switch_objc_opt_class:
    cbz     x0, L_oc_ret
    tbnz    x0, #63, L_oc_tagged
    ldr     x8, [x0]
    and     x16, x8, #0x7ffffffffffff8
L_oc_check:
    ldrsh   w8, [x16, #0x1e]
    tbz     w8, #31, L_oc_slow
    tst     w8, #4
    csel    x0, x16, x0, eq
L_oc_ret:
    ret
L_oc_tagged:
    and     x8, x0, #7
    adrp    x9, _dsc_objc_tagged_classes@PAGE
    add     x9, x9, _dsc_objc_tagged_classes@PAGEOFF
    ldr     x16, [x9, x8, lsl #3]
    adrp    x8, _dsc_objc_tagged_ext_sentinel@PAGE
    add     x8, x8, _dsc_objc_tagged_ext_sentinel@PAGEOFF
    cmp     x16, x8
    b.ne    L_oc_check
    ubfx    x8, x0, #55, #8
    adrp    x9, _dsc_objc_tagged_ext_classes@PAGE
    add     x9, x9, _dsc_objc_tagged_ext_classes@PAGEOFF
    ldr     x16, [x9, x8, lsl #3]
    b       L_oc_check
L_oc_slow:
    b       _dsc_objc_opt_class_slow

.p2align 4
.global _switch_objc_retainAutoreleasedReturnValue
_switch_objc_retainAutoreleasedReturnValue:
    mrs     x8, TPIDRRO_EL0
    ldr     x9, [x8, #0x160]
    cmn     x9, #1
    b.eq    L_rarv_retain
    ldr     x10, [x8, #0x168]
    cmp     x9, #3
    ccmp    x10, #0, #0, ls
    b.eq    L_rarv_retain
    sub     x11, x30, x10
    stp     xzr, xzr, [x8, #0x160]
    cmp     x11, #8
    b.eq    L_rarv_check_bit
    ldr     w12, [x10]
    mov     w13, #0x03fd
    movk    w13, #0xaa1d, lsl #16
    cmp     w12, w13
    b.ne    L_rarv_mismatch
L_rarv_check_bit:
    tbz     w9, #0, L_rarv_retain
    ret
L_rarv_mismatch:
    tbz     w9, #0, L_rarv_retain
    stp     x29, x30, [sp, #-0x20]!
    str     x0, [sp, #0x10]
    mov     x29, sp
    mov     x0, x9
    mov     x1, x10
    bl      _dsc_moveTLSAutoreleaseToPool
    ldr     x0, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
L_rarv_retain:
    b       _dsc_objc_retain

.p2align 4
.global _switch_objc_claimAutoreleasedReturnValue
_switch_objc_claimAutoreleasedReturnValue:
    mrs     x8, TPIDRRO_EL0
    ldr     x9, [x8, #0x160]
    cmn     x9, #1
    b.eq    L_carv_retain
    ldr     x10, [x8, #0x168]
    cmp     x9, #3
    ccmp    x10, #0, #0, ls
    b.eq    L_carv_retain
    sub     x11, x30, x10
    stp     xzr, xzr, [x8, #0x160]
    cmp     x11, #4
    b.ne    L_carv_mismatch
    tbz     w9, #0, L_carv_retain
    ret
L_carv_mismatch:
    tbz     w9, #0, L_carv_retain
    stp     x29, x30, [sp, #-0x20]!
    str     x0, [sp, #0x10]
    mov     x29, sp
    mov     x0, x9
    mov     x1, x10
    bl      _dsc_moveTLSAutoreleaseToPool
    ldr     x0, [sp, #0x10]
    ldp     x29, x30, [sp], #0x20
L_carv_retain:
    b       _dsc_objc_retain

.p2align 4
.global _switch_objc_autoreleaseReturnValue
_switch_objc_autoreleaseReturnValue:
    mrs     x8, TPIDRRO_EL0
    ldr     x9, [x8, #0x160]
    cbnz    x9, L_arv_slow
    cmp     x0, #0
    b.le    L_arv_nil_tagged
    mov     x10, #0x7fffffffff8
    movk    x10, #0x0f00, lsl #48
    ldr     x9, [x0]
    and     x12, x9, #0x7fffffffff8
    ldr     x11, [x12, #0x20]
    and     x13, x11, x10
    ldr     w13, [x13]
    tbnz    w13, #0, L_arv_rw_ok
    ldr     x13, [x12]
    and     x13, x13, #0x7fffffffff8
    ldr     x13, [x13, #0x20]
    and     x13, x13, x10
    ldr     w13, [x13]
L_arv_rw_ok:
    tbz     w13, #29, L_arv_slow
    tbnz    w11, #2, L_arv_store
    ldr     w9, [x30]
    mov     w10, #0x03fd
    movk    w10, #0xaa1d, lsl #16
    cmp     w9, w10
    b.ne    L_arv_autorelease
L_arv_store:
    and     x9, x0, #0x7ffffffffffffffc
    orr     x9, x9, #1
    stp     x9, x30, [x8, #0x160]
    ret
L_arv_nil_tagged:
    stp     xzr, xzr, [x8, #0x160]
    ret
L_arv_autorelease:
    str     xzr, [x8, #0x168]
    b       _dsc_objc_autorelease
L_arv_slow:
    b       _dsc_objc_autoreleaseReturnValue_slow

.p2align 4
.global _switch_objc_retain_full
_switch_objc_retain_full:
    tbnz    x0, #63, L_retf_ret
    ldr     x8, [x0]
    and     x11, x8, #0x7fffffffff8
    ldr     x10, [x11, #0x20]
    tbz     w10, #2, L_retf_slow
    tbz     w8, #0, L_retf_slow
    mov     x9, #0x100000000000000
1:
    ldxr    x8, [x0]
    and     x12, x8, #0x7fffffffff8
    cmp     x12, x11
    b.ne    L_retf_slow_clrex
    tbz     w8, #0, L_retf_slow_clrex
    lsr     x10, x8, #55
    cbz     x10, L_retf_clrex_ret
    adds    x10, x8, x9
    b.hs    L_retf_slow_clrex
    stxr    w12, x10, [x0]
    cbnz    w12, 1b
L_retf_ret:
    ret
L_retf_clrex_ret:
    clrex
    ret
L_retf_slow_clrex:
    clrex
L_retf_slow:
    b       _dsc_objc_retain_full_slow

.p2align 4
.global _switch_objc_release_full
_switch_objc_release_full:
    tbnz    x0, #63, L_relf_ret
    ldr     x8, [x0]
    and     x11, x8, #0x7fffffffff8
    ldr     x10, [x11, #0x20]
    tbz     w10, #2, L_relf_slow
    tbz     w8, #0, L_relf_slow
    mov     x9, #0x100000000000000
1:
    ldxr    x8, [x0]
    and     x12, x8, #0x7fffffffff8
    cmp     x12, x11
    b.ne    L_relf_slow_clrex
    tbz     w8, #0, L_relf_slow_clrex
    lsr     x10, x8, #55
    cbz     x10, L_relf_clrex_ret
    subs    x10, x8, x9
    b.lo    L_relf_underflow
    stlxr   w12, x10, [x0]
    cbnz    w12, 1b
    lsr     x8, x10, #55
    cbz     x8, L_relf_dealloc
L_relf_ret:
    ret
L_relf_dealloc:
    b       _dsc_objc_release_full_dealloc
L_relf_clrex_ret:
    clrex
    ret
L_relf_underflow:
    clrex
    b       _dsc_objc_release_full_underflow
L_relf_slow_clrex:
    clrex
L_relf_slow:
    b       _dsc_objc_release_full_slow
