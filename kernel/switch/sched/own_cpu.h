// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_SCHED_OWN_CPU_H
#define SWITCH_SCHED_OWN_CPU_H

#include <kern/recount.h>
#include <machine/machine_routines.h>
#include <stdint.h>

static inline uint64_t switch_own_cpu_mach(void)
{
    const boolean_t enabled = ml_set_interrupts_enabled(FALSE);
    const uint64_t cpu = recount_current_thread_time_mach();

    ml_set_interrupts_enabled(enabled);
    return cpu;
}

#endif
