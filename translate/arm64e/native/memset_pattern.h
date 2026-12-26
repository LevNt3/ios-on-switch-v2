/* Shared ARMv8.0 NEON memset_pattern body included by splice assembly units. */
/* clang-format off */
#ifndef SWITCH_TRANSLATE_ARM64E_NATIVE_MEMSET_PATTERN_H
#define SWITCH_TRANSLATE_ARM64E_NATIVE_MEMSET_PATTERN_H

.macro SWITCH_MEMSET_PATTERN_TAIL
    cbz     x2, L_mp_ret
    cmp     x2, #16
    b.lo    L_mp_tail
    cmp     x2, #64
    b.lo    L_mp_16
L_mp_loop64:
    stp     q0, q0, [x0]
    stp     q0, q0, [x0, #32]
    add     x0, x0, #64
    sub     x2, x2, #64
    cmp     x2, #64
    b.hs    L_mp_loop64
    cbz     x2, L_mp_ret
L_mp_16:
    cmp     x2, #16
    b.lo    L_mp_tail
    str     q0, [x0], #16
    sub     x2, x2, #16
    b       L_mp_16
L_mp_tail:
    cbz     x2, L_mp_ret
    fmov    x3, d0
    tbz     x2, #3, L_mp_t4
    str     x3, [x0], #8
    umov    x3, v0.d[1]
L_mp_t4:
    tbz     x2, #2, L_mp_t2
    str     w3, [x0], #4
    lsr     x3, x3, #32
L_mp_t2:
    tbz     x2, #1, L_mp_t1
    strh    w3, [x0], #2
    lsr     x3, x3, #16
L_mp_t1:
    tbz     x2, #0, L_mp_ret
    strb    w3, [x0]
L_mp_ret:
    ret
.endm

.macro SWITCH_MEMSET_PATTERN_4_8_16 vis, p4, p8, p16
.p2align 4
\vis \p4
\p4:
    cbz     x2, L_mp_ret
    ldr     w3, [x1]
    dup     v0.4s, w3
    b       L_mp_common

.p2align 4
\vis \p8
\p8:
    cbz     x2, L_mp_ret
    ldr     x3, [x1]
    dup     v0.2d, x3
    b       L_mp_common

.p2align 4
\vis \p16
\p16:
    cbz     x2, L_mp_ret
    ldr     q0, [x1]
L_mp_common:
    SWITCH_MEMSET_PATTERN_TAIL
.endm

#endif
                                                                               /* clang-format on */
