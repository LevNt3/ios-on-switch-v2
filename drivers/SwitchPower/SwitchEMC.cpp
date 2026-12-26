// SPDX-License-Identifier: BSD-2-Clause-Patent
// The EMC (DRAM) clock on demand: ACTMON's watermark interrupts and the frame and input hints decide
// (SwitchEMCGovernor.h), the BPMP firmware changes the clock (TegraBPMP tegra_bpmp_emc_set, as L4T's T210B01 does).
//
// ACTMON (T210 TRM "Activity Monitor"; L4T cactmon_t21x.c and actmon_common.c, the console DT's actmon@6000c800):
// global period control and status, then one block per monitored device; MC_ALL's at 0x1c0 counts all
// memory-controller traffic. Its interrupt is SPI 45 (INTID 77), level high. Its clock is CAR clock 119 on clk_m.
//
// Governing starts at System Boot Complete (the boot runs at the top rate, as the CPU does) and pauses across SC7:
// switch_thermal_suspend stops it before the BPMP drops the EMC for SC7, switch_thermal_resume starts it again after
// the BPMP has restored the rate (ACTMON lost its state with the SoC).
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <machine/machine_routines.h>
#include <os/log.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "../TegraBPMP/TegraBPMP.h"
#include "../TegraI2C/TegraI2C.h"
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchIdle/switch_idle.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchMMIO/SwitchMMIOWords.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "SwitchClocks.h"
#include "SwitchDisplayMemoryState.h"
#include "SwitchGpuMcLa.h"
#include "SwitchEMC.h"
#include "SwitchEMCGovernor.h"
#include "SwitchEMCHold.h"
#include "SwitchEMCMove.h"
#include "SwitchPerfGovernor.h"
#include "SwitchDisplayBandwidth.h"
#include "SwitchPower.h"
#include "SwitchSocTherm.h"
#if SWITCH_RECORDER
#include "../../kernel/switch/include/switch/recorder_clock.h"
#endif

namespace {
uint64_t gDisplayBytes = 78000000ULL * 4;
constexpr uint64_t kActmonPA = 0x6000c800;
constexpr uint32_t kGlbStatus = 0x00, kGlbPeriodCtrl = 0x04, kGlbMcAll = 1u << 26;
constexpr uint32_t kMcAll = 0x1c0;
constexpr uint32_t kCtrl = 0x00, kUpWmark = 0x04, kDownWmark = 0x08, kInitAvg = 0x0c, kCountWeight = 0x18,
                   kIntrStatus = 0x24;
constexpr uint32_t kCtrlEnable = 1u << 31, kCtrlUpWmark = 1u << 30, kCtrlDownWmark = 1u << 29, kCtrlPeriodic = 1u << 18;
constexpr uint32_t kCtrlUpNumShift = 26, kCtrlDownNumShift = 23, kCtrlKShift = 10;
constexpr uint32_t kIntrUp = 1u << 31, kIntrDown = 1u << 30;
// L4T's mc_all values (the console DT): count weight 0x400, average window 2^7 samples.
constexpr uint32_t kMcAllCountWeight = 0x400, kAvgWindowLog2 = 7;
// ACTMON's clock is left on the parent the boot chain gave it, as L4T leaves it: its sample period does not run on it.
constexpr uint32_t kActmonIntid = 32 + 45, kActmonClock = 119;

volatile uint8_t *mapEmcMmio(volatile uint8_t **cache, uint64_t pa, size_t size)
{
    if (!*cache)
        *cache = switch_mmio_map(pa, size);
    return *cache;
}

unsigned queryBpmpLatency(const uint32_t *khz, unsigned count, uint32_t *maxNs)
{
    tegra_bpmp_emc_latency pairs[TEGRA_BPMP_EMC_LATENCY_MAX] = {};
    const int rows = tegra_bpmp_emc_dvfs_latency(pairs, TEGRA_BPMP_EMC_LATENCY_MAX);
    if (rows <= 0) {
        *maxNs = 0;
        return 0;
    }
    uint32_t activeMax = 0;
    uint32_t allMax = 0;
    for (unsigned i = 0; i < static_cast<unsigned>(rows); ++i) {
        if (pairs[i].latency_ns > allMax)
            allMax = pairs[i].latency_ns;
        if (switch_emc_row(khz, count, pairs[i].freq_khz) < count && pairs[i].latency_ns > activeMax)
            activeMax = pairs[i].latency_ns;
    }
    *maxNs = activeMax ? activeMax : allMax;
    return static_cast<unsigned>(rows);
}

void emcHoldTimingNs(uint32_t latencyMaxNs, uint64_t *hintHoldNs, uint64_t *busyFloorNs)
{
    constexpr uint64_t kMaxLatencyAdjustNs = 5000000ULL;
    constexpr uint64_t kMaxBusyFloorNs = 4000000ULL;
    const uint64_t latencyNs = latencyMaxNs < kMaxLatencyAdjustNs ? latencyMaxNs : kMaxLatencyAdjustNs;
    const uint64_t baseBusyNs = uint64_t{SWITCH_EMC_BUSY_FLOOR_US} * NSEC_PER_USEC;
    *hintHoldNs = uint64_t{SWITCH_EMC_HINT_HOLD_US} * NSEC_PER_USEC + latencyNs;
    *busyFloorNs = latencyNs > baseBusyNs ? (latencyNs < kMaxBusyFloorNs ? latencyNs : kMaxBusyFloorNs) : baseBusyNs;
}
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchEMC : public OSObject {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchEMC) IOWorkLoop *loop = nullptr;
    IOInterruptEventSource *actmon = nullptr;
    // Hints' wakes: one source per CPU, signalled only from that CPU with interrupts masked, so interruptOccurred's
    // producer count has one producer each.
    IOInterruptEventSource *signal[switchperf::kSignalCpus] = {};
    IOInterruptEventSource *memorySignal = nullptr;
    IOInterruptEventSource *policySignal = nullptr;
    IOSimpleLock *memoryPendingLock = nullptr;
    IOSimpleLock *policyLock = nullptr;
    volatile uint8_t *regs = nullptr;
    SwitchMMIOWords mcRegs;
    switch_display::MemoryState memoryState, memoryCommitted;
    switch_display_memory_head memoryPendingHeads[2] = {};
    uint32_t memorySeq = 0, memoryPendingMask = 0;
    bool memorySignalQueued = false;

