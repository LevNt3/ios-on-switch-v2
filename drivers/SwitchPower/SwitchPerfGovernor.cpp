// SPDX-License-Identifier: BSD-2-Clause-Patent
// On-demand CPU clock for the A57 cluster on the DFLL (SwitchThermal's governed mode, the default).
//
// What iOS does on Apple silicon (CLPC, the performance controller behind XNU's sched_perfcontrol_* callouts) and what
// Horizon does by hand with its boost mode: clocks up when there is work, down when there is none.
//   * Load: XNU's context-switch callout (sched_perfcontrol_csw_t, osfmk/arm/machine_routines_common.c
//     machine_switch_perfcontrol_context, called by thread_dispatch on every switch with interrupts masked) marks each
//     CPU busy or idle (IDLE = switching to the idle thread) and adds up its busy time, in its own slot
//     (SwitchCpuLoad.h). No sampling, no timer of ours.
//   * Tick: XNU's perfcontrol deadline (sched_perfcontrol_update_callback_deadline, the deadline_passed callout),
//     which the scheduler checks for free in sched_timeshare_consider_maintenance: at every context switch, quantum
//     expiry and interrupt wake-up of an idle CPU. While the system runs it fires within a context switch of each
//     kCpuWindowUs; a fully idle system has no ticks and needs none (its clock was already lowered, or is lowered at
//     the first wake-up after the hold).
//   * Decision (SwitchGovernor.h, host-tested): a window's busy share is the sum over all CPUs capped at one CPU (the
//     cluster shares one clock, and a thread that migrated between CPUs in the window shows up in the sum). At or above kCpuUpPermille: the top point at once; else the lowest point whose
//     kCpuTargetPermille share covers the work; down only after kCpuDownHoldUs of lower targets.
//   * Boosts (switch_perf_hint, SwitchPower.h): a touch (SwitchTouch's interrupt), a frame that took two or more
//     refresh periods (NativeLegacyDisplay's present stamps), an exec (XNU exec_activate_image) or an app's task taking
//     the foreground role (XNU task policy: RunningBoard's launch or resume, a prewarmed app's too), each holding the top
//     point for a while, applied at once (the owner applies the top while any boost runs; the tick folds the boosts in
//     at its next window); and the boot itself, held at the top from the governor's start (as soon as the DFLL is up)
//     until SpringBoard's System Boot Complete (XNU IOPMrootDomain, SWITCH_PERF_HINT_BOOT_DONE) or kBootFallbackUs of
//     uptime, whichever is first. The GPU's idle clock is held off for that window too (the idle tick below), so the
//     boot runs both at their full clocks. After it the governor's own rule holds the top while the post-boot load
//     saturates the CPU (11-05 r8a: 100 % residency at the ceiling with 0 down-steps from the floor's end at 60 s to
//     158 s, busy mean 86-100 %), and lowers it once that load ends.
//   * Wait windows (SwitchWaitWindows.h): the same hints say when the user is waiting on the screen (SpringBoard's
//     start to boot done, a foreground role, a touch), and while the cores are contended the tick hands XNU's SFI
//     overlay the mask of those windows, which holds other tasks' default-and-below work back for part of every 26 ms.
//   * Thermal: SwitchThermal's DFLL floor/cap indices (L4T's T210B01 trips) become the governor's lowest/highest
//     points (limits()), applied at once, boot window included (one line if they clip it). The DFLL's own voltage cap
//     stays in force underneath in hardware.
//   * iPadOS's thermal ceiling: thermalmonitord (CLTM) caps the CPU with the DVD factor it writes on ApplePMGR
//     (kits/qemu/ShengPlatformPower.cpp hands it to switch_perf_cltm_ceiling, SwitchPower.h): the highest point is
//     also at or below that share of the top clock (SwitchGovernor.h switch_gov_index_at_fraction), whichever ceiling
//     is lower. Applied at once, from thermalmonitord's thread; kept across a governor restart.
// The callouts and hints only decide; when the clock must move they wake SwitchThermal's work loop (one software
// interrupt source per CPU), which owns the DFLL and calls take()/applied(). No callout and no hint takes a lock: who
// writes what is in SwitchPerfGovernorState.h.
//
// Points: the DFLL's own OPP table (L4T cvb.c from this chip's CPUB01_CVB_TABLE row, via tegra_dfll_cpu_opps), from the
// highest row at the CVB Vmin (918 MHz at 620 mV on speedo 1659; the rows below share its voltage and would run on the
// DFLL's pulse skipper) to Horizon's boost clock, 1785 MHz.
//
// Periodic line (os_log only, every kLogWindowUs while the system runs): residency per point, steps, boosts, the
// window's busy share, and the DFLL's target and measured rate, to check kprof's probe ("core MHz") against.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <machine/machine_routines.h>
#include <os/log.h>
#include "SwitchEMC.h"
#include "SwitchPerfGovernorLine.h"
#include "SwitchPerfGovernorState.h"
#include "SwitchPower.h"
#include "../NativeSwitchBlock/SwitchCryptex.h"  // switch_boot_io_complete
#include "../TegraGM20B/TegraGM20BGpu.h"         // tegra_gm20b_perf_hint, tegra_gm20b_idle_tick: the GPU's idle clock
#include "../../kits/SwitchTime/SwitchTime.h"

