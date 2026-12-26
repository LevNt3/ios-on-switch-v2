/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libdispatch.dylib os_object and
 * dispatch_retain / dispatch_release reference counting (24B119).
 *
 * os_object layout:
 *   +0x00 do_vtable / isa
 *   +0x08 do_ref_cnt  (int32_t; INT32_MAX = immortal)
 *   +0x0c do_xref_cnt (int32_t; INT32_MAX = immortal)
 */

.text

.p2align 4
.global _switch_os_object_retain
_switch_os_object_retain:
    ldr     w8, [x0, #0x0c]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_oor_ret
    add     x8, x0, #0x0c
1:
    ldxr    w10, [x8]
    add     w11, w10, #1
    stxr    w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w10, #0
    b.le    L_oor_trap
L_oor_ret:
    ret
L_oor_trap:
    b       _dsc_os_object_retain_trap

.p2align 4
.global _switch_os_object_release
_switch_os_object_release:
    ldr     w8, [x0, #0x0c]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_oorel_ret
    add     x8, x0, #0x0c
1:
    ldxr    w10, [x8]
    sub     w11, w10, #1
    stlxr   w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w10, #1
    b.le    L_oorel_zero
L_oorel_ret:
    ret
L_oorel_zero:
    b.ne    L_oorel_trap
    b       _dsc_os_object_xref_dispose
L_oorel_trap:
    b       _dsc_os_object_release_trap

.p2align 4
.global _switch_os_object_retain_internal
_switch_os_object_retain_internal:
    ldr     w8, [x0, #0x08]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_oori_ret
    add     x8, x0, #0x08
1:
    ldxr    w10, [x8]
    add     w11, w10, #1
    stxr    w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w10, #0
    b.le    L_oori_trap
L_oori_ret:
    ret
L_oori_trap:
    b       _dsc_os_object_retain_internal_trap

.p2align 4
.global _switch_os_object_release_internal
_switch_os_object_release_internal:
    ldr     w8, [x0, #0x08]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_ooreli_ret
    add     x8, x0, #0x08
1:
    ldxr    w10, [x8]
    sub     w11, w10, #1
    stlxr   w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w10, #1
    b.le    L_ooreli_zero
L_ooreli_ret:
    ret
L_ooreli_zero:
    b.ne    L_ooreli_trap
    b       _dsc_os_object_dispose
L_ooreli_trap:
    b       _dsc_os_object_release_internal_trap

.p2align 4
.global _switch_os_object_retain_internal_n
_switch_os_object_retain_internal_n:
    ldr     w8, [x0, #0x08]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_oorin_ret
    add     x8, x0, #0x08
1:
    ldxr    w10, [x8]
    add     w11, w10, w1
    stxr    w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w10, #0
    b.le    L_oorin_trap
L_oorin_ret:
    ret
L_oorin_trap:
    b       _dsc_os_object_retain_internal_trap

.p2align 4
.global _switch_os_object_release_internal_n
_switch_os_object_release_internal_n:
    ldr     w8, [x0, #0x08]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_oorelin_ret
    add     x8, x0, #0x08
1:
    ldxr    w10, [x8]
    sub     w11, w10, w1
    stlxr   w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w11, #0
    b.le    L_oorelin_zero
L_oorelin_ret:
    ret
L_oorelin_zero:
    tbnz    w11, #31, L_oorelin_trap
    b       _dsc_os_object_dispose
L_oorelin_trap:
    b       _dsc_os_object_release_internal_trap

.p2align 4
.global _switch_dispatch_retain
_switch_dispatch_retain:
    ldr     x16, [x0]
    tbnz    w16, #0, L_dr_objc
    cbz     x16, L_dr_objc
    adrp    x8, _dsc_dispatch_class_lo@PAGE
    ldr     x8, [x8, _dsc_dispatch_class_lo@PAGEOFF]
    cmp     x16, x8
    adrp    x8, _dsc_dispatch_class_hi@PAGE
    ldr     x8, [x8, _dsc_dispatch_class_hi@PAGEOFF]
    ccmp    x16, x8, #2, cs
    b.hs    L_dr_objc
    b       _switch_os_object_retain
L_dr_objc:
    b       _dsc_dispatch_objc_retain

.p2align 4
.global _switch_dispatch_release
_switch_dispatch_release:
    ldr     x16, [x0]
    tbnz    w16, #0, L_drel_objc
    cbz     x16, L_drel_objc
    adrp    x8, _dsc_dispatch_class_lo@PAGE
    ldr     x8, [x8, _dsc_dispatch_class_lo@PAGEOFF]
    cmp     x16, x8
    adrp    x8, _dsc_dispatch_class_hi@PAGE
    ldr     x8, [x8, _dsc_dispatch_class_hi@PAGEOFF]
    ccmp    x16, x8, #2, cs
    b.hs    L_drel_objc
    ldr     w8, [x0, #0x0c]
    mov     w9, #0x7fffffff
    cmp     w8, w9
    b.eq    L_drel_ret
    add     x8, x0, #0x0c
1:
    ldxr    w10, [x8]
    sub     w11, w10, #1
    stlxr   w12, w11, [x8]
    cbnz    w12, 1b
    cmp     w10, #1
    b.le    L_drel_zero
L_drel_ret:
    ret
L_drel_zero:
    b.ne    L_drel_overrel
    ldar    wzr, [x8]
    b       _dsc_dispatch_dispose
L_drel_overrel:
    b       _dsc_dispatch_over_release
L_drel_objc:
    b       _dsc_dispatch_objc_release