    enum : uint32_t {
        kPolicyBoostCap = 1u << 0,
        kPolicyThermal = 1u << 1,
        kPolicyBatteryBoost = 1u << 2,
        kPolicyRetick = 1u << 3,
        kPolicyGovern = 1u << 4,
        kPolicyDisplayLower = 1u << 5,
    };

    uint32_t policyPendingMask = 0;
    bool policySignalQueued = false;
    int pendingSocMillic = 0;
    bool pendingBatteryBoost = true;
    uint64_t pendingDisplayBytes = 0;
    bool memoryQualified = false, memoryDirty = false, memoryDirtyPublished = false, fixed = false;
    uint32_t memoryAppliedKhz = 0;
    volatile uint8_t *car = nullptr;
    uint32_t khz[SWITCH_EMC_MAX_RATES] = {};
    unsigned count = 0, cur = 0, curPublished = 0;
    uint32_t emcLatencyMaxNs = 0;
    unsigned emcLatencyCount = 0;
    bool governing = false, refusalLogged = false, planRefusalLogged = false, thermalBoostAllowed = true,
         batteryBoostAllowed = true;
    // From SC7 entry's pause to the resume's govern: no rate change, so none of this loop's MRQs is still out when
    // SwitchSuspend later sends the BPMP its SC7 request. Shut Down's pause (switch_thermal_shutdown) sets it too, and
    // nothing clears it then.
    bool asleep = false;

    // A hint's deadline in the slot of the CPU it ran on, written only there with interrupts masked.
    struct alignas(64) HintSlot {
        uint64_t until;
#if SWITCH_STATS_POWER
        uint64_t asked;  // the first hint that found the EMC below its top rate, cleared by the loop that raised it
#endif
    };

    HintSlot hints[switchperf::kSignalCpus] = {};
    uint64_t holdTicks = 0, activeHoldTicks = 0;
    bool displayOn = true, lpmMode = false, gameMode = false;
    switch_emc_hold holdState = {};
#if SWITCH_STATS_POWER
    uint64_t residency[SWITCH_EMC_MAX_RATES] = {}, since = 0;
    unsigned moves = 0;
    bool bpmpChangeLogged = false;
    // Hints that found the EMC below its top rate: from the first such hint to the BPMP's answer at the top rate.
    uint64_t raiseTicks = 0, raiseMax = 0, bpmpMax = 0;
    unsigned raises = 0;
    // The tick's (one CPU at a time), only ever growing: the CPUs' busy time in its windows, and the windows of work that
    // found the EMC not held at its top rate, the first of a run (it wakes the loop) and the ones after it (late: the
    // loop had not raised it a window later).
    uint64_t busyTotal = 0;
    uint32_t unheld = 0, late = 0;
    bool unheldBefore = false;
    // The loop's: the busy time at each rate, attributed where `residency` is, and the counts at the last line.
    uint64_t busyAt[SWITCH_EMC_MAX_RATES] = {}, busyMark = 0;
    uint32_t unheldSeen = 0, lateSeen = 0;
    unsigned refusals = 0;  // moves the BPMP or the display memory plan refused
#endif

