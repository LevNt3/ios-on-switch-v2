/* Native ARMv8.0 leaf LL/SC allocation fast paths for libsystem_malloc.dylib nanov2 (24B119). */

.text

.p2align 4
.global _switch_nanov2_allocate_from_block
_switch_nanov2_allocate_from_block:
    mov     x5, x1
    mov     w6, w2
    mov     w4, #4
    b       L_nv2_fast_alloc

.macro NANOV2_BAND_DISPATCH mode, slow_lbl
    cmp     x8, #0x100
    b.hi    \slow_lbl
    lsr     x6, x8, #4
    sub     w6, w6, #1
    adrp    x8, _dsc_nanov2_single_cpu@PAGE
    ldrb    w8, [x8, _dsc_nanov2_single_cpu@PAGEOFF]
    cmp     w8, #1
    b.ne    \slow_lbl
    mrs     x8, TPIDR_EL0
    and     w7, w8, #0x3f
    add     x8, x0, #0x4, lsl #12
    ubfiz   x9, x6, #9, #32
    add     x8, x8, x9
    ldr     x5, [x8, w7, uxtw #3]
    cbz     x5, \slow_lbl
    mov     w4, #\mode
    b       L_nv2_fast_alloc
.endm

.macro NANOV2_MALLOC_ENTRY sym, mode, slow_sym
.p2align 4
.global \sym
\sym:
    add     x8, x1, #0xf
    and     x8, x8, #0xfffffffffffffff0
    cmp     x1, #0x10
    mov     w9, #0x10
    csel    x8, x8, x9, hi
    NANOV2_BAND_DISPATCH \mode, 2f
2:
    b       \slow_sym
.endm

.macro NANOV2_CALLOC_ENTRY sym, mode, slow_lbl, emit_slow=1
.p2align 4
.global \sym
\sym:
    mov     x8, x2
    cmp     x1, #1
    b.eq    1f
    umulh   x9, x1, x8
    cbnz    x9, \slow_lbl
    mul     x8, x1, x8
1:
    cmp     x8, #0x100
    b.hi    \slow_lbl
    add     x9, x8, #0xf
    and     x9, x9, #0xfffffffffffffff0
    cmp     x8, #0x10
    mov     w10, #0x10
    csel    x8, x9, x10, hi
    NANOV2_BAND_DISPATCH \mode, \slow_lbl
.if \emit_slow
\slow_lbl:
    b       _dsc_nanov2_calloc_slow
.endif
.endm

NANOV2_MALLOC_ENTRY _switch_nanov2_malloc, 0, _dsc_nanov2_malloc_slow
NANOV2_MALLOC_ENTRY _switch_nanov2_malloc_type, 1, _dsc_nanov2_malloc_type_slow
NANOV2_CALLOC_ENTRY _switch_nanov2_calloc, 2, L_nc_slow, 1
NANOV2_CALLOC_ENTRY _switch_nanov2_calloc_type, 3, L_nct_slow, 0

/* Shared zero-stack-frame leaf pop body (w4: 0=malloc, 1=malloc_type, 2=calloc, 3=calloc_type, 4=allocate_from_block). */
L_nv2_fast_alloc:
    and     x10, x5, #0xfffffffffc000000
    lsl     w9, w5, #4
    and     w9, w9, #0xfc0
    bfxil   w9, w5, #8, #6
    ubfiz   x11, x9, #14, #32
    add     x9, x10, x11
    lsl     w10, w6, #4
    add     w10, w10, #0x10
    mov     w12, #0x1ff800
    mov     w13, #0x7fb
    ldr     w14, [x5]
L_nfa_loop:
    tbz     w14, #31, L_nfa_fail
    and     w15, w14, #0x7ff
    cmp     w15, #0x7fc
    b.eq    L_nfa_fail
    ubfx    w16, w14, #11, #10
    add     w17, w14, w12
    and     w17, w17, #0x1ff800
    add     w7, w14, #0x200, lsl #12
    and     w7, w7, #0x7fe00000
    orr     w17, w17, w7
    cmp     w15, #0x7fb
    b.eq    L_nfa_bump
    cmp     w15, #0x7fd
    b.ne    L_nfa_fl
L_nfa_bump:
    cmp     w16, #0
    cinc    w8, w13, eq
    orr     w8, w17, w8
    orr     w8, w8, #0x80000000
    ldxr    w7, [x5]
    cmp     w7, w14
    b.ne    L_nfa_retry_clrex
    stxr    w11, w8, [x5]
    cbnz    w11, L_nfa_reload
    adrp    x8, _dsc_nanov2_slots_per_block@PAGE
    add     x8, x8, _dsc_nanov2_slots_per_block@PAGEOFF
    ldr     w8, [x8, w6, uxtw #2]
    mvn     w11, w16
    add     w15, w8, w11
    mul     w8, w15, w10
    add     x0, x9, w8, sxtw
    b       L_nfa_commit
L_nfa_fl:
    sub     w15, w15, #1
    mul     w8, w15, w10
    add     x7, x9, w8, sxtw
    cbz     w16, L_nfa_fl_last
    ldr     w16, [x7, #8]
    and     w16, w16, #0x7ff
    b       L_nfa_fl_cas
L_nfa_fl_last:
    mov     w16, #0x7fc
L_nfa_fl_cas:
    orr     w8, w17, w16
    orr     w8, w8, #0x80000000
    ldxr    w15, [x5]
    cmp     w15, w14
    b.ne    L_nfa_fl_retry_clrex
    stxr    w11, w8, [x5]
    cbnz    w11, L_nfa_reload
    ldr     x8, [x7]
    ldr     x11, [x0, #0x7018]
    eor     x8, x11, x8
    cmp     x8, x7
    b.ne    L_nfa_corrupt
    mov     x0, x7
L_nfa_commit:
    tbnz    w4, #2, L_nfa_ret
    tbz     w4, #1, L_nfa_zero16
    adrp    x8, _dsc_nanov2_zof_disabled@PAGE
    ldr     w8, [x8, _dsc_nanov2_zof_disabled@PAGEOFF]
    cbz     w8, L_nfa_zero16
    add     x8, x0, w10, uxtw
    mov     x9, x0
1:
    stp     xzr, xzr, [x9], #16
    cmp     x9, x8
    b.lo    1b
    ret
L_nfa_zero16:
    stp     xzr, xzr, [x0]
L_nfa_ret:
    ret
L_nfa_fl_retry_clrex:
    mov     w7, w15
L_nfa_retry_clrex:
    clrex
    mov     w14, w7
    b       L_nfa_check_retry
L_nfa_reload:
    ldr     w14, [x5]
L_nfa_check_retry:
    and     w8, w14, #0x7ff
    sub     w8, w8, #0x7fd
    cmp     w8, #3
    b.hs    L_nfa_loop
    tbz     w4, #2, L_nfa_slow_dispatch
    stp     x29, x30, [sp, #-0x10]!
    mov     x29, sp
    mov     w3, #0x7ff
    bl      _dsc_nanov2_madvise_block
    mov     x0, #0
    ldp     x29, x30, [sp], #0x10
    ret
L_nfa_fail:
    tbz     w4, #2, L_nfa_slow_dispatch
    mov     x0, #0
    ret
L_nfa_slow_dispatch:
    cmp     w4, #1
    b.lo    L_nfa_slow_m
    b.eq    L_nfa_slow_mt
    cmp     w4, #2
    b.eq    L_nfa_slow_c
L_nct_slow:
    b       _dsc_nanov2_calloc_type_slow
L_nfa_slow_m:
    b       _dsc_nanov2_malloc_slow
L_nfa_slow_mt:
    b       _dsc_nanov2_malloc_type_slow
L_nfa_slow_c:
    b       _dsc_nanov2_calloc_slow
L_nfa_corrupt:
    mov     x0, x7
    b       _dsc_nanov2_guard_corruption_detected
