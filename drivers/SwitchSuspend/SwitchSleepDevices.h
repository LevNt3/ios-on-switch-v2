// SPDX-License-Identifier: BSD-2-Clause-Patent
// The device half of system sleep (SwitchSleepDevices.cpp): every driver's sleep and wake hook in the order
// SwitchSuspend.h lists, each a power-trail step (SwitchSleepSteps.h) and a power-journal line with its time. Thread
// context, TegraI2C up. SwitchSuspend.cpp runs the SoC's part around them.
#pragma once
#include <stdint.h>
#include <kern/clock.h>
#include "../../kits/SwitchTime/SwitchTime.h"

struct SwitchSleepWakeFlags {
    bool btWake;
    bool wifiWake;
};

// From the ambient light sensor to the gauge's alert; reports which radios were armed to wake the console.
SwitchSleepWakeFlags switch_sleep_devices();
// The journal to Data, then the SD down: the last durable record of the sleep, after the wake events and the BPMP.
void switch_sleep_storage();
// One step: its mark, the hook, its time in the journal.
void switch_sleep_timed(uint8_t step, void (*hook)());
// From the security engines to the ambient light sensor.
void switch_wake_devices(bool darkWake = false);

#ifdef __cplusplus
extern "C" {
#endif
// Idempotent shutdown helpers: PagingOff stops background VFS writers before vfs_unmountall();
// switch_shutdown_devices quiesces active peripherals before PMIC soft reset. Returns whether the panel is dark.
void switch_shutdown_paging_off(void);
bool switch_shutdown_devices(bool restart);
// SwitchBacklight's power-on, its work loop, once the panel is lit: the external display and the dock's wake that a
// dark wake left for it (both wait on their own work loops; nothing when there is none).
void switch_suspend_display_on(void);
#if DEVELOPMENT || DEBUG
uint64_t switch_sleep_last_steps(void);
#endif
#ifdef __cplusplus
}
#endif