    static void actmonFired(OSObject *owner, IOInterruptEventSource *, int);
    static void signalFired(OSObject *owner, IOInterruptEventSource *, int);
    static void memorySignalFired(OSObject *owner, IOInterruptEventSource *, int);
    static void policySignalFired(OSObject *owner, IOInterruptEventSource *, int);
    void kickPolicy(uint32_t bits);
    bool held(uint64_t now);
    uint64_t hintUntil() const;
#if SWITCH_STATS_POWER
    uint64_t takeAsked();
    void noteWindow(uint64_t busy, bool topHeld);
    void account(uint64_t now);
#endif
    unsigned activeCount() const
    {
        return switch_emc_active_count(khz, count,
                                       switch_emc_boost_allowed(thermalBoostAllowed, batteryBoostAllowed,
                                                                __atomic_load_n(&displayOn, __ATOMIC_ACQUIRE),
                                                                __atomic_load_n(&lpmMode, __ATOMIC_ACQUIRE)));
    }

    bool hasBoostRates() const
    {
        return !fixed && count > 1 && khz[count - 1] > SWITCH_EMC_STOCK_MAX_KHZ + SWITCH_EMC_STOCK_MAX_KHZ / 1000u;
    }

    void applyBoostCapLocked();

    unsigned topRow() const
    {
        return activeCount() - 1;
    }

    void program();
    SwitchEMCMove moveTo(unsigned asked, switch_emc_reason reason);
    unsigned reconcileRate(uint32_t observed, bool quiesced = false);
    bool useFixedRate(unsigned now);
    IOReturn holdFixedRate();

    unsigned carEmcKhz() const
    {
        return car ? switchclk::readEmc(car).kHz : 0;
    }

    uint64_t floorBytes() const;
    unsigned memoryFloor(unsigned first) const;
    void publishMemorySnapshot();
    IOInterruptState lockMemoryPending();
    void unlockMemoryPending(IOInterruptState state);
    int applyMemoryLocked(const switch_display_memory_head &request);
    void drainPendingMemory(unsigned skipHead = 2);

    void signalMemory()
    {
        if (memorySignal)
            memorySignal->interruptOccurred(nullptr, nullptr, 0);
    }

    void uncoveredDisplayMemory(uint32_t runningKhz, const char *why);
    bool programMemory(uint32_t before, uint32_t after, bool force = false);
    void programGpuMc(uint32_t dramKhz, bool logDump = false);
    static IOReturn memoryAction(OSObject *owner, void *request, void *result, void *, void *);
    static IOReturn displayAction(OSObject *owner, void *bytes, void *result, void *, void *);
    bool setup(char *why, size_t size);
    void startActmon();
    void stopActmon();
    void free() override;
    static IOReturn governAction(OSObject *owner, void *, void *, void *, void *);
    static IOReturn pauseAction(OSObject *owner, void *, void *, void *, void *);

public:
    // Thread context, once: the governor ready but not yet governing; nullptr with `why` filled when it cannot run.
    static SwitchEMC *create(char *why, size_t size);
    void govern(bool resume = false);
    void governAsync();
    void pause();
    void hint();
    void setDisplayPower(bool on);
    void setPowerMode(bool lpm, bool game);
    void updateHoldTicks();
    void tick(uint64_t now, uint64_t busy);
    void retick();
    void thermalUpdate(int socMillic);
    void setBatteryBoostAllowed(bool allowed);
    int reserveDisplay(uint64_t bytes);
    int reserveMemory(const switch_display_memory_head &request);

    bool displayMemoryReady() const
    {
        return __atomic_load_n(&memoryQualified, __ATOMIC_ACQUIRE);
    }

    uint32_t latencyMaxNs() const
    {
        return emcLatencyMaxNs;
    }

    unsigned latencyCount() const
    {
        return emcLatencyCount;
    }
#if SWITCH_STATS_POWER
    static IOReturn statsAction(OSObject *owner, void *line, void *size, void *written, void *);
    size_t stats(char *line, size_t size);
    void logMove(unsigned from, unsigned to, unsigned asked, switch_emc_reason reason) const;
    bool logBpmpChange(unsigned asked, unsigned set, uint32_t laBefore, uint32_t ptsaBefore);

    void runStats(char *line, size_t size, size_t *written)
    {
        loop->runAction(&SwitchEMC::statsAction, this, line, &size, written);
    }
#endif
#if DEVELOPMENT || DEBUG
    uint32_t holdUs() const
    {
        return static_cast<uint32_t>(switch_abs_to_us(__atomic_load_n(&activeHoldTicks, __ATOMIC_ACQUIRE)));
    }

    uint32_t currentKhz() const
    {
        const unsigned idx = __atomic_load_n(&curPublished, __ATOMIC_ACQUIRE);
        return idx < count ? khz[idx] : 0u;
    }
#endif

    // After each publish of cur: the flight recorder's EMC clock (<switch/recorder_clock.h>).
    void noteRate() const
    {
#if SWITCH_RECORDER
        switch_recorder_clock(SWITCH_RECORDER_CLOCK_EMC, cur < count ? khz[cur] : 0u);
#endif
    }
};

