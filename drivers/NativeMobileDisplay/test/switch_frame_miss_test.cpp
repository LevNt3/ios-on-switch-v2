// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "../SwitchFrameMiss.h"

namespace {

constexpr uint64_t kPeriodUs = 16667;
constexpr uint64_t kGapUs = 250000;

// Hints over presents `frameCounts` refresh periods apart, a touch held for the first `touchedFrames` of them.
unsigned countHints(const std::vector<uint64_t> &frameCounts, size_t touchedFrames = 0)
{
    SwitchFrameMiss miss;
    uint64_t t = 1000000;
    unsigned hints = 0;
    EXPECT_FALSE(miss.present(t, kPeriodUs, kGapUs, touchedFrames != 0));
    for (size_t i = 0; i < frameCounts.size(); ++i) {
        t += frameCounts[i] * kPeriodUs;
        if (miss.present(t, kPeriodUs, kGapUs, i < touchedFrames))
            ++hints;
    }
    return hints;
}

// Ten seconds of content at `hz` on the 60 Hz panel, each present at the first frame end after its own time.
std::vector<uint64_t> cadence(unsigned hz)
{
    std::vector<uint64_t> seq;
    uint64_t shown = 0;
    for (unsigned n = 1; n <= hz * 10; ++n) {
        const uint64_t at = (uint64_t(n) * 60 + hz - 1) / hz;
        seq.push_back(at - shown);
        shown = at;
    }
    return seq;
}

TEST(SwitchFrameMiss, Steady60HzNeverFires)
{
    EXPECT_EQ(countHints(std::vector<uint64_t>(120, 1)), 0u);
    EXPECT_EQ(countHints(std::vector<uint64_t>(120, 1), 120), 0u);
}

TEST(SwitchFrameMiss, SingleDropFiresOnce)
{
    EXPECT_EQ(countHints({1, 1, 2, 1, 1, 1}), 1u);
    EXPECT_EQ(countHints({1, 1, 3, 1, 1, 1}), 1u);
}

TEST(SwitchFrameMiss, NoUntouchedCadenceFires)
{
    for (unsigned hz : {30u, 25u, 24u, 20u, 15u, 12u, 10u, 5u})
        EXPECT_EQ(countHints(cadence(hz)), 0u) << hz << " Hz";
}

TEST(SwitchFrameMiss, ABreakFromFullRateIntoAnyCadenceFiresOnce)
{
    for (unsigned hz : {30u, 25u, 24u, 20u, 15u, 12u, 10u, 5u}) {
        std::vector<uint64_t> seq(10, 1);
        const std::vector<uint64_t> slow = cadence(hz);
        seq.insert(seq.end(), slow.begin(), slow.end());
        EXPECT_EQ(countHints(seq), 1u) << hz << " Hz";
    }
}

TEST(SwitchFrameMiss, ATouchedScrollHeldAtHalfRateRearms)
{
    // 4 s at two periods a present: one hint at once, then one each kRearmUs (13 presents, 433 ms).
    const unsigned hints = countHints(std::vector<uint64_t>(120, 2), 120);
    EXPECT_GE(hints, 9u);
    EXPECT_LE(hints, 10u);
}

TEST(SwitchFrameMiss, ATouchedIrregularScrollRearms)
{
    std::vector<uint64_t> seq = {1, 1};
    const uint64_t pattern[] = {3, 2, 3, 3, 2, 2, 3};
    for (int i = 0; i < 9; ++i)
        seq.insert(seq.end(), std::begin(pattern), std::end(pattern));
    const unsigned hints = countHints(seq, seq.size());
    EXPECT_GE(hints, 5u);
    EXPECT_LE(hints, 8u);
}

TEST(SwitchFrameMiss, TheRearmEndsWithTheTouch)
{
    // Half rate throughout, the touch's motion over after the first second: no hint after it.
    const std::vector<uint64_t> seq(240, 2);
    EXPECT_EQ(countHints(seq, 30), countHints(std::vector<uint64_t>(30, 2), 30));
}

TEST(SwitchFrameMiss, AStillScreenIsNotAMiss)
{
    SwitchFrameMiss miss;
    uint64_t t = 1000000;
    EXPECT_FALSE(miss.present(t, kPeriodUs, kGapUs, true));
    t += kGapUs + kPeriodUs;
    EXPECT_FALSE(miss.present(t, kPeriodUs, kGapUs, true));
    t += 2 * kPeriodUs;
    EXPECT_TRUE(miss.present(t, kPeriodUs, kGapUs, true));
    t += kGapUs;
    EXPECT_FALSE(miss.present(t, kPeriodUs, kGapUs, true));
}

}  // namespace
