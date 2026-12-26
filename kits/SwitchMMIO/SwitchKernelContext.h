// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_KERNEL_CONTEXT_H
#define SWITCH_KERNEL_CONTEXT_H

#include <stdbool.h>
#include <stdint.h>
#include <machine/machine_routines.h>

#ifdef __cplusplus
extern "C" {
#endif

// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
boolean_t preemption_enabled(void);
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
unsigned panic_active(void);

// On arm64 XNU, ml_set_interrupts_enabled(FALSE) leaves preemption_count at 0. Blocking waits (IOLockLock, IOSleep,
// thread_call_cancel_wait) require thread context with preemption enabled, interrupts unmasked, and no active panic.
static inline bool switch_can_sleep_context(void)
{
    return preemption_enabled() != 0 && ml_get_interrupts_enabled() != 0 && ml_at_interrupt_context() == 0 &&
           panic_active() == 0;
}

// IOPlatformActions.cpp invokes callPlatformFunction(fn, false, (void *)priority, param1, param2, param3), so p1 is
// always priority and p2 carries the kPE* halt/restart message.
static inline unsigned int switch_platform_halt_type(const void *p2)
{
    return (unsigned int)(uintptr_t)p2;
}

#ifdef __cplusplus
}
#endif

#endif
