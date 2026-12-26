// SPDX-License-Identifier: BSD-2-Clause-Patent
// The LCD panels' backlight: PWM controller channel 0, driven as hekate's display_backlight_brightness() does.
#ifndef TEGRA_PANEL_PWM_H
#define TEGRA_PANEL_PWM_H
#include <stdint.h>

namespace tegra_panel {

constexpr uint32_t kPwmEnable = 1u << 31;
constexpr uint32_t kPwmDutyShift = 16;
constexpr uint32_t kPwmDutyMax = 255;

// Panel levels are 11 bits (TEGRA_PANEL_BRIGHTNESS_MAX), hekate's duties 8.
constexpr uint32_t pwmCsrForLevel(unsigned level)
{
    const uint32_t duty = level >> 3;
    return kPwmEnable | (duty > kPwmDutyMax ? kPwmDutyMax : duty) << kPwmDutyShift;
}

// -1 if the channel is off.
constexpr int pwmLevelFromCsr(uint32_t csr)
{
    if (!(csr & kPwmEnable))
        return -1;
    const uint32_t raw = (csr >> kPwmDutyShift) & 0x1ffu;  // 0x100 is always on
    const uint32_t duty = raw > kPwmDutyMax ? kPwmDutyMax : raw;
    return static_cast<int>(duty << 3 | duty >> 5);
}

}  // namespace tegra_panel
#endif
