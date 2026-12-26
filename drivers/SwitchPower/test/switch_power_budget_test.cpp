// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "drivers/SwitchPower/SwitchPowerBudget.h"

#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

namespace {

switch_power_budget_input coolHandheld()
{
    return {
        .soc_mc = 45000,
        .pcb_mc = 35000,
        .gpu_mc = 45000,
        .skin_mc = 36000,
        .docked = false,
        .game_mode = false,
        .low_power_mode = false,
        .fan_stalled = false,
    };
}

TEST(SwitchPowerBudget, StockHandheldAllowsFullStockGpuAndCpuAt1785)
{
    const switch_power_budget_input in = coolHandheld();
    switch_power_budget out = {};
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.tier, 0u);
    EXPECT_EQ(out.cpu_max_khz, 1785000u);
    EXPECT_EQ(out.gpu_max_khz, SWITCH_BUDGET_GPU_STOCK_KHZ);
    EXPECT_FALSE(out.gpu_boost_allowed);
    EXPECT_FALSE(out.emc_lpm);
}

TEST(SwitchPowerBudget, DockedOrGameModeAllowsGpuBoostOnlyWithinThermalHeadroom)
{
    switch_power_budget_input in = coolHandheld();
    in.docked = true;
    switch_power_budget out = {};
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.gpu_max_khz, 921600u);
    EXPECT_TRUE(out.gpu_boost_allowed);

    in.docked = false;
    in.game_mode = true;
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.gpu_max_khz, 921600u);
    EXPECT_TRUE(out.gpu_boost_allowed);

    in.soc_mc = 68000;
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.gpu_max_khz, SWITCH_BUDGET_GPU_STOCK_KHZ);
    EXPECT_FALSE(out.gpu_boost_allowed);

    in.soc_mc = 60000;
    in.skin_mc = 44000;
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.gpu_max_khz, SWITCH_BUDGET_GPU_STOCK_KHZ);
    EXPECT_FALSE(out.gpu_boost_allowed);
}

TEST(SwitchPowerBudget, ThermalTiersHaveTwoDegreeHysteresis)
{
    EXPECT_EQ(switch_power_budget_tier(0, 71999, 40000), 0u);
    EXPECT_EQ(switch_power_budget_tier(0, 72000, 40000), 1u);
    EXPECT_EQ(switch_power_budget_tier(1, 70000, 40000), 1u);
    EXPECT_EQ(switch_power_budget_tier(1, 69999, 40000), 0u);
    EXPECT_EQ(switch_power_budget_tier(0, 84000, 40000), 3u);
    EXPECT_EQ(switch_power_budget_tier(3, 81999, 40000), 2u);
    EXPECT_EQ(switch_power_budget_tier(0, 50000, 49000), 2u);
}

TEST(SwitchPowerBudget, LowPowerModeOverridesBoostAndCapsBothDomains)
{
    switch_power_budget_input in = coolHandheld();
    in.docked = true;
    in.game_mode = true;
    in.low_power_mode = true;
    switch_power_budget out = {};
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.cpu_max_khz, 1224000u);
    EXPECT_EQ(out.gpu_max_khz, 384000u);
    EXPECT_FALSE(out.gpu_boost_allowed);
    EXPECT_TRUE(out.emc_lpm);
}

TEST(SwitchPowerBudget, StalledFanTightensBudgetWithoutBoost)
{
    switch_power_budget_input in = coolHandheld();
    in.docked = true;
    in.fan_stalled = true;
    switch_power_budget out = {};
    switch_power_budget_step(0, &in, &out);
    EXPECT_EQ(out.cpu_max_khz, 1224000u);
    EXPECT_EQ(out.gpu_max_khz, 384000u);
    EXPECT_FALSE(out.gpu_boost_allowed);

    in.soc_mc = 76000;
    switch_power_budget_step(out.tier, &in, &out);
    EXPECT_EQ(out.cpu_max_khz, 918000u);
    EXPECT_EQ(out.gpu_max_khz, 153600u);
}

TEST(SwitchPowerBudget, DockedNeedsADisplayAndADocksPowerComingIn)
{
    EXPECT_TRUE(switch_power_docked(true, true, true));
    EXPECT_FALSE(switch_power_docked(true, true, false));
    EXPECT_FALSE(switch_power_docked(true, false, true));
    EXPECT_FALSE(switch_power_docked(false, true, true));
}

TEST(SwitchPowerBudget, ThermalDecidesDockedOnce)
{
    const std::string thermal = switch_ios::test::StripComments(switch_ios::test::SourceText("../SwitchThermal.cpp"));
    const auto docked = switch_ios::test::Block(thermal, "extern \"C\" bool switch_power_is_docked(void)");
    for (const char *input :
         {"switch_displayport_connected()", "switch_pd_dock_power()", "switch_battery_power_in()"}) {
        EXPECT_TRUE(docked.after("switch_power_docked(").has(input)) << input;
    }
    for (const char *user : {"void SwitchThermal::selectProfile()", "void SwitchThermal::applyBudget("})
        EXPECT_TRUE(switch_ios::test::Block(thermal, user).has("switch_power_is_docked()")) << user;
}

}  // namespace
