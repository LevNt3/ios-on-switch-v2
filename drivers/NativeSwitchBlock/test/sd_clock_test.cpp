// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "../SwitchSdClock.h"

namespace {

TEST(SwitchSdClockTest, Pllc4FrequenciesWithinHardwareAndSpecLimits)
{
    EXPECT_EQ(switchSdPllc4VcoKHz(kSwitchSdPllc4Config200), 998400u);
    EXPECT_EQ(switchSdPllc4Out2KHz(kSwitchSdPllc4Config200), 199680u);
    EXPECT_EQ(switchSdPllc4Ddr200KHz(kSwitchSdPllc4Config200), 199680u);

    EXPECT_EQ(switchSdPllc4VcoKHz(kSwitchSdPllc4Config208), 1036800u);
    EXPECT_EQ(switchSdPllc4Out2KHz(kSwitchSdPllc4Config208), 207360u);
    EXPECT_EQ(switchSdPllc4Ddr200KHz(kSwitchSdPllc4Config208), 207360u);

    EXPECT_GE(switchSdPllc4VcoKHz(kSwitchSdPllc4Config208), kSwitchSdPllc4VcoMinKHz);
    EXPECT_LE(switchSdPllc4VcoKHz(kSwitchSdPllc4Config208), kSwitchSdPllc4VcoMaxKHz);
    EXPECT_LE(switchSdPllc4Out2KHz(kSwitchSdPllc4Config208), kSwitchSdSpecMaxKHz);
    EXPECT_LE(switchSdPllc4Ddr200KHz(kSwitchSdPllc4Config208), kSwitchSdSpecMaxKHz);

    // N=109 would exceed the 208 MHz SD specification ceiling.
    EXPECT_GT(switchSdPllc4Out2KHz((109u << 8) | kSwitchSdPllc4DivM), kSwitchSdSpecMaxKHz);
}

TEST(SwitchSdClockTest, SpeedLadderMonotonicallyDescendsAndRecognizesConfigs)
{
    ASSERT_EQ(kSwitchSdSpeedCount, 5u);
    EXPECT_EQ(kSwitchSdSpeeds[0].kHz, 207360u);
    EXPECT_EQ(kSwitchSdSpeeds[0].pllc4Config, kSwitchSdPllc4Config208);
    EXPECT_EQ(kSwitchSdSpeeds[1].kHz, 199680u);
    EXPECT_EQ(kSwitchSdSpeeds[1].pllc4Config, kSwitchSdPllc4Config200);
    EXPECT_EQ(kSwitchSdSpeeds[2].kHz, 163200u);
    EXPECT_EQ(kSwitchSdSpeeds[2].pllc4Config, 0u);
    EXPECT_EQ(kSwitchSdSpeeds[3].kHz, 99840u);
    EXPECT_EQ(kSwitchSdSpeeds[4].kHz, 49920u);

    for (unsigned i = 1; i < kSwitchSdSpeedCount; ++i) {
        EXPECT_LT(kSwitchSdSpeeds[i].kHz, kSwitchSdSpeeds[i - 1].kHz);
    }

    EXPECT_TRUE(switchSdPllc4ConfigRecognized(kSwitchSdPllc4Config200));
    EXPECT_TRUE(switchSdPllc4ConfigRecognized(kSwitchSdPllc4Config208));
    EXPECT_FALSE(switchSdPllc4ConfigRecognized((100u << 8) | 4u));
    EXPECT_EQ(switchSdTargetPllc4Config(true), kSwitchSdPllc4Config208);
    EXPECT_EQ(switchSdTargetPllc4Config(false), kSwitchSdPllc4Config200);
}

}  // namespace
