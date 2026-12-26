// SPDX-License-Identifier: GPL-2.0-only
#include <arm/cpu_data_internal.h>
#include <arm/machine_cpu.h>
#include <switch/idle.h>

void __attribute__((noreturn)) switch_cpu_abort_sleep(void)
{
    cpu_data_t *cdp = getCpuDatap();
#if XNU_12377_121_6
    arm_init_cpu(cdp, 0);
#else
    arm_init_cpu(cdp);
#endif
    __builtin_unreachable();
}
