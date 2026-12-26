// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "../SwitchRecorderPacing.h"

namespace {

constexpr uint64_t kPeriodUs = 16667;

struct Presents {
    SwitchRecorderPacing pacing;
    uint64_t t = 1000000;
    bool touched = true;
    std::vector<SwitchRecorderPacing::Verdict> fired;

    void frames(uint64_t periods, unsigned n, bool idle = false)
    {
        for (unsigned i = 0; i < n; ++i) {
            t += periods * kPeriodUs;
            const auto v = pacing.present(t, kPeriodUs, idle, touched);
            if (v.kind != SwitchRecorderPacing::kNone)
                fired.push_back(v);
        }
    }

    unsigned count(SwitchRecorderPacing::Kind kind) const
    {
        unsigned n = 0;
        for (const auto &v : fired)
            n += v.kind == kind;
        return n;
    }
};

TEST(SwitchRecorderPacing, Steady60HzNeverFires)
{
    Presents r;
    r.frames(1, 600);
    EXPECT_TRUE(r.fired.empty());
}

TEST(SwitchRecorderPacing, ATouchedSceneHeldAtHalfRateCapturesItselfOnce)
{
    Presents r;
    r.frames(2, 30 * 20);
    ASSERT_EQ(r.count(SwitchRecorderPacing::kSlow), 1u);
    EXPECT_EQ(r.count(SwitchRecorderPacing::kLate), 0u);
    const uint64_t value = r.fired[0].value;
    EXPECT_GE(value >> 32, SwitchRecorderPacing::kMinPresents);
    EXPECT_EQ(value >> 32, value & 0xffffffffu);
}

TEST(SwitchRecorderPacing, NothingFiresWithoutATouchAtAnyContentRate)
{
    // 30 Hz video, 24 Hz film's 3:2 cadence, and content at 20, 15, 10, 6 and 5 Hz
    for (const std::vector<uint64_t> &cadence : {std::vector<uint64_t>{2}, {3, 2}, {3}, {4}, {6}, {10}, {12}}) {
        Presents r;
        r.touched = false;
        for (unsigned i = 0; i < 300; ++i)
            r.frames(cadence[i % cadence.size()], 1);
        EXPECT_TRUE(r.fired.empty()) << cadence[0] << " periods";
    }
}

TEST(SwitchRecorderPacing, ASecondPacedWellArmsItAgain)
{
    Presents r;
    r.frames(2, 90);
    r.frames(1, 120);
    r.frames(2, 90);
    EXPECT_EQ(r.count(SwitchRecorderPacing::kSlow), 2u);
}

TEST(SwitchRecorderPacing, AStillScreenBetweenSlowStretchesDoesNotArmIt)
{
    Presents r;
    r.frames(2, 90);
    r.frames(30, 1, true);
    r.frames(2, 90);
    EXPECT_EQ(r.count(SwitchRecorderPacing::kSlow), 1u);
    EXPECT_EQ(r.count(SwitchRecorderPacing::kLate), 0u);
}

TEST(SwitchRecorderPacing, OccasionalDropsAreNotASlowScene)
{
    Presents r;
    for (unsigned i = 0; i < 40; ++i) {
        r.frames(1, 5);
        r.frames(2, 1);
    }
    EXPECT_EQ(r.count(SwitchRecorderPacing::kSlow), 0u);
}

TEST(SwitchRecorderPacing, ASixPeriodMissUnderAFingerIsLateHoweverLong)
{
    Presents r;
    r.frames(1, 10);
    r.frames(6, 1);
    ASSERT_EQ(r.count(SwitchRecorderPacing::kLate), 1u);
    EXPECT_EQ(r.fired[0].value, 6 * kPeriodUs);
    r.frames(1, 10);
    r.frames(30, 1);
    ASSERT_EQ(r.count(SwitchRecorderPacing::kLate), 2u);
    EXPECT_EQ(r.fired[1].value, 30 * kPeriodUs);
}

TEST(SwitchRecorderPacing, AScreenThatWentStillUnderAFingerIsNotLate)
{
    Presents r;
    r.frames(1, 10);
    r.frames(30, 1, true);
    r.frames(1, 10);
    EXPECT_TRUE(r.fired.empty());
}

TEST(SwitchRecorderPacing, TheSlowSecondEndsWithTheTouch)
{
    Presents r;
    r.frames(2, 20);
    r.touched = false;
    r.frames(2, 300);
    EXPECT_TRUE(r.fired.empty());
}

}  // namespace
