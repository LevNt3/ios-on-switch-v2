// SPDX-License-Identifier: BSD-2-Clause-Patent
// The CPU governor's thread side: SwitchThermal's DFLL floor and caps and its power budget (its work loop),
// thermalmonitord's ceiling (its own thread), Low Power Mode and the boot window (System Boot Complete on
// IOPMrootDomain's thread, or the owner's fallback). They share gThreadLock, which no callout and no interrupt filter
// takes, and publish what the callouts need as one limits word (gLimits) and one deadline (gBootUntil).
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "SwitchEMC.h"
#include "SwitchPerfGovernorState.h"
#include "SwitchPower.h"
#include "../../kits/SwitchTime/SwitchTime.h"

extern "C" __attribute__((weak)) void switch_gpu_mode_notify(int game_mode, int lpm)
{
    (void)game_mode;
    (void)lpm;
}

extern "C" __attribute__((weak)) void switch_thermal_dock_changed(void)
{}

namespace {
constexpr uint64_t kBootFallbackUs = switchperf::kBootFallbackSeconds * 1000000ULL;  // uptime (SwitchPerfGovernor.h)
constexpr uint64_t kBootSettleUs = 15000000ULL;  // quiet-gated post-boot SFI settle cap for Lock Screen scene-create
constexpr uint32_t kLpmCpuMaxKhz = 1224000u;

uint32_t gFloorMv, gCapMv;  // the DFLL's thermal floor and cap last given to limits() (0: none)
uint32_t gCltm = 0x10000u;  // thermalmonitord's CPU ceiling, a 16.16 share of the top clock (atomic: set before start)
uint32_t gBudgetKhz;        // unified sustained thermal budget ceiling in kHz (0: none)
bool gClipNoted;            // a thermal limit clipped the boot window: one line

struct Clip {
    uint32_t khz, capMv, cltm;
    uint64_t at;
};

// Under gThreadLock: the limits from the DFLL's thermal floor/cap, thermalmonitord's ceiling, the budget and Low Power
// Mode, published in one store. Returns the boot window's clip to log (khz 0: none).
Clip publishLimits(uint64_t now)
{
    const switchperf::Config &in = switchperf::config();
    const unsigned top = in.top;
    const unsigned points = in.count;
    const unsigned lo = switch_gov_index_at_mv(in.mv, points, gFloorMv);
    unsigned hi = gCapMv ? switch_gov_index_at_mv(in.mv, points, gCapMv) : top;
    const bool capped = hi < top;  // the DFLL's cap binds (with none in force it reports the LUT's top voltage)
    const uint32_t share = __atomic_load_n(&gCltm, __ATOMIC_RELAXED);
    const unsigned cltm = switch_gov_index_at_fraction(in.khz, points, share);
    if (cltm < hi)
        hi = cltm;
    const uint32_t budgetKhz = __atomic_load_n(&gBudgetKhz, __ATOMIC_RELAXED);
    const bool lpm = __atomic_load_n(&switchperf::gLowPowerMode, __ATOMIC_RELAXED);
    uint32_t capKhz = budgetKhz;
    if (lpm && (!capKhz || kLpmCpuMaxKhz < capKhz))
        capKhz = kLpmCpuMaxKhz;
    if (capKhz) {
        unsigned budgetIdx = 0;
        while (budgetIdx + 1 < points && in.khz[budgetIdx + 1] <= capKhz)
            ++budgetIdx;
        if (budgetIdx < hi)
            hi = budgetIdx;
    }
    Clip clip = {};
    if (hi < top && now < __atomic_load_n(&switchperf::gBootUntil, __ATOMIC_RELAXED) && !gClipNoted) {
        gClipNoted = true;
        clip = {in.khz[hi], capped ? gCapMv : 0, share, now};
    }
    // A cap below the floor keeps the cap, as the DFLL's own voltage cap does.
    __atomic_store_n(&switchperf::gLimits, switchperf::packLimits(lo > hi ? hi : lo, hi), __ATOMIC_RELEASE);
    return clip;
}

// Outside the lock, thread context: the boot window's one thermal line, if it was clipped.
void noteClip(const Clip &clip)
{
    if (!clip.khz)
        return;
    const uint64_t ns = switch_abs_to_ns(clip.at);
    char cap[16] = "none";
    if (clip.capMv)
        snprintf(cap, sizeof(cap), "%u mV", clip.capMv);
    IOLog("SwitchPerf: thermal limits clip the boot window at %llu.%llu s of uptime: CPU ceiling %u MHz (DFLL voltage "
          "cap %s, thermalmonitord %u%%)\n",
          ns / 1000000000, ns / 100000000 % 10, clip.khz / 1000, cap,
          clip.cltm >= 0x10000u ? 100u : static_cast<unsigned>(clip.cltm * 100ULL >> 16));
}

// Outside the lock: the owner woken if what it would apply now is not what it runs.
void wakeIfMoved(uint64_t now)
{
    if (switchperf::indexNow(now) != __atomic_load_n(&switchperf::gApplied, __ATOMIC_ACQUIRE))
        switchperf::signalHere();
}
}  // namespace