extern "C" void switch_gpu_mode_notify(int game_mode, int lpm);
extern "C" void switch_sfi_set_windows(uint32_t windows);

#if SWITCH_RECORDER
#include "../../kernel/switch/include/switch/recorder_clock.h"

// XNU kernel/switch/recorder (--//kernel:recorder): the CPU clock, the wait windows SFI holds for and SwitchEMC.cpp's
// memory clock.
extern "C" __attribute__((weak)) void switch_recorder_clock(unsigned int, uint64_t)
{}
#endif

namespace {
// Tunables, in microseconds (test/switch_governor_test.cpp reads these lines).
constexpr uint32_t kCpuWindowUs = 8000;       // two windows per 60 Hz frame
constexpr uint32_t kCpuUpPermille = 900;      // ondemand's up_threshold is 80-95 %
constexpr uint32_t kCpuTargetPermille = 750;  // schedutil aims at 80 % (util x 1.25)
constexpr uint32_t kCpuDownHoldUs = 280000;   // ~17 frames; avoids intra-burst DFLL drops
constexpr uint32_t kBoostTouchUs = 600000;    // refreshed by every touch event while a finger moves
constexpr uint32_t kBoostFrameUs = 1000000;   // after a frame that took two refresh periods or more
constexpr uint32_t kBoostLaunchUs = 1500000;  // after an exec
constexpr uint64_t kLogWindowUs = 10000000;   // the periodic line, as kprof's window
// The wait windows (SwitchWaitWindows.h). A launch has no first-frame signal in the kernel: its window runs from the
// foreground role to quiet cores, at most kWaitLaunchUs (a first open measured 3.2 s on a loaded boot).
constexpr uint32_t kWaitEnterBusyPermille = 1600;
constexpr uint32_t kWaitQuietBusyPermille = 800;
constexpr uint32_t kWaitEnterWindows = 2;
constexpr uint32_t kWaitMinHoldUs = 500000;
constexpr uint32_t kWaitQuietHoldUs = 600000;
constexpr uint32_t kWaitLaunchUs = 3000000;
constexpr uint32_t kThreadGroupFlagGameMode = 0x800u;
constexpr unsigned kMaxGameGroups = 16;

uint64_t gGameGroups[kMaxGameGroups];
bool gNotifiedGame;
bool gNotifiedLpm;

// The tick's own state. XNU runs deadline_passed on one CPU at a time: the CPU whose cmpxchg took
// sched_perfcontrol_callback_deadline to 0 (sched_timeshare_consider_maintenance, both trees), until deadlinePassed
// re-arms it, last. That cmpxchg and the re-arm's exchange are relaxed, so the tick's fences hand this state from one
// CPU to the next.
struct Tick {
    uint32_t generation;  // gGeneration this state was made for
    switch_gov gov;
    switch_wait_windows wait;
    uint64_t prevTotal[switchperf::kCpus], prevNow;
#if SWITCH_STATS_POWER
    uint64_t prevEfficiency[switchperf::kCpus];
#endif
    uint32_t limits;  // gLimits as last folded in
    uint64_t logDue;
    bool gameMode;
    switchperf::LineStats stats;
};

Tick gTick;

void threadGroupTrack(uint64_t id, bool game)
{
    const uint64_t tag = id + 1u;
    if (!tag)
        return;
    if (game) {
        for (uint64_t &slot : gGameGroups) {
            if (__atomic_load_n(&slot, __ATOMIC_ACQUIRE) == tag)
                return;
        }
        for (uint64_t &slot : gGameGroups) {
            uint64_t empty = 0;
            if (__atomic_compare_exchange_n(&slot, &empty, tag, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                __atomic_fetch_add(&switchperf::gGameGroupCount, 1u, __ATOMIC_RELEASE);
                return;
            }
        }
    } else {
        for (uint64_t &slot : gGameGroups) {
            uint64_t cur = tag;
            if (__atomic_compare_exchange_n(&slot, &cur, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                uint32_t count = __atomic_load_n(&switchperf::gGameGroupCount, __ATOMIC_ACQUIRE);
                while (count > 0u && !__atomic_compare_exchange_n(&switchperf::gGameGroupCount, &count, count - 1u,
                                                                  true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                }
                return;
            }
        }
    }
}

void threadGroupInit(thread_group_data_t data)
{
    if (data && (data->thread_group_flags & kThreadGroupFlagGameMode))
        threadGroupTrack(data->thread_group_id, true);
}

void threadGroupDeinit(thread_group_data_t data)
{
    if (data)
        threadGroupTrack(data->thread_group_id, false);
}

void threadGroupFlagsUpdate(thread_group_data_t data)
{
    if (data)
        threadGroupTrack(data->thread_group_id, (data->thread_group_flags & kThreadGroupFlagGameMode) != 0);
}

void restartTick(const switchperf::Config &config, uint32_t generation, uint64_t now)
{
    gTick.generation = generation;
    switch_gov_init(&gTick.gov, config.khz, config.count, config.start, config.tunables, now);
    switch_wait_windows_init(&gTick.wait, config.waitTunables);
    for (unsigned c = 0; c < switchperf::kCpus; ++c) {
        gTick.prevTotal[c] = switch_cpu_load_busy(&switchperf::gLoad[c], now);
#if SWITCH_STATS_POWER
        gTick.prevEfficiency[c] = switch_cpu_load_busy(&switchperf::gLoadEfficiency[c], now);
#endif
    }
    gTick.prevNow = now;
    gTick.limits = switchperf::packLimits(0, config.top);
    gTick.logDue = now + config.logWindow;
    gTick.gameMode = __atomic_load_n(&switchperf::gGameGroupCount, __ATOMIC_RELAXED) != 0;
    gTick.stats = {};
    gTick.stats.since = now;
}

#if SWITCH_STATS_POWER
bool efficiencyClass(const struct perfcontrol_thread_data *oncore)
{
    return oncore && (oncore->perfctl_class == PERFCONTROL_CLASS_BACKGROUND ||
                      oncore->perfctl_class == PERFCONTROL_CLASS_UTILITY);
}
#endif

// The scheduler's context-switch callout (interrupts masked, the switching CPU's own slots only).
void csw(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t, struct perfcontrol_thread_data *,
         struct perfcontrol_thread_data *oncore, struct perfcontrol_cpu_counters *, switchperf::CswTimeout)
{
    if (cpu >= switchperf::kCpus)
        return;
    switch_cpu_load_switch(&switchperf::gLoad[cpu], timestamp, event != IDLE);
#if SWITCH_STATS_POWER
    switch_cpu_load_switch(&switchperf::gLoadEfficiency[cpu], timestamp, event != IDLE && efficiencyClass(oncore));
#else
    (void)oncore;
#endif
}

uint32_t permilleOf(uint64_t done, uint64_t span)
{
    const uint64_t permille = span ? done * 1000 / span : 0;
    return static_cast<uint32_t>(permille > 1000 ? 1000 : permille);
}

// One window's busy shares; `cpuTime` the CPUs' busy time in it, summed over them. The decision is all CPUs' busy time
// capped at one CPU (the cluster shares one clock, and a thread that migrated in the window shows up in the sum); the
// busiest CPU's share never exceeds it.
switchperf::WindowBusy windowBusy(const switchperf::Config &config, uint64_t now, uint64_t *cpuTime)
{
    const uint64_t span = now - gTick.prevNow;
    switchperf::WindowBusy busy = {};
    *cpuTime = 0;
    for (unsigned c = 0; c < config.cpus; ++c) {
        const uint64_t total = switch_cpu_load_busy(&switchperf::gLoad[c], now);
        const uint64_t done = total > gTick.prevTotal[c] ? total - gTick.prevTotal[c] : 0;
        gTick.prevTotal[c] = total;
        *cpuTime += done;
        const uint32_t permille = permilleOf(done, span);
        busy.all += permille;
        if (permille > busy.peak)
            busy.peak = permille;
#if SWITCH_STATS_POWER
        const uint64_t efficiency = switch_cpu_load_busy(&switchperf::gLoadEfficiency[c], now);
        const uint64_t efficient = efficiency > gTick.prevEfficiency[c] ? efficiency - gTick.prevEfficiency[c] : 0;
        gTick.prevEfficiency[c] = efficiency;
        busy.efficiency += permilleOf(efficient < done ? efficient : done, span);
#endif
    }
    gTick.prevNow = now;
    busy.decision = busy.all > 1000 ? 1000 : busy.all;
    return busy;
}

// One window: the limits and boosts the other sides posted, folded in; the step; the decision published. Returns
// whether the owner must be woken (the clock moves, the boot window's fallback passed, or the periodic line is due);
// `boot` whether the boot window runs, `cpuTime` the window's busy time.
bool step(const switchperf::Config &config, uint64_t now, bool *boot, uint64_t *cpuTime)
{
    const switchperf::WindowBusy shares = windowBusy(config, now, cpuTime);
    uint32_t busy = shares.decision;
    const uint32_t limits = __atomic_load_n(&switchperf::gLimits, __ATOMIC_RELAXED);
    if (limits != gTick.limits) {
        gTick.limits = limits;
        switch_gov_limit(&gTick.gov, switchperf::limitsLo(limits), switchperf::limitsHi(limits), now);
    }
    const uint64_t until = switchperf::boostUntil();
    if (until > now)
        switch_gov_boost(&gTick.gov, gTick.gov.count - 1, until, now);
    const uint64_t bootUntil = __atomic_load_n(&switchperf::gBootUntil, __ATOMIC_RELAXED);
    *boot = now < bootUntil;
    if (*boot)
        busy = 1000;  // the boot runs at the top point (the ceiling: thermal limits still apply)
    switch_gov_step(&gTick.gov, now, busy);
    __atomic_store_n(&switchperf::gDecided, gTick.gov.cur | gTick.generation << 8, __ATOMIC_RELEASE);
    const bool game = __atomic_load_n(&switchperf::gGameGroupCount, __ATOMIC_RELAXED) != 0;
    const bool modeMoved = game != gTick.gameMode;
    gTick.gameMode = game;
    const uint64_t settleUntil = __atomic_load_n(&switchperf::gBootSettleUntil, __ATOMIC_RELAXED);
    const switch_wait_open open = {
        .boot = (*boot || now < settleUntil) && __atomic_load_n(&switchperf::gShellStarted, __ATOMIC_RELAXED),
        .launch_until = switchperf::launchWaitUntil(),
        .touch_until = switchperf::touchUntil(),
        .game_mode = game,
    };
    const uint32_t wait = switch_wait_windows_step(&gTick.wait, now, &open, shares.all);
    if (!*boot && settleUntil != 0 && (now >= settleUntil || (wait & SWITCH_WAIT_BOOT) == 0))
        __atomic_store_n(&switchperf::gBootSettleUntil, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&switchperf::gWaitWanted, wait, __ATOMIC_RELEASE);
    const bool waitMoved = wait != __atomic_load_n(&switchperf::gWaitApplied, __ATOMIC_RELAXED);
#if SWITCH_STATS_POWER
    switchperf::lineWindow(&gTick.stats, shares, config.tunables.up_permille, wait != 0);
    if (now >= gTick.logDue) {
        gTick.logDue = now + config.logWindow;
        switchperf::linePublish(&gTick.stats, &gTick.gov, now);
        return true;
    }
#endif
    // gBootUntil stays set past its end until the owner's take() (closeBootWindow) zeroes it: each tick until then
    // wakes the owner, whose clock may never move otherwise.
    const bool bootEnded = bootUntil != 0 && !*boot;
    return bootEnded || modeMoved || waitMoved ||
           gTick.gov.cur != __atomic_load_n(&switchperf::gApplied, __ATOMIC_RELAXED);
}

// XNU's perfcontrol deadline: the window's tick (interrupts masked; context-switch, quantum or idle-wake context).
void deadlinePassed(uint64_t)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&switchperf::gRunning, __ATOMIC_ACQUIRE))
        return;
    const uint32_t generation = __atomic_load_n(&switchperf::gGeneration, __ATOMIC_ACQUIRE);
    const switchperf::Config &config = switchperf::gConfig[generation & 1];
    const uint64_t now = mach_absolute_time();
    if (gTick.generation != generation)
        restartTick(config, generation, now);
    bool boot = false;
    uint64_t cpuTime = 0;
    if (step(config, now, &boot, &cpuTime)) {
        if (switchperf::Signal fn = __atomic_load_n(&switchperf::gSignal, __ATOMIC_ACQUIRE))
            fn(__atomic_load_n(&switchperf::gCtx, __ATOMIC_ACQUIRE), static_cast<unsigned>(cpu_number()));
        switchperf::lineWake(&gTick.stats);
    }
    // The GPU's idle clock takes this tick too (loads; a work item once it is idle), from the end of the boot window:
    // until then the GPU never leaves its full clock.
    if (!boot)
        tegra_gm20b_idle_tick();
    switch_emc_tick(now, cpuTime);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    sched_perfcontrol_update_callback_deadline(now + config.window);
}

struct sched_perfcontrol_callbacks gCallbacks = {
    .version = SCHED_PERFCONTROL_CALLBACKS_VERSION_6,
    .thread_group_init = threadGroupInit,
    .thread_group_deinit = threadGroupDeinit,
    .deadline_passed = deadlinePassed,
    .csw = csw,
    .thread_group_flags_update = threadGroupFlagsUpdate,
};

// A boost source's own deadline, from its one writer with interrupts masked: the owner is woken when the boost starts
// (it applies the top at once) or while the clock it applied is below the ceiling. The deadline is a time and publishes
// nothing else; the owner reads it after interruptOccurred's work-loop lock, the tick at its next window.
void boost(switchperf::Boost *source, uint64_t until, uint64_t now, unsigned cpu)
{
    const uint64_t was = __atomic_load_n(&source->until, __ATOMIC_RELAXED);
    __atomic_store_n(&source->until, until, __ATOMIC_RELAXED);
    const unsigned ceiling = switchperf::limitsHi(__atomic_load_n(&switchperf::gLimits, __ATOMIC_RELAXED));
    const bool wake = was <= now || __atomic_load_n(&switchperf::gApplied, __ATOMIC_RELAXED) < ceiling;
    if (wake) {
        if (switchperf::Signal fn = __atomic_load_n(&switchperf::gSignal, __ATOMIC_ACQUIRE))
            fn(__atomic_load_n(&switchperf::gCtx, __ATOMIC_ACQUIRE), cpu);
    }
#if SWITCH_STATS_POWER
    __atomic_store_n(&source->hints, source->hints + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&source->wakes, source->wakes + (wake ? 1 : 0), __ATOMIC_RELAXED);
#endif
}
}  // namespace

