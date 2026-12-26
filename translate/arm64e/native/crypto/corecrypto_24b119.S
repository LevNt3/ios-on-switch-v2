// SPDX-License-Identifier: BSD-2-Clause-Patent
// 24B119 libcorecrypto.dylib Cortex-A57 native splice:
// Replaces the sole LSE atomic (swp) in _ccrng_schedule_atomic_flag_read with ARMv8.0 LL/SC.

.text
.p2align 4

// Entry: _ccrng_schedule_atomic_flag_read @ 0x1d3cee774.
// Stock: add x8, x0, #16; mov w9, #1; swp w9, w0, [x8]; ret
.globl _switch_corecrypto_rng_flag_read
_switch_corecrypto_rng_flag_read:
    add     x8, x0, #16
    mov     w9, #1
1:
    ldxr    w0, [x8]
    stxr    w10, w9, [x8]
    cbnz    w10, 1b
    ret
