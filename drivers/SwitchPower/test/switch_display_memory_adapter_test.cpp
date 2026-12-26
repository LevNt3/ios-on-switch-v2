// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <array>
#include <cstdio>
#include <deque>
#include <stdexcept>
#include <string>
#include <vector>
#include "../../NativeMobileDisplay/SwitchDisplayMemoryEnvelope.h"
#include "../SwitchDisplayBandwidth.h"
#include "../SwitchDisplayMemoryState.h"
#include "../SwitchGpuMcLa.h"
#include "../SwitchEMCGovernor.h"
#include "../SwitchEMCMove.h"

uint64_t mach_absolute_time()
{
    return 100;
}

struct OSObject {};

using IOReturn = int;
using IOInterruptState = unsigned int;

struct IOSimpleLock {
    bool held = false;
    unsigned locks = 0;
};

IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
    if (!lock || lock->held)
        throw std::runtime_error("simple lock recursion");
    lock->held = true;
    ++lock->locks;
    return 1u;
}

void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState state)
{
    if (!lock || !lock->held || state != 1u)
        throw std::runtime_error("simple lock unlock");
    lock->held = false;
}

constexpr int kIOReturnSuccess = 0, kIOReturnError = -1;
constexpr int OS_LOG_DEFAULT = 0;

std::vector<std::string> gLines, gErrors;

template <class... T> void os_log_error(int, const char *format, T... args)
{
    char line[256];
    snprintf(line, sizeof(line), format, args...);
    gErrors.emplace_back(line);
}

template <class... T> void os_log(int, const char *format, T... args)
{
    char line[256];
    snprintf(line, sizeof(line), format, args...);
    gLines.emplace_back(line);
}

template <class... T> [[noreturn]] void panic(const char *, T...)
{
    throw std::runtime_error("clock authority");
}

struct Loop {
    unsigned actions = 0;

    template <class Function, class... Args> void runAction(Function action, OSObject *owner, Args... args)
    {
        ++actions;
        action(owner, args..., nullptr, nullptr);
    }
};

struct Registers {
    std::array<uint32_t, 1024> values{};
    unsigned writes = 0;

    struct Word {
        Registers *regs;
        unsigned index;

        operator uint32_t() const
        {
            return regs->values[index];
        }

        void operator=(uint32_t value)
        {
            regs->values[index] = value;
            ++regs->writes;
        }
    };

    Word operator[](unsigned index)
    {
        return {this, index};
    }
};

class SwitchEMC : public OSObject {
public:
    Loop object;
    Loop *loop = &object;
    Registers mcRegs;
    switch_display::MemoryState memoryState, memoryCommitted;
    switch_display_memory_head memoryPendingHeads[2] = {};
    IOSimpleLock memoryPendingLockStorage;
    IOSimpleLock *memoryPendingLock = &memoryPendingLockStorage;
    uint32_t memorySeq = 0, memoryPendingMask = 0;
    bool memorySignalQueued = false;
    bool memoryQualified = true, memoryDirty = false, memoryDirtyPublished = false, fixed = false;
    uint32_t memoryAppliedKhz = 0;
    unsigned carRate = 0;
    uint32_t khz[5] = {204000, 1331200, 1600000, 1866000, 2133000};
    unsigned count = 3, cur = 0, curPublished = 0, starts = 0, stops = 0, watermarks = 0, memorySignals = 0;
    uint64_t residency[5] = {}, since = 0, busyTotal = 0, busyMark = 0;
    unsigned moves = 0, refusals = 0;
    bool governing = false, refusalLogged = false, planRefusalLogged = false, bpmpChangeLogged = false, asleep = false,
         thermalBoostAllowed = true;
    uint64_t floorBytes() const;

    unsigned activeCount() const
    {
        return switch_emc_active_count(khz, count, thermalBoostAllowed);
    }

    unsigned topRow() const
    {
        return activeCount() - 1;
    }

