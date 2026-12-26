// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchPerfGovernor.cpp itself on the host, over stand-ins for XNU: what the scheduler's context-switch callout, its
// deadline tick and the touch filter's hint cost (locks, read-modify-writes, fences, counted per call), that none of
// them may lock, and that a touch, a thermal limit and thermalmonitord's ceiling still reach the clock the owner applies
// at once, without waiting for a tick. Under TSAN (switch_perf_governor_callouts_tsan_test) every context runs on its
// own thread at once.
#include "drivers/SwitchPower/SwitchPerfGovernor.h"
#include "drivers/SwitchPower/SwitchPower.h"
#include "drivers/SwitchPower/SwitchWaitWindows.h"
#include "drivers/SwitchPower/test/switch_perf_governor_kernel_stubs.h"

#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
struct Counts {
    unsigned locks, rmws, fences;
};

thread_local Counts tCounts;
thread_local bool tCallout;
thread_local int tCpu;
std::atomic<uint64_t> gNow{1'000'000'000};
std::atomic<sched_perfcontrol_callbacks *> gCallbacks;
std::atomic<uint64_t> gDeadline;
std::atomic<unsigned> gSignals;
std::atomic<uint64_t> gEmcCpuTime;      // what the last tick handed the EMC
std::atomic<unsigned> gGpuHint;         // the last hint the GPU's idle clock took
std::atomic<uint32_t> gWaitWindows{0};  // what the owner last handed to XNU's SFI overlay
unsigned gTouchSent;

constexpr uint64_t kMs = 1'000'000;  // the stand-in timebase counts nanoseconds
constexpr uint32_t kKhz[] = {918000, 1020000, 1122000, 1224000, 1326000, 1428000, 1581000, 1683000, 1785000};
constexpr uint32_t kMv[] = {620, 640, 660, 690, 720, 760, 820, 880, 950};
constexpr unsigned kCount = sizeof(kKhz) / sizeof(kKhz[0]);
constexpr unsigned kTop = kCount - 1;

void mayNotBlock(const char *what)
{
    if (tCallout)
        throw std::runtime_error(std::string(what) + " in a callout or the touch filter");
}

template <class... Cpu> void signalOwner(void *, Cpu...)
{
    gSignals.fetch_add(1, std::memory_order_relaxed);
}

struct Callout {
    Callout()
    {
        tCallout = true;
    }

    ~Callout()
    {
        tCallout = false;
    }

    Callout(const Callout &) = delete;
    Callout &operator=(const Callout &) = delete;
};

// Runs `fn` as a callout; the lock, sleep or allocation it threw on, or "".
template <class Fn> std::string asCallout(Fn fn)
{
    const Callout callout;
    try {
        fn();
    } catch (const std::runtime_error &error) {
        return error.what();
    }
    return "";
}

void contextSwitch(uint32_t cpu, bool idle, uint64_t at)
{
    gCallbacks.load()->csw(idle ? IDLE : CONTEXT_SWITCH, cpu, at, 0, nullptr, nullptr, nullptr, nullptr);
}

void tick(uint64_t at)
{
    gCallbacks.load()->deadline_passed(at);
}

// The owner's work loop after a signal: the index switchperf decided, applied.
unsigned own()
{
    char line[960];
    const unsigned index = switchperf::take(line, sizeof(line));
    switchperf::applied(index);
    return index;
}

class SwitchPerfCallouts : public ::testing::Test {
protected:
    void SetUp() override
    {
        char why[256] = "";
        gNow += 1000 * kMs;
        ASSERT_TRUE(switchperf::start(kKhz, kMv, kCount, kTop, &signalOwner, nullptr, why, sizeof(why))) << why;
        ASSERT_NE(gCallbacks.load(), nullptr);
        switch_perf_hint(SWITCH_PERF_HINT_BOOT_DONE);
        switch_perf_cltm_ceiling(0x10000);
        switch_perf_thermal_budget_khz(0);
        switch_perf_set_low_power_mode(false);
        switch_perf_set_low_latency_audio(false);
        switchperf::limits(0, 0);
        own();
    }

    void TearDown() override
    {
        switchperf::stop();
    }

    // `windows` windows of 8 ms on every CPU, busy `percent` of each, each ended by a tick; then the owner applies.
    static void load(unsigned percent, unsigned windows)
    {
        for (unsigned w = 0; w < windows; ++w) {
            const uint64_t start = gNow.load();
            for (uint32_t cpu = 0; cpu < 4; ++cpu) {
                contextSwitch(cpu, false, start);
                contextSwitch(cpu, true, start + 8 * kMs * percent / 100);
            }
            gNow = start + 8 * kMs;
            tick(gNow);
        }
        own();
    }
};
}  // namespace

