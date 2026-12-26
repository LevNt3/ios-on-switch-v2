// SPDX-License-Identifier: MIT
#include "../recent_peak.h"

#include <gtest/gtest.h>

namespace {

// What a take reads and what every completion's note writes are on separate cache lines
static_assert(alignof(gm20b::RecentPeak<4>) >= 64 && sizeof(gm20b::RecentPeak<4>) >= 128);

TEST(RecentPeak, ABurstRaisesItAtOnce)
{
    gm20b::RecentPeak<4> peak(64);
    EXPECT_EQ(peak.current(), 64u);
    peak.note(32);
    EXPECT_EQ(peak.current(), 64u) << "never below the floor";
    peak.note(192);
    EXPECT_EQ(peak.current(), 192u);
}

TEST(RecentPeak, ItFallsAWindowAfterTheBurstEnds)
{
    gm20b::RecentPeak<4> peak(64);
    peak.note(192);
    for (int i = 0; i < 3; i++)
        peak.note(128);
    EXPECT_EQ(peak.current(), 192u) << "the burst's window is the last one";
    for (int i = 0; i < 4; i++)
        peak.note(128);
    EXPECT_EQ(peak.current(), 128u) << "a whole window without the burst";
    peak.reset();
    EXPECT_EQ(peak.current(), 64u);
}

}  // namespace
