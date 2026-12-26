/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_TEST_START
#define SWITCH_TEST_START switch_control_test_start
#endif
#ifndef SWITCH_TEST_RUN
#define SWITCH_TEST_RUN switch_control_test_run
#endif

.syntax unified
.cpu cortex-r4
.thumb
.section .text.switch_test_start,"ax",%progbits
.global SWITCH_TEST_START
.type SWITCH_TEST_START,%function
.thumb_func
SWITCH_TEST_START:
    cpsid if
    ldr sp, =0xfff000
    bl SWITCH_TEST_RUN
1:  wfi
    b 1b
.size SWITCH_TEST_START, .-SWITCH_TEST_START
