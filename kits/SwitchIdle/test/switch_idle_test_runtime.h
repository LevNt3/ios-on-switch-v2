// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared host kernel runtime stand-ins for kernel/switch/idle/idle.c tests
// (kits/SwitchIdle/test/*_test.cpp, kernel/tests/xnu_idle_cpc_test.cpp).
// Define SWITCH_IDLE_TEST_CUSTOM_* macros before including to override specific hooks.
#pragma once
#include <cstdint>

extern "C" {
int idle_test_masked;
unsigned idle_test_violations;
const char *idle_test_violation;
uint64_t idle_test_now = 1'000 * SWITCH_IDLE_TICKS_US(1000);
uint64_t idle_test_wfi_until;
unsigned idle_test_thread_call_enters;
}

namespace {
thread_call_func_t gReport;
}  // namespace

extern "C" {
#ifndef SWITCH_IDLE_TEST_CUSTOM_RMW
void idle_test_count_rmw(void)
{}
#endif

#ifndef SWITCH_IDLE_TEST_CUSTOM_CLOCK
uint64_t mach_absolute_time(void)
{
    return idle_test_now;
}
#endif

#ifndef SWITCH_IDLE_TEST_CUSTOM_CPU_DATAP
cpu_data_t *cpu_datap(int)
{
    return nullptr;
}
#endif

#ifndef SWITCH_IDLE_TEST_CUSTOM_CPU_SIGNAL
int cpu_signal(cpu_data_t *, unsigned int, void *, void *)
{
    return 0;
}
#endif

void ClearIdlePop(int)
{}

void switch_secondary_vectors_leave(void)
{}

#ifndef SWITCH_IDLE_TEST_CUSTOM_WFI
void idle_test_wfi(void)
{
    if (idle_test_wfi_until > idle_test_now)
        idle_test_now = idle_test_wfi_until;
}
#endif

#ifndef SWITCH_IDLE_TEST_CUSTOM_THREAD_CALL
thread_call_t thread_call_allocate_with_options(thread_call_func_t func, thread_call_param_t, int, unsigned)
{
    gReport = func;
    return reinterpret_cast<thread_call_t>(&gReport);
}

bool thread_call_enter(thread_call_t)
{
    ++idle_test_thread_call_enters;
    return true;
}
#endif

#ifndef SWITCH_IDLE_TEST_CUSTOM_LOG
void os_log(void *, const char *, ...)
{}

void os_log_error(void *, const char *, ...)
{}
#endif
}