extern "C" {
void switch_gov_test_rmw(void)
{
    ++tCounts.rmws;
}

void switch_gov_test_fence(void)
{
    ++tCounts.fences;
}

IOSimpleLock *IOSimpleLockAlloc(void)
{
    return reinterpret_cast<IOSimpleLock *>(new std::mutex);
}

// The kernel locks' stand-ins lock and unlock in separate calls, which thread-safety analysis cannot pair.
__attribute__((no_thread_safety_analysis)) IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
    ++tCounts.locks;
    mayNotBlock("IOSimpleLockLockDisableInterrupt");
    reinterpret_cast<std::mutex *>(lock)->lock();
    return 0;
}

__attribute__((no_thread_safety_analysis)) void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState)
{
    reinterpret_cast<std::mutex *>(lock)->unlock();
}

IOLock *IOLockAlloc(void)
{
    return reinterpret_cast<IOLock *>(new std::mutex);
}

__attribute__((no_thread_safety_analysis)) void IOLockLock(IOLock *lock)
{
    ++tCounts.locks;
    mayNotBlock("IOLockLock");
    reinterpret_cast<std::mutex *>(lock)->lock();
}

__attribute__((no_thread_safety_analysis)) void IOLockUnlock(IOLock *lock)
{
    reinterpret_cast<std::mutex *>(lock)->unlock();
}

void IOSleep(unsigned)
{
    mayNotBlock("IOSleep");
}

void *IOMalloc(size_t size)
{
    mayNotBlock("IOMalloc");
    return ::operator new(size);
}

void IOLog(const char *, ...)
{}

void os_log(void *, const char *, ...)
{}

uint64_t mach_absolute_time(void)
{
    return gNow.load(std::memory_order_relaxed);
}

void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result)
{
    *result = nanoseconds;
}

void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result)
{
    *result = abstime;
}

int cpu_number(void)
{
    return tCpu;
}

boolean_t ml_set_interrupts_enabled(boolean_t)
{
    return FALSE;
}

void sched_perfcontrol_register_callbacks(struct sched_perfcontrol_callbacks *callbacks, unsigned long)
{
    gCallbacks.store(callbacks);
}

boolean_t sched_perfcontrol_update_callback_deadline(uint64_t deadline)
{
    return gDeadline.exchange(deadline) != 0;
}

unsigned int ml_get_cpu_count(void)
{
    return 4;
}

std::atomic<unsigned> gBootIoComplete{0};

void switch_boot_io_complete(void)
{
    gBootIoComplete.fetch_add(1, std::memory_order_relaxed);
}

void tegra_dfll_cpu_status(unsigned long *target_hz, unsigned long *measured_hz, unsigned int *vdd_mv)
{
    *target_hz = *measured_hz = 0;
    *vdd_mv = 0;
}

void tegra_gm20b_perf_hint(unsigned int hint)
{
    gGpuHint.store(hint, std::memory_order_relaxed);
}

void tegra_gm20b_idle_tick(void)
{}

std::atomic<unsigned> gEmcHint{0};

void switch_emc_hint(unsigned int hint)
{
    gEmcHint.store(hint, std::memory_order_relaxed);
}

