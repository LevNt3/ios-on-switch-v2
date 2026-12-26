// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include "../TegraPanel.h"
#include "../TegraPanelPwm.h"

using namespace tegra_panel;

TEST(PanelPwm, LevelsMapToHekatesDuty)
{
    EXPECT_EQ(pwmCsrForLevel(0), 0x80000000u);
    EXPECT_EQ(pwmCsrForLevel(1024), 0x80800000u);
    EXPECT_EQ(pwmCsrForLevel(TEGRA_PANEL_BRIGHTNESS_MAX), 0x80ff0000u);
    EXPECT_EQ(pwmCsrForLevel(~0u), 0x80ff0000u);
}

TEST(PanelPwm, BootLevelReadsBackTheDuty)
{
    EXPECT_EQ(pwmLevelFromCsr(0x00ff0000u), -1);
    EXPECT_EQ(pwmLevelFromCsr(0x80000000u), 0);
    EXPECT_EQ(pwmLevelFromCsr(0x80ff0000u), TEGRA_PANEL_BRIGHTNESS_MAX);
    EXPECT_EQ(pwmLevelFromCsr(0x81000000u), TEGRA_PANEL_BRIGHTNESS_MAX);
    for (uint32_t duty = 0; duty <= kPwmDutyMax; ++duty) {
        const uint32_t csr = kPwmEnable | duty << kPwmDutyShift;
        EXPECT_EQ(pwmCsrForLevel(static_cast<unsigned>(pwmLevelFromCsr(csr))), csr);
    }
}
