    .syntax unified
    .cpu cortex-m3
    .thumb

    .section .vectors, "a", %progbits
    .align 2
    .global switch_bt_test_vectors
switch_bt_test_vectors:
    .word switch_bt_test_stack_top
    .word switch_bt_test_reset
    .word switch_bt_test_fault
    .word switch_bt_test_fault
    .word switch_bt_test_fault
    .word switch_bt_test_fault
    .word switch_bt_test_fault

    .section .text.switch_bt_test_reset, "ax", %progbits
    .align 2
    .global switch_bt_test_reset
    .thumb_func
switch_bt_test_reset:
    ldr r0, =switch_bt_test_bss_start
    ldr r1, =switch_bt_test_bss_end
    movs r2, #0
1:
    cmp r0, r1
    bhs 2f
    str r2, [r0], #4
    b 1b
2:
    bl switch_bt_test_main
3:
    wfi
    b 3b

    .section .text.switch_bt_test_fault, "ax", %progbits
    .align 2
    .global switch_bt_test_fault
    .thumb_func
switch_bt_test_fault:
    ldr r0, =switch_bt_test_result
    ldr r1, =0x4641494c
    str r1, [r0, #0]
    movs r1, #0xff
    str r1, [r0, #8]
    dsb
1:
    wfi
    b 1b