void switch_emc_tick(uint64_t, uint64_t busy)
{
    gEmcCpuTime.store(busy, std::memory_order_relaxed);
}

void switch_emc_retick(void)
{}

void switch_emc_power_mode(bool, bool)
{}

int switch_battery_avg_ma(bool *)
{
    return INT32_MIN;
}

void switch_sfi_set_windows(uint32_t windows)
{
    mayNotBlock("switch_sfi_set_windows");
    gWaitWindows.store(windows, std::memory_order_relaxed);
}
}

TEST_F(SwitchPerfCallouts, AContextSwitchIsPlainStores)
{
    tCounts = {};
    const std::string blocked = asCallout([] {
        for (unsigned i = 0; i < 100; ++i)
            contextSwitch(1, i & 1, gNow + i * kMs);
    });
    EXPECT_EQ(blocked, "");
    EXPECT_EQ(tCounts.fences, 0u) << "fences over 100 context switches";
    EXPECT_EQ(tCounts.rmws, 0u) << "read-modify-writes over 100 context switches";
    EXPECT_EQ(tCounts.locks, 0u);
}

TEST_F(SwitchPerfCallouts, ATickTakesNoLockAndNoReadModifyWrite)
{
    load(50, 2);
    tCounts = {};
    std::string blocked;
    for (unsigned i = 0; i < 10 && blocked.empty(); ++i) {
        gNow += 8 * kMs;
        blocked = asCallout([] {
            tick(gNow);
        });
    }
    EXPECT_EQ(blocked, "");
    EXPECT_EQ(tCounts.locks, 0u) << "locks over 10 ticks";
    EXPECT_EQ(tCounts.rmws, 0u) << "read-modify-writes over 10 ticks";
    EXPECT_EQ(tCounts.fences, 20u) << "fences over 10 ticks: an acquire as each starts, a release before it re-arms";
}

TEST_F(SwitchPerfCallouts, TheTouchFilterTakesNoLockAndNoReadModifyWrite)
{
    tCounts = {};
    std::string blocked;
    for (unsigned i = 0; i < 60 && blocked.empty(); ++i) {
        gNow += 8 * kMs;
        blocked = asCallout([] {
            switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
        });
    }
    EXPECT_EQ(blocked, "");
    EXPECT_EQ(tCounts.locks, 0u) << "locks over 60 touch interrupts";
    EXPECT_EQ(tCounts.rmws, 0u) << "read-modify-writes over 60 touch interrupts";
    EXPECT_EQ(tCounts.fences, 0u) << "fences over 60 touch interrupts";
}

// A touch while the clock idles low: the owner, woken by the filter, applies the top at once, with no tick between.
TEST_F(SwitchPerfCallouts, ATouchRaisesTheClockAtOnce)
{
    load(5, 40);
    ASSERT_LT(switchperf::take(nullptr, 0), kTop) << "an idle load lowered the clock";
    own();
    const unsigned signals = gSignals.load();
    gNow += kMs;
    switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
    EXPECT_GT(gSignals.load(), signals) << "the filter woke the owner";
    EXPECT_EQ(own(), kTop);
    EXPECT_EQ(switch_perf_cpu_khz(), kKhz[kTop]);
    load(5, 10);
    EXPECT_EQ(switchperf::take(nullptr, 0), kTop) << "the touch's hold outlasts 80 ms of idle windows";
}

// A finger moving: one wake for its first interrupt, none for the rest while the clock is at the top.
TEST_F(SwitchPerfCallouts, AMovingFingerWakesTheOwnerOnce)
{
    load(5, 40);
    own();
    const unsigned signals = gSignals.load();
    for (unsigned i = 0; i < 60; ++i) {
        gNow += 8 * kMs;
        switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
        own();
    }
    EXPECT_EQ(gSignals.load() - signals, 1u);
}

