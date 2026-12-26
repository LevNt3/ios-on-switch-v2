// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "drivers/SwitchPower/SwitchRtcWake.h"

#include <gtest/gtest.h>

namespace {

constexpr uint64_t kNowMs = 1700000000000ULL;

TEST(SwitchRtcWake, PicksEarliestAcrossSlotsAndPreservesLaterOnConsume)
{
    switch_rtc_wake_table t = {};
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_AUTO_CAL, kNowMs + 60000, SWITCH_RTC_WAKE_ALARM);
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_MAINT_CAL, kNowMs + 10000, SWITCH_RTC_WAKE_MAINTENANCE);
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_SLEEP_SVC_CAL, kNowMs + 30000, SWITCH_RTC_WAKE_SLEEP_SERVICE);

    const switch_rtc_wake_plan p1 = switch_rtc_wake_pick(&t, kNowMs);
    EXPECT_TRUE(p1.use_pmic_alarm);
    EXPECT_FALSE(p1.use_soc_rtc);
    EXPECT_EQ(p1.pmic_delay_secs, 10u);
    EXPECT_EQ(p1.kind, SWITCH_RTC_WAKE_MAINTENANCE);

    EXPECT_EQ(switch_rtc_wake_consume(&t, kNowMs + 10000, true), SWITCH_RTC_WAKE_MAINTENANCE);
    EXPECT_EQ(t.deadline_ms[SWITCH_RTC_SLOT_MAINT_CAL], 0u);
    EXPECT_EQ(t.deadline_ms[SWITCH_RTC_SLOT_SLEEP_SVC_CAL], kNowMs + 30000);
    EXPECT_EQ(t.deadline_ms[SWITCH_RTC_SLOT_AUTO_CAL], kNowMs + 60000);

    const switch_rtc_wake_plan p2 = switch_rtc_wake_pick(&t, kNowMs + 10000);
    EXPECT_TRUE(p2.use_pmic_alarm);
    EXPECT_EQ(p2.pmic_delay_secs, 20u);
    EXPECT_EQ(p2.kind, SWITCH_RTC_WAKE_SLEEP_SERVICE);
}

TEST(SwitchRtcWake, TieBreaksAlarmOverSleepServiceOverMaintenance)
{
    switch_rtc_wake_table t = {};
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_MAINT_CAL, kNowMs + 15000, SWITCH_RTC_WAKE_MAINTENANCE);
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_SLEEP_SVC_CAL, kNowMs + 15000, SWITCH_RTC_WAKE_SLEEP_SERVICE);
    EXPECT_EQ(switch_rtc_wake_pick(&t, kNowMs).kind, SWITCH_RTC_WAKE_SLEEP_SERVICE);

    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_AUTO_CAL, kNowMs + 15000, SWITCH_RTC_WAKE_ALARM);
    EXPECT_EQ(switch_rtc_wake_pick(&t, kNowMs).kind, SWITCH_RTC_WAKE_ALARM);
}

TEST(SwitchRtcWake, RoutesSubTwoSecondDeadlinesToSocRtc)
{
    switch_rtc_wake_table t = {};
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_AUTO_SEC, kNowMs + 1200, SWITCH_RTC_WAKE_ALARM);
    const switch_rtc_wake_plan p = switch_rtc_wake_pick(&t, kNowMs);
    EXPECT_FALSE(p.use_pmic_alarm);
    EXPECT_TRUE(p.use_soc_rtc);
    EXPECT_EQ(p.soc_delay_ms, 1200u);
    EXPECT_EQ(p.kind, SWITCH_RTC_WAKE_ALARM);

    // Just-missed deadline within stale threshold clamps to SWITCH_RTC_SOC_MIN_MS.
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_AUTO_SEC, kNowMs - 100, SWITCH_RTC_WAKE_ALARM);
    const switch_rtc_wake_plan soon = switch_rtc_wake_pick(&t, kNowMs);
    EXPECT_TRUE(soon.use_soc_rtc);
    EXPECT_EQ(soon.soc_delay_ms, SWITCH_RTC_SOC_MIN_MS);
}

TEST(SwitchRtcWake, PrunesStaleDeadlinesAndPrioritizesRelativeDebugWake)
{
    switch_rtc_wake_table t = {};
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_AUTO_CAL, kNowMs - 10000, SWITCH_RTC_WAKE_ALARM);
    const switch_rtc_wake_plan empty = switch_rtc_wake_pick(&t, kNowMs);
    EXPECT_FALSE(empty.use_pmic_alarm);
    EXPECT_FALSE(empty.use_soc_rtc);
    EXPECT_EQ(t.deadline_ms[SWITCH_RTC_SLOT_AUTO_CAL], 0u);

    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_MAINT_CAL, kNowMs + 5000, SWITCH_RTC_WAKE_MAINTENANCE);
    switch_rtc_wake_set_relative(&t, false, 30);
    const switch_rtc_wake_plan rel = switch_rtc_wake_pick(&t, kNowMs);
    EXPECT_TRUE(rel.use_pmic_alarm);
    EXPECT_EQ(rel.pmic_delay_secs, 30u);
    EXPECT_EQ(rel.kind, SWITCH_RTC_WAKE_ALARM);
    EXPECT_EQ(switch_rtc_wake_consume(&t, kNowMs + 30000, true), SWITCH_RTC_WAKE_ALARM);
    EXPECT_EQ(t.relative_wake_secs, 0u);
}

TEST(SwitchRtcWake, NonFiredConsumePreservesScheduledSlots)
{
    switch_rtc_wake_table t = {};
    switch_rtc_wake_set_slot(&t, SWITCH_RTC_SLOT_SLEEP_SVC_CAL, kNowMs + 20000, SWITCH_RTC_WAKE_SLEEP_SERVICE);
    (void)switch_rtc_wake_pick(&t, kNowMs);
    EXPECT_EQ(switch_rtc_wake_consume(&t, kNowMs + 5000, false), SWITCH_RTC_WAKE_NONE);
    EXPECT_EQ(t.deadline_ms[SWITCH_RTC_SLOT_SLEEP_SVC_CAL], kNowMs + 20000);
}

}  // namespace
