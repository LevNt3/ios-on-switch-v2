// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "drivers/SwitchPower/SwitchPmicSleep.h"

namespace {
using namespace switch_pmic_sleep;

TEST(SwitchPmicSleep, RegisterMapsMatchHardware)
{
    EXPECT_EQ(kMax77620SdCfgRegs[0], 0x1du);
    EXPECT_EQ(kMax77620SdCfgRegs[1], 0x1eu);
    EXPECT_EQ(kMax77620SdCfgRegs[2], 0x1fu);
    EXPECT_EQ(kMax77620SdCfgRegs[3], 0x20u);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[0], 0x1eu);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[1], 0x1fu);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[2], 0x20u);
    EXPECT_EQ(kMax77620SleepSdCfgRegs[kMax77620SleepSd2Index], kMax77620Sd2Cfg);
    EXPECT_EQ(kMax77620Sd2Cfg, 0x1fu);
    EXPECT_EQ(kMax77620SdFpwmMask, 0x04u);
    EXPECT_EQ(kMax77620SdPowerModeMask, 0x30u);
    EXPECT_EQ(kMax77620LdoPowerModeMask, 0xc0u);
    EXPECT_EQ(kMax77620Ldo7Cfg, 0x31u);
    EXPECT_EQ(kMax77620Ldo8Cfg, 0x33u);

    EXPECT_EQ(kMax77620FpsSdRegs[0], 0x4fu);
    EXPECT_EQ(kMax77620FpsSdRegs[2], kMax77620FpsSd2Reg);
    EXPECT_EQ(kMax77620FpsSd2Reg, 0x51u);
    EXPECT_EQ(kMax77620FpsSdRegs[3], 0x52u);
    EXPECT_EQ(kMax77620FpsLdoRegs[0], 0x46u);
    EXPECT_EQ(kMax77620FpsLdoRegs[8], 0x4eu);
    EXPECT_EQ(kMax77620FpsGpioRegs[0], 0x54u);
    EXPECT_EQ(kMax77620FpsGpioRegs[2], 0x56u);
    EXPECT_EQ(kMax77620GpioCfgRegs[0], 0x36u);
    EXPECT_EQ(kMax77620GpioCfgRegs[7], 0x3du);
    EXPECT_EQ(kMax77620AmeGpioReg, 0x40u);
    EXPECT_EQ(kMax77620Cnfg1_32kReg, 0x03u);

    EXPECT_EQ(kMax77812Phase211, 0x33u);
    EXPECT_EQ(kMax77812CfgRegs[0], 0x2fu);
    EXPECT_EQ(kMax77812CfgRegs[2], kMax77812M3Cfg);
    EXPECT_EQ(kMax77812M3Cfg, 0x31u);
    EXPECT_EQ(kMax77812CfgRegs[3], 0x32u);
    EXPECT_EQ(kMax77812FpwmMask, 0x08u);
}

TEST(SwitchPmicSleep, ClearMaskPreservesOtherBitsAndNoOpsWhenClear)
{
    uint8_t next = 0xffu;
    EXPECT_FALSE(clearMaskIfSet(0x78u, kMax77620SdFpwmMask, &next));
    EXPECT_EQ(next, 0xffu);

    EXPECT_TRUE(clearMaskIfSet(0xfdu, kMax77620SdFpwmMask, &next));
    EXPECT_EQ(next, 0xf9u);

    EXPECT_FALSE(clearMaskIfSet(0xf7u, kMax77812FpwmMask, &next));
    EXPECT_TRUE(clearMaskIfSet(0xffu, kMax77812FpwmMask, &next));
    EXPECT_EQ(next, 0xf7u);
}

TEST(SwitchPmicSleep, RestoreRequiresValidSavedBit)
{
    EXPECT_FALSE(shouldRestoreMask(false, 0xffu, kMax77620SdFpwmMask));
    EXPECT_FALSE(shouldRestoreMask(true, 0xfbu, kMax77620SdFpwmMask));
    EXPECT_TRUE(shouldRestoreMask(true, 0x04u, kMax77620SdFpwmMask));

    EXPECT_FALSE(shouldRestoreMask(false, 0xffu, kMax77812FpwmMask));
    EXPECT_FALSE(shouldRestoreMask(true, 0xf7u, kMax77812FpwmMask));
    EXPECT_TRUE(shouldRestoreMask(true, 0x08u, kMax77812FpwmMask));
}

TEST(SwitchPmicSleep, Sd2PowerOffRequiresAllDownstreamLdosOffAndNoFps)
{
    EXPECT_TRUE(sd2CanPowerOff(true, true, 0x04u, 0x04u, 0xc0u));
    EXPECT_FALSE(sd2CanPowerOff(false, true, 0x04u, 0x04u, 0xc0u));
    EXPECT_FALSE(sd2CanPowerOff(true, false, 0x04u, 0x04u, 0xc0u));
    EXPECT_FALSE(sd2CanPowerOff(true, true, 0xc4u, 0x04u, 0xc0u));
    EXPECT_FALSE(sd2CanPowerOff(true, true, 0x04u, 0x44u, 0xc0u));
    EXPECT_FALSE(sd2CanPowerOff(true, true, 0x04u, 0x04u, 0x4fu));
    EXPECT_FALSE(sd2CanPowerOff(true, true, 0x04u, 0x04u, 0x00u));

    EXPECT_EQ(sdSleepClearMask(0x1eu, true), kMax77620SdFpwmMask);
    EXPECT_EQ(sdSleepClearMask(0x20u, true), kMax77620SdFpwmMask);
    EXPECT_EQ(sdSleepClearMask(kMax77620Sd2Cfg, false), kMax77620SdFpwmMask);
    EXPECT_EQ(sdSleepClearMask(kMax77620Sd2Cfg, true), kMax77620SdFpwmMask | kMax77620SdPowerModeMask);

    uint8_t next = 0xffu;
    EXPECT_TRUE(clearMaskIfSet(0x71u, sdSleepClearMask(kMax77620Sd2Cfg, true), &next));
    EXPECT_EQ(next, 0x41u);

    EXPECT_TRUE(sd2NeedsEarlyRestore(true, 0x71u, true));
    EXPECT_FALSE(sd2NeedsEarlyRestore(false, 0x71u, true));
    EXPECT_FALSE(sd2NeedsEarlyRestore(true, 0x71u, false));
    EXPECT_FALSE(sd2NeedsEarlyRestore(true, 0x41u, true));
}

TEST(SwitchPmicSleep, HardPowerOffTimerRaisesMrtTo12sWithoutTriggeringReset)
{
    EXPECT_EQ(kMax77620OnOffCnfg1MrtMask, 0x38u);
    EXPECT_EQ(kMax77620OnOffCnfg1Mrt12s, 0x38u);
    EXPECT_EQ(withHardPowerOff12s(0x58u), 0x78u);  // hekate's RSVD | (3 << 3) -> RSVD | (7 << 3)
    EXPECT_EQ(withHardPowerOff12s(0x78u), 0x78u);
    EXPECT_EQ(withHardPowerOff12s(0x5cu), 0x7cu);  // preserves SLPEN
    EXPECT_EQ(withHardPowerOff12s(0xc2u), 0x78u);  // never leaves SFT_RST or PWR_OFF set
}
}  // namespace
