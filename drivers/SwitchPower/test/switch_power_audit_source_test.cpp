// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

namespace {
using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(SwitchPowerAuditSource, ThermalAndEmcBreakAbbaAndAvoidBlockingWorkLoops)
{
    const std::string thermal = SourceText("../SwitchThermal.cpp");
    EXPECT_THAT(Body(thermal, "void SwitchThermal::dockChanged()"), HasSubstr("kickEval()"));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::dockChanged()"), Not(HasSubstr("setTimeoutMS")));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::gpuReady()"), HasSubstr("kickEval()"));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::gpuReady()"), Not(HasSubstr("runAction")));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::socThermMoved("), HasSubstr("kickEval()"));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::socThermMoved("), Not(HasSubstr("armThermalTimer")));
    EXPECT_THAT(Body(thermal, "bool SwitchThermal::start("), Not(HasSubstr("switch_soctherm_use_workloop")));
    EXPECT_THAT(Body(thermal, "bool SwitchThermal::evaluate()"), HasSubstr("publishCached("));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::stop("), HasSubstr("IOService::stop(provider)"));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::free()"), HasSubstr("IOService::free()"));
    EXPECT_THAT(Body(thermal, "bool SwitchThermal::mapRegisters()"), HasSubstr("mapThermalMmio(&gCar"));

    const std::string emc = SourceText("../SwitchEMC.cpp") + SourceText("../SwitchEMCHints.h");
    for (const char *sig :
         {"void SwitchEMC::setDisplayPower(", "void SwitchEMC::setPowerMode(", "void SwitchEMC::retick()"}) {
        const std::string body = Body(emc, sig);
        ASSERT_FALSE(body.empty()) << sig;
        EXPECT_THAT(body, HasSubstr("kickPolicy(")) << sig;
        EXPECT_THAT(body, Not(HasSubstr("runAction"))) << sig;
    }
    for (const char *sig : {"void SwitchEMC::thermalUpdate(", "void SwitchEMC::setBatteryBoostAllowed("}) {
        const std::string body = Body(emc, sig);
        ASSERT_FALSE(body.empty()) << sig;
        EXPECT_THAT(body, HasSubstr("policySignal->interruptOccurred")) << sig;
        EXPECT_THAT(body, Not(HasSubstr("runAction"))) << sig;
    }
    EXPECT_THAT(Body(emc, "void SwitchEMC::free()"), HasSubstr("OSObject::free()"));
    EXPECT_THAT(Body(emc, "bool SwitchEMC::setup("), HasSubstr("mapEmcMmio(&gCar"));
}

TEST(SwitchPowerAuditSource, SocThermAndSensorsProtectMmioAcrossSc7)
{
    const std::string socTherm = SourceText("../SwitchSocTherm.cpp");
    EXPECT_THAT(Body(socTherm, "void SwitchSocTherm::free()"), HasSubstr("IOSimpleLockFree(mmioLock)"));
    EXPECT_THAT(Body(socTherm, "bool SwitchSocTherm::readGroup("),
                HasSubstr("IOSimpleLockLockDisableInterrupt(mmioLock)"));
    EXPECT_THAT(Body(socTherm, "void switch_soctherm_use_workloop("), Not(HasSubstr("gPreferredLoop")));

    const std::string sensors = SourceText("../SwitchSensors.cpp");
    EXPECT_THAT(Body(sensors, "extern \"C\" void switch_sensors_suspend(void)"),
                HasSubstr("switch_soctherm_armed(nullptr)"));
    EXPECT_THAT(Body(sensors, "extern \"C\" int switch_sensors_wait_ready("), HasSubstr("IOLockUnlock(lock)"));
    EXPECT_THAT(Body(sensors, "bool read("), HasSubstr("IOSimpleLockLockDisableInterrupt"));
}

