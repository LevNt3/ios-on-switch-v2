// SPDX-License-Identifier: GPL-2.0-only
/*
 * Shut down and restart (<switch/shutdown.h>). Debug kernels: reboot(2)'s start and every step reboot_kernel and the
 * IOKit halt path finish go to the power trail, as lines and as durable marks (SwitchPowerTrail.h), each mark in the
 * RTC before the next step starts; then the SoC watchdog is armed, and a shutdown still running DEADLINE_S after
 * reboot(2) flags that on the mark of the step it is stuck after and panics, naming that step. The durable mark
 * survives POWER held; the panic's record and the trail survive only a warm reset that gets back to iPadOS. XNU's own
 * halt timeout ("Halt/Restart Timed Out") starts only at PEHaltRestart. A healthy shutdown is over in a few seconds.
 *
 * debug.switch_watchdog_bench (debug kernels, written by BlueTool when the Mac posts
 * com.brunostjohn.switch.debug.watchdog-bench): the SoC watchdog armed for that many seconds and never petted, with a
 * durable mark first. A console back in hekate shows a watchdog and a warm reset that work; one left dark, a reset
 * that does not come back; one still running, a watchdog that never fires.
 */
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <switch/app_prefetch.h>
#include <switch/prefetch_vm.h>
#include <switch/shutdown.h>
#include <switch/xnu.h>
#include "SwitchPowerTrail.h"

extern void switch_gpu_pack_shutdown_request(void) __attribute__((weak));
extern void switch_gpu_pack_shutdown(void) __attribute__((weak));

#if DEVELOPMENT || DEBUG
#include <machine/machine_routines.h>
#include <switch/idle.h>

extern int get_preemption_level(void);
extern void switch_display_shutdown_snapshot(const char *stage, char *summary, size_t size) __attribute__((weak));

#define DEADLINE_S 30u
#define WATCHDOG_S 50u

static int shutdown_howto;
static const char *volatile last_step = "none";
static const char *volatile active_step;
static uint64_t volatile active_step_at;
static char stuck_proc[48];
static unsigned procs_done, unmounts_done;

/* A mark in the RTC before the caller's next step. */
static void switch_shutdown_mark_sync(unsigned code)
{
    switch_power_trail_mark(code);
    if (ml_get_interrupts_enabled() && get_preemption_level() == 0)
        switch_power_trail_mark_flush();
}

static void switch_shutdown_stalled(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
    switch_power_trail_flag_now(SWITCH_MARK_FLAG_DEADLINE);
    const char *active = active_step;
    const uint64_t started = active_step_at;
    uint64_t active_ms = 0;
    if (active && started) {
        const uint64_t now = mach_absolute_time();
        if (now > started)
            active_ms = switch_abs_to_ms(now - started);
    }
    char disp[220] = "";
    if (switch_display_shutdown_snapshot != NULL)
        switch_display_shutdown_snapshot("stalled", disp, sizeof(disp));
    panic("SwitchShutdown: reboot(%#x) stalled %u s; active: %s (%llu ms), last done: %s%s", shutdown_howto, DEADLINE_S,
          active ? active : "none", active_ms, last_step, disp);
}

/* The durable mark for a halt_log_enter step (reboot_kernel and IOPMrootDomain.cpp name them). */
static unsigned switch_shutdown_mark(const char *what)
{
    static const struct {
        const char *what;
        unsigned mark;
    } steps[] = {
        {"IOPMRootDomainWillShutdown", SWITCH_MARK_HALT_NOTIFIED},
        {"PagingOff", SWITCH_MARK_HALT_NOTIFIED},
        {"bufferclean", SWITCH_MARK_HALT_BUFFERS},
        {"if_down_all", SWITCH_MARK_HALT_INTERFACES},
        {"PowerOff/Restart still waiting on handler", SWITCH_MARK_HALT_DRIVER_SLOW},
        {"Quiesce", SWITCH_MARK_HALT_QUIESCED},
        {"PowerOff", SWITCH_MARK_HALT_DRIVERS},
        {"Restart", SWITCH_MARK_HALT_DRIVERS},
    };

    if (!strcmp(what, "proc_shutdown"))
        return procs_done++ ? SWITCH_MARK_HALT_PROCS_ALL : SWITCH_MARK_HALT_PROCS;
    if (!strcmp(what, "vfs_unmountall"))
        return unmounts_done++ ? SWITCH_MARK_HALT_UNMOUNTED_ALL : SWITCH_MARK_HALT_UNMOUNTED;
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        if (!strcmp(what, steps[i].what))
            return steps[i].mark;
    }
    return SWITCH_MARK_HALT_OTHER;
}

