// SPDX-License-Identifier: GPL-2.0-only
/*
 * The flight recorder's clocks (--//kernel:recorder, kernel/switch/recorder): what the drivers set the CPU, GPU and
 * memory clocks to and which wait windows the SFI overlay holds for. A driver reports every value it sets; the recorder
 * traces a change only (SWITCH_RECORDER_KDBG_CLOCK: arg1 the clock, arg2 its value, arg3 the value before) and a
 * capture's header names each clock's value when it was taken, so a reader knows the state across the whole ring.
 * The kexts call switch_recorder_clock through a weak stub of their own. Free of kernel types: C and C++.
 */
#ifndef SWITCH_RECORDER_CLOCK_H
#define SWITCH_RECORDER_CLOCK_H

#include <stdint.h>

enum switch_recorder_clock {
    SWITCH_RECORDER_CLOCK_CPU, /* kHz */
    SWITCH_RECORDER_CLOCK_GPU, /* kHz, the GPC clock */
    SWITCH_RECORDER_CLOCK_EMC, /* kHz */
    SWITCH_RECORDER_CLOCK_SFI, /* <switch/wait_windows.h>: the windows SFI holds for and SWITCH_WAIT_RECORDED, or 0 */
    SWITCH_RECORDER_CLOCKS
};

#ifdef __cplusplus
extern "C" {
#endif
void switch_recorder_clock(unsigned int clock, uint64_t value);
#ifdef __cplusplus
}
#endif

#endif
