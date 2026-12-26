// SPDX-License-Identifier: GPL-2.0-only
/*
 * The flight recorder's stacks (--//kernel:recorder): kperf's timer, armed at boot by kperf_init_early, samples the
 * thread each busy core runs every SWITCH_RECORDER_PERIOD_NS: its thread info, its kernel stack at the timer interrupt
 * and its user stack at its next return to user space, all into the kdebug ring (recorder.c). kperf's timer is a
 * running timer, so an idle core is never woken for a sample. The timer is the trigger, not a counter overflow. Each
 * sample also logs the thread's cumulative instructions and cycles (SAMPLER_TH_INSCYC): recount's per-thread totals,
 * which CONFIG_PERVASIVE_CPI keeps from the PMU at every context switch, so the sample reads memory, not counters.
 */

#include <switch/recorder.h>

#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>
#include <kperf/action.h>
#include <kperf/kperf.h>
#include <kperf/kptimer.h>
#include <os/atomic_private.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/ktrace.h>

#include "state.h"

#if SWITCH_RECORDER

#define SWITCH_RECORDER_PERIOD_NS     4000000ull /* of a core's time */
#define SWITCH_RECORDER_PERIOD_MIN_US 250u
#define SWITCH_RECORDER_PERIOD_MAX_US 100000u
#define SWITCH_RECORDER_USTACK        64 /* user frames a sample walks with copyin, at the thread's AST */
#define SWITCH_RECORDER_KSTACK        32
#define SWITCH_RECORDER_CPUS          8

static bool switch_recorder_kperf_ours;
static uint32_t switch_recorder_period_us = (uint32_t)(SWITCH_RECORDER_PERIOD_NS / NSEC_PER_USEC);
static uint64_t switch_recorder_cpu_samples[SWITCH_RECORDER_CPUS];

/* kperf_kernel_configure's form: samplers, '@', the period in ns. Apple's kperf= boot-arg wins, depths included. */
bool switch_recorder_kperf(bool found, char *config, size_t size)
{
    if (found && config[0] != '\0') {
        return true;
    }
    snprintf(config, size, "%u@%llu",
             (unsigned int)(SAMPLER_TH_INFO | SAMPLER_TH_INSCYC | SAMPLER_KSTACK | SAMPLER_USTACK),
             SWITCH_RECORDER_PERIOD_NS);
    switch_recorder_kperf_ours = true;
    return true;
}

void switch_recorder_kperf_configured(void)
{
    if (switch_recorder_kperf_ours) {
        (void)kperf_action_set_ucallstack_depth(1, SWITCH_RECORDER_USTACK);
        (void)kperf_action_set_kcallstack_depth(1, SWITCH_RECORDER_KSTACK);
    }
    switch_recorder_start();
}

/* The timer interrupt: this CPU's counter alone, so a plain increment with no atomic read-modify-write. */
void switch_recorder_sampled(void)
{
    const int cpu = cpu_number();

    if (cpu >= 0 && cpu < SWITCH_RECORDER_CPUS) {
        os_atomic_store(&switch_recorder_cpu_samples[cpu], switch_recorder_cpu_samples[cpu] + 1, relaxed);
    }
}

uint64_t switch_recorder_samples(void)
{
    uint64_t n = 0;

    for (unsigned int i = 0; i < SWITCH_RECORDER_CPUS; i++) {
        n += os_atomic_load(&switch_recorder_cpu_samples[i], relaxed);
    }
    return n;
}

uint32_t switch_recorder_period_us_get(void)
{
    return os_atomic_load(&switch_recorder_period_us, relaxed);
}

int switch_recorder_period_us_set(uint32_t period_us)
{
    if (period_us < SWITCH_RECORDER_PERIOD_MIN_US || period_us > SWITCH_RECORDER_PERIOD_MAX_US) {
        return EINVAL;
    }
    ktrace_lock();
    if (!switch_recorder_kperf_ours || ktrace_get_owning_pid() != 0 || !kperf_is_sampling()) {
        ktrace_unlock();
        return EBUSY;
    }
    uint64_t period_abs = 0;
    nanoseconds_to_absolutetime((uint64_t)period_us * NSEC_PER_USEC, &period_abs);
    kptimer_stop();
    const int error = kptimer_set_period(0, period_abs);
    kptimer_start();
    if (error == 0) {
        os_atomic_store(&switch_recorder_period_us, period_us, relaxed);
    }
    ktrace_unlock();
    return error;
}

#endif /* SWITCH_RECORDER */