namespace {
SwitchEMC *gEMC;
// At the top rate with the down watermark off: a hint then only extends the hold, and a GPU submission costs this one
// load, without waking the work loop.
bool gTopHeld;
// Latched while a raise to top rate is already queued on the work loop so concurrent submits don't storm signal[cpu].
bool gRaisePending;

void framesStarted()
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->hint();
}
}  // namespace

#include "SwitchDisplayMemoryEMC.h"
#include "SwitchEMCClock.h"
#include "SwitchEMCFixed.h"

SwitchEMC *SwitchEMC::create(char *why, size_t size)
{
    auto *emc = OSTypeAlloc(SwitchEMC);
    if (!emc || !emc->init()) {
        snprintf(why, size, "no memory");
        OSSafeReleaseNULL(emc);
        return nullptr;
    }
    if (!emc->setup(why, size)) {
        emc->release();
        return nullptr;
    }
    return emc;
}

static void dropSource(IOWorkLoop *loop, IOEventSource *source)
{
    if (!source)
        return;
    source->disable();
    if (loop)
        loop->removeEventSource(source);
    source->release();
}

void SwitchEMC::free()
{
    dropSource(loop, actmon);
    dropSource(loop, memorySignal);
    dropSource(loop, policySignal);
    for (IOInterruptEventSource *source : signal)
        dropSource(loop, source);
    OSSafeReleaseNULL(loop);
    if (memoryPendingLock) {
        IOSimpleLockFree(memoryPendingLock);
        memoryPendingLock = nullptr;
    }
    if (policyLock) {
        IOSimpleLockFree(policyLock);
        policyLock = nullptr;
    }
    regs = nullptr;
    car = nullptr;
    mcRegs = SwitchMMIOWords();
    OSObject::free();
}

bool SwitchEMC::setup(char *why, size_t size)
{
    static volatile uint8_t *gMc, *gEmcProfile, *gChipProfile, *gCar, *gRegs;
    mcRegs = SwitchMMIOWords(mapEmcMmio(&gMc, 0x70019000, 0x1000));
    const auto emcProfile = mapEmcMmio(&gEmcProfile, 0x7001b000, 0x1000);
    const auto chipProfile = mapEmcMmio(&gChipProfile, 0x70000800, 0x100);
    const uint32_t hidrev = chipProfile ? switch_mmio_read32(chipProfile, 4) : 0;
    const uint32_t fbio = emcProfile ? switch_mmio_read32(emcProfile, 0x104) : 0;
    memoryQualified = mcRegs && emcProfile && chipProfile && switch_display::memoryProfile(hidrev, fbio);

    uint32_t table[SWITCH_EMC_MAX_RATES * 2];
    unsigned now = 0;
    const int rows = tegra_bpmp_emc_rates(table, sizeof(table) / sizeof(table[0]));
    const int err = rows < 0 ? rows : tegra_bpmp_emc_get(&now);
    if (rows < 0 || err) {
        car = mapEmcMmio(&gCar, switchclk::kCarPA, 0x1000);
        now = carEmcKhz();
        if (!useFixedRate(now)) {
            snprintf(why, size, "the BPMP gave no EMC table or rate (%d) and CLK_SOURCE_EMC reads no rate",
                     rows < 0 ? rows : err);
            return false;
        }
        cur = 0;
    } else {
        uint8_t sd0 = 0;
        const uint32_t coreMv =
            !tegra_i2c_init(5) && !tegra_i2c_read(5, 0x3c, 0x16, &sd0, 1) ? 600u + (sd0 & 0x7fu) * 25u / 2u : 0u;
        const uint32_t baseCeiling = now > SWITCH_EMC_STOCK_MAX_KHZ ? now : SWITCH_EMC_STOCK_MAX_KHZ;
        const uint32_t ceiling =
            switch_emc_unlock_ceiling(table, static_cast<unsigned>(rows), baseCeiling, hidrev, fbio, coreMv, true);
        count = switch_emc_rates(table, static_cast<unsigned>(rows), ceiling + ceiling / 1000, khz);
        cur = switch_emc_row(khz, count, now);
        if (count < 2 || cur >= count) {
            snprintf(why, size, "EMC at %u kHz is not in %u usable BPMP rates", now, count);
            return false;
        }
        int socMillic = 0;
        int32_t bpmpMillic = 0;
        if (!switch_soctherm_read(SWITCH_SOCTHERM_PLLX, &socMillic))
            thermalBoostAllowed = switch_emc_thermal_safe(true, socMillic);
        else if (!tegra_bpmp_thermal_get_temp(0, &bpmpMillic))
            thermalBoostAllowed = switch_emc_thermal_safe(true, bpmpMillic);
        emcLatencyCount = queryBpmpLatency(khz, count, &emcLatencyMaxNs);
    }
    publishMemorySnapshot();
    if (!memoryQualified) {
        IOLog("SwitchEMC: display memory admission off: HIDREV %#x FBIO_CFG5 %#x is not a T21x with LPDDR4\n", hidrev,
              fbio);
    } else {
        switch_mc::initClientMcPtsa(mcRegs);
        programGpuMc(khz[cur], true);
    }
    if (fixed)
        IOLog("SwitchEMC: no BPMP firmware: the EMC stays at %u kHz (%s), where display memory admission plans\n", now,
              switchclk::emcSourceName(switchclk::readEmc(car).source));
    regs = mapEmcMmio(&gRegs, kActmonPA, 0x400);
    memoryPendingLock = IOSimpleLockAlloc();
    policyLock = IOSimpleLockAlloc();
    loop = IOWorkLoop::workLoop();
    IOService *nub = switch_interrupt_nub(kActmonIntid, false);
    actmon = IOInterruptEventSource::interruptEventSource(this, &SwitchEMC::actmonFired, nub, 0);
    memorySignal = IOInterruptEventSource::interruptEventSource(this, &SwitchEMC::memorySignalFired);
    policySignal = IOInterruptEventSource::interruptEventSource(this, &SwitchEMC::policySignalFired);
    if (!regs || !memoryPendingLock || !policyLock || !loop || !actmon || !memorySignal || !policySignal ||
        loop->addEventSource(actmon) != kIOReturnSuccess || loop->addEventSource(memorySignal) != kIOReturnSuccess ||
        loop->addEventSource(policySignal) != kIOReturnSuccess) {
        snprintf(why, size, "no ACTMON mapping or work loop");
        return false;
    }
    memorySignal->enable();
    policySignal->enable();
    for (IOInterruptEventSource *&source : signal) {
        source = IOInterruptEventSource::interruptEventSource(this, &SwitchEMC::signalFired);
        if (!source || loop->addEventSource(source) != kIOReturnSuccess) {
            snprintf(why, size, "no work loop source");
            return false;
        }
        source->enable();
    }
    uint64_t hintHoldNs = 0;
    uint64_t busyFloorNs = 0;
    emcHoldTimingNs(emcLatencyMaxNs, &hintHoldNs, &busyFloorNs);
    holdTicks = switch_abs_from_ns(hintHoldNs);
    activeHoldTicks = holdTicks;
    holdState.frame_ticks = switch_abs_from_ms(SWITCH_EMC_FRAME_HOLD_MS);
    holdState.busy_floor = switch_abs_from_ns(busyFloorNs);
    return true;
}

