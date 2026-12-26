// <switch/sched_clutch_ageout.h>: pending ageout without 0/0 or cpu_blocked==0 lockup, uint8 interval clamping,
// and non-dispatch runq removals preserving scbg_pending_data.scct_timestamp in both XNU trees.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "kernel/tests/test_text.h"

#include <switch/sched_clutch_ageout.h>

using switch_ios::test::ReadRunfile;
using testing::HasSubstr;
using testing::Not;

namespace {

constexpr uint64_t kThreshold = 9600000;
constexpr uint64_t kRatio = 10;
constexpr uint64_t kMinWindow = kThreshold / kRatio;
constexpr uint8_t kInteractivePri = 8;

TEST(SwitchSchedClutchAgeout, ZeroPendingIntervalsLeavesCountersUntouchedWithoutDivByZero)
{
    uint64_t used = 372479;
    uint64_t blocked = 0;
    switch_sched_clutch_pending_adjust(&used, &blocked, 0, kInteractivePri, 0, kMinWindow);
    EXPECT_EQ(used, 372479u);
    EXPECT_EQ(blocked, 0u);
}

TEST(SwitchSchedClutchAgeout, RecoversScoreStepByStepFromDecayedZeroBlocked)
{
    uint64_t used = 6501119;
    uint64_t blocked = 0;
    uint8_t score = 0;
    for (uint8_t expected = 1; expected <= 16; expected++) {
        switch_sched_clutch_pending_adjust(&used, &blocked, 1, kInteractivePri, score, kMinWindow);
        score = switch_sched_clutch_score(used, blocked, kInteractivePri, score);
        EXPECT_EQ(score, expected);
        EXPECT_GE(used + blocked, kMinWindow);
    }
    switch_sched_clutch_pending_adjust(&used, &blocked, 5, kInteractivePri, score, kMinWindow);
    EXPECT_EQ(switch_sched_clutch_score(used, blocked, kInteractivePri, score), 16u);
}

TEST(SwitchSchedClutchAgeout, RecoversFromZeroZeroCachedZeroState)
{
    uint64_t used = 0;
    uint64_t blocked = 0;
    switch_sched_clutch_pending_adjust(&used, &blocked, 1, kInteractivePri, 0, kMinWindow);
    EXPECT_EQ(used + blocked, kMinWindow);
    EXPECT_EQ(switch_sched_clutch_score(used, blocked, kInteractivePri, 0), 1u);
}

TEST(SwitchSchedClutchAgeout, DoesNotCollapseWindowAfterMicroBlockedAgeout)
{
    uint64_t used = 960000;
    uint64_t blocked = 9;
    switch_sched_clutch_pending_adjust(&used, &blocked, 16, kInteractivePri, 0, kMinWindow);
    EXPECT_EQ(switch_sched_clutch_score(used, blocked, kInteractivePri, 0), 16u);
    EXPECT_GE(blocked, kMinWindow);
    /* One 6 ms quantum (115200 ticks at 19.2 MHz) should reduce score gradually, not drop it to 0. */
    used += 115200;
    EXPECT_GE(switch_sched_clutch_score(used, blocked, kInteractivePri, 16), 14u);
}

TEST(SwitchSchedClutchAgeout, HandlesLargeTotalsAndZeroInteractivePri)
{
    uint64_t used = UINT64_MAX - 10;
    uint64_t blocked = 100;
    switch_sched_clutch_pending_adjust(&used, &blocked, 4, kInteractivePri, 0, kMinWindow);
    EXPECT_EQ(switch_sched_clutch_score(used, blocked, kInteractivePri, 0), 4u);

    uint64_t u2 = 500000;
    uint64_t b2 = 0;
    switch_sched_clutch_pending_adjust(&u2, &b2, 3, 0, 0, kMinWindow);
    EXPECT_EQ(u2, 500000u);
    EXPECT_EQ(b2, 0u);
}

TEST(SwitchSchedClutchAgeout, ClampsPendingIntervalsWithoutUint8Wrap)
{
    EXPECT_EQ(switch_sched_clutch_pending_intervals(100, 0), 0u);
    EXPECT_EQ(switch_sched_clutch_pending_intervals(99, 100), 0u);
    EXPECT_EQ(switch_sched_clutch_pending_intervals(100, 100), 1u);
    EXPECT_EQ(switch_sched_clutch_pending_intervals(256ull * 141000ull, 141000ull), 255u);
    EXPECT_EQ(switch_sched_clutch_pending_intervals(UINT64_MAX, 1000ull), 255u);
}

TEST(SwitchSchedClutchAgeout, BothTreesWireAgeoutAndNonDispatchRemoval)
{
    for (const char *path : {SCHED_CLUTCH_10063, SCHED_CLUTCH_12377}) {
        const std::string s = ReadRunfile(path);
        EXPECT_THAT(s, HasSubstr("#include <switch/sched_clutch_ageout.h>")) << path;
        EXPECT_THAT(s, HasSubstr("switch_sched_clutch_pending_adjust(")) << path;
        EXPECT_THAT(s, HasSubstr("switch_sched_clutch_pending_intervals(")) << path;
        EXPECT_THAT(s, Not(HasSubstr("sched_clutch_bucket_group_cpu_pending_adjust("))) << path;
        EXPECT_THAT(s, HasSubstr("else if (advance_pending_ts)")) << path;

        const size_t qrem = s.find("sched_clutch_processor_queue_remove(\n");
        ASSERT_NE(qrem, std::string::npos) << path;
        const size_t qrem_end = s.find("\n}\n", qrem);
        ASSERT_NE(qrem_end, std::string::npos) << path;
        const std::string qrem_body = s.substr(qrem, qrem_end - qrem);
        EXPECT_THAT(qrem_body, HasSubstr("SCHED_CLUTCH_BUCKET_OPTIONS_NONE, false)")) << path;
    }
}

}  // namespace