// RunningBoard brings a prewarmed app to the front: no exec, but its task's role turns foreground. The owner applies the
// top at once and the GPU's idle clock takes it as a launch; another role is no launch.
TEST_F(SwitchPerfCallouts, AForegroundRoleBoostsLikeALaunch)
{
    load(5, 40);
    ASSERT_LT(switchperf::take(nullptr, 0), kTop) << "an idle load lowered the clock";
    gGpuHint = 0;
    switch_perf_role(false);
    EXPECT_LT(own(), kTop);
    EXPECT_EQ(gGpuHint.load(), 0u);
    switch_perf_role(true);
    EXPECT_EQ(own(), kTop);
    EXPECT_EQ(gGpuHint.load(), unsigned{SWITCH_PERF_HINT_LAUNCH});
}

// The tick hands the EMC its window's CPU time, summed over the CPUs: the EMC holds its top rate while the CPUs work.
TEST_F(SwitchPerfCallouts, TheEmcTickTakesTheWindowsCpuTime)
{
    load(50, 2);
    EXPECT_EQ(gEmcCpuTime.load(), 4 * 4 * kMs) << "four CPUs, each busy 4 ms of an 8 ms window";
    load(0, 1);
    EXPECT_EQ(gEmcCpuTime.load(), 0u);
}

// The DFLL's thermal cap and thermalmonitord's ceiling apply at once, from their own threads, both ways.
TEST_F(SwitchPerfCallouts, ThermalLimitsApplyAtOnce)
{
    load(100, 2);
    ASSERT_EQ(own(), kTop);
    switchperf::limits(0, kMv[4]);
    EXPECT_EQ(own(), 4u);
    switchperf::limits(0, 0);
    switch_perf_cltm_ceiling(0x8000);  // half the top clock: 892 MHz, under the lowest point
    EXPECT_EQ(own(), 0u);
    switch_perf_cltm_ceiling(0x10000);
    load(100, 1);
    EXPECT_EQ(own(), kTop);
}

// Every context at once on its own thread: four CPUs' context switches, the tick (one CPU at a time, as XNU's deadline
// cmpxchg runs it), the touch filter, the owner's work loop and thermalmonitord.
TEST_F(SwitchPerfCallouts, EveryContextAtOnce)
{
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> maxAt{gNow.load()};
    std::vector<std::thread> threads;
    for (uint32_t cpu = 0; cpu < 4; ++cpu) {
        threads.emplace_back([&stop, &maxAt, cpu] {
            tCpu = static_cast<int>(cpu);
            uint64_t at = gNow.load();
            for (unsigned i = 0; !stop.load(std::memory_order_relaxed); ++i) {
                at += 100'000 + cpu * 1000;
                contextSwitch(cpu, i & 1, at);
            }
            uint64_t seen = maxAt.load(std::memory_order_relaxed);
            while (at > seen && !maxAt.compare_exchange_weak(seen, at, std::memory_order_relaxed)) {
            }
        });
    }
    threads.emplace_back([&stop] {
        tCpu = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint64_t at = gNow.fetch_add(kMs) + kMs;
            tick(at);
        }
    });
    threads.emplace_back([&stop] {
        tCpu = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
            std::this_thread::yield();
        }
    });
    threads.emplace_back([&stop] {
        tCpu = 2;
        for (unsigned i = 0; !stop.load(std::memory_order_relaxed); ++i)
            switch_perf_cltm_ceiling(i & 1 ? 0x10000 : 0xc000);
    });
    std::atomic<unsigned> outOfRange{0};
    for (unsigned i = 0; i < 20000; ++i) {
        if (own() >= kCount)
            outOfRange.fetch_add(1);
    }
    stop.store(true);
    for (std::thread &thread : threads)
        thread.join();
    if (maxAt.load() > gNow.load())
        gNow.store(maxAt.load() + kMs);
    EXPECT_EQ(outOfRange.load(), 0u);
}