bool SwitchEMC::held(uint64_t now)
{
    return now < switch_emc_hold_end(&holdState, hintUntil(), switch_idle_last_frame());
}

void SwitchEMC::programGpuMc(uint32_t dramKhz, bool logDump)
{
    if (!__atomic_load_n(&memoryQualified, __ATOMIC_ACQUIRE))
        return;
#if DEVELOPMENT || DEBUG
    const switch_mc::GpuMcSnapshot before = logDump ? switch_mc::captureGpuMc(mcRegs) : switch_mc::GpuMcSnapshot{};
#else
    (void)logDump;
#endif
    switch_mc::programGpuMc(mcRegs, dramKhz);
    switch_mc::programClientMcLa(mcRegs, dramKhz);
#if DEVELOPMENT || DEBUG
    if (logDump) {
        const switch_mc::GpuMcSnapshot after = switch_mc::captureGpuMc(mcRegs);
        os_log(OS_LOG_DEFAULT,
               "SwitchEMC: GPU MC @ %u kHz: LA_GPU_0 %#x->%#x LA_GPU2_0 %#x->%#x GK_PTSA rate=%#x min=%#x->%#x "
               "max=%#x->%#x GK2_PTSA rate=%#x min=%#x->%#x max=%#x->%#x OUT_REQ %#x RING3 %#x NISO %#x MISC0 %#x "
               "THROT r3=%#x niso=%#x GRANT_DEC %#x",
               dramKhz, before.gpu0, after.gpu0, before.gpu2, after.gpu2, after.gkRate, before.gkMin, after.gkMin,
               before.gkMax, after.gkMax, after.gk2Rate, before.gk2Min, after.gk2Min, before.gk2Max, after.gk2Max,
               after.outstandingReq, after.outstandingRing3, after.outstandingNiso, after.arbMisc0, after.ring3Throttle,
               after.nisoThrottle, after.grantDec);
    }
#endif
}