TEST(SwitchPowerAuditSource, DfllLandingVirtualTempsCltmAndPmicHardening)
{
    const std::string landing = SourceText("../SwitchThermalDfllLanding.h");
    EXPECT_THAT(landing, Not(HasSubstr("CTLFLAG_ANYBODY")));
    EXPECT_THAT(landing, Not(HasSubstr("governor[0]")));
    EXPECT_THAT(landing, HasSubstr("dfllLandingLock()"));

    const std::string vtemps = SourceText("../SwitchVirtualTemps.cpp");
    EXPECT_THAT(vtemps, HasSubstr("kAllowedKeys"));
    EXPECT_THAT(Body(vtemps, "void AppleVTempDispatcher::stop("), HasSubstr("IOService::stop(provider)"));

    const std::string cltm = SourceText("../SwitchCltmBridge.cpp");
    EXPECT_THAT(cltm, HasSubstr("GPUMaxPower"));
    EXPECT_THAT(cltm, HasSubstr("CPUMaxPower"));
    EXPECT_THAT(Body(cltm, "void AppleDieTempController::stop("), HasSubstr("IOService::stop(provider)"));

    const std::string pmic = SourceText("../SwitchPMIC.cpp");
    EXPECT_THAT(pmic, HasSubstr("max77620::rtcLock()"));
    EXPECT_THAT(Body(pmic, "void SwitchRTC::stop("), HasSubstr("OSSafeReleaseNULL(pmSettingHandle)"));
    EXPECT_THAT(Body(pmic, "int haltRestart("), HasSubstr("switch_can_sleep_context()"));
    EXPECT_THAT(Body(pmic, "int haltRestart("), HasSubstr("switch_pmic_mark_suspend()"));
    EXPECT_THAT(Body(pmic, "int haltRestart("), HasSubstr("kCarSclkBurstPolicy"));
    EXPECT_THAT(Body(pmic, "int haltRestart("), HasSubstr("native_legacy_display_set_scanout(true)"));
    EXPECT_THAT(Body(pmic, "extern \"C\" int switch_pmic_start("), HasSubstr("withHardPowerOff12s("));
    EXPECT_THAT(Body(pmic, "extern \"C\" void switch_rtc_interrupt("), HasSubstr("max77620::rtcLock()"));

    const std::string mark = SourceText("../SwitchPowerMark.cpp");
    const std::string markNow = Body(mark, "extern \"C\" void switch_pmic_mark_now(");
    const size_t wrote = markNow.find("writeMark(rawWrite, code)");
    ASSERT_NE(wrote, std::string::npos);
    EXPECT_THAT(markNow.substr(wrote), Not(HasSubstr("rtcQuiet")));
    EXPECT_THAT(Body(mark, "extern \"C\" void switch_pmic_mark_suspend("), HasSubstr("thread_call_cancel_wait"));
    EXPECT_THAT(Body(mark, "extern \"C\" void switch_pmic_mark_suspend("), HasSubstr("rtcQuiet(true)"));
    EXPECT_THAT(Body(mark, "extern \"C\" void switch_pmic_mark_flush("), HasSubstr("gMarkSuspended"));
    EXPECT_THAT(Body(mark, "extern \"C\" void switch_pmic_flag_now("), HasSubstr("switch_can_sleep_context()"));

    const std::string thermal = SourceText("../SwitchThermal.cpp");
    const std::string flight = SourceText("../../../kits/SwitchLock/SwitchAsyncFlight.h");
    EXPECT_THAT(Body(thermal, "void SwitchThermal::drainTmpI2c()"), HasSubstr("i2cFlight.drainTimeoutMs("));
    EXPECT_THAT(Body(flight, "bool drainTimeoutMs("), HasSubstr("IOLockSleepDeadline("));
    EXPECT_THAT(Body(thermal, "bool SwitchThermal::setCurrentLimit()"),
                HasSubstr("tegra_i2c_read(kPmicBus, cpuRail, kMax77812M4Cfg"));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::restoreCpu("), HasSubstr("kSourceDfll"));
    EXPECT_THAT(Body(thermal, "void SwitchThermal::fanPowerOn()"),
                HasSubstr("switch_mmio_read32(car, CLK_SOURCE_PWM) != kPwmSource"));
    // The block also drives the LCD backlight: only a stopped one may be reset.
    EXPECT_THAT(Body(thermal, "void SwitchThermal::fanPowerOn()"),
                HasSubstr("if (!running) {\n            switch_mmio_write32(car, RST_DEV_L_SET, kPwmClock);"));
    EXPECT_THAT(Body(thermal, "bool SwitchThermal::raiseCpu("),
                HasSubstr("(outb & 0xffffu) | (keptOutb & 0xffff0000u)"));
}
}  // namespace