    void account(uint64_t now)
    {
        residency[cur] += now - since;
        since = now;
    }

    unsigned memoryFloor(unsigned) const;
    void publishMemorySnapshot();
    IOInterruptState lockMemoryPending();
    void unlockMemoryPending(IOInterruptState);
    int applyMemoryLocked(const switch_display_memory_head &);
    void drainPendingMemory(unsigned skipHead = 2);

    void signalMemory()
    {
        EXPECT_TRUE(memoryPendingLockStorage.held) << "memorySignal must be kicked while holding memoryPendingLock";
        ++memorySignals;
    }

    void uncoveredDisplayMemory(uint32_t, const char *);

    bool displayMemoryReady() const
    {
        return memoryQualified;
    }

    bool programMemory(uint32_t, uint32_t, bool = false);

    void programGpuMc(uint32_t dramKhz, bool = false)
    {
        if (memoryQualified)
            switch_mc::programGpuMc(mcRegs, dramKhz);
    }

    void noteRate() const
    {}

    static IOReturn memoryAction(OSObject *, void *, void *, void *, void *);
    static IOReturn governAction(OSObject *, void *, void *, void *, void *);
    static IOReturn pauseAction(OSObject *, void *, void *, void *, void *);
    unsigned reconcileRate(uint32_t, bool = false);
    SwitchEMCMove moveTo(unsigned, switch_emc_reason);
    void logMove(unsigned, unsigned, unsigned, switch_emc_reason) const;
    bool logBpmpChange(unsigned, unsigned, uint32_t, uint32_t);
    int reserveMemory(const switch_display_memory_head &);
    bool useFixedRate(unsigned);
    IOReturn holdFixedRate();

    unsigned carEmcKhz() const
    {
        return carRate;
    }

    void program()
    {
        ++watermarks;
    }

    void startActmon()
    {
        ++starts;
    }

    void stopActmon()
    {
        ++stops;
    }
};

namespace {
SwitchEMC *gEMC;
uint64_t gDisplayBytes;
bool gTopHeld;
std::deque<std::pair<int, unsigned>> setResults;
std::vector<unsigned> requestedRates;
std::vector<uint64_t> activeDemandsAtSet;
int getResult;
unsigned getRate;
uint32_t bpmpLatencyAllowance;
}

int tegra_bpmp_emc_set(unsigned requested, unsigned *actual)
{
    requestedRates.push_back(requested);
    if (bpmpLatencyAllowance)
        gEMC->mcRegs.values[0x2e8 / 4] = bpmpLatencyAllowance;
    activeDemandsAtSet.push_back(gEMC->memoryState.owned[0] ? gEMC->memoryState.heads[0].peak_bytes_per_second : 0);
    if (setResults.empty()) {
        *actual = requested;
        return 0;
    }
    const auto answer = setResults.front();
    setResults.pop_front();
    *actual = answer.second;
    return answer.first;
}

int tegra_bpmp_emc_get(unsigned *actual)
{
    *actual = getRate;
    return getResult;
}

#include "../SwitchDisplayMemoryEMC.h"
#include "../SwitchEMCClock.h"
#include "../SwitchEMCFixed.h"

namespace {
using namespace switch_display;

switch_display_memory_head request(uint64_t bytes = 312000000)
{
    switch_display_memory_head head{};
    head.pixel_clock_hz = 78000000;
    head.active_width = 720;
    head.active_height = 1280;
    head.total_width = 800;
    head.total_height = 1320;
    head.peak_bytes_per_second = bytes;
    EXPECT_TRUE(memoryWindow(head.windows[0], bytes, 720, 1280, 720, 1280, false, false, false));
    return head;
}

class MemoryAdapter : public ::testing::Test {
protected:
    SwitchEMC emc;