// ACTMON's watermarks for the rate now; its sample count restarts there.
void SwitchEMC::program()
{
    const bool keep = switch_emc_hold_program(&holdState, mach_absolute_time(), hintUntil(), switch_idle_last_frame(),
                                              switchperf::running());
    const unsigned active = activeCount();
    const unsigned effCount = cur < active ? active : cur + 1;
    switch_emc_wmarks w = switch_emc_watermarks(khz, effCount, cur, keep);
    if (cur <= memoryFloor(0))
        w.down_on = false;
    const uint32_t base = kMcAll;
    switch_mmio_write32(regs, kGlbPeriodCtrl, w.sample_ms - 1);
    switch_mmio_write32(regs, base + kUpWmark, w.up);
    switch_mmio_write32(regs, base + kDownWmark, w.down);
    switch_mmio_write32(regs, base + kInitAvg, khz[cur] * w.sample_ms);
    switch_mmio_write32(regs, base + kIntrStatus, ~0u);
    switch_mmio_write32(regs, base + kCtrl,
                        kCtrlEnable | kCtrlPeriodic | (kAvgWindowLog2 - 1) << kCtrlKShift |
                            (SWITCH_EMC_DOWN_SAMPLES - 1) << kCtrlDownNumShift | 0u << kCtrlUpNumShift |
                            (w.up_on ? kCtrlUpWmark : 0) | (w.down_on ? kCtrlDownWmark : 0));
    const bool topHeld = cur + 1 >= active && !w.down_on;
    __atomic_store_n(&gTopHeld, topHeld, __ATOMIC_RELEASE);
    if (topHeld)
        __atomic_store_n(&gRaisePending, false, __ATOMIC_RELEASE);
}

IOReturn SwitchEMC::displayAction(OSObject *owner, void *bytes, void *result, void *, void *)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    const uint64_t demand = *static_cast<uint64_t *>(bytes);
    const unsigned floor = switch_display::row(self->khz, self->count, demand);
    int error = floor >= self->count ? -28 : 0;
    if (!error && floor > self->cur) {
        if (const SwitchEMCMove move = self->moveTo(floor, SWITCH_EMC_REASON_DISPLAY); !move)
            error = move.why == SwitchEMCMove::kAsleep ? kSwitchEMCAsleep : -5;
    }
    if (!error) {
        __atomic_store_n(&gDisplayBytes, demand, __ATOMIC_RELEASE);
        if (self->governing)
            self->program();
    }
    *static_cast<int *>(result) = error;
    return kIOReturnSuccess;
}

int SwitchEMC::reserveDisplay(uint64_t bytes)
{
    if (bytes <= __atomic_load_n(&gDisplayBytes, __ATOMIC_ACQUIRE)) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(policyLock);
        pendingDisplayBytes = bytes;
        policyPendingMask |= kPolicyDisplayLower;
        const bool kick = !policySignalQueued;
        policySignalQueued = true;
        if (kick)
            policySignal->interruptOccurred(nullptr, nullptr, 0);
        IOSimpleLockUnlockEnableInterrupt(policyLock, s);
        return 0;
    }
    int error = 0;
    loop->runAction(&SwitchEMC::displayAction, this, &bytes, &error);
    return error;
}

void SwitchEMC::actmonFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    self->drainPendingMemory();
    if (!self->governing)
        return;
    const uint32_t status = switch_mmio_read32(self->regs, kGlbStatus) & kGlbMcAll
                                ? switch_mmio_read32(self->regs, kMcAll + kIntrStatus)
                                : 0;
    switch_mmio_write32(self->regs, kMcAll + kIntrStatus, status);
    const uint32_t events =
        (status & kIntrUp ? SWITCH_EMC_EVENT_UP : 0) | (status & kIntrDown ? SWITCH_EMC_EVENT_DOWN : 0);
    const unsigned active = self->activeCount();
    const unsigned next =
        switch_emc_next(active, self->cur < active ? self->cur : active - 1, events, self->held(mach_absolute_time()));
    self->moveTo(next, SWITCH_EMC_REASON_ACTMON);
    self->program();
}

void SwitchEMC::memorySignalFired(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SwitchEMC *>(owner)->drainPendingMemory();
}

void SwitchEMC::signalFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    self->drainPendingMemory();
    if (!self->governing) {
        __atomic_store_n(&gRaisePending, false, __ATOMIC_RELEASE);
        return;
    }
#if SWITCH_STATS_POWER
    const unsigned before = self->cur;
    const uint64_t bpmp = mach_absolute_time();
#endif
    const unsigned target = self->topRow();
    self->moveTo(target, SWITCH_EMC_REASON_HINT);
#if SWITCH_STATS_POWER
    const uint64_t asked = self->takeAsked();
    if (before != self->cur && asked) {
        const uint64_t now = mach_absolute_time();
        self->raises++;
        self->raiseTicks += now - asked;
        self->raiseMax = now - asked > self->raiseMax ? now - asked : self->raiseMax;
        self->bpmpMax = now - bpmp > self->bpmpMax ? now - bpmp : self->bpmpMax;
    }
#endif
    self->program();
    __atomic_store_n(&gRaisePending, false, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&gTopHeld, __ATOMIC_ACQUIRE) && self->cur < self->topRow() &&
        self->held(mach_absolute_time())) {
        self->moveTo(self->topRow(), SWITCH_EMC_REASON_HINT);
        self->program();
    }
}

