/* Native ARMv8.0 LL/SC fast paths for libsystem_platform.dylib os_unfair_lock (24B119). */

.text

.p2align 4
.global _switch_os_unfair_lock_lock
_switch_os_unfair_lock_lock:
    mrs     x9, TPIDRRO_EL0
    ldr     w3, [x9, #0x18]
1:
    ldaxr   w8, [x0]
    cbnz    w8, 2f
    stxr    w10, w3, [x0]
    cbnz    w10, 1b
    ret
2:
    clrex
    mov     w1, #0
    mov     x2, #0
    b       _dsc_os_unfair_lock_lock_slow

.p2align 4
.global _switch_os_unfair_lock_lock_with_options
_switch_os_unfair_lock_lock_with_options:
    mrs     x9, TPIDRRO_EL0
    ldr     w3, [x9, #0x18]
1:
    ldaxr   w8, [x0]
    cbnz    w8, 2f
    stxr    w10, w3, [x0]
    cbnz    w10, 1b
    ret
2:
    clrex
    mov     x2, #0
    b       _dsc_os_unfair_lock_lock_slow

.p2align 4
.global _switch_os_unfair_lock_lock_no_tsd
_switch_os_unfair_lock_lock_no_tsd:
1:
    ldaxr   w8, [x0]
    cbnz    w8, 2f
    stxr    w10, w2, [x0]
    cbnz    w10, 1b
    ret
2:
    clrex
    mov     x3, x2
    mov     x2, #0
    b       _dsc_os_unfair_lock_lock_slow

.p2align 4
.global _switch_os_unfair_lock_trylock
_switch_os_unfair_lock_trylock:
    mrs     x9, TPIDRRO_EL0
    ldr     w9, [x9, #0x18]
1:
    ldaxr   w8, [x0]
    cbnz    w8, 2f
    stxr    w10, w9, [x0]
    cbnz    w10, 1b
    mov     w0, #1
    ret
2:
    clrex
    mov     w0, #0
    ret

.p2align 4
.global _switch_os_unfair_lock_unlock
_switch_os_unfair_lock_unlock:
    mrs     x8, TPIDRRO_EL0
    ldr     w1, [x8, #0x18]
1:
    ldxr    w2, [x0]
    stlxr   w9, wzr, [x0]
    cbnz    w9, 1b
    cmp     w2, w1
    b.eq    2f
    b       _dsc_os_unfair_lock_unlock_slow
2:
    ret

.p2align 4
.global _switch_os_unfair_lock_unlock_no_tsd
_switch_os_unfair_lock_unlock_no_tsd:
1:
    ldxr    w2, [x0]
    stlxr   w9, wzr, [x0]
    cbnz    w9, 1b
    cmp     w2, w1
    b.eq    2f
    b       _dsc_os_unfair_lock_unlock_slow
2:
    ret