    void SetUp() override
    {
        gEMC = &emc;
        gDisplayBytes = 312000000;
        setResults.clear();
        requestedRates.clear();
        activeDemandsAtSet.clear();
        gLines.clear();
        gErrors.clear();
        getResult = 0;
        getRate = 204000;
        bpmpLatencyAllowance = 0;
    }

    void TearDown() override
    {
        gEMC = nullptr;
    }
};

TEST_F(MemoryAdapter, RefusesUnqualifiedOrMalformedRequestsWithoutPublication)
{
    auto head = request();
    emc.memoryQualified = false;
    EXPECT_EQ(emc.reserveMemory(head), -95);
    emc.memoryQualified = true;
    head.total_width = 0;
    EXPECT_EQ(emc.reserveMemory(head), -28);
    EXPECT_FALSE(emc.memoryState.owned[0]);
    EXPECT_EQ(emc.mcRegs.writes, 0u);
    EXPECT_TRUE(requestedRates.empty());
}

TEST_F(MemoryAdapter, RaisesForNewDemandBeforePublishingIt)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_EQ(requestedRates.size(), 1u);
    EXPECT_EQ(requestedRates[0], 1331200u);
    EXPECT_EQ(activeDemandsAtSet[0], 312000000u);
    EXPECT_EQ(emc.cur, 1u);
    EXPECT_EQ(emc.memoryFloor(0), 1u);
    EXPECT_EQ(gDisplayBytes, 2000000000u);
}

TEST_F(MemoryAdapter, EachRateMoveLogsOneLine)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_EQ(gLines.size(), 1u);
    EXPECT_EQ(gLines[0], "SwitchEMC: 204000 -> 1331200 kHz, display memory asked 1331200 kHz; display floor 204000 kHz "
                         "for 312 MB/s");
}

TEST_F(MemoryAdapter, ABpmpRateChangeThatRewritesTheLatencyAllowanceIsLoggedOnce)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    bpmpLatencyAllowance = 0x80;
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_TRUE(emc.moveTo(2, SWITCH_EMC_REASON_GOVERN));
    ASSERT_EQ(requestedRates.size(), 2u);
    unsigned changes = 0;
    for (const auto &line : gLines)
        changes += line.find("SwitchEMC: the BPMP rate change asked 1331200 kHz and set 1331200 kHz; MC "
                             "LATENCY_ALLOWANCE_DC_0") == 0;
    EXPECT_EQ(changes, 1u);
    EXPECT_EQ(gLines.size(), 3u);
}

TEST_F(MemoryAdapter, ABpmpRateChangeThatSetsAnotherRateNamesBoth)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    setResults.push_back({0, 1320000});
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_FALSE(gLines.empty());
    EXPECT_EQ(gLines[0].find("SwitchEMC: the BPMP rate change asked 1331200 kHz and set 1320000 kHz;"), 0u);
}

TEST_F(MemoryAdapter, WarmIdenticalAdmissionDoesNoRegisterOrClockWork)
{
    const auto head = request();
    ASSERT_EQ(emc.reserveMemory(head), 0);
    const unsigned writes = emc.mcRegs.writes;
    const unsigned actions = emc.object.actions;
    for (unsigned i = 0; i != 100; ++i)
        ASSERT_EQ(emc.reserveMemory(head), 0);
    EXPECT_EQ(emc.mcRegs.writes, writes);
    EXPECT_EQ(emc.object.actions, actions) << "identical head plan hits lock-free fast path without runAction";
    EXPECT_TRUE(requestedRates.empty());
}

TEST_F(MemoryAdapter, RefusedClockLeavesOldDemandAndPolicy)
{
    const auto old = request();
    ASSERT_EQ(emc.reserveMemory(old), 0);
    setResults.push_back({-5, 0});
    EXPECT_EQ(emc.reserveMemory(request(2000000000)), -28);
    EXPECT_TRUE(emc.memoryState.same(old));
    EXPECT_EQ(emc.cur, 0u);
    EXPECT_EQ(emc.memoryAppliedKhz, 204000u);
    EXPECT_EQ(gDisplayBytes, 312000000u);
}