namespace switchperf {
Config gConfig[2];
uint32_t gGeneration;
bool gRunning;
Signal gSignal;
void *gCtx;
switch_cpu_load gLoad[kCpus];
#if SWITCH_STATS_POWER
switch_cpu_load gLoadEfficiency[kCpus];
#endif
Boost gTouch, gFrame, gLaunch[kCpus];
uint64_t gLaunchWaitUntil[kCpus];
bool gShellStarted;
alignas(64) uint32_t gApplied;
uint32_t gAppliedKhz;
alignas(64) uint32_t gDecided;
uint32_t gWaitWanted;
uint32_t gWaitApplied;
uint32_t gGameGroupCount;
#if SWITCH_STATS_POWER
uint32_t gBootHints;
#endif

uint64_t boostUntil()
{
    uint64_t until = __atomic_load_n(&gTouch.until, __ATOMIC_RELAXED);
    const uint64_t frame = __atomic_load_n(&gFrame.until, __ATOMIC_RELAXED);
    if (frame > until)
        until = frame;
    for (const Boost &slot : gLaunch) {
        const uint64_t launch = __atomic_load_n(&slot.until, __ATOMIC_RELAXED);
        if (launch > until)
            until = launch;
    }
    return until;
}

uint64_t touchUntil()
{
    return __atomic_load_n(&gTouch.until, __ATOMIC_RELAXED);
}

uint64_t launchWaitUntil()
{
    uint64_t until = 0;
    for (const uint64_t &slot : gLaunchWaitUntil) {
        const uint64_t launch = __atomic_load_n(&slot, __ATOMIC_RELAXED);
        if (launch > until)
            until = launch;
    }
    return until;
}

unsigned indexNow(uint64_t now)
{
    const uint32_t generation = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
    const Config &in = gConfig[generation & 1];
    const uint32_t decided = __atomic_load_n(&gDecided, __ATOMIC_ACQUIRE);
    unsigned index = (decided >> 8) == (generation & 0xffffffu) ? decided & 0xffu : in.start;
    if (boostUntil() > now)
        index = in.top;
    const uint32_t limits = __atomic_load_n(&gLimits, __ATOMIC_ACQUIRE);
    const unsigned hi = limitsHi(limits);
    const unsigned lo = limitsLo(limits) > hi ? hi : limitsLo(limits);
    if (index > hi)
        index = hi;
    if (index < lo)
        index = lo;
    return index;
}

void signalHere()
{
    const boolean_t enabled = ml_set_interrupts_enabled(FALSE);
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) {
        if (Signal fn = __atomic_load_n(&gSignal, __ATOMIC_ACQUIRE))
            fn(__atomic_load_n(&gCtx, __ATOMIC_ACQUIRE), static_cast<unsigned>(cpu_number()));
    }
    ml_set_interrupts_enabled(enabled);
}
}  // namespace switchperf

