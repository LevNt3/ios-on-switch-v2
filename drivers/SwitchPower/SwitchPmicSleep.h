// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_PMIC_SLEEP_H
#define SWITCH_PMIC_SLEEP_H

#include <stddef.h>
#include <stdint.h>

namespace switch_pmic_sleep {

// MAX77620 SDx_CFG (0x1D..0x20): bits 5:4 are SD_POWER_MODE, bit 2 is FPWM (Linux max77620.h).
// SD0 (VDD_CORE) turns off on FPS1 during SC7; SD1 (VDD_DDR) and SD3 (VDD_1V8) stay live; SD2 (1.325 V
// pre-regulator for LDO0/1/7/8) can power off in SC7 once those LDOs are off and FPS_SD2 is unbound.
constexpr uint8_t kMax77620SdCfgRegs[4] = {0x1d, 0x1e, 0x1f, 0x20};
constexpr uint8_t kMax77620SleepSdCfgRegs[3] = {0x1e, 0x1f, 0x20};
constexpr uint8_t kMax77620Sd2Cfg = 0x1f;
constexpr size_t kMax77620SleepSd2Index = 1;
constexpr uint8_t kMax77620SdFpwmMask = 1u << 2;
constexpr uint8_t kMax77620SdPowerModeMask = 3u << 4;
constexpr uint8_t kMax77620LdoPowerModeMask = 3u << 6;
constexpr uint8_t kMax77620Ldo7Cfg = 0x31;
constexpr uint8_t kMax77620Ldo8Cfg = 0x33;

constexpr uint8_t kMax77620FpsSdRegs[4] = {0x4f, 0x50, 0x51, 0x52};
constexpr uint8_t kMax77620FpsSd2Reg = 0x51;
constexpr uint8_t kMax77620FpsSrcMask = 3u << 6;
constexpr uint8_t kMax77620FpsSrcNone = 3u << 6;
constexpr uint8_t kMax77620FpsLdoRegs[9] = {0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e};
constexpr uint8_t kMax77620FpsGpioRegs[3] = {0x54, 0x55, 0x56};
constexpr uint8_t kMax77620GpioCfgRegs[8] = {0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d};
constexpr uint8_t kMax77620AmeGpioReg = 0x40;
constexpr uint8_t kMax77620Cnfg1_32kReg = 0x03;

// MAX77620 ONOFFCNFG1 (0x41): MRT[2:0] (bits 5:3) sets EN0 manual hard-reset hold time (3 = 5 s, 7 = 12 s max).
constexpr uint8_t kMax77620OnOffCnfg1SftRst = 1u << 7;
constexpr uint8_t kMax77620OnOffCnfg1PwrOff = 1u << 1;
constexpr uint8_t kMax77620OnOffCnfg1MrtMask = 7u << 3;
constexpr uint8_t kMax77620OnOffCnfg1Mrt12s = 7u << 3;

constexpr uint8_t withHardPowerOff12s(uint8_t onOffCnfg1)
{
    return static_cast<uint8_t>((onOffCnfg1 & ~(static_cast<unsigned>(kMax77620OnOffCnfg1SftRst) |
                                                kMax77620OnOffCnfg1PwrOff | kMax77620OnOffCnfg1MrtMask)) |
                                kMax77620OnOffCnfg1Mrt12s);
}

// MAX77812 (0x33, phase 2+1+1): M3 is vddio-ddr (0.60 V, held on by MAX77620 GPIO2 during SC7).
// Mx_CFG (0x2F..0x32): bit 3 is Mx_FPWM (bit 2 is Mx_FSREN; bits 6:4 are Mx_ILIM).
constexpr uint8_t kMax77812Phase211 = 0x33;
constexpr uint8_t kMax77812CfgRegs[4] = {0x2f, 0x30, 0x31, 0x32};
constexpr uint8_t kMax77812M3Cfg = 0x31;
constexpr uint8_t kMax77812FpwmMask = 1u << 3;

constexpr uint8_t kMax77801Config1 = 0x02;
constexpr uint8_t kMax77801FpwmMask = 1u << 0;

constexpr bool clearMaskIfSet(uint8_t value, uint8_t mask, uint8_t *next)
{
    if ((value & mask) == 0u)
        return false;
    if (next)
        *next = static_cast<uint8_t>(value & ~static_cast<unsigned>(mask));
    return true;
}

constexpr bool shouldRestoreMask(bool valid, uint8_t saved, uint8_t mask)
{
    return valid && (saved & mask) != 0u;
}

constexpr bool sd2CanPowerOff(bool ldo0Off, bool ldo1Off, uint8_t ldo7Cfg, uint8_t ldo8Cfg, uint8_t fpsSd2)
{
    return ldo0Off && ldo1Off && (ldo7Cfg & kMax77620LdoPowerModeMask) == 0u &&
           (ldo8Cfg & kMax77620LdoPowerModeMask) == 0u && (fpsSd2 & kMax77620FpsSrcMask) == kMax77620FpsSrcNone;
}

// SD1 (VDD_DDR) and SD3 (VDD_1V8) can only drop FPWM in SC7, never their power-mode bits.
constexpr uint8_t sdSleepClearMask(uint8_t reg, bool canPowerOffSd2)
{
    if (reg == kMax77620Sd2Cfg && canPowerOffSd2)
        return static_cast<uint8_t>(kMax77620SdFpwmMask | kMax77620SdPowerModeMask);
    return kMax77620SdFpwmMask;
}

constexpr bool sd2NeedsEarlyRestore(bool valid, uint8_t savedSd2Cfg, bool poweredOff)
{
    return poweredOff && shouldRestoreMask(valid, savedSd2Cfg, kMax77620SdPowerModeMask);
}

}  // namespace switch_pmic_sleep

#endif