// The periodic line: the tick publishes it once per 10 s, the owner's take() makes it, with who woke the owner.
TEST_F(SwitchPerfCallouts, TheTenSecondLineCountsTheOwnersWakes)
{
    char line[960] = "";
    for (unsigned lines = 0; lines < 2;) {
        gNow += 8 * kMs;
        if (lines == 1 && line[0] == 0 && gTouchSent == 0) {
            switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
            gTouchSent = 1;
        }
        line[0] = 0;
        tick(gNow);
        switchperf::applied(switchperf::take(line, sizeof(line)));
        if (line[0])
            ++lines;
    }
    const std::string text = line;
    EXPECT_EQ(text.rfind("SwitchPerf governor: 10", 0), 0u) << text;
    EXPECT_NE(text.find("boosts touch 1 frame 0 launch 0 (0 foreground)"), std::string::npos) << text;
    EXPECT_NE(text.find("; owner wakes: tick "), std::string::npos) << text;
    EXPECT_NE(text.find(", touch 1, frame 0, launch 0"), std::string::npos) << text;
    EXPECT_NE(text.find("; sfi "), std::string::npos) << text;
}

// One utility thread spinning on one CPU while the others idle: the clock goes to the top as before (the decision is
// the CPUs' busy time summed), and the line says that one CPU alone, and utility work alone, put it there.
TEST_F(SwitchPerfCallouts, TheLineTellsOneSpinningUtilityThreadFromSharedLoad)
{
    char line[960] = "";
    perfcontrol_thread_data utility = {0, PERFCONTROL_CLASS_UTILITY};
    for (unsigned lines = 0; lines < 2;) {
        const uint64_t start = gNow.load();
        gCallbacks.load()->csw(CONTEXT_SWITCH, 0, start, 0, nullptr, &utility, nullptr, nullptr);
        for (uint32_t cpu = 1; cpu < 4; ++cpu)
            contextSwitch(cpu, true, start);
        gNow = start + 8 * kMs;
        line[0] = 0;
        tick(gNow);
        switchperf::applied(switchperf::take(line, sizeof(line)));
        if (line[0])
            ++lines;
    }
    EXPECT_EQ(own(), kTop);
    const std::string text = line;
    unsigned windows = 0;
    unsigned oneCpu = 0;
    unsigned efficiency = 0;
    ASSERT_EQ(sscanf(text.c_str() + text.find(" over "), " over %u windows", &windows), 1) << text;
    EXPECT_NE(text.find("busy by CPU: busiest mean 100%, all summed 100% of 400%, utility and background 100%"),
              std::string::npos)
        << text;
    const size_t at = text.find("top-point windows from one CPU alone ");
    ASSERT_NE(at, std::string::npos) << text;
    ASSERT_EQ(sscanf(text.c_str() + at,
                     "top-point windows from one CPU alone %u, from utility and background work "
                     "alone %u",
                     &oneCpu, &efficiency),
              2)
        << text;
    EXPECT_EQ(oneCpu, windows);
    EXPECT_EQ(efficiency, windows);
}

// The same spin on a UI thread: one CPU alone, but not utility work.
TEST_F(SwitchPerfCallouts, AUiThreadsSpinIsNotCountedAsUtilityWork)
{
    char line[960] = "";
    perfcontrol_thread_data ui = {0, PERFCONTROL_CLASS_UI};
    for (unsigned lines = 0; lines < 2;) {
        const uint64_t start = gNow.load();
        gCallbacks.load()->csw(CONTEXT_SWITCH, 0, start, 0, nullptr, &ui, nullptr, nullptr);
        for (uint32_t cpu = 1; cpu < 4; ++cpu)
            contextSwitch(cpu, true, start);
        gNow = start + 8 * kMs;
        line[0] = 0;
        tick(gNow);
        switchperf::applied(switchperf::take(line, sizeof(line)));
        if (line[0])
            ++lines;
    }
    const std::string text = line;
    EXPECT_NE(text.find("utility and background 0%"), std::string::npos) << text;
    EXPECT_NE(text.find(", from utility and background work alone 0"), std::string::npos) << text;
}