bool switchperf::start(const uint32_t *khz, const uint32_t *mv, unsigned count, unsigned startIndex, Signal signal,
                       void *ctx, char *why, size_t len)
{
    if (__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE)) {
        snprintf(why, len, "already running");
        return false;
    }
    if (!count || !khz || !mv || !signal) {
        snprintf(why, len, "no operating points");
        return false;
    }
    IOLock *lock = __atomic_load_n(&gThreadLock, __ATOMIC_SEQ_CST);
    if (!lock)
        lock = IOLockAlloc();
    if (!lock) {
        snprintf(why, len, "no lock");
        return false;
    }
    if (count > SWITCH_GOV_MAX_OPPS)
        count = SWITCH_GOV_MAX_OPPS;
    const uint64_t now = mach_absolute_time();
    const uint32_t generation = gGeneration + 1;
    Config &next = gConfig[generation & 1];
    for (unsigned i = 0; i < SWITCH_GOV_MAX_OPPS; ++i) {
        next.khz[i] = i < count ? khz[i] : 0;
        next.mv[i] = i < count ? mv[i] : 0;
    }
    next.count = count;
    next.top = count - 1;
    next.start = startIndex < next.top ? startIndex : next.top;
    next.cpus = ml_get_cpu_count();
    if (next.cpus > kCpus)
        next.cpus = kCpus;
    if (!next.cpus)
        next.cpus = 1;
    next.tunables = {kCpuUpPermille, kCpuTargetPermille, switch_abs_from_us(kCpuDownHoldUs)};
    next.waitTunables = {kWaitEnterBusyPermille, kWaitQuietBusyPermille, kWaitEnterWindows,
                         switch_abs_from_us(kWaitMinHoldUs), switch_abs_from_us(kWaitQuietHoldUs)};
    next.window = switch_abs_from_us(kCpuWindowUs);
    next.logWindow = switch_abs_from_us(kLogWindowUs);
    next.touchHold = switch_abs_from_us(kBoostTouchUs);
    next.frameHold = switch_abs_from_us(kBoostFrameUs);
    next.launchHold = switch_abs_from_us(kBoostLaunchUs);
    next.launchWait = switch_abs_from_us(kWaitLaunchUs);
    __atomic_store_n(&gCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gSignal, signal, __ATOMIC_RELEASE);
    __atomic_store_n(&gApplied, next.start, __ATOMIC_RELEASE);
    __atomic_store_n(&gAppliedKhz, next.khz[next.start], __ATOMIC_RELEASE);