TEST_F(MemoryAdapter, RingCapacityRefusalDoesNotPublishDemand)
{
    const auto old = request();
    ASSERT_EQ(emc.reserveMemory(old), 0);
    emc.mcRegs.values[0x44c / 4] = 4095;
    const auto before = emc.mcRegs.values;
    EXPECT_EQ(emc.reserveMemory(request(400000000)), -28);
    EXPECT_TRUE(emc.memoryState.same(old));
    EXPECT_EQ(emc.mcRegs.values, before);
}

TEST_F(MemoryAdapter, UnknownSuccessfulRateIsRestoredBeforePublishingNewDemand)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    setResults.push_back({0, 1320000});
    setResults.push_back({0, 1600000});
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_EQ(requestedRates.size(), 2u);
    EXPECT_EQ(requestedRates[1], 1600000u);
    EXPECT_EQ(activeDemandsAtSet[1], 312000000u);
    EXPECT_EQ(emc.cur, 2u);
    EXPECT_EQ(emc.memoryAppliedKhz, 1600000u);
}

TEST_F(MemoryAdapter, UnknownResumeClockReconcilesBeforeActmonStarts)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    getRate = 1300000;
    EXPECT_EQ(SwitchEMC::governAction(&emc, nullptr, nullptr, nullptr, nullptr), 0);
    EXPECT_EQ(emc.cur, 2u);
    EXPECT_EQ(emc.memoryAppliedKhz, 1600000u);
    EXPECT_EQ(emc.starts, 1u);
    EXPECT_TRUE(emc.governing);
}

TEST_F(MemoryAdapter, ARateOutsideTheTableThatCarriesThePlanProgramsItThere)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    getRate = 1300000;
    setResults.push_back({0, 1310000});
    EXPECT_NO_THROW(SwitchEMC::governAction(&emc, nullptr, nullptr, nullptr, nullptr));
    EXPECT_TRUE(emc.displayMemoryReady());
    EXPECT_TRUE(emc.memoryState.owned[0]);
    EXPECT_TRUE(gErrors.empty());
    EXPECT_EQ(emc.reserveMemory(request(400000000)), 0);
    EXPECT_EQ(switch_emc_display_memory_ready(), 1);
}

// The BPMP refuses the top rate at resume: the 2 GB/s head is not covered at 204 MHz (one line), stays held, and the
// governor's next move plans by where it goes, so it reaches a rate that carries the head and programs it there.
TEST_F(MemoryAdapter, ResumeWhoseBpmpRefusesTheTopRateKeepsTheHeadAndTheNextMoveCarriesIt)
{
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    EXPECT_EQ(switch_emc_display_memory_ready(), 1);
    getRate = 204000;
    setResults.push_back({-5, 204000});
    EXPECT_NO_THROW(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr));
    ASSERT_EQ(gErrors.size(), 1u);
    EXPECT_EQ(gErrors[0],
              "SwitchEMC: display memory plan (heads 0, 2000 MB/s) does not cover 204000 kHz: the BPMP "
              "did not restore a rate in the table; programmed at the next rate or request that carries it");
    EXPECT_TRUE(emc.displayMemoryReady());
    EXPECT_TRUE(emc.memoryState.owned[0]);
    EXPECT_EQ(emc.khz[emc.cur], 1331200u);
    EXPECT_EQ(emc.memoryAppliedKhz, 1331200u);
    EXPECT_TRUE(emc.governing);
}