// The boot's wait window: nothing is held before SpringBoard starts, everything from its exec to System Boot Complete.
TEST(SwitchPerfBootWindow, TheShellsExecOpensTheWaitWindowAndBootDoneClosesIt)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        char why[256] = "";
        REQUIRE(switchperf::start(kKhz, kMv, kCount, kTop, &signalOwner, nullptr, why, sizeof(why)));
        switch_perf_cltm_ceiling(0x10000);
        switchperf::limits(0, 0);
        const auto busy = [](unsigned windows) {
            for (unsigned w = 0; w < windows; ++w) {
                for (uint32_t cpu = 0; cpu < 4; ++cpu)
                    contextSwitch(cpu, false, gNow);
                gNow += 8 * kMs;
                tick(gNow);
                own();
            }
        };
        busy(50);
        EXPECT_EQ(gWaitWindows.load(), 0u) << "the boot before SpringBoard";
        switch_perf_hint(SWITCH_PERF_HINT_SHELL);
        busy(2);
        EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_BOOT});
        busy(500);
        EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_BOOT});
        switch_perf_hint(SWITCH_PERF_HINT_BOOT_DONE);
        busy(70);
        EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_BOOT}) << "held through busy post-boot settle";
        busy(1880);  // past the 15 s settle cap and 0.5 s minimum hold
        EXPECT_EQ(gWaitWindows.load(), 0u) << "closed after post-boot settle cap";
        switchperf::stop();
    });

    switch_ios::test::ExpectPassesInFreshProcess([] {
        char why[256] = "";
        REQUIRE(switchperf::start(kKhz, kMv, kCount, kTop, &signalOwner, nullptr, why, sizeof(why)));
        switch_perf_cltm_ceiling(0x10000);
        switchperf::limits(0, 0);
        const auto run = [](bool idle, unsigned windows) {
            for (unsigned w = 0; w < windows; ++w) {
                for (uint32_t cpu = 0; cpu < 4; ++cpu)
                    contextSwitch(cpu, idle, gNow);
                gNow += 8 * kMs;
                tick(gNow);
                own();
            }
        };
        switch_perf_hint(SWITCH_PERF_HINT_SHELL);
        run(false, 100);
        EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_BOOT});
        switch_perf_hint(SWITCH_PERF_HINT_BOOT_DONE);
        run(true, 80);  // 0.64 s quiet after System Boot Complete
        EXPECT_EQ(gWaitWindows.load(), 0u) << "released early when cores go quiet";
        run(false, 20);
        EXPECT_EQ(gWaitWindows.load(), 0u) << "does not reopen once settled";
        switchperf::stop();
    });
}

// No System Boot Complete: the first tick past the fallback wakes the owner, which closes the boot window, though the
// clock stays at the top. Release builds have no periodic line to wake it (switch_perf_governor_release_test).
TEST(SwitchPerfBootWindow, TheFallbackWakesTheOwnerWhenTheClockStays)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        char why[256] = "";
        REQUIRE(switchperf::start(kKhz, kMv, kCount, kTop, &signalOwner, nullptr, why, sizeof(why)));
        switch_perf_cltm_ceiling(0x10000);
        switchperf::limits(0, 0);
        for (uint32_t cpu = 0; cpu < 4; ++cpu)
            contextSwitch(cpu, false, gNow);
        gNow += 8 * kMs;
        tick(gNow);
        REQUIRE(own() == kTop);
        REQUIRE(!switch_perf_boot_done());
        gEmcHint = 0;
        gBootIoComplete = 0;
        gNow = uint64_t{switchperf::kBootFallbackSeconds} * 1000 * kMs + 8 * kMs;
        const unsigned signals = gSignals.load();
        tick(gNow);
        EXPECT_GT(gSignals.load(), signals) << "the tick past the fallback woke the owner";
        EXPECT_EQ(own(), kTop);
        EXPECT_TRUE(switch_perf_boot_done());
        EXPECT_EQ(gEmcHint.load(), unsigned{SWITCH_PERF_HINT_BOOT_DONE});
        EXPECT_GT(gBootIoComplete.load(), 0u);
        switchperf::stop();
    });
}

