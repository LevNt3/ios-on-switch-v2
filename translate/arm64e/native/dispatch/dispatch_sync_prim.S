/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libdispatch.dylib synchronization
 * primitives: dispatch_once, dispatch_semaphore, dispatch_group (24B119).
 */

.text

.p2align 4
.global _switch_dispatch_once
_switch_dispatch_once:
    ldr     x2, [x1, #0x10]
    b       _switch_dispatch_once_f

.p2align 4
.global _switch_dispatch_once_f
_switch_dispatch_once_f:
    ldar    x8, [x0]
    cmn     x8, #1
    b.eq    L_do_done
    and     x9, x8, #3
    cmp     x9, #2
    b.ne    L_do_acquire
    /* Commpage quiescent counter (_COMM_PAGE_CPU_QUIESCENT_COUNTER = 0xfffffc180). */
    mov     x9, #0xfffff0000
    movk    x9, #0xc180
    ldr     x9, [x9]
    lsl     x9, x9, #2
    sub     x8, x9, x8
    sub     x8, x8, #0xe
    cmn     x8, #0x11
    b.hi    L_do_done
    mov     x8, #-1
    str     x8, [x0]
L_do_done:
    ret
L_do_acquire:
    mrs     x9, TPIDRRO_EL0
    ldr     x9, [x9, #0x18]
    and     x9, x9, #0xfffffffc
1:
    ldxr    x8, [x0]
    cbnz    x8, L_do_wait
    stxr    w10, x9, [x0]
    cbnz    w10, 1b
    b       _switch_dispatch_once_callout
L_do_wait:
    clrex
    b       _dsc_dispatch_once_wait

.p2align 4
.global _switch_dispatch_once_callout
_switch_dispatch_once_callout:
    stp     x20, x19, [sp, #-32]!
    stp     fp, lr, [sp, #16]
    add     fp, sp, #16
    mov     x19, x0
    mov     x0, x1
    mov     x1, x2
    bl      _dsc_dispatch_client_callout
    mrs     x8, TPIDRRO_EL0
    ldr     w8, [x8, #0x18]
    and     w8, w8, #0xfffffffc
    mov     x9, #0xfffff0000
    movk    x9, #0xc180
    ldr     x9, [x9]
    mov     w10, #2
    orr     x9, x10, x9, lsl #2
1:
    ldxr    x1, [x19]
    stlxr   w10, x9, [x19]
    cbnz    w10, 1b
    cmp     w8, w1
    b.ne    L_doc_broadcast
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    ret
L_doc_broadcast:
    mov     x0, x19
    ldp     fp, lr, [sp, #16]
    ldp     x20, x19, [sp], #32
    b       _dsc_dispatch_once_gate_broadcast_slow

.p2align 4
.global _switch_dispatch_semaphore_signal
_switch_dispatch_semaphore_signal:
    add     x8, x0, #0x30
1:
    ldxr    x9, [x8]
    add     x10, x9, #1
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    tbnz    x9, #63, L_dsem_sig_slow
    mov     x0, #0
    ret
L_dsem_sig_slow:
    b       _dsc_dispatch_semaphore_signal_slow

.p2align 4
.global _switch_dispatch_semaphore_wait
_switch_dispatch_semaphore_wait:
    add     x8, x0, #0x30
1:
    ldaxr   x9, [x8]
    sub     x10, x9, #1
    stxr    w11, x10, [x8]
    cbnz    w11, 1b
    cmp     x9, #0
    b.le    L_dsem_wait_slow
    mov     x0, #0
    ret
L_dsem_wait_slow:
    b       _dsc_dispatch_semaphore_wait_slow

.p2align 4
.global _switch_dispatch_group_enter
_switch_dispatch_group_enter:
    add     x9, x0, #0x30
1:
    ldaxr   w10, [x9]
    sub     w11, w10, #4
    stxr    w12, w11, [x9]
    cbnz    w12, 1b
    ands    w11, w10, #0xfffffffc
    b.eq    L_dge_retain
    cmp     w11, #4
    b.eq    L_dge_overflow
    ret
L_dge_retain:
    b       _switch_os_object_retain_internal
L_dge_overflow:
    mov     w0, w10
    b       _dsc_dispatch_group_overflow

.p2align 4
.global _switch_dispatch_group_leave
_switch_dispatch_group_leave:
    add     x8, x0, #0x30
1:
    ldxr    x9, [x8]
    add     x10, x9, #4
    stlxr   w11, x10, [x8]
    cbnz    w11, 1b
    and     w11, w9, #0xfffffffc
    cmn     w11, #4
    b.eq    L_dgl_wake
    cbz     w11, L_dgl_underflow
    ret
L_dgl_wake:
    add     x1, x9, #4
    tst     x1, #3
    b.eq    L_dgl_wake_call
    mov     x13, #0xfffffffffffffffd
    mov     x14, #0xffffffff00000000
2:
    ldxr    x1, [x8]
    tst     x1, #0xfffffffc
    csel    x10, x14, x13, eq
    and     x11, x10, x1
    cmp     x1, x11
    b.eq    L_dgl_wake_clrex
    stxr    w12, x11, [x8]
    cbnz    w12, 2b
L_dgl_wake_call:
    mov     w2, #1
    b       _dsc_dispatch_group_wake
L_dgl_wake_clrex:
    clrex
    mov     w2, #1
    b       _dsc_dispatch_group_wake
L_dgl_underflow:
    mov     x0, #0
    b       _dsc_dispatch_group_underflow