void SwitchEMC::applyBoostCapLocked()
{
    if (!governing)
        return;
    const unsigned target = topRow();
    if (cur > target)
        moveTo(target, SWITCH_EMC_REASON_ACTMON);
    else if (cur < target && held(mach_absolute_time()))
        moveTo(target, SWITCH_EMC_REASON_HINT);
    program();
}

void SwitchEMC::kickPolicy(uint32_t bits)
{
    if (!policyLock || !policySignal)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(policyLock);
    policyPendingMask |= bits;
    const bool kick = !policySignalQueued;
    policySignalQueued = true;
    if (kick)
        policySignal->interruptOccurred(nullptr, nullptr, 0);
    IOSimpleLockUnlockEnableInterrupt(policyLock, s);
}

void SwitchEMC::policySignalFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->policyLock);
    const uint32_t mask = self->policyPendingMask;
    const int socMillic = self->pendingSocMillic;
    const bool batBoost = self->pendingBatteryBoost;
    const uint64_t displayBytes = self->pendingDisplayBytes;
    self->policyPendingMask = 0;
    self->policySignalQueued = false;
    IOSimpleLockUnlockEnableInterrupt(self->policyLock, s);

    self->drainPendingMemory();
    if ((mask & kPolicyGovern) && !self->governing && !self->asleep)
        (void)governAction(self, nullptr, nullptr, nullptr, nullptr);
    if (mask & kPolicyDisplayLower) {
        const unsigned floor = switch_display::row(self->khz, self->count, displayBytes);
        if (floor < self->count && floor <= self->cur) {
            __atomic_store_n(&gDisplayBytes, displayBytes, __ATOMIC_RELEASE);
            if (self->governing)
                self->program();
        }
    }
    bool needCap = (mask & kPolicyBoostCap) != 0;
    if ((mask & kPolicyThermal) && !self->fixed) {
        const bool allow = switch_emc_thermal_safe(self->thermalBoostAllowed, socMillic);
        if (allow != self->thermalBoostAllowed) {
            self->thermalBoostAllowed = allow;
            needCap = true;
        }
    }
    if ((mask & kPolicyBatteryBoost) && !self->fixed) {
        if (batBoost != self->batteryBoostAllowed) {
            self->batteryBoostAllowed = batBoost;
            needCap = true;
        }
    }
    if (needCap && !self->fixed)
        self->applyBoostCapLocked();
    if ((mask & kPolicyRetick) && self->governing) {
        if (!switchperf::running())
            self->moveTo(self->topRow(), SWITCH_EMC_REASON_UNTICKED);
        self->program();
    }
}

void SwitchEMC::thermalUpdate(int socMillic)
{
    if (!hasBoostRates() || !policyLock || !policySignal)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(policyLock);
    pendingSocMillic = socMillic;
    policyPendingMask |= kPolicyThermal;
    const bool kick = !policySignalQueued;
    policySignalQueued = true;
    if (kick)
        policySignal->interruptOccurred(nullptr, nullptr, 0);
    IOSimpleLockUnlockEnableInterrupt(policyLock, s);
}

void SwitchEMC::setBatteryBoostAllowed(bool allowed)
{
    if (!hasBoostRates() || !policyLock || !policySignal)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(policyLock);
    pendingBatteryBoost = allowed;
    policyPendingMask |= kPolicyBatteryBoost;
    const bool kick = !policySignalQueued;
    policySignalQueued = true;
    if (kick)
        policySignal->interruptOccurred(nullptr, nullptr, 0);
    IOSimpleLockUnlockEnableInterrupt(policyLock, s);
}

void SwitchEMC::governAsync()
{
    kickPolicy(kPolicyGovern);
}

#include "SwitchEMCHints.h"

void SwitchEMC::startActmon()
{
    switch_car_clock_disable(kActmonClock);
    switch_car_reset_assert(kActmonClock);
    switch_car_clock_enable(kActmonClock);
    IODelay(10);
    switch_car_reset_deassert(kActmonClock);
    switch_mmio_write32(regs, kGlbPeriodCtrl, SWITCH_EMC_SAMPLE_MS - 1);
    switch_mmio_write32(regs, kMcAll + kCountWeight, kMcAllCountWeight);
    __atomic_store_n(&gRaisePending, false, __ATOMIC_RELEASE);
    program();
    actmon->enable();
}

void SwitchEMC::stopActmon()
{
    __atomic_store_n(&gTopHeld, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gRaisePending, false, __ATOMIC_RELEASE);
    actmon->disable();
    switch_mmio_write32(regs, kMcAll + kCtrl, 0);
    switch_mmio_write32(regs, kMcAll + kIntrStatus, ~0u);
}