namespace switchperf {
IOLock *gThreadLock;
alignas(64) uint32_t gLimits;
uint64_t gBootUntil;
uint64_t gBootSettleUntil;
bool gBootDone;
bool gLowPowerMode;
bool gLowLatencyAudio;
}  // namespace switchperf

// start(), before it sets gRunning. gThreadLock and gBootDone are stored and loaded sequentially consistent here and in
// bootDone() and switch_perf_cltm_ceiling(), which may run before the lock exists: one side always sees the other's store.
void switchperf::startLimits(IOLock *lock, uint64_t now)
{
    __atomic_store_n(&gThreadLock, lock, __ATOMIC_SEQ_CST);
    IOLockLock(lock);
    gFloorMv = gCapMv = 0;
    // The boot window, once per boot: up to System Boot Complete, at most to kBootFallbackUs of uptime.
    __atomic_store_n(&gBootUntil,
                     __atomic_load_n(&gBootDone, __ATOMIC_SEQ_CST) ? 0 : switch_abs_from_us(kBootFallbackUs),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&gBootSettleUntil, 0, __ATOMIC_RELAXED);
    const Clip clip = publishLimits(now);
    IOLockUnlock(lock);
    noteClip(clip);
}

// The owner: no System Boot Complete by the fallback, so the window closes here. Once per boot, against bootDone():
// the exchange picks the one that logs.
bool switchperf::closeBootWindow(uint64_t now)
{
    const uint64_t until = __atomic_load_n(&gBootUntil, __ATOMIC_RELAXED);
    if (!until || now < until)
        return false;
    IOLockLock(gThreadLock);
    __atomic_store_n(&gBootUntil, 0, __ATOMIC_RELAXED);
    IOLockUnlock(gThreadLock);
    if (!__atomic_exchange_n(&gBootDone, true, __ATOMIC_SEQ_CST)) {
        switch_emc_hint(SWITCH_PERF_HINT_BOOT_DONE);
        return true;
    }
    return false;
}

void switchperf::limits(unsigned floorMv, unsigned capMv)
{
    if (!running())
        return;
    const uint64_t now = mach_absolute_time();
    IOLockLock(gThreadLock);
    gFloorMv = floorMv;
    gCapMv = capMv;
    const Clip clip = publishLimits(now);
    IOLockUnlock(gThreadLock);
    wakeIfMoved(now);
    noteClip(clip);
}

unsigned switchperf::ceiling()
{
    return limitsHi(__atomic_load_n(&gLimits, __ATOMIC_ACQUIRE));
}

