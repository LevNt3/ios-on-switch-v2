// XudcSettle.h: XUDC endpoint state changes (EP_RELOAD, EP_STCHG, EP_THREAD_ACTIVE, EP_STOPPED) check immediately,
// poll briefly in microseconds for normal hardware completion, and otherwise transition to non-blocking timer ticks
// up to kStateChangeMs without ever sleeping or releasing the work-loop gate.
#include "drivers/SwitchUSB/XudcSettle.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

TEST(XudcSettle, AlreadySettledSkipsClockAndPoll)
{
    unsigned reads = 0;
    unsigned clocks = 0;
    uint32_t seen = 0xdeadbeefu;
    const bool ok = xudc::trySettleFast(
        1u << 4, 0u, xudc::kFastSettleUs,
        [&] {
            ++reads;
            return 0u;
        },
        [&] {
            ++clocks;
            return uint64_t{0};
        },
        &seen);
    EXPECT_TRUE(ok);
    EXPECT_EQ(reads, 1u);
    EXPECT_EQ(clocks, 0u);
    EXPECT_EQ(seen, 0u);
}

TEST(XudcSettle, FastMicrosecondCheckSettlesSynchronously)
{
    uint64_t now = 1000000ULL;
    unsigned reads = 0;
    uint32_t seen = 0;
    const bool ok = xudc::trySettleFast(
        1u << 2, 1u << 2, xudc::kFastSettleUs,
        [&] {
            ++reads;
            return now >= 1005000ULL ? (1u << 2) : 0u;
        },
        [&] {
            now += 1000ULL;
            return now;
        },
        &seen);
    EXPECT_TRUE(ok);
    EXPECT_GT(reads, 1u);
    EXPECT_EQ(seen, 1u << 2);
}

TEST(XudcSettle, SlowTransitionDefersToTimerTicksAndCompletesEarly)
{
    uint64_t now = 0;
    uint32_t reg = 1u << 3;
    xudc::SettleWait wait = {};
    wait.mask = 1u << 3;
    wait.value = 0u;
    wait.active = true;

    const auto read = [&] {
        return reg;
    };
    const auto clock = [&] {
        now += 10000ULL;
        return now;
    };

    uint32_t seen = 0;
    EXPECT_EQ(xudc::pollSettleWait(wait, true, read, clock, &seen), xudc::SettleStatus::Pending);
    EXPECT_TRUE(wait.active);
    EXPECT_EQ(wait.ticksLeft, xudc::kSettleMaxTicks);
    EXPECT_EQ(seen, 1u << 3);

    // First timer tick: still busy.
    EXPECT_EQ(xudc::pollSettleWait(wait, false, read, clock, &seen), xudc::SettleStatus::Pending);
    EXPECT_TRUE(wait.active);
    EXPECT_EQ(wait.ticksLeft, xudc::kSettleMaxTicks - 1u);

    // Hardware completes before tick 2.
    reg = 0u;
    EXPECT_EQ(xudc::pollSettleWait(wait, false, read, clock, &seen), xudc::SettleStatus::Done);
    EXPECT_FALSE(wait.active);
    EXPECT_EQ(seen, 0u);
}

TEST(XudcSettle, TimeoutAfterMaxTicksReportsLastObservedBits)
{
    uint64_t now = 0;
    xudc::SettleWait wait = {};
    wait.mask = 0x3u << 4;
    wait.value = 0u;
    wait.active = true;

    const auto read = [] {
        return 0x2u << 4;
    };
    const auto clock = [&] {
        now += 10000ULL;
        return now;
    };

    uint32_t seen = 0;
    ASSERT_EQ(xudc::pollSettleWait(wait, true, read, clock, &seen), xudc::SettleStatus::Pending);
    for (unsigned tick = 1; tick < xudc::kSettleMaxTicks; ++tick)
        EXPECT_EQ(xudc::pollSettleWait(wait, false, read, clock, &seen), xudc::SettleStatus::Pending);
    EXPECT_EQ(xudc::pollSettleWait(wait, false, read, clock, &seen), xudc::SettleStatus::TimedOut);
    EXPECT_FALSE(wait.active);
    EXPECT_EQ(seen, 0x2u << 4);
}

TEST(XudcSettle, MultiStepChainedWaitCountsFullWindowOnTimerPath)
{
    xudc::SettleWait wait = {};
    wait.mask = 1u << 5;
    wait.value = 1u << 5;
    wait.ticksLeft = static_cast<uint8_t>(xudc::kSettleMaxTicks + 1u);
    wait.active = true;

    const auto read = [] {
        return 0u;
    };
    const auto clock = [] {
        return uint64_t{0};
    };

    // Immediate non-blocking check + 4 intermediate ticks remain Pending; 5th tick (1 ms) times out.
    for (unsigned check = 0; check < xudc::kSettleMaxTicks; ++check)
        EXPECT_EQ(xudc::pollSettleWait(wait, false, read, clock), xudc::SettleStatus::Pending);
    EXPECT_EQ(xudc::pollSettleWait(wait, false, read, clock), xudc::SettleStatus::TimedOut);
    EXPECT_FALSE(wait.active);
}

}  // namespace