#if SWITCH_RECORDER
    switch_recorder_clock(SWITCH_RECORDER_CLOCK_CPU, next.khz[next.start]);
#endif
    __atomic_store_n(&gWaitWanted, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWaitApplied, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBootSettleUntil, 0u, __ATOMIC_RELAXED);
    for (uint64_t &slot : gLaunchWaitUntil)
        __atomic_store_n(&slot, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gGeneration, generation, __ATOMIC_RELEASE);
    for (uint64_t &slot : gGameGroups)
        __atomic_store_n(&slot, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gGameGroupCount, 0u, __ATOMIC_RELEASE);
    startLimits(lock, now);
    __atomic_store_n(&gRunning, true, __ATOMIC_RELEASE);
    if (indexNow(now) != next.start)
        signalHere();  // a ceiling thermalmonitord set before this start: the clock moves down
    sched_perfcontrol_register_callbacks(&gCallbacks, 0);
    sched_perfcontrol_update_callback_deadline(now + next.window);
    switch_emc_retick();
    return true;
}

void switchperf::stop()
{
    if (!__atomic_load_n(&gRunning, __ATOMIC_ACQUIRE))
        return;
    sched_perfcontrol_update_callback_deadline(0);
    sched_perfcontrol_register_callbacks(nullptr, 0);  // XNU's defaults again
    IOLock *lock = __atomic_load_n(&gThreadLock, __ATOMIC_ACQUIRE);
    if (lock)
        IOLockLock(lock);
    __atomic_store_n(&gRunning, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gAppliedKhz, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWaitWanted, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWaitApplied, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBootSettleUntil, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gSignal, static_cast<Signal>(nullptr), __ATOMIC_RELEASE);
    __atomic_store_n(&gCtx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
    for (uint64_t &slot : gGameGroups)
        __atomic_store_n(&slot, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gGameGroupCount, 0u, __ATOMIC_RELEASE);
    if (lock)
        IOLockUnlock(lock);
    switch_sfi_set_windows(0);
#if SWITCH_RECORDER
    switch_recorder_clock(SWITCH_RECORDER_CLOCK_SFI, 0);
#endif
    switch_emc_retick();
}

bool switchperf::running()
{
    return __atomic_load_n(&gRunning, __ATOMIC_ACQUIRE);
}

uint32_t switchperf::khzAt(unsigned index)
{
    const Config &in = config();
    return index < in.count ? in.khz[index] : 0;
}

unsigned switchperf::take(char *line, size_t len)
{
    if (line && len)
        line[0] = 0;
    if (!running())
        return 0;
    const uint64_t now = mach_absolute_time();
    const bool fellBack = closeBootWindow(now);
    const bool game = __atomic_load_n(&gGameGroupCount, __ATOMIC_ACQUIRE) != 0;
    const bool lpm = __atomic_load_n(&gLowPowerMode, __ATOMIC_ACQUIRE);
    if (game != gNotifiedGame || lpm != gNotifiedLpm) {
        gNotifiedGame = game;
        gNotifiedLpm = lpm;
        switch_gpu_mode_notify(game ? 1 : 0, lpm ? 1 : 0);
        switch_emc_power_mode(lpm, game);
        switch_thermal_dock_changed();
    }
    const uint32_t wait = running() ? __atomic_load_n(&gWaitWanted, __ATOMIC_ACQUIRE) : 0u;
    if (wait != __atomic_load_n(&gWaitApplied, __ATOMIC_RELAXED)) {
        __atomic_store_n(&gWaitApplied, wait, __ATOMIC_RELEASE);
        switch_sfi_set_windows(wait);
#if SWITCH_RECORDER
        switch_recorder_clock(SWITCH_RECORDER_CLOCK_SFI, wait ? wait | SWITCH_WAIT_RECORDED : 0);
#endif
    }
#if SWITCH_STATS_POWER
    LineTaken taken = {};
    const bool logDue = lineTake(&taken);
#endif
    const unsigned index = indexNow(now);
    if (fellBack) {
        switch_boot_io_complete();
        switch_emc_hint(SWITCH_PERF_HINT_BOOT_DONE);
        IOLog("SwitchPerf: boot done at %llu s of uptime (no System Boot Complete by then): the CPU governor (ceiling "
              "%u MHz) and the GPU's idle clock decide from here\n",
              static_cast<unsigned long long>(kBootFallbackSeconds), khzAt(ceiling()) / 1000);
    }
#if SWITCH_STATS_POWER
    if (logDue && line && len)
        lineFormat(taken, index, line, len);
#endif
    return index;
}

void switchperf::applied(unsigned index)
{
    const Config &in = config();
    if (index >= in.count)
        return;
    __atomic_store_n(&gApplied, index, __ATOMIC_RELEASE);
    __atomic_store_n(&gAppliedKhz, in.khz[index], __ATOMIC_RELEASE);
#if SWITCH_RECORDER
    switch_recorder_clock(SWITCH_RECORDER_CLOCK_CPU, in.khz[index]);
#endif
    // A limit or boost that moved between take() and here compared itself with the index applied before, which may
    // equal its new answer, and woke no one: the owner looks again now that this one is in force.
    if (indexNow(mach_absolute_time()) != index)
        signalHere();
}

extern "C" void switch_perf_hint(unsigned int hint)
{
    if (hint == SWITCH_PERF_HINT_SHELL) {
        __atomic_store_n(&switchperf::gShellStarted, true, __ATOMIC_RELAXED);
        return;
    }
    // The GPU back at its full clock if it idles low; a foreground role is a launch to it.
    tegra_gm20b_perf_hint(hint == SWITCH_PERF_HINT_FOREGROUND ? SWITCH_PERF_HINT_LAUNCH : hint);
    switch_emc_hint(hint);
    if (hint == SWITCH_PERF_HINT_BOOT_DONE) {
        switch_boot_io_complete();
        switchperf::bootDone();
        return;
    }
    if (!switchperf::running() || hint > SWITCH_PERF_HINT_FOREGROUND || !hint)
        return;
    const boolean_t enabled = ml_set_interrupts_enabled(FALSE);
    if (!switchperf::running()) {
        ml_set_interrupts_enabled(enabled);
        return;
    }
    const switchperf::Config &in = switchperf::config();
    const auto cpu = static_cast<unsigned>(cpu_number());
    const uint64_t now = mach_absolute_time();
    const bool shorten = __atomic_load_n(&switchperf::gLowPowerMode, __ATOMIC_RELAXED) &&
                         !__atomic_load_n(&switchperf::gLowLatencyAudio, __ATOMIC_RELAXED);
    if (hint == SWITCH_PERF_HINT_TOUCH) {
        boost(&switchperf::gTouch, now + (shorten ? in.touchHold >> 1 : in.touchHold), now, cpu);
    } else if (hint == SWITCH_PERF_HINT_FRAME_MISS) {
        boost(&switchperf::gFrame, now + (shorten ? in.frameHold >> 1 : in.frameHold), now, cpu);
    } else if (cpu < switchperf::kCpus) {
        switchperf::Boost &slot = switchperf::gLaunch[cpu];
        boost(&slot, now + (shorten ? in.launchHold >> 1 : in.launchHold), now, cpu);
        if (hint == SWITCH_PERF_HINT_FOREGROUND)
            __atomic_store_n(&switchperf::gLaunchWaitUntil[cpu], now + in.launchWait, __ATOMIC_RELAXED);
#if SWITCH_STATS_POWER
        if (hint == SWITCH_PERF_HINT_FOREGROUND)
            __atomic_store_n(&slot.foreground, slot.foreground + 1, __ATOMIC_RELAXED);
#endif
    }
    ml_set_interrupts_enabled(enabled);
}

extern "C" void switch_perf_contact(void)
{}

extern "C" void switch_perf_role(bool foreground)
{
    if (foreground)
        switch_perf_hint(SWITCH_PERF_HINT_FOREGROUND);
}

extern "C" bool switch_perf_game_mode(void)
{
    return __atomic_load_n(&switchperf::gGameGroupCount, __ATOMIC_ACQUIRE) != 0;
}

extern "C" unsigned int switch_perf_cpu_khz(void)
{
    return __atomic_load_n(&switchperf::gAppliedKhz, __ATOMIC_ACQUIRE);
}

extern "C" bool switch_perf_boot_done(void)
{
    return __atomic_load_n(&switchperf::gBootDone, __ATOMIC_ACQUIRE);
}