TEST_F(MemoryAdapter, PausedForSc7SendsNoRateChangeUntilTheResume)
{
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    ASSERT_EQ(SwitchEMC::governAction(&emc, nullptr, nullptr, nullptr, nullptr), 0);
    requestedRates.clear();
    EXPECT_EQ(SwitchEMC::pauseAction(&emc, nullptr, nullptr, nullptr, nullptr), 0);
    EXPECT_FALSE(emc.governing);
    EXPECT_EQ(emc.stops, 1u);
    EXPECT_EQ(emc.reserveMemory(request(2000000000)), kSwitchEMCAsleep);
    EXPECT_FALSE(emc.moveTo(2, SWITCH_EMC_REASON_HINT));
    EXPECT_TRUE(requestedRates.empty());
    getRate = emc.khz[emc.cur];
    EXPECT_EQ(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr), 0);
    EXPECT_TRUE(emc.governing);
    EXPECT_FALSE(requestedRates.empty());
    EXPECT_EQ(emc.reserveMemory(request(2000000000)), 0);
}

TEST_F(MemoryAdapter, FailedResumeReadDoesNotUsePreviousRow)
{
    getResult = -5;
    EXPECT_EQ(SwitchEMC::governAction(&emc, nullptr, nullptr, nullptr, nullptr), kIOReturnError);
    EXPECT_FALSE(emc.governing);
    EXPECT_EQ(emc.starts, 0u);
    EXPECT_TRUE(requestedRates.empty());
}

TEST_F(MemoryAdapter, QuiescedResumeRestoresBeforeAnInsufficientKnownRateCanReachDisplay)
{
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    requestedRates.clear();
    getRate = 204000;
    ASSERT_EQ(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr), 0);
    ASSERT_EQ(requestedRates.size(), 1u);
    EXPECT_EQ(requestedRates[0], 1600000u);
    EXPECT_EQ(emc.cur, 2u);
    EXPECT_EQ(emc.memoryAppliedKhz, 1600000u);
    EXPECT_EQ(emc.starts, 1u);
}

TEST_F(MemoryAdapter, QuiescedResumeCanRecoverAFailedRateRead)
{
    getResult = -5;
    getRate = 0;
    ASSERT_EQ(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr), 0);
    EXPECT_EQ(emc.cur, 2u);
    EXPECT_EQ(emc.starts, 1u);
}
}

TEST_F(MemoryAdapter, T210AdmitsAtTheBootChainsRateAndNeverAsksTheBpmp)
{
    ASSERT_TRUE(emc.useFixedRate(1600000));
    ASSERT_EQ(SwitchEMC::governAction(&emc, nullptr, nullptr, nullptr, nullptr), kIOReturnError);
    emc.carRate = 1600000;
    ASSERT_EQ(SwitchEMC::governAction(&emc, nullptr, nullptr, nullptr, nullptr), 0);
    EXPECT_EQ(emc.starts, 0u);
    EXPECT_TRUE(gTopHeld);
    EXPECT_EQ(emc.reserveMemory(request(2000000000)), 0);
    EXPECT_GT(emc.mcRegs.writes, 0u);
    EXPECT_EQ(emc.reserveMemory(request(20000000000ULL)), -28);
    EXPECT_TRUE(requestedRates.empty());
    EXPECT_TRUE(emc.displayMemoryReady());
}

TEST_F(MemoryAdapter, T210KeepsAdmissionAndPlansTheNextRequestAtTheRestoredRate)
{
    emc.carRate = 1600000;
    ASSERT_TRUE(emc.useFixedRate(emc.carRate));
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    emc.carRate = 204000;
    ASSERT_EQ(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr), 0);
    EXPECT_EQ(emc.khz[0], 204000u);
    EXPECT_EQ(emc.count, 1u);
    EXPECT_TRUE(requestedRates.empty());
    EXPECT_TRUE(emc.displayMemoryReady());
    EXPECT_TRUE(emc.memoryState.owned[0]);
    ASSERT_EQ(gErrors.size(), 1u);
    EXPECT_EQ(gErrors[0], "SwitchEMC: display memory plan (heads 0, 2000 MB/s) does not cover 204000 kHz: the rate "
                          "the warm boot restored; programmed at the next rate or request that carries it");
    EXPECT_EQ(emc.reserveMemory(request(2000000000)), 0);  // held already: nothing to plan
    EXPECT_EQ(emc.reserveMemory(request(2100000000)), -28);
    const unsigned writes = emc.mcRegs.writes;
    EXPECT_EQ(emc.reserveMemory(request()), 0);
    EXPECT_GT(emc.mcRegs.writes, writes);
    EXPECT_EQ(emc.memoryAppliedKhz, 204000u);
    EXPECT_TRUE(emc.displayMemoryReady());
    EXPECT_TRUE(requestedRates.empty());
}

