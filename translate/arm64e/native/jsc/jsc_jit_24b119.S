// SPDX-License-Identifier: BSD-2-Clause-Patent
// 24B119 JavaScriptCore JIT emission & LinkBuffer splice for Cortex-A57 (ARMv8.0).
// Lowers 1:1 ARM64e PAC/LDRA/LDAPR words directly at emission/link time while maintaining
// ARM64EHash (under identity PAC, (pacda(w) >> 23) ^ (pacda(w) >> 39) reduces to w >> 23).

.text
.p2align 2

// Rewrites wreg in place for all 1:1 ARM64e->ARMv8.0 encodings (matches a64x_rewrite1).
// Clobbers only t0, t1, t2 and NZCV.
.macro SWITCH_JSC_REWRITE_A64E wreg, t0, t1, t2
    lsr     \t0, \wreg, #24
    and     \t1, \t0, #0xfe
    cmp     \t1, #0xd6
    b.eq    10f
    cmp     \t0, #0xda
    b.eq    20f
    and     \t1, \t0, #0x3f
    cmp     \t1, #0x38
    b.eq    30f
    cmp     \t0, #0xf9
    b.eq    40f
    b       99f

10: // RETAA/RETAB -> RET; BRAA*/BLRAA* -> BR/BLR Xn
    bic     \t1, \wreg, #0x400
    mov     \t2, #0x0bff
    movk    \t2, #0xd65f, lsl #16
    cmp     \t1, \t2
    b.ne    11f
    mov     \wreg, #0x03c0
    movk    \wreg, #0xd65f, lsl #16
    b       99f
11:
    mov     \t2, #0xf800
    movk    \t2, #0xfedf, lsl #16
    and     \t1, \wreg, \t2
    mov     \t2, #0x0800
    movk    \t2, #0xd61f, lsl #16
    cmp     \t1, \t2
    b.ne    99f
    tbnz    \wreg, #24, 12f
    and     \t1, \wreg, #0x1f
    cmp     \t1, #31
    b.ne    99f
12:
    mov     \t2, #0x03e0
    movk    \t2, #0x0020, lsl #16
    and     \wreg, \wreg, \t2
    mov     \t2, #0x0000
    movk    \t2, #0xd61f, lsl #16
    orr     \wreg, \wreg, \t2
    b       99f

20: // PACIA..AUTDZB and XPACI/XPACD -> NOP
    lsr     \t1, \wreg, #16
    mov     \t2, #0xdac1
    cmp     \t1, \t2
    b.ne    99f
    tst     \wreg, #0xc000
    b.eq    21f
    bic     \t1, \wreg, #0x400
    and     \t1, \t1, #0xffe0
    mov     \t2, #0x43e0
    cmp     \t1, \t2
    b.ne    99f
21:
    mov     \wreg, #0x201f
    movk    \wreg, #0xd503, lsl #16
    b       99f

30: // LDAPR{B,H} -> LDAR{B,H}; 0xF8 falls through to LDRAA/LDRAB
    and     \t1, \wreg, #0x3fffffff
    lsr     \t1, \t1, #10
    mov     \t2, #0x2ff0
    movk    \t2, #0x000e, lsl #16
    cmp     \t1, \t2
    b.ne    31f
    bic     \wreg, \wreg, #0x3ffffc00
    mov     \t2, #0xfc00
    movk    \t2, #0x08df, lsl #16
    orr     \wreg, \wreg, \t2
    b       99f
31:
    cmp     \t0, #0xf8
    b.ne    99f

40: // LDRAA/LDRAB -> LDR/LDUR when the signed offset fits in one ARMv8.0 instruction
    mov     \t2, #0x0400
    movk    \t2, #0xff20, lsl #16
    and     \t1, \wreg, \t2
    mov     \t2, #0x0400
    movk    \t2, #0xf820, lsl #16
    cmp     \t1, \t2
    b.ne    99f
    ubfx    \t1, \wreg, #12, #9
    ubfx    \t2, \wreg, #22, #1
    orr     \t1, \t1, \t2, lsl #9
    sbfx    \t1, \t1, #0, #10
    lsl     \t2, \t1, #3
    tbz     \wreg, #11, 41f
    add     \t0, \t1, #32
    cmp     \t0, #63
    b.hi    99f
    and     \wreg, \wreg, #0x3ff
    bfi     \wreg, \t2, #12, #9
    mov     \t0, #0x0c00
    movk    \t0, #0xf840, lsl #16
    orr     \wreg, \wreg, \t0
    b       99f
