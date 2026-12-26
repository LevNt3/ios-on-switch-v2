/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.syntax unified
.arch armv7-r

.section .bss
.balign 4
.global switch_a3_state
switch_a3_state:
    .space 64
.global switch_mpu_test_results
switch_mpu_test_results:
    .space 32
.global switch_mpu_test_done
switch_mpu_test_done:
    .space 4
fault_count:
    .space 4
fault_dfar:
    .space 4
arena_blocks:
    .space 4
arena_bytes:
    .space 4
arena_nonzero:
    .space 4

.section .text.start,"ax"
.arm
.global switch_mpu_test_start
switch_mpu_test_start:
    ldr sp, =0x0023fe00
    cps #0x17
    ldr sp, =0x0023f800
    cps #0x13

    /* Patch vectors and ROM arena_add hook before stock Region 2 locks [0x0, 0x80000) read-only. */
    ldr r0, =0x00000010
    ldr r1, =0xe59ff018
    str r1, [r0]
    ldr r0, =0x00000030
    ldr r1, =dabt_handler
    str r1, [r0]

    ldr r0, =0x000080c8
    ldr r1, =0xf000f8df
    str r1, [r0]
    ldr r1, =arena_add_recorder
    str r1, [r0, #4]

    ldr r3, =0x00182d71
    blx r3
    ldr r3, =0x001e0941
    blx r3

    ldr r0, =0x001a1b78
    mov r1, #0
    str r1, [r0]
    ldr r4, =switch_mpu_test_results
    ldr r0, =fault_count
    ldr r1, [r0]
    str r1, [r4, #0]
    mov r1, #0
    str r1, [r0]
    ldr r0, =fault_dfar
    ldr r1, [r0]
    str r1, [r4, #4]
    mov r1, #0
    str r1, [r0]

    ldr r3, =switch_a3_reclaim_nsc_aloe
    blx r3

    ldr r4, =switch_mpu_test_results
    ldr r0, =fault_count
    ldr r1, [r0]
    str r1, [r4, #8]
    mov r1, #0
    str r1, [r0]
    ldr r0, =arena_blocks
    ldr r1, [r0]
    str r1, [r4, #12]
    ldr r0, =arena_bytes
    ldr r1, [r0]
    str r1, [r4, #16]
    ldr r0, =arena_nonzero
    ldr r1, [r0]
    str r1, [r4, #20]

    ldr r0, =0x001a4000
    mov r1, #0
    str r1, [r0]
    ldr r0, =fault_count
    ldr r1, [r0]
    str r1, [r4, #24]
    ldr r0, =fault_dfar
    ldr r1, [r0]
    str r1, [r4, #28]

    ldr r0, =switch_mpu_test_done
    ldr r1, =0x53574133
    str r1, [r0]
1:
    wfi
    b 1b

dabt_handler:
    push {r0-r3}
    ldr r0, =fault_count
    ldr r1, [r0]
    add r1, r1, #1
    str r1, [r0]
    mrc p15, 0, r1, c6, c0, 0
    ldr r0, =fault_dfar
    str r1, [r0]
    pop {r0-r3}
    subs pc, lr, #4

.thumb
.thumb_func
arena_add_recorder:
    push {r4, r5, lr}
    ldr r2, =arena_blocks
    ldr r3, [r2]
    adds r3, #1
    str r3, [r2]
    ldr r2, =arena_bytes
    ldr r3, [r2]
    adds r3, r3, r1
    str r3, [r2]
    movs r4, #0
    movs r2, #0
1:
    cmp r2, r1
    bcs 2f
    ldr r5, [r0, r2]
    orrs r4, r5
    adds r2, #4
    b 1b
2:
    ldr r2, =arena_nonzero
    ldr r3, [r2]
    orrs r3, r4
    str r3, [r2]
    pop {r4, r5, pc}