TEST_F(SwitchPerfCallouts, GameModeThreadGroupCallbacksAreLockFree)
{
    thread_group_data tg = {42, nullptr, 0, 0x800u};
    tCounts = {};
    const std::string blocked = asCallout([&] {
        gCallbacks.load()->thread_group_flags_update(&tg);
    });
    EXPECT_EQ(blocked, "");
    EXPECT_EQ(tCounts.locks, 0u);
    EXPECT_TRUE(switch_perf_game_mode());

    tg.thread_group_flags = 0;
    EXPECT_EQ(asCallout([&] {
                  gCallbacks.load()->thread_group_flags_update(&tg);
              }),
              "");
    EXPECT_FALSE(switch_perf_game_mode());

    tg.thread_group_flags = 0x800u;
    gCallbacks.load()->thread_group_init(&tg);
    EXPECT_TRUE(switch_perf_game_mode());
    gCallbacks.load()->thread_group_deinit(&tg);
    EXPECT_FALSE(switch_perf_game_mode());
}

TEST_F(SwitchPerfCallouts, ConcurrentGameModeInsertAndRemoveNeverLosesActiveGroup)
{
    thread_group_data steady = {100, nullptr, 0, 0x800u};
    gCallbacks.load()->thread_group_init(&steady);
    ASSERT_TRUE(switch_perf_game_mode());

    std::atomic<bool> dropped{false};
    std::vector<std::thread> workers;
    for (uint64_t tid = 0; tid < 4; ++tid) {
        workers.emplace_back([tid, &dropped] {
            for (unsigned i = 0; i < 500; ++i) {
                thread_group_data tg = {200 + tid * 2 + (i & 1u), nullptr, 0, 0x800u};
                gCallbacks.load()->thread_group_flags_update(&tg);
                if (!switch_perf_game_mode())
                    dropped.store(true, std::memory_order_relaxed);
                tg.thread_group_flags = 0;
                gCallbacks.load()->thread_group_flags_update(&tg);
                if (!switch_perf_game_mode())
                    dropped.store(true, std::memory_order_relaxed);
            }
        });
    }
    for (std::thread &w : workers)
        w.join();
    EXPECT_FALSE(dropped.load());
    EXPECT_TRUE(switch_perf_game_mode());

    gCallbacks.load()->thread_group_deinit(&steady);
    EXPECT_FALSE(switch_perf_game_mode());
}

TEST_F(SwitchPerfCallouts, LowPowerModeAndThermalBudgetClampCpuCeiling)
{
    load(100, 2);
    ASSERT_EQ(own(), kTop);

    switch_perf_thermal_budget_khz(1428000u);
    EXPECT_EQ(kKhz[own()], 1428000u);

    switch_perf_set_low_power_mode(true);
    EXPECT_TRUE(switch_perf_low_power_mode());
    EXPECT_EQ(kKhz[own()], 1224000u);

    switch_perf_set_low_power_mode(false);
    EXPECT_FALSE(switch_perf_low_power_mode());
    load(100, 1);
    EXPECT_EQ(kKhz[own()], 1428000u);

    switch_perf_thermal_budget_khz(0);
    load(100, 1);
    EXPECT_EQ(own(), kTop);
}

TEST_F(SwitchPerfCallouts, LowLatencyAudioOverridesLowPowerHoldShortening)
{
    load(5, 45);
    own();
    switch_perf_set_low_power_mode(true);
    switch_perf_set_low_latency_audio(false);
    gNow += kMs;
    switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
    EXPECT_EQ(kKhz[own()], 1224000u);
    // In LPM without low-latency audio, touch hold is 300 ms + 280 ms down-hold = 580 ms: expires by 608 ms.
    load(5, 76);
    EXPECT_LT(kKhz[own()], 1224000u);

    switch_perf_set_low_latency_audio(true);
    EXPECT_TRUE(switch_perf_low_latency_audio());
    gNow += kMs;
    switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
    EXPECT_EQ(kKhz[own()], 1224000u);
    // With low-latency audio, full 600 ms touch hold (+ 280 ms down-hold) remains active at 608 ms.
    load(5, 76);
    EXPECT_EQ(kKhz[own()], 1224000u);
}