41:
    tbnz    \t1, #31, 42f
    and     \wreg, \wreg, #0x3ff
    orr     \wreg, \wreg, \t1, lsl #10
    mov     \t0, #0x0000
    movk    \t0, #0xf940, lsl #16
    orr     \wreg, \wreg, \t0
    b       99f
42:
    cmn     \t1, #32
    b.lt    99f
    and     \wreg, \wreg, #0x3ff
    bfi     \wreg, \t2, #12, #9
    mov     \t0, #0x0000
    movk    \t0, #0xf840, lsl #16
    orr     \wreg, \wreg, \t0
99:
.endm

// Entry 1: JSC::AssemblerBuffer::putIntegralUnchecked<int>(int value) @ 0x19adaa9a0.
// x0 = AssemblerBuffer*, w1 = instruction word.
// Layout: [x0, #0]=m_buffer, [x0, #144]=m_index, [x0, #152]=m_hash, [x0, #168]=m_hashBuffer.
.globl _switch_jsc_put_integral
.p2align 4
_switch_jsc_put_integral:
    SWITCH_JSC_REWRITE_A64E w1, w11, w12, w13
    lsr     w8, w1, #23
    ldr     w10, [x0, #144]
    str     x8, [x0, #152]
    ldr     x9, [x0, #168]
    str     w8, [x9, x10]
    ldr     x9, [x0]
    str     w1, [x9, x10]
    add     w10, w10, #4
    str     w10, [x0, #144]
    ret

// Entry 2: JSC::LinkBuffer::copyCompactAndLinkCode<uint32_t> Loop 1 @ 0x19addf464..0x19addf4cc.
// Live in:  x11=src_end, x12=dst, x13=src (x13!=x11), x26=m_hashBuffer, x28=m_buffer.
// Live out: x12, x13 (==x11), w19=last pre-rewrite hash.
// Scratch:  x8, x9, x14, x15, x16, x17 only (x0..x7, x10, x11, x18, x20..x30, sp preserved).
.globl _switch_jsc_link_loop1
.p2align 4
_switch_jsc_link_loop1:
1:
    ldr     w8, [x13]
    sub     x9, x13, x28
    add     x14, x9, #3
    cmp     x9, #0
    csel    x14, x14, x9, lt
    and     x14, x14, #0x3fffffffc
    ldr     w14, [x26, x14]
    lsr     w9, w8, #23
    cmp     w14, w9
    b.ne    2f
    mov     w19, w9
    SWITCH_JSC_REWRITE_A64E w8, w15, w16, w17
    add     x13, x13, #4
    str     w8, [x12], #4
    cmp     x13, x11
    b.ne    1b
    b       _dsc_jsc_link_loop1_done
2:
    b       _dsc_jsc_link_loop1_fail

// Entry 3: JSC::LinkBuffer::copyCompactAndLinkCode<uint32_t> Loop 2 @ 0x19addf710..0x19addf778.
// Live in:  x10=dst, x11=src, x12=byte_len (>0), x13=0, x26=m_hashBuffer, x28=m_buffer.
// Live out: x10, x11, x13 (==x12), x19=last pre-rewrite hash (zero-extended).
// Scratch:  x8, x9, x14, x15, x16, x17 only (x0..x7, x12, x18, x20..x30, sp preserved).
.globl _switch_jsc_link_loop2
.p2align 4
_switch_jsc_link_loop2:
1:
    ldr     w8, [x11]
    sub     x9, x11, x28
    add     x16, x9, #3
    cmp     x9, #0
    csel    x16, x16, x9, lt
    and     x16, x16, #0x3fffffffc
    ldr     w14, [x26, x16]
    lsr     w19, w8, #23
    cmp     w14, w19
    b.ne    2f
    SWITCH_JSC_REWRITE_A64E w8, w15, w16, w17
    add     x11, x11, #4
    str     w8, [x10], #4
    add     x13, x13, #4
    cmp     x13, x12
    b.lo    1b
    b       _dsc_jsc_link_loop2_done
2:
    b       _dsc_jsc_link_loop2_fail