static void switch_shutdown_arm_deadline(void)
{
    thread_call_t call = thread_call_allocate_with_options(switch_shutdown_stalled, NULL,
                                                           THREAD_CALL_PRIORITY_KERNEL_HIGH, THREAD_CALL_OPTIONS_ONCE);
    if (!call) {
        switch_power_trail("no shutdown deadline: no thread call");
        return;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(DEADLINE_S, NSEC_PER_SEC, &deadline);
    thread_call_enter_delayed(call, deadline);
}

/* The trail, the SoC watchdog and the deadline come first: the replay and pack stops below wait on other threads.
 * The pack is told to stop before the replay wait, so both threads wind down side by side. */
void switch_shutdown_begin(int howto)
{
    shutdown_howto = howto;
    switch_power_trail("reboot(%#x) began", howto);
    switch_shutdown_mark_sync(SWITCH_MARK_HALT_BEGAN);
    /* TRM 8.4/8.6: CPU0 C7 resets CPU0 and clears WDT0 while WDT4 is held off. */
    switch_idle_set_c7_paused(true);
    switch_power_trail_watch(WATCHDOG_S, "shutdown");
    switch_shutdown_arm_deadline();
    if (switch_display_shutdown_snapshot != NULL)
        switch_display_shutdown_snapshot("reboot_begin", NULL, 0);
    last_step = "reboot(2) began; stopping the boot replay and the GPU pack";
    active_step = "prefetch_and_gpu_pack";
    active_step_at = mach_absolute_time();
    if (switch_gpu_pack_shutdown_request != NULL)
        switch_gpu_pack_shutdown_request();
    if (switch_prefetch_shutdown != NULL)
        switch_prefetch_shutdown();
    if (switch_app_prefetch_shutdown != NULL)
        switch_app_prefetch_shutdown();
    if (switch_gpu_pack_shutdown != NULL)
        switch_gpu_pack_shutdown();
    active_step = NULL;
    last_step = "boot replay and GPU pack stopped";
}

void switch_shutdown_enter(const char *what, unsigned mark)
{
    if (!what)
        return;
    active_step = what;
    active_step_at = mach_absolute_time();
    switch_power_trail("enter %s", what);
    if (mark == 0u) {
        if (!strncmp(what, "proc_shutdown", 13))
            mark = SWITCH_MARK_HALT_ENTER_PROCS;
        else if (!strncmp(what, "vfs_unmountall", 14))
            mark = SWITCH_MARK_HALT_ENTER_UNMOUNT;
    }
    if (mark != 0u)
        switch_shutdown_mark_sync(mark);
}

void switch_shutdown_proc_stuck(const char *stage, const char *comm, int pid)
{
    (void)snprintf(stuck_proc, sizeof(stuck_proc), "%s:%s[%d]", stage ? stage : "proc", comm ? comm : "?", pid);
    switch_power_trail("%s", stuck_proc);
    if (stage && !strcmp(stage, "exit1")) {
        active_step = stuck_proc;
        active_step_at = mach_absolute_time();
    }
}

void switch_shutdown_step(const char *what, const void *pc, uint64_t elapsed)
{
    if (!get_system_inshutdown())
        return;
    active_step = NULL;
    last_step = what;
    const uint64_t ms = switch_abs_to_ms(elapsed);
    if (pc)
        switch_power_trail("%s %llu ms at %#lx", what, ms, (unsigned long)VM_KERNEL_UNSLIDE(pc));
    else
        switch_power_trail("%s %llu ms", what, ms);
    switch_shutdown_mark_sync(switch_shutdown_mark(what));
}

static int switch_watchdog_bench SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    if (!kauth_cred_issuser(kauth_cred_get())) {
        char name[MAXCOMLEN + 1] = "";
        proc_selfname(name, sizeof(name));
        if (strcmp(name, "BlueTool") != 0)
            return EPERM;
    }
    int seconds = 0;
    int changed = 0;
    const int error = sysctl_io_number(req, 0, sizeof(seconds), &seconds, &changed);
    if (error || !changed)
        return error;
    if (seconds < 5 || seconds > 255)
        return EINVAL;
    switch_power_trail("watchdog bench: %d s, never petted", seconds);
    switch_power_trail_mark(SWITCH_MARK_WATCHDOG_BENCH);
    switch_power_trail_mark_flush();
    switch_idle_set_c7_paused(true);
    switch_power_trail_watch((unsigned)seconds, "bench");
    return 0;
}

SYSCTL_PROC(_debug, OID_AUTO, switch_watchdog_bench, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL,
            0, switch_watchdog_bench, "I", "SoC watchdog bench: seconds to a reset, never petted");
#else
void switch_shutdown_begin(int howto __unused)
{
    if (switch_gpu_pack_shutdown_request != NULL)
        switch_gpu_pack_shutdown_request();
    if (switch_prefetch_shutdown != NULL)
        switch_prefetch_shutdown();
    if (switch_app_prefetch_shutdown != NULL)
        switch_app_prefetch_shutdown();
    if (switch_gpu_pack_shutdown != NULL)
        switch_gpu_pack_shutdown();
}

void switch_shutdown_step(const char *what __unused, const void *pc __unused, uint64_t elapsed __unused)
{}
#endif