// The display's own envelope (NativeMobileDisplay), which sends no request it already holds: the EMC keeps the head the
// envelope holds, and the envelope captured again after SC7 is planned at the restored rate, where the overlay is then
// refused as one request.
TEST_F(MemoryAdapter, T210HeldHeadMatchesTheDisplaysEnvelopeUntilItsNextRequest)
{
    emc.carRate = 1600000;
    ASSERT_TRUE(emc.useFixedRate(emc.carRate));
    const auto timing = request();
    switch_display::MemoryEnvelope display;
    const auto reserve = [this](const switch_display_memory_head *head) {
        return emc.reserveMemory(*head);
    };
    ASSERT_TRUE(display.configure(timing, 720, 1280, false));
    ASSERT_TRUE(display.applyUiAlone(reserve));
    switch_display_memory_window windows[3] = {display.uiWindow(), {}, {}};
    ASSERT_TRUE(switch_display::memoryWindow(windows[1], 2000000000, 720, 1280, 720, 1280, false, false, false));
    ASSERT_TRUE(display.armWindows(windows, 2000000000, reserve));
    emc.carRate = 204000;
    ASSERT_EQ(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr), 0);
    EXPECT_TRUE(emc.displayMemoryReady());
    EXPECT_TRUE(display.armWindows(windows, 2000000000, reserve));
    EXPECT_TRUE(emc.memoryState.same(display.reservation()));
    ASSERT_TRUE(display.configure(timing, 720, 1280, false));
    ASSERT_TRUE(display.applyUiAlone(reserve));
    EXPECT_TRUE(emc.memoryState.same(display.reservation()));
    EXPECT_EQ(emc.memoryAppliedKhz, 204000u);
    EXPECT_FALSE(display.armWindows(windows, 2000000000, reserve));
    EXPECT_TRUE(emc.displayMemoryReady());
}

TEST_F(MemoryAdapter, T210KeepsTheHeadsTheRestoredRateStillCarries)
{
    emc.carRate = 1600000;
    ASSERT_TRUE(emc.useFixedRate(emc.carRate));
    ASSERT_EQ(emc.reserveMemory(request()), 0);
    emc.carRate = 1331200;
    ASSERT_EQ(SwitchEMC::governAction(&emc, &emc, nullptr, nullptr, nullptr), 0);
    EXPECT_TRUE(emc.memoryState.owned[0]);
    EXPECT_EQ(emc.memoryAppliedKhz, 1331200u);
    EXPECT_TRUE(gErrors.empty());
}

TEST_F(MemoryAdapter, LoweringDemandTakesNonBlockingAsyncPathAndAppliesOnDrain)
{
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_EQ(emc.cur, 1u);
    emc.governing = true;
    const unsigned actionsBefore = emc.object.actions;
    const unsigned signalsBefore = emc.memorySignals;
    const unsigned watermarksBefore = emc.watermarks;

    ASSERT_EQ(emc.reserveMemory(request(312000000)), 0);
    EXPECT_EQ(emc.object.actions, actionsBefore) << "floor-lowering retire must not block on loop->runAction";
    EXPECT_EQ(emc.memorySignals, signalsBefore + 1u);

    emc.drainPendingMemory();
    EXPECT_TRUE(emc.memoryState.same(request(312000000)));
    EXPECT_EQ(gDisplayBytes, 312000000u);
    EXPECT_GT(emc.watermarks, watermarksBefore);
}

