/*
 * Cortex-A57 ARMv8.0 LL/SC fast paths for libdispatch.dylib queue enqueue and
 * synchronous dispatch paths (24B119).
 */

.text

.p2align 4
.global _switch_dispatch_lane_push
_switch_dispatch_lane_push:
    mov     x8, x1
    ldr     x9, [x1]
    mov     w10, #0x81
    and     x10, x9, x10
    cmp     x9, #0xfff
    ccmp    x10, #0, #4, ls
    b.ne    L_dlp_slow
    ldr     wzr, [x0, #8]
    ldr     w9, [x0, #0x54]
    ubfx    w9, w9, #8, #4
    cmp     w2, w9
    csel    w1, w2, wzr, hi
    str     xzr, [x8, #0x10]
    add     x10, x0, #0x30
    mrs     x9, TPIDRRO_EL0
    str     x10, [x9, #0x3d0]
1:
    ldxr    x11, [x10]
    stlxr   w12, x8, [x10]
    cbnz    w12, 1b
    cbz     x11, L_dlp_first
    ldr     w12, [x0, #0x3c]
    and     w12, w12, #7
    cmp     w12, #0
    ccmp    w12, w1, #0, ne
    b.lo    L_dlp_override
    str     x8, [x11, #0x10]
    str     xzr, [x9, #0x3d0]
    ret
L_dlp_first:
    add     x10, x0, #8
2:
    ldxr    w12, [x10]
    add     w13, w12, #2
    stxr    w14, w13, [x10]
    cbnz    w14, 2b
    str     x8, [x0, #0x68]
    mov     w2, #3
    b       L_dlp_wakeup
L_dlp_override:
    add     x12, x0, #8
3:
    ldxr    w13, [x12]
    add     w14, w13, #2
    stxr    w15, w14, [x12]
    cbnz    w15, 3b
    str     x8, [x11, #0x10]
    mov     w2, #1
L_dlp_wakeup:
    str     xzr, [x9, #0x3d0]
    ldr     x16, [x0]
    ldr     x3, [x16, #0x58]
    br      x3
L_dlp_slow:
    mov     x1, x8
    b       _dsc_dispatch_lane_push_slow

.p2align 4
.global _switch_dispatch_async_f
_switch_dispatch_async_f:
    mov     x8, x1
    mrs     x9, TPIDRRO_EL0
    ldr     x1, [x9, #0xb0]
    cbz     x1, L_daf_slow
    ldr     x10, [x1, #0x10]
    str     x10, [x9, #0xb0]
    mov     w10, #0x104
    str     x10, [x1]
    stp     x2, x8, [x1, #0x20]
    ldr     x8, [x9, #0x20]
    and     x10, x8, #0xffffff
    mov     w8, #0x10ff
    cmp     x10, x8
    csel    x8, x10, x8, cc
    ldr     x9, [x9, #0xe0]
    cbz     x9, L_daf_no_voucher
    add     x11, x9, #0x0c
1:
    ldxr    w12, [x11]
    add     w13, w12, #1
    stxr    w14, w13, [x11]
    cbnz    w14, 1b
    cmp     w12, #0
    b.le    L_daf_voucher_trap
L_daf_no_voucher:
    str     x9, [x1, #0x18]
    cbz     x10, L_daf_zero_pri
    ldr     w9, [x0, #0x54]
    tbnz    w9, #30, L_daf_use_pri
    and     w9, w9, #0xfff
    cbnz    w9, L_daf_zero_pri
L_daf_use_pri:
    lsr     x9, x8, #8
    rbit    w9, w9
    clz     w9, w9
    add     w2, w9, #1
    b       L_daf_push
L_daf_zero_pri:
    mov     w2, #0
    mov     x8, #0
L_daf_push:
    str     x8, [x1, #8]
    ldr     x16, [x0]
    ldr     x3, [x16, #0x60]
    br      x3
L_daf_slow:
    mov     x1, x8
    mov     x3, #0
    mov     w4, #4
    b       _dsc_dispatch_async_f_slow
L_daf_voucher_trap:
    b       _dsc_dispatch_async_voucher_trap

.p2align 4
.global _switch_dispatch_sync
_switch_dispatch_sync:
    ldr     x2, [x1, #0x10]
    adrp    x8, _dsc_dispatch_block_special_invoke@PAGE
    ldr     x8, [x8, _dsc_dispatch_block_special_invoke@PAGEOFF]
    cmp     x8, x2
    b.eq    L_ds_special
    mov     w3, #0x10
    b       _switch_dispatch_sync_f_flags
L_ds_special:
    mov     w2, #0x10
    b       _dsc_dispatch_sync_block_special

.p2align 4
.global _switch_dispatch_sync_f
_switch_dispatch_sync_f:
    mov     x3, #0
    b       _switch_dispatch_sync_f_flags

.p2align 4
.global _switch_dispatch_sync_f_flags
_switch_dispatch_sync_f_flags:
    mov     x5, x3
    ldrh    w8, [x0, #0x50]
    cmp     w8, #1
    b.ne    L_dsff_conc
    mov     x3, x5
    b       _switch_dispatch_barrier_sync_f_int
L_dsff_conc:
    ldr     x16, [x0]
    ldrb    w8, [x16, #0x28]
    cmp     w8, #0x11
    b.ne    L_dsff_badq
    ldr     w8, [x0, #0x50]
    tbz     w8, #24, L_dsff_chk_tail
    tbnz    w8, #18, L_dsff_badq
L_dsff_chk_tail:
    ldr     x8, [x0, #0x30]
    cbnz    x8, L_dsff_slow
    mov     x8, #0x18000000000
    movk    x8, #0xffc0, lsl #48
    mov     x10, #0x20000000000
    add     x12, x0, #0x38
1:
    ldxr    x9, [x12]
    tst     x9, x8
    b.ne    L_dsff_clrex_slow
    add     x11, x9, x10
    stxr    w13, x11, [x12]
    cbnz    w13, 1b
    ldr     x8, [x0, #0x18]
    ldr     x8, [x8, #0x18]
    cbnz    x8, L_dsff_recurse
    b       _dsc_dispatch_lane_sync_invoke_and_complete
L_dsff_clrex_slow:
    clrex
L_dsff_slow:
    mov     x3, #0
    mov     x4, x0
    b       _dsc_dispatch_sync_f_slow
L_dsff_recurse:
    mov     x3, x5
    b       _dsc_dispatch_sync_recurse
L_dsff_badq:
    b       _dsc_dispatch_sync_badq_trap

.p2align 4
.global _switch_dispatch_barrier_sync
_switch_dispatch_barrier_sync:
    ldr     x2, [x1, #0x10]
    adrp    x8, _dsc_dispatch_block_special_invoke@PAGE
    ldr     x8, [x8, _dsc_dispatch_block_special_invoke@PAGEOFF]
    cmp     x8, x2
    b.eq    L_dbs_special
    mov     w3, #0x12
    b       _switch_dispatch_barrier_sync_f_int
L_dbs_special:
    mov     w2, #0x12
    b       _dsc_dispatch_sync_block_special

.p2align 4
.global _switch_dispatch_barrier_sync_f
_switch_dispatch_barrier_sync_f:
    mov     x3, #0
    /* Fall through into _switch_dispatch_barrier_sync_f_int. */

.p2align 4
.global _switch_dispatch_barrier_sync_f_int
_switch_dispatch_barrier_sync_f_int:
    ldr     x16, [x0]
    ldrb    w9, [x16, #0x28]
    cmp     w9, #0x11
    b.ne    L_dbs_badq
    mrs     x8, TPIDRRO_EL0
    ldr     x11, [x8, #0x18]
    ldr     w8, [x0, #0x50]
    tbz     w8, #24, L_dbs_width
    tbnz    w8, #18, L_dbs_badq
L_dbs_width:
    and     w8, w8, #0xffff
    lsl     x8, x8, #41
    and     x11, x11, #0xfffffffc
    mov     x12, #2
    movk    x12, #0x60, lsl #48
    orr     x11, x11, x12
    mov     x9, #0x20000000000000
    add     x14, x0, #0x38
1:
    ldaxr   x10, [x14]
    and     x13, x10, #0x3000000000
    sub     x15, x13, x8
    add     x15, x15, x9
    cmp     x10, x15
    b.ne    L_dbs_clrex_slow
    orr     x13, x11, x13
    stxr    w15, x13, [x14]
    cbnz    w15, 1b
    ldr     x8, [x0, #0x18]
    ldr     x8, [x8, #0x18]
    cbnz    x8, L_dbs_recurse
    b       _switch_dispatch_lane_barrier_sync_invoke_and_complete
L_dbs_clrex_slow:
    clrex
    orr     x5, x3, #2
    mov     w3, #2
    mov     x4, x0
    b       _dsc_dispatch_sync_f_slow
L_dbs_recurse:
    orr     x3, x3, #2
    b       _dsc_dispatch_sync_recurse
L_dbs_badq:
    b       _dsc_dispatch_sync_badq_trap

.p2align 4
.global _switch_dispatch_lane_barrier_sync_invoke_and_complete
_switch_dispatch_lane_barrier_sync_invoke_and_complete:
    sub     sp, sp, #48
    stp     x20, x19, [sp, #16]
    stp     fp, lr, [sp, #32]
    add     fp, sp, #32
    mov     x19, x0
    mrs     x20, TPIDRRO_EL0
    ldr     q0, [x20, #0xa0]
    str     q0, [sp]
    mov     x8, sp
    stp     x0, x8, [x20, #0xa0]
    mov     x0, x1
    mov     x1, x2
    bl      _dsc_dispatch_client_callout
    ldr     q0, [sp]
    str     q0, [x20, #0xa0]
    ldr     x8, [x19, #0x30]
    cbnz    x8, L_dlbs_slow
    ldrh    w8, [x19, #0x50]
    cmp     w8, #1
    b.hi    L_dlbs_slow
    mov     x8, #0xff80000000000001
    movk    x8, #0x88, lsl #32
    mov     x10, #0xff7000000000
    movk    x10, #0x7f, lsl #48
    mov     x11, #0xfe0000000000
    movk    x11, #0xffbf, lsl #48
    add     x13, x19, #0x38
1:
    ldxr    x9, [x13]
    tst     x9, x8
    b.ne    L_dlbs_clrex_slow
    and     x12, x9, x10
    add     x12, x12, x11
    stlxr   w14, x12, [x13]
    cbnz    w14, 1b
L_dlbs_done:
    ldp     fp, lr, [sp, #32]
    ldp     x20, x19, [sp, #16]
    add     sp, sp, #48
    ret
L_dlbs_clrex_slow:
    clrex
L_dlbs_slow:
    mov     x0, x19
    mov     w1, #0
    mov     w2, #0
    bl      _dsc_dispatch_lane_barrier_complete_slow
    b       L_dlbs_done
