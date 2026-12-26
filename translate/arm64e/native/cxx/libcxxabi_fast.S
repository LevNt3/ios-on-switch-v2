/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libc++abi.dylib (24B119).
 *
 * Separate splice unit from libc++.1.dylib because libc++abi.dylib resides
 * ~4.7 GiB away in the 24B119 DSC (outside +-124 MiB BRANCH26 range).
 */

.text

.p2align 4
.global _switch_cxa_guard_acquire
_switch_cxa_guard_acquire:
    ldarb   w8, [x0]
    cbz     w8, L_cga_slow
    mov     w0, #0
    ret
L_cga_slow:
    b       _dsc_cxa_guard_acquire_slow

.p2align 4
.global _switch_cxa_guard_release
_switch_cxa_guard_release:
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    mov     w8, #1
    stlrb   w8, [x0]
    adrp    x0, _dsc_cxa_guard_mutex@PAGE
    add     x0, x0, _dsc_cxa_guard_mutex@PAGEOFF
    bl      _dsc_abi_pm_lock
    cbnz    w0, L_cgr_fail
    ldrb    w20, [x19, #1]
    mov     w8, #1
    strb    w8, [x19, #1]
    adrp    x0, _dsc_cxa_guard_mutex@PAGE
    add     x0, x0, _dsc_cxa_guard_mutex@PAGEOFF
    bl      _dsc_abi_pm_unlock
    cbnz    w0, L_cgr_fail
    tbz     w20, #2, L_cgr_done
    adrp    x0, _dsc_cxa_guard_cv@PAGE
    add     x0, x0, _dsc_cxa_guard_cv@PAGEOFF
    bl      _dsc_abi_pc_broadcast
    cbnz    w0, L_cgr_fail
L_cgr_done:
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
L_cgr_fail:
    brk     #1

.p2align 4
.global _switch_cxa_guard_abort
_switch_cxa_guard_abort:
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    adrp    x0, _dsc_cxa_guard_mutex@PAGE
    add     x0, x0, _dsc_cxa_guard_mutex@PAGEOFF
    bl      _dsc_abi_pm_lock
    cbnz    w0, L_cgab_fail
    str     wzr, [x19, #4]
    ldrb    w20, [x19, #1]
    strb    wzr, [x19, #1]
    adrp    x0, _dsc_cxa_guard_mutex@PAGE
    add     x0, x0, _dsc_cxa_guard_mutex@PAGEOFF
    bl      _dsc_abi_pm_unlock
    cbnz    w0, L_cgab_fail
    tbz     w20, #2, L_cgab_done
    adrp    x0, _dsc_cxa_guard_cv@PAGE
    add     x0, x0, _dsc_cxa_guard_cv@PAGEOFF
    bl      _dsc_abi_pc_broadcast
    cbnz    w0, L_cgab_fail
L_cgab_done:
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
L_cgab_fail:
    brk     #1

.p2align 4
.global _switch_cxa_inc_exc_refcount
_switch_cxa_inc_exc_refcount:
    cbz     x0, L_cier_ret
    sub     x8, x0, #0x78
1:
    ldaxr   x9, [x8]
    add     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
L_cier_ret:
    ret

.p2align 4
.global _switch_cxa_dec_exc_refcount
_switch_cxa_dec_exc_refcount:
    cbz     x0, L_cder_ret
    sub     x8, x0, #0x78
1:
    ldaxr   x9, [x8]
    sub     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    cmp     x9, #1
    b.eq    L_cder_destroy
L_cder_ret:
    ret
L_cder_destroy:
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    ldur    x9, [x19, #-0x68]
    cbz     x9, L_cder_free
    blr     x9
L_cder_free:
    sub     x0, x19, #0x80
    bl      _dsc_abi_free_exc
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