TEST_F(MemoryAdapter, SyncRaiseSupersedesPendingAsyncLower)
{
    const auto high = request(2000000000);
    ASSERT_EQ(emc.reserveMemory(high), 0);
    const unsigned actionsBefore = emc.object.actions;
    ASSERT_EQ(emc.reserveMemory(request(312000000)), 0);
    EXPECT_EQ(emc.object.actions, actionsBefore);
    EXPECT_NE(emc.memoryPendingMask, 0u);

    ASSERT_EQ(emc.reserveMemory(high), 0);
    EXPECT_EQ(emc.object.actions, actionsBefore + 1u) << "pending lower forces sync confirmation of the newer request";
    EXPECT_EQ(emc.memoryPendingMask, 0u);
    emc.drainPendingMemory();
    EXPECT_TRUE(emc.memoryState.same(high));
    EXPECT_EQ(gDisplayBytes, 2000000000u);
}

TEST_F(MemoryAdapter, ReconcilesLiveBootRateBeforeApplyingFirstDisplayMemoryPlan)
{
    emc.cur = 2u;  // stale boot index claiming 1600 MHz while hardware is still at 204 MHz
    getRate = 204000u;
    ASSERT_EQ(emc.reserveMemory(request(2000000000)), 0);
    ASSERT_EQ(requestedRates.size(), 1u);
    EXPECT_EQ(requestedRates[0], 1331200u);
    EXPECT_EQ(emc.cur, 1u);
    EXPECT_EQ(emc.memoryAppliedKhz, 1331200u);
}

TEST_F(MemoryAdapter, ReconcilesHigherLiveBootRateWithoutUnnecessaryMove)
{
    emc.cur = 0u;  // stale boot index claiming 204 MHz while hardware is already at 1600 MHz
    getRate = 1600000u;
    ASSERT_EQ(emc.reserveMemory(request(312000000)), 0);
    EXPECT_TRUE(requestedRates.empty());
    EXPECT_EQ(emc.cur, 2u);
    EXPECT_EQ(emc.memoryAppliedKhz, 1600000u);
}

TEST_F(MemoryAdapter, MultiProducerAsyncLowersSerializeSignalAndNeverLoseWakeup)
{
    auto head0High = request(1000000000);
    auto head1High = request(1000000000);
    head1High.head = 1;
    ASSERT_EQ(emc.reserveMemory(head0High), 0);
    ASSERT_EQ(emc.reserveMemory(head1High), 0);
    emc.governing = true;
    const unsigned signalsBefore = emc.memorySignals;
    const unsigned locksBefore = emc.memoryPendingLockStorage.locks;

    auto head0Low = request(312000000);
    auto head1Low = request(312000000);
    head1Low.head = 1;
    ASSERT_EQ(emc.reserveMemory(head0Low), 0);
    ASSERT_EQ(emc.reserveMemory(head1Low), 0);
    EXPECT_EQ(emc.memorySignals, signalsBefore + 1u) << "coalesced producers kick memorySignal once under spinlock";
    EXPECT_EQ(emc.memoryPendingMask, 0x3u);
    EXPECT_GT(emc.memoryPendingLockStorage.locks, locksBefore);

    emc.drainPendingMemory();
    EXPECT_TRUE(emc.memoryState.same(head0Low));
    EXPECT_TRUE(emc.memoryState.same(head1Low));
    EXPECT_FALSE(emc.memorySignalQueued);

    auto head0Lower = request(200000000);
    ASSERT_EQ(emc.reserveMemory(head0Lower), 0);
    EXPECT_EQ(emc.memorySignals, signalsBefore + 2u) << "post-drain update kicks memorySignal again";
    emc.drainPendingMemory();
    EXPECT_TRUE(emc.memoryState.same(head0Lower));
}