TEST_F(SwitchPerfCallouts, ATouchHoldsOnlyUnderContentionAndStopClearsIt)
{
    gWaitWindows = 0;

    // High background load with no window open holds nothing.
    load(100, 10);
    EXPECT_EQ(gWaitWindows.load(), 0u);

    // Light load with a touch holds nothing.
    switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
    load(20, 5);
    EXPECT_EQ(gWaitWindows.load(), 0u);

    // A touch plus contention holds within two 8 ms ticks (and only from the owner's take(), never a callout).
    switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
    load(100, 2);
    EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_TOUCH});

    // Holds while the touch window lasts, then releases after the boost expires.
    load(25, 30);
    EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_TOUCH});
    load(100, 55);
    EXPECT_EQ(gWaitWindows.load(), 0u);

    // Game Mode under contention holds without touches, and stop() clears it at once.
    thread_group_data tg = {77, nullptr, 0, 0x800u};
    gCallbacks.load()->thread_group_init(&tg);
    load(80, 2);
    EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_TOUCH});
    switchperf::stop();
    EXPECT_EQ(gWaitWindows.load(), 0u);
}

// A foreground role opens the launch window; an exec alone (an app extension's, a prewarmed app's) does not.
TEST_F(SwitchPerfCallouts, AForegroundRoleOpensTheLaunchWindowAndAnExecDoesNot)
{
    gWaitWindows = 0;
    switch_perf_hint(SWITCH_PERF_HINT_LAUNCH);
    load(100, 4);
    EXPECT_EQ(gWaitWindows.load(), 0u);

    switch_perf_role(true);
    load(100, 2);
    EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_LAUNCH});
    load(100, 360);  // 2.9 s of a launch on busy cores
    EXPECT_EQ(gWaitWindows.load(), unsigned{SWITCH_WAIT_LAUNCH});
    load(100, 80);  // past the 3 s bound and the minimum hold
    EXPECT_EQ(gWaitWindows.load(), 0u);

    // After System Boot Complete, SpringBoard starting again (a respring) cannot reopen the boot window.
    switch_perf_hint(SWITCH_PERF_HINT_SHELL);
    load(100, 10);
    EXPECT_EQ(gWaitWindows.load(), 0u);
}

TEST_F(SwitchPerfCallouts, TheTenSecondLineReportsSfiActiveWindowsAndTransitions)
{
    char line[960] = "";
    unsigned lines = 0;
    for (unsigned step = 0; lines < 2 && step < 3000; ++step) {
        const uint64_t start = gNow.load();
        const bool burst = (lines == 1 && step >= 1260 && step < 1280);
        if (lines == 1 && step == 1260)
            switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
        for (uint32_t cpu = 0; cpu < 4; ++cpu)
            contextSwitch(cpu, !burst, start);
        gNow = start + 8 * kMs;
        line[0] = 0;
        tick(gNow);
        switchperf::applied(switchperf::take(line, sizeof(line)));
        if (line[0])
            ++lines;
    }
    const std::string text = line;
    const size_t at = text.find("; sfi ");
    ASSERT_NE(at, std::string::npos) << text;
    unsigned active = 0, windows = 0, transitions = 0;
    ASSERT_EQ(sscanf(text.c_str() + at, "; sfi %u/%u windows (%u transitions)", &active, &windows, &transitions), 3)
        << text;
    EXPECT_GT(active, 0u);
    EXPECT_LT(active, windows);
    EXPECT_EQ(transitions, 2u);
}