// Thread context: the work loop runs it.
void SwitchEMC::govern(bool resume)
{
    const IOReturn error = loop->runAction(&SwitchEMC::governAction, this, resume ? this : nullptr);
    if (resume && error != kIOReturnSuccess)
        os_log_error(OS_LOG_DEFAULT, "SwitchEMC: not governing after SC7 (%#x): the EMC stays at %u kHz", error,
                     khz[cur]);
}

void SwitchEMC::pause()
{
    loop->runAction(&SwitchEMC::pauseAction, this);
}

#include "SwitchEMCStats.h"

extern "C" void switch_emc_start(void)
{
    char why[128];
    // NOLINTNEXTLINE(misc-const-correctness): __atomic_store_n publishes it as gEMC, which is not const
    SwitchEMC *emc = SwitchEMC::create(why, sizeof(why));
    if (!emc) {
        IOLog("SwitchEMC: on-demand EMC off: %s\n", why);
        return;
    }
    // The boot runs at the top rate and nothing lowers it before governing starts: hints and ticks need not wake the loop.
    __atomic_store_n(&gTopHeld, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gEMC, emc, __ATOMIC_RELEASE);
    switch_idle_set_frames_started(framesStarted);
    if (emc->latencyCount()) {
        IOLog("SwitchEMC: on demand from System Boot Complete (ACTMON MC_ALL, INTID %u; BPMP DVFS latency %u us max "
              "across %u rates)\n",
              kActmonIntid, (emc->latencyMaxNs() + 999u) / 1000u, emc->latencyCount());
    } else {
        IOLog("SwitchEMC: on demand from System Boot Complete (ACTMON MC_ALL, INTID %u)\n", kActmonIntid);
    }
}

extern "C" void switch_emc_tick(uint64_t now, uint64_t busy)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->tick(now, busy);
}

extern "C" void switch_emc_retick(void)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->retick();
}

extern "C" void switch_emc_hint(unsigned int hint)
{
    SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE);
    if (!emc)
        return;
    if (hint == SWITCH_PERF_HINT_BOOT_DONE) {
        emc->governAsync();
    } else {
        emc->hint();
    }
}

// TegraGM20B and TegraHost1x, before each channel's doorbell: work for the GPU or a host1x engine, so the EMC goes to
// its top rate ahead of that work's traffic, as for a hint. One load while it is already there and held; never blocks.
extern "C" void switch_emc_gpu_submit(void)
{
    if (__atomic_load_n(&gTopHeld, __ATOMIC_RELAXED) || __atomic_load_n(&gRaisePending, __ATOMIC_RELAXED))
        return;
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->hint();
}

extern "C" void switch_emc_io_burst(void)
{
    if (__atomic_load_n(&gTopHeld, __ATOMIC_RELAXED) || __atomic_load_n(&gRaisePending, __ATOMIC_RELAXED))
        return;
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->hint();
}

extern "C" int switch_emc_display_reserve(uint64_t bytes_per_second)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE)) {
        if (bytes_per_second == __atomic_load_n(&gDisplayBytes, __ATOMIC_ACQUIRE))
            return 0;
        return emc->reserveDisplay(bytes_per_second);
    }
    uint64_t old = __atomic_load_n(&gDisplayBytes, __ATOMIC_RELAXED);
    while (old < bytes_per_second && !__atomic_compare_exchange_n(&gDisplayBytes, &old, bytes_per_second, true,
                                                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        return emc->reserveDisplay(bytes_per_second);
    unsigned khz = 0;
    const int error = tegra_bpmp_emc_get(&khz);
    return error ? error : khz >= switch_display::floorKhz(bytes_per_second) ? 0 : -28;
}

extern "C" void switch_emc_suspend(void)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->pause();
}

extern "C" void switch_emc_resume(void)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->govern(true);
}

extern "C" void switch_emc_display_power(bool on)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->setDisplayPower(on);
}

extern "C" void switch_emc_power_mode(bool lpm, bool game_mode)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->setPowerMode(lpm, game_mode);
}

extern "C" void switch_emc_thermal_update(int soc_millic)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->thermalUpdate(soc_millic);
}

extern "C" void switch_emc_set_battery_boost_allowed(bool allowed)
{
    if (SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE))
        emc->setBatteryBoostAllowed(allowed);
}

#if SWITCH_STATS_POWER
extern "C" size_t switch_emc_stats(char *line, size_t size)
{
    SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE);
    size_t written = 0;
    if (emc)
        emc->runStats(line, size, &written);
    return written;
}
#endif

#if DEVELOPMENT || DEBUG
extern "C" uint32_t switch_emc_hold_us(void)
{
    const SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE);
    return emc ? emc->holdUs() : 0u;
}

extern "C" uint32_t switch_emc_cur_khz(void)
{
    SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE);
    return emc ? emc->currentKhz() : 0u;
}
#endif

OSDefineMetaClassAndStructors(SwitchEMC, OSObject)
