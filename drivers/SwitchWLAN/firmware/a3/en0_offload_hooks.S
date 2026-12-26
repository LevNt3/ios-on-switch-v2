/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.syntax unified
.cpu cortex-r4
.thumb
.section .text.switch_a3_en0_rx_hook,"ax",%progbits
.global switch_a3_en0_rx_hook
.type switch_a3_en0_rx_hook,%function
.thumb_func
switch_a3_en0_rx_hook:
    push {r0, r1, r2, lr}
    mov r2, r4
    mov r3, r8
    bl switch_a3_en0_rx_filter
    cmp r0, #1
    pop.w {r0, r1, r2, lr}
    bne 1f
    b.w switch_a3_en0_pkt_filter_original
1:
    bhi 2f
    movs r0, #0
    bx lr
2:
    movs r0, #1
    bx lr
.size switch_a3_en0_rx_hook, .-switch_a3_en0_rx_hook
