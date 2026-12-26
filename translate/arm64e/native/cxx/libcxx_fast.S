/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libc++.1.dylib (24B119).
 *
 * Covers std::__1::__shared_weak_count, std::__1::mutex, std::__1::recursive_mutex,
 * std::__1::__hash_memory, and std::__1::basic_string<char>::push_back.
 */
#include "pthread_mutex_fast.h"

.text

.p2align 4
.global _switch_cxx_add_shared
_switch_cxx_add_shared:
    add     x8, x0, #8
1:
    ldxr    x9, [x8]
    add     x10, x9, #1
    stxr    w11, x10, [x8]
    cbnz    w11, 1b
    ret

.p2align 4
.global _switch_cxx_add_weak
_switch_cxx_add_weak:
    add     x8, x0, #0x10
1:
    ldxr    x9, [x8]
    add     x10, x9, #1
    stxr    w11, x10, [x8]
    cbnz    w11, 1b
    ret

.p2align 4
.global _switch_cxx_release_shared
_switch_cxx_release_shared:
    add     x8, x0, #8
1:
    ldaxr   x9, [x8]
    sub     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    cbz     x9, L_rs_zero
    ret
L_rs_zero:
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    ldr     x16, [x0]
    ldr     x8, [x16, #0x10]
    blr     x8
    add     x8, x19, #0x10
    ldar    x9, [x8]
    cbz     x9, L_rs_zero_weak
2:
    ldaxr   x9, [x8]
    sub     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 2b
    cbz     x9, L_rs_zero_weak
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
L_rs_zero_weak:
    mov     x0, x19
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    ldr     x16, [x0]
    ldr     x1, [x16, #0x20]
    br      x1

.p2align 4
.global _switch_cxx_release_weak
_switch_cxx_release_weak:
    add     x8, x0, #0x10
    ldar    x9, [x8]
    cbz     x9, L_rw_zero
1:
    ldaxr   x9, [x8]
    sub     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    cbz     x9, L_rw_zero
    ret
L_rw_zero:
    ldr     x16, [x0]
    ldr     x1, [x16, #0x20]
    br      x1

.p2align 4
.global _switch_cxx_weak_lock
_switch_cxx_weak_lock:
    add     x8, x0, #8
1:
    ldaxr   x9, [x8]
    cmn     x9, #1
    b.eq    L_wl_expired
    add     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    ret
L_wl_expired:
    clrex
    mov     x0, #0
    ret

SWITCH_PM_LOCK_FN _switch_cxx_mutex_lock, 1, 0, _dsc_cxx_mutex_lock_slow
/* Only PTHREAD_MUTEX_NORMAL (flags & 0x1c0 == 0) skips owner validation on waiter handoff. */
SWITCH_PM_UNLOCK_FN _switch_cxx_mutex_unlock, 1, 0, , _dsc_cxx_stub_pm_unlock
SWITCH_PM_TRYLOCK_FN _switch_cxx_mutex_try_lock, 1, 1, 0, L_cmt_slow, L_cmt_slow
L_cmt_slow:
    b       _dsc_cxx_mutex_try_lock_slow

.p2align 4
.global _switch_cxx_rmutex_lock
_switch_cxx_rmutex_lock:
    stp     fp, lr, [sp, #-16]!
    mov     fp, sp
    bl      _dsc_cxx_stub_pm_lock
    cbnz    w0, L_rml_err
    ldp     fp, lr, [sp], #16
    ret
L_rml_err:
    adrp    x1, _dsc_cxx_rmutex_err_str@PAGE
    add     x1, x1, _dsc_cxx_rmutex_err_str@PAGEOFF
    bl      _dsc_cxx_throw_system_error

.p2align 4
.global _switch_cxx_rmutex_unlock
_switch_cxx_rmutex_unlock:
    b       _dsc_cxx_stub_pm_unlock

.p2align 4
.global _switch_cxx_rmutex_try_lock
_switch_cxx_rmutex_try_lock:
    stp     fp, lr, [sp, #-16]!
    mov     fp, sp
    bl      _dsc_cxx_stub_pm_trylock
    cmp     w0, #0
    cset    w0, eq
    ldp     fp, lr, [sp], #16
    ret

.p2align 4
.global _switch_cxx_hash_memory
_switch_cxx_hash_memory:
    mov     x2, x1
    mov     x1, x0
    b       _dsc_cxx_cityhash64

.p2align 4
.global _switch_cxx_string_push_back
_switch_cxx_string_push_back:
    ldrsb   w8, [x0, #0x17]
    tbnz    w8, #31, L_spb_long
    cmp     w8, #22
    b.eq    L_spb_grow
    add     w9, w8, #1
    strb    w9, [x0, #0x17]
    add     x10, x0, w8, uxtw
    strb    w1, [x10]
    strb    wzr, [x10, #1]
    ret
L_spb_long:
    ldp     x8, x9, [x0, #8]
    and     x9, x9, #0x7fffffffffffffff
    sub     x9, x9, #1
    cmp     x8, x9
    b.eq    L_spb_grow
    add     x10, x8, #1
    str     x10, [x0, #8]
    ldr     x11, [x0]
    add     x11, x11, x8
    strb    w1, [x11]
    strb    wzr, [x11, #1]
    ret
L_spb_grow:
    b       _dsc_cxx_string_push_back_slow
