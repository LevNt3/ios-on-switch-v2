// Guards on the charging drivers' source for what switch_charging_test's models cannot see: the PD request never waits
// (every step is an ALERT or a one-shot timer; the models' clock does not run while code spins), the charger's REG05
// is written only from the policy's value and by the watchdog's owner, and SwitchBattery never addresses the BM92T36
// (SwitchPD owns it).
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <regex>
#include <set>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::Body;
using switch_ios::test::Count;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(SwitchChargingSource, PdRequestNeverWaits)
{
    const std::string negotiation = SourceText("../../SwitchUSB/SwitchPDRequest.cpp");
    ASSERT_FALSE(negotiation.empty());
    for (const char *wait : {"IOSleep", "IODelay", "while (", "for (;;)", "check_delivery"})
        EXPECT_THAT(negotiation, Not(HasSubstr(wait))) << wait;
}

// The input limit's ramp uses rampTimer between steps: no IOSleep, no busy wait.
TEST(SwitchChargingSource, InputRampUsesTimerNotSleep)
{
    const std::string battery = SourceText("../SwitchBattery.cpp");
    const std::string apply = Body(battery, "void SwitchBattery::applyInput(");
    ASSERT_FALSE(apply.empty());
    EXPECT_THAT(apply, Not(HasSubstr("IODelay")));
    EXPECT_THAT(apply, Not(HasSubstr("IOSleep")));
    EXPECT_THAT(apply, HasSubstr("rampTimer->setTimeoutMS(1)"));
    EXPECT_THAT(battery, Not(HasSubstr("IOSleep")));
}

// The refresh timer re-reads what has no interrupt; it samples no interrupt line.
TEST(SwitchChargingSource, RefreshSamplesNoInterruptLine)
{
    const std::string fired = Body(SourceText("../SwitchBattery.cpp"), "void SwitchBattery::timerFired(");
    ASSERT_FALSE(fired.empty());
    EXPECT_THAT(fired, Not(HasSubstr("check_delivery")));
}

TEST(SwitchChargingSource, Reg05HasTwoWriters)
{
    const std::string battery = SourceText("../SwitchBattery.cpp");
    // The managed settings (queueWriteCharger) write REG05 only from the policy's value...
    std::vector<std::string> writes;
    const std::regex update(R"(queueChargerUpdate\(bq::TerminationTimer, ([^;]*)\);)");
    for (std::sregex_iterator it(battery.begin(), battery.end(), update), end; it != end; ++it)
        writes.push_back((*it)[1]);
    EXPECT_EQ(writes, std::vector<std::string>{"charge::kReg05Mask, s.reg05"});
    // ...and the watchdog's owner is the one direct sync writer.
    EXPECT_EQ(Count(battery, "tegra_i2c_write(kBus, kCharger, bq::TerminationTimer"), 1u);
    EXPECT_THAT(Body(battery, "int watchdogLocked()"),
                HasSubstr("tegra_i2c_write(kBus, kCharger, bq::TerminationTimer"));
}

TEST(SwitchChargingSource, BatteryAddressesOnlyGaugeAndCharger)
{
    const std::string battery = SourceText("../SwitchBattery.cpp");
    std::set<std::string> addresses;
    const std::regex syncAccess(R"(tegra_i2c_(?:read|write)\(kBus, (\w+),)");
    for (std::sregex_iterator it(battery.begin(), battery.end(), syncAccess), end; it != end; ++it)
        addresses.insert((*it)[1]);
    const std::regex queuedAccess(R"(queue(?:Read|Write)\((\w+),)");
    for (std::sregex_iterator it(battery.begin(), battery.end(), queuedAccess), end; it != end; ++it)
        addresses.insert((*it)[1]);
    EXPECT_EQ(addresses, (std::set<std::string>{"kCharger", "kGauge"}));
    EXPECT_THAT(Body(battery, "bool SwitchBattery::submitRead("), HasSubstr("addr != kGauge && addr != kCharger"));
    EXPECT_THAT(Body(battery, "bool SwitchBattery::submitWrite("), HasSubstr("addr != kGauge && addr != kCharger"));
}

TEST(SwitchChargingSource, NonBlockingPdAndLifecycleGuards)
{
    const std::string battery = SourceText("../SwitchBattery.cpp");
    const std::string pd = Body(battery, "void SwitchBattery::pdChanged(");
    ASSERT_FALSE(pd.empty());
    EXPECT_THAT(pd, Not(HasSubstr("runAction")));
    EXPECT_THAT(pd, Not(HasSubstr("setTimeoutMS")));

    const std::string prep = Body(battery, "extern \"C\" int switch_battery_prepare_pd_input(");
    ASSERT_FALSE(prep.empty());
    EXPECT_THAT(prep, Not(HasSubstr("runAction")));

    const std::string stop = Body(battery, "void SwitchBattery::stop(");
    ASSERT_FALSE(stop.empty());
    EXPECT_THAT(stop, HasSubstr("switch_pd_remove_listener"));
    EXPECT_THAT(stop, HasSubstr("SWITCH_BATTERY_SUPER::stop(provider)"));

    EXPECT_THAT(battery, HasSubstr("kIOTimeOptionsWithLeeway"));
    EXPECT_THAT(battery, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));

    const std::string sleepFn = Body(battery, "void SwitchBattery::sleep(");
    EXPECT_THAT(sleepFn, Not(HasSubstr("needRequestApply = false")));
    EXPECT_THAT(sleepFn, Not(HasSubstr("if (__atomic_load_n(&self->published, __ATOMIC_ACQUIRE))\n                    "
                                       "self->timer->setTimeoutMS")));
    const std::string flight = SourceText("../../../kits/SwitchLock/SwitchAsyncFlight.h");
    EXPECT_THAT(Body(battery, "void SwitchBattery::drainI2c()"), HasSubstr("i2cFlight.drainTimeoutMs("));
    EXPECT_THAT(Body(flight, "bool drainTimeoutMs("), HasSubstr("IOLockSleepDeadline("));
    EXPECT_THAT(Body(battery, "void SwitchBattery::flushNvram()"), HasSubstr("saveStoredWorker("));
    EXPECT_THAT(Body(battery, "void SwitchBattery::shutdown()"), HasSubstr("drainI2c();"));
}

TEST(SwitchChargingSource, DockWakeNotAfterExit)
{
    const std::string service = switch_ios::test::StripComments(SourceText("../../SwitchUSB/SwitchPDService.h"));
    const auto dockWake = Block(service, "void dockWake() const");
    EXPECT_TRUE(dockWake.has("if (!leaving && explicitContract) switch_pd_alt_resume();"));
}