extern "C" unsigned int switch_perf_cltm_ceiling(uint32_t fraction16)
{
    if (fraction16 > 0x10000u)
        fraction16 = 0x10000u;
    __atomic_store_n(&gCltm, fraction16, __ATOMIC_SEQ_CST);
    IOLock *lock = __atomic_load_n(&switchperf::gThreadLock, __ATOMIC_SEQ_CST);
    if (!lock || !switchperf::running())
        return 0;
    const uint64_t now = mach_absolute_time();
    IOLockLock(lock);
    const Clip clip = publishLimits(now);
    // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): the ceiling is an index of the table in force
    const unsigned khz = switchperf::config().khz[switchperf::ceiling()];
    IOLockUnlock(lock);
    wakeIfMoved(now);
    noteClip(clip);
    return khz;
}

static void republishLimits()
{
    IOLock *lock = __atomic_load_n(&switchperf::gThreadLock, __ATOMIC_SEQ_CST);
    if (!lock || !switchperf::running())
        return;
    const uint64_t now = mach_absolute_time();
    IOLockLock(lock);
    const Clip clip = publishLimits(now);
    IOLockUnlock(lock);
    wakeIfMoved(now);
    noteClip(clip);
}

extern "C" void switch_perf_thermal_budget_khz(uint32_t max_khz)
{
    if (__atomic_exchange_n(&gBudgetKhz, max_khz, __ATOMIC_SEQ_CST) != max_khz)
        republishLimits();
}

extern "C" bool switch_perf_low_power_mode(void)
{
    return __atomic_load_n(&switchperf::gLowPowerMode, __ATOMIC_ACQUIRE);
}

extern "C" void switch_perf_set_low_power_mode(bool on)
{
    if (__atomic_exchange_n(&switchperf::gLowPowerMode, on, __ATOMIC_SEQ_CST) == on)
        return;
    republishLimits();
    const bool game = __atomic_load_n(&switchperf::gGameGroupCount, __ATOMIC_ACQUIRE) != 0;
    switch_gpu_mode_notify(game ? 1 : 0, on ? 1 : 0);
    switch_emc_power_mode(on, game);
    switch_thermal_dock_changed();
}

extern "C" bool switch_perf_low_latency_audio(void)
{
    return __atomic_load_n(&switchperf::gLowLatencyAudio, __ATOMIC_ACQUIRE);
}

extern "C" void switch_perf_set_low_latency_audio(bool on)
{
    __atomic_store_n(&switchperf::gLowLatencyAudio, on, __ATOMIC_RELEASE);
}

#if DEVELOPMENT || DEBUG
extern "C" uint32_t switch_perf_cpu_cap_khz(void)
{
    if (!switchperf::running())
        return 0;
    return switchperf::khzAt(switchperf::ceiling());
}
#endif

// System Boot Complete (XNU IOPMrootDomain, its thread): the boot window ends, once per boot, with one line.
void switchperf::bootDone()
{
    if (__atomic_exchange_n(&gBootDone, true, __ATOMIC_SEQ_CST))
        return;  // the fallback came first
    const uint64_t now = mach_absolute_time();
    const uint64_t ns = switch_abs_to_ns(now);
    unsigned khz = 0;
    if (IOLock *lock = __atomic_load_n(&gThreadLock, __ATOMIC_SEQ_CST)) {
        IOLockLock(lock);
        __atomic_store_n(&gBootUntil, 0, __ATOMIC_RELAXED);
        const uint64_t settle =
            __atomic_load_n(&gShellStarted, __ATOMIC_RELAXED) ? now + switch_abs_from_us(kBootSettleUs) : 0;
        __atomic_store_n(&gBootSettleUntil, settle, __ATOMIC_RELAXED);
#if SWITCH_STATS_POWER
        __atomic_store_n(&gBootHints, gBootHints + 1, __ATOMIC_RELAXED);
#endif
        if (running())
            khz = khzAt(ceiling());
        IOLockUnlock(lock);
    }
    char cpu[48] = "not governed";
    if (khz)
        snprintf(cpu, sizeof(cpu), "ceiling %u MHz", khz / 1000);
    IOLog("SwitchPerf: boot done at %llu.%llu s of uptime (System Boot Complete): the CPU governor (%s) and the GPU's "
          "idle clock decide from here\n",
          ns / 1000000000, ns / 100000000 % 10, cpu);
}
