/* Shared ARMv8.0 leaf LL/SC fast paths for pthread_mutex_t (used by libsystem_pthread and libc++). */
/* clang-format off */
#ifndef SWITCH_TRANSLATE_ARM64E_NATIVE_PTHREAD_MUTEX_FAST_H
#define SWITCH_TRANSLATE_ARM64E_NATIVE_PTHREAD_MUTEX_FAST_H

.macro SWITCH_PM_CHECK_HEADER normal_only, badsig_lbl, rec_lbl
    ldr     x8, [x0]
    mov     w9, #0x545a
    movk    w9, #0x4d55, lsl #16
    cmp     x8, x9
    b.ne    \badsig_lbl
    ldr     w8, [x0, #0xc]
.if \normal_only
    tst     w8, #0x1c0
    b.ne    \rec_lbl
.else
    and     w9, w8, #0x1c0
    cmp     w9, #0x40
    b.eq    \rec_lbl
.endif
.endm

.macro SWITCH_PM_LOCK_FN sym, normal_only, ret_zero, slow_sym
.p2align 4
.global \sym
\sym:
    SWITCH_PM_CHECK_HEADER \normal_only, 3f, 3f
    tbnz    w8, #14, 2f
    mrs     x11, TPIDRRO_EL0
    add     x8, x0, #0x27
    and     x8, x8, #0xfffffffffffffff8
    add     x10, x0, #0x1f
    and     x10, x10, #0xfffffffffffffff8
    ldur    x11, [x11, #-8]
1:
    ldaxr   x9, [x8]
    tbnz    w9, #1, 4f
    orr     x12, x9, #2
    stxr    w13, x12, [x8]
    cbnz    w13, 1b
    str     x11, [x10]
.if \ret_zero
    mov     w0, #0
.endif
    ret
2:
    mrs     x9, TPIDRRO_EL0
    ldr     w9, [x9, #0x18]
    and     w9, w9, #0xfffffffc
    add     x8, x0, #0x18
5:
    ldaxr   w10, [x8]
    cbnz    w10, 4f
    stxr    w11, w9, [x8]
    cbnz    w11, 5b
.if \ret_zero
    mov     w0, #0
.endif
    ret
4:
    clrex
3:
    b       \slow_sym
.endm

.macro SWITCH_PM_UNLOCK_FN sym, normal_only, ret_zero, waiters_sym, prologue_sym
.p2align 4
.global \sym
\sym:
    SWITCH_PM_CHECK_HEADER \normal_only, 3f, 3f
    tbnz    w8, #14, 3f
    add     x10, x0, #0x1f
    and     x10, x10, #0xfffffffffffffff8
    add     x8, x0, #0x27
    and     x8, x8, #0xfffffffffffffff8
    str     xzr, [x10]
1:
    ldxr    x9, [x8]
    lsr     x10, x9, #32
    eor     w10, w10, w9
    tst     x10, #0xffffff00
    b.ne    2f
    and     x10, x9, #0xfffffffffffffffd
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
.if \ret_zero
    mov     w0, #0
.endif
    ret
2:
    clrex
.ifnb \waiters_sym
    b       \waiters_sym
.endif
3:
    b       \prologue_sym
.endm

.macro SWITCH_PM_TRYLOCK_FN sym, normal_only, ok_val, busy_val, badsig_lbl, rec_lbl
.p2align 4
.global \sym
\sym:
    SWITCH_PM_CHECK_HEADER \normal_only, \badsig_lbl, \rec_lbl
    tbnz    w8, #14, 3f
    add     x8, x0, #0x1f
    and     x8, x8, #0xfffffffffffffff8
    mrs     x9, TPIDRRO_EL0
    ldur    x9, [x9, #-8]
    add     x10, x0, #0x27
    and     x10, x10, #0xfffffffffffffff8
1:
    ldaxr   x11, [x10]
    tbnz    w11, #1, 2f
    orr     x12, x11, #2
    stxr    w13, x12, [x10]
    cbnz    w13, 1b
    str     x9, [x8]
    mov     w0, #\ok_val
    ret
2:
    clrex
    dmb     ishld
    mov     w0, #\busy_val
    ret
3:
    mrs     x9, TPIDRRO_EL0
    ldr     w9, [x9, #0x18]
    and     w9, w9, #0xfffffffc
    add     x10, x0, #0x18
4:
    ldaxr   w8, [x10]
    cbnz    w8, 5f
    stxr    w11, w9, [x10]
    cbnz    w11, 4b
    mov     w0, #\ok_val
    ret
5:
    clrex
    mov     w0, #\busy_val
    ret
.endm

#endif
/* clang-format on */
