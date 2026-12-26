// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cctype>
#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::Between;
using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::Configured;
using switch_ios::test::CountKeyword;
using switch_ios::test::RawBlock;
using switch_ios::test::SourceText;

TEST(SwitchSc7Source, ArmCpuSupportsIos27HaltFastResumeAndSafeSc7Exit)
{
    const std::string src = SourceText("../../ArmCpu/ArmCpu.cpp");
    const std::string halt = Between(src, "void ArmCpu::haltCPU()", "void ArmCpu::resumeCPU()");
    EXPECT_NE(halt.find("#if !XNU_12377_121_6"), std::string::npos);
    EXPECT_NE(halt.find("processor_exit(machProcessor)"), std::string::npos);

    const CodeText start(Block(src, "kern_return_t ArmCpu::startCPU("));
    EXPECT_TRUE(start.has("(!resume && !cleanKernelSegments())"));

    const CodeText psci(Block(src, "static void psciSleep("));
    EXPECT_TRUE(psci.before("switch_panic_save_watchdog(0);", "switch_sleep_trail(SWITCH_STEP_SYSTEM_SUSPEND);"));
    EXPECT_FALSE(psci.has("switch_power_trail_mark_now("));
    EXPECT_TRUE(psci.has("switch_suspend_sc7_aborted()"));
    EXPECT_TRUE(psci.has("switch_cpu_abort_sleep()"));

    const CodeText exitFn(Block(src, "static void sc7Exit()"));
    EXPECT_TRUE(exitFn.has("switch_sleep_trail(SWITCH_STEP_RESUME);"));
    EXPECT_FALSE(exitFn.has("switch_power_trail_mark_now("));
    EXPECT_TRUE(exitFn.has("switch_power_trail_watch("));
}

TEST(SwitchSc7Source, WatchdogRestoresTimerUsecCfgBeforeArming)
{
    const std::string src = SourceText("../../../diagnostics/switch/SwitchPanicSave.c");
    const CodeText panicSave(src);
    const CodeText arm(Block(src, "static void arm_watchdog("));
    EXPECT_TRUE(panicSave.has("TIMERUS_USEC_CFG"));
    EXPECT_TRUE(arm.before("car[CAR_CLK_ENB_L_SET / 4] = CAR_L_TMR;", "disarm_watchdog();"));
    EXPECT_TRUE(arm.before("car[CAR_RST_DEV_L_CLR / 4] = CAR_L_TMR;", "disarm_watchdog();"));
    EXPECT_TRUE(arm.before("disarm_watchdog();", "tmr[WDT0_CFG / 4]"));
    EXPECT_TRUE(arm.before("tmr[TIMERUS_USEC_CFG / 4] = usec_cfg;", "tmr[TMR5_PTV / 4]"));
}

TEST(SwitchSc7Source, PmicProgramsSlpenAndClearWakeEn0ForSc7)
{
    const std::string pmic = SourceText("../../SwitchPower/SwitchPMIC.cpp");
    const CodeText suspend(Block(pmic, "extern \"C\" void switch_pmic_suspend(void)"));
    EXPECT_TRUE(suspend.has("kSleepEnable"));
    EXPECT_TRUE(suspend.has("kWakeEn0"));
    EXPECT_TRUE(suspend.has("kWakeAlarm2"));
    EXPECT_TRUE(suspend.has("LDO0_CFG"));
    EXPECT_TRUE(suspend.has("LDO1_CFG"));
    EXPECT_TRUE(suspend.has("kMax77801Config1"));
    EXPECT_TRUE(suspend.has("kMax77620SleepSdCfgRegs"));
    EXPECT_TRUE(suspend.has("sd2CanPowerOff"));
    EXPECT_TRUE(suspend.has("sdSleepClearMask"));
    EXPECT_TRUE(suspend.has("kMax77812M3Cfg"));
    const CodeText resume(Block(pmic, "extern \"C\" void switch_pmic_resume(void)"));
    EXPECT_TRUE(resume.has("gSavedOnOffCnfg1"));
    EXPECT_TRUE(resume.has("gSavedOnOffCnfg2"));
    EXPECT_TRUE(resume.before("sd2NeedsEarlyRestore", "LDO0_CFG"));
    EXPECT_TRUE(resume.before("kMax77620Sd2Cfg", "LDO0_CFG"));
    EXPECT_TRUE(resume.before("kMax77620Sd2Cfg", "LDO1_CFG"));
    EXPECT_TRUE(resume.has("gSavedLdo0"));
    EXPECT_TRUE(resume.has("gSavedLdo1"));
    EXPECT_TRUE(resume.has("gSavedMax77801Cfg1"));
    EXPECT_TRUE(resume.has("gSavedSdCfg"));
    EXPECT_TRUE(resume.has("gSavedMax77812M3Cfg"));
    EXPECT_TRUE(resume.has("IOSleep(1)"));
}

TEST(SwitchSc7Source, SuspendSequencesPmcCntrl2C7PauseBpmpAndPmic)
{
    const std::string suspendSrc = SourceText("../SwitchSuspend.cpp");
    const CodeText start(Block(suspendSrc, "bool SwitchSuspend::start("));
    EXPECT_TRUE(start.has("tegra_bpmp_sc7_ready()"));

    const CodeText sleep(Block(suspendSrc, "void SwitchSuspend::sleepDevices()"));
    EXPECT_TRUE(sleep.has("switch_idle_set_c7_paused(true);"));
    EXPECT_TRUE(sleep.before("switch_sleep_devices();", "tegra_bpmp_sc7_suspend(line, sizeof(line));"));
    EXPECT_TRUE(sleep.before("tegra_bpmp_sc7_suspend(line, sizeof(line));",
                             "__atomic_store_n(&sc7Aborted, true, __ATOMIC_RELEASE);"));
    const std::string thermal = SourceText("../../SwitchPower/SwitchThermal.cpp");
    EXPECT_TRUE(Block(thermal, "extern \"C\" void switch_thermal_suspend(void)").startsWith("switch_emc_suspend();"));
    const CodeText thermalSuspend(Block(thermal, "void SwitchThermal::suspend()"));
    const CodeText thermalShutdown(Block(thermal, "void SwitchThermal::shutdown()"));
    const CodeText thermalQuiesce(Block(thermal, "void SwitchThermal::quiesce(bool forShutdown)"));
    EXPECT_TRUE(thermalSuspend.has("quiesce(false);"));
    EXPECT_TRUE(thermalShutdown.has("quiesce(true);"));
    EXPECT_TRUE(thermalQuiesce.before("setDrive(0);", "restoreCpu("));
    EXPECT_TRUE(thermalQuiesce.before("drainTmpI2c();", "kConfigShutdown"));

    const std::string dispPowerSrc = SourceText("../../NativeMobileDisplay/TegraDisplayPower.cpp");
    const CodeText dispDown(Block(dispPowerSrc, "extern \"C\" void tegra_display_power_down(void)"));
    EXPECT_TRUE(dispDown.has("switch_pmc_io_pad_off(kDpdDsiPad)"));
    EXPECT_TRUE(dispDown.has("switch_pmc_io_pad_off(kDpdDsibPad)"));
    EXPECT_TRUE(dispDown.has("switch_pmc_io_pad_off(kDpdMipiBiasPad)"));
    const CodeText dispUp(Block(dispPowerSrc, "extern \"C\" void tegra_display_power_up(void)"));
    EXPECT_TRUE(dispUp.before("switch_pmc_io_pad_on(kDpdMipiBiasPad)", "switch_pmc_io_pad_on(kDpdDsiPad)"));

    const CodeText sleepCode(Block(switch_ios::test::StripComments(suspendSrc), "void SwitchSuspend::sleepDevices()"));
    EXPECT_EQ(sleepCode.count("tegra_bpmp_sc7_suspend("), 1u);
    EXPECT_EQ(sleepCode.count("tegra_bpmp_sc7_resume("), 0u);
    EXPECT_EQ(sleepCode.count("IOSleep("), 0u);
    const std::string bpmpSource = SourceText("../../TegraBPMP/TegraBPMP.c");
    const CodeText bpmp(Block(switch_ios::test::StripComments(bpmpSource), "int tegra_bpmp_sc7_suspend("));
    EXPECT_EQ(bpmp.count("tegra_bpmp_semaphore()"), 1u);
    const std::string bpmpBody = RawBlock(bpmpSource, "int tegra_bpmp_sc7_suspend(", true);
    ASSERT_FALSE(bpmpBody.empty());
    for (const char *loop : {"while", "for", "do", "goto"})
        EXPECT_EQ(CountKeyword(bpmpBody, loop), 0u) << loop;

    EXPECT_TRUE(sleep.before("switch_pd_wake_baseline()", "switch_pd_alert_wake_armable()"));
    for (const char *input : {".usb_pd = switch_pd_alert_wake_armable(),", ".usb_device = switch_usb_remote_wake(),"}) {
        EXPECT_TRUE(sleep.before(input, "switch_wake_pmc_armed(&arming)")) << input;
    }
    EXPECT_EQ(sleepCode.count("TEGRA_GPIO_PD_ALERT"), 0u);
    EXPECT_EQ(sleepCode.count("PMC_WAKE_MASK"), 0u);
    EXPECT_TRUE(sleep.before("switch_sleep_storage();", "switch_sleep_mark(SWITCH_STEP_SLEEP_I2C);"));
    EXPECT_TRUE(sleep.before("switch_sleep_mark(SWITCH_STEP_SLEEP_I2C);", "switch_pmic_suspend();"));
    EXPECT_TRUE(sleep.before("switch_pmic_suspend();", "tegra_dfll_cpu_sc7_arm("));
    EXPECT_TRUE(sleep.before("tegra_dfll_cpu_sc7_arm(", "switch_pmic_sleep_report("));
    EXPECT_TRUE(sleep.before("switch_pmic_sleep_report(", "tegra_i2c_suspend();"));
    EXPECT_TRUE(sleep.before("tegra_i2c_suspend();", "tegra_apbdma_suspend();"));

    const CodeText checkPmc(Block(suspendSrc, "const char *SwitchSuspend::checkPmc("));
    EXPECT_TRUE(checkPmc.has("(rd(PMC_COREPWRGOOD_TIMER) & ~0xffffu) | kCorePowerGood"));
    EXPECT_TRUE(checkPmc.has("wr(PMC_CPUPWRGOOD_TIMER, 0);"));
    EXPECT_TRUE(checkPmc.has("wr(PMC_CPUPWROFF_TIMER, 0);"));
    EXPECT_TRUE(CodeText(suspendSrc).has("static_assert(kCorePmu == 0xffu"));

    const CodeText thermalResume(Block(thermal, "void SwitchThermal::resume()"));
    EXPECT_TRUE(thermalResume.has("self->setDrive(0);"));
    EXPECT_FALSE(thermalResume.has("self->setDrive(kSafeDrive);"));

    const CodeText quiesce(Block(suspendSrc, "void SwitchSuspend::quiesce()"));
    EXPECT_TRUE(quiesce.before("PMC_CNTRL2", "PMC_WAKE_LVL"));
    EXPECT_TRUE(quiesce.before("PMC_WAKE_LVL", "CNTRL_LATCH_WAKEUPS"));
    EXPECT_TRUE(quiesce.before("CNTRL_LATCH_WAKEUPS", "PMC_WAKE_MASK"));
    EXPECT_TRUE(quiesce.before("PMC_WAKE_MASK", "(rd(PMC_CNTRL2) & ~CNTRL2_WAKE_DET_EN) | CNTRL2_ALLOW_PULSE_WAKE"));
    EXPECT_FALSE(quiesce.has("| CNTRL2_WAKE_DET_EN"));

    const std::string timersSrc = SourceText("../SwitchSuspendTimers.cpp");
    EXPECT_TRUE(Block(timersSrc, "bool SwitchSuspend::rtcWrite(").has("switch_can_sleep_context()"));

    const CodeText activate(Block(suspendSrc, "void SwitchSuspend::activate()"));
    EXPECT_TRUE(activate.has("CNTRL2_WAKE_DET_EN"));

    const CodeText wake(Block(suspendSrc, "void SwitchSuspend::wakeDevices()"));
    EXPECT_TRUE(wake.has("switch_power_trail_watch(kWakeWatchSeconds, \"wake action\");"));
    EXPECT_TRUE(wake.before("tegra_apbdma_resume();", "tegra_i2c_resume();"));
    EXPECT_TRUE(wake.before("tegra_i2c_resume();", "switch_pmic_resume();"));
    EXPECT_TRUE(wake.before("tegra_i2c_resume()", "switch_pd_wake_reason()"));
    EXPECT_TRUE(wake.has("const bool powerKeyPending = switch_wake_str_eq(reason, \"pwrbtn\") && "
                         "switch_pmic_power_key_pending();"));
    EXPECT_TRUE(wake.has("if (rtcWake != SWITCH_RTC_WAKE_NONE && switch_wake_rtc_overrides(reason, powerKeyPending)) "
                         "reason = \"rtc\";"));
    EXPECT_TRUE(wake.has("if (switch_wake_str_eq(reason, \"usb-c\")) reason = switch_pd_wake_reason();"));
    EXPECT_EQ(wake.count("switch_pd_wake_reason()"), 1u);
    for (const char *read :
         {"switch_pd_wake_reason()", "switch_battery_wake_critical()", "switch_wake_is_dark(reason,"}) {
        EXPECT_TRUE(wake.before(read, "switch_wake_devices(darkWake)")) << read;
    }
    EXPECT_TRUE(wake.has("switch_wake_type(reason, rtcWake, lowBattery)"));
    EXPECT_TRUE(wake.before("switch_wake_devices(darkWake)", "switch_buttons_bt_click(SWITCH_BT_HOME)"));
    EXPECT_EQ(wake.count("switch_buttons_bt_click(SWITCH_BT_HOME)"), 1u);
    EXPECT_TRUE(wake.has("else if (strcmp(reason, \"wifi\") == 0) { armWakeHold(5000u); }"));
    EXPECT_TRUE(wake.has("else if (lowBattery) { armWakeHold(10000u); }"));
    for (const bool lpw : {false, true}) {
        const CodeText arm(Block(Configured(suspendSrc, "XNU_12377_121_6", lpw), "void SwitchSuspend::wakeDevices()"));
        EXPECT_EQ(arm.count("isLPWMode()"), lpw ? 1u : 0u);
        EXPECT_TRUE(arm.before("switch_wake_full_in_lpw(reason, rtcWake)", "switch_wake_devices(darkWake)"));
    }
    EXPECT_TRUE(wake.before("switch_pmic_resume();", "tegra_dfll_cpu_sc7_disarm();"));
    EXPECT_TRUE(wake.before("tegra_dfll_cpu_sc7_disarm();", "switch_sleep_mark(SWITCH_STEP_RESUME);"));
    EXPECT_TRUE(wake.has("switch_idle_set_c7_paused(false);"));
}

TEST(SwitchSc7Source, GicI2cApbdmaAndSeQuiesceAndRestoreCleanly)
{
    const CodeText gicSuspend(Block(SourceText("../../ArmGIC/ArmGIC.cpp"), "void ArmGIC::suspend()"));
    EXPECT_TRUE(gicSuspend.has("GICD_ICENABLER"));
    EXPECT_TRUE(gicSuspend.has("GICD_ICPENDR"));
    EXPECT_TRUE(gicSuspend.has("GICD_CTLR"));

    const CodeText i2cResume(
        Block(SourceText("../../TegraI2C/TegraI2C.cpp"), "extern \"C\" void tegra_i2c_resume(void)"));
    EXPECT_FALSE(i2cResume.has("adopted"));
    EXPECT_TRUE(i2cResume.has("clockEnable(info);"));
    EXPECT_TRUE(i2cResume.has("configure(bus, b);"));

    const std::string devices = SourceText("../SwitchSleepDevices.cpp");
    const CodeText sleepDev(Block(devices, "SwitchSleepWakeFlags switch_sleep_devices()"));
    EXPECT_TRUE(sleepDev.before("switch_backlight_suspend();", "tegra_display_suspend"));
    EXPECT_TRUE(sleepDev.before("switch_display_audio_suspend();", "switch_displayport_suspend();"));
    EXPECT_TRUE(sleepDev.before("switch_displayport_suspend();", "tegra_display_suspend"));
    EXPECT_TRUE(sleepDev.before("tegra_display_suspend", "tegra_media_suspend();"));
    EXPECT_TRUE(sleepDev.before("tegra_media_suspend();", "tegra_gm20b_suspend"));
    EXPECT_TRUE(sleepDev.before("tegra_gm20b_suspend", "tegra_host1x_suspend"));
    EXPECT_TRUE(sleepDev.before("switch_wlan_suspend()", "switch_usb_suspend"));
    EXPECT_EQ(sleepDev.count("tegra_apbdma_suspend"), 0u);
    EXPECT_TRUE(sleepDev.before("switch_block_save_trim_cursor();", "switch_nvram_flush()"));
    EXPECT_TRUE(sleepDev.before("switch_battery_flush_nvram();", "switch_nvram_flush()"));
    const CodeText wakeDev(Block(devices, "void switch_wake_devices(bool darkWake)"));
    EXPECT_TRUE(wakeDev.before("switch_block_resume", "switch_power_journal_resume();"));
    EXPECT_TRUE(wakeDev.before("switch_sensors_resume", "switch_thermal_resume"));
    EXPECT_TRUE(wakeDev.before("tegra_host1x_resume", "tegra_gm20b_resume"));
    EXPECT_TRUE(wakeDev.before("tegra_gm20b_resume", "switch_sleep_mark(SWITCH_STEP_WAKE_MEDIA);"));
    EXPECT_TRUE(wakeDev.before("switch_sleep_mark(SWITCH_STEP_WAKE_MEDIA);", "tegra_media_resume();"));
    EXPECT_TRUE(wakeDev.before("tegra_media_resume();", "tegra_display_resume_mode(darkWake);"));
    EXPECT_TRUE(wakeDev.has("switch_audio_resume_mode(darkWake);"));
    EXPECT_TRUE(wakeDev.has("switch_buttons_resume();"));
    EXPECT_EQ(wakeDev.count("tegra_apbdma_resume"), 0u);
    EXPECT_TRUE(wakeDev.before("tegra_display_resume_mode(darkWake);", "switch_backlight_resume();"));
    EXPECT_TRUE(sleepDev.has("switch_sensors_suspend();"));
    EXPECT_TRUE(sleepDev.has("switch_buttons_suspend();"));
    const CodeText storage(Block(devices, "void switch_sleep_storage()"));
    EXPECT_TRUE(storage.before("switch_power_journal_suspend();", "switch_block_suspend"));
    EXPECT_TRUE(storage.before("switch_block_suspend", "emmcPadsDpdOff();"));
    const CodeText shutdownDev(Block(devices, "bool runShutdownDevices(bool restart)"));
    EXPECT_TRUE(shutdownDev.before("switch_block_shutdown();", "emmcPadsDpdOn();"));

    const std::string suspendSrc = SourceText("../SwitchSuspend.cpp");
    const CodeText suspendWake(Block(suspendSrc, "void SwitchSuspend::wakeDevices()"));
    EXPECT_TRUE(suspendWake.before("__atomic_store_n(&statusGen, nextGen, __ATOMIC_RELEASE);", "++sleeps;"));
    EXPECT_TRUE(Block(suspendSrc, "void SwitchSuspend::stop(").has("IOService::stop(provider);"));
    EXPECT_TRUE(Block(suspendSrc, "void SwitchSuspend::free()").has("IOService::free();"));

    const CodeText seResume(Block(SourceText("../../TegraSE/TegraSE.cpp"), "extern \"C\" void tegra_se_resume(void)"));
    EXPECT_TRUE(seResume.has("switch_car_clock_enable(kClockSe);"));
    EXPECT_TRUE(seResume.has("bzero(e.slots, sizeof e.slots);"));
}

TEST(SwitchSc7Source, ExternalDisplayResumeCallSites)
{
    const std::string devices = switch_ios::test::StripComments(SourceText("../SwitchSleepDevices.cpp"));
    const CodeText wakeDev(Block(devices, "void switch_wake_devices(bool darkWake)"));
    EXPECT_EQ(wakeDev.count("switch_displayport_resume"), 0u);
    EXPECT_EQ(wakeDev.count("switch_pd_dock_wake"), 0u);
    EXPECT_TRUE(wakeDev.before("if (switch_external_resume_before_display(darkWake)) resumeExternal();",
                               "displayUp = tegra_display_resume_mode(darkWake);"));
    EXPECT_TRUE(wakeDev.before("displayUp = tegra_display_resume_mode(darkWake);",
                               "if (switch_external_resume_after_display(&gExternalDeferred, darkWake, displayUp)) "
                               "resumeExternal();"));
    EXPECT_TRUE(wakeDev.before("switch_external_resume_after_display(", "switch_backlight_resume();"));
    const CodeText external(Block(devices, "void resumeExternal()"));
    EXPECT_TRUE(external.startsWith("switch_pd_dock_wake(); switch_displayport_resume();"));
    EXPECT_TRUE(Block(devices, "extern \"C\" void switch_suspend_display_on(void)")
                    .startsWith("if (switch_external_resume_on_lighting(&gExternalDeferred)) resumeExternal();"));

    const CodeText resumeMode(
        Block(switch_ios::test::StripComments(SourceText("../../NativeMobileDisplay/NativeLegacyDisplay.cpp")),
              "extern \"C\" bool tegra_display_resume_mode(bool darkWake)"));
    EXPECT_TRUE(resumeMode.has("if (defer) return false;"));
    EXPECT_TRUE(resumeMode.endsWith("return true;"));

    const std::string backlight =
        switch_ios::test::StripComments(SourceText("../../SwitchBrightness/SwitchBacklight.cpp"));
    EXPECT_TRUE(Block(backlight, "void SwitchBacklight::powerOn()")
                    .before("const int err = tegra_panel_power_on(level);", "switch_suspend_display_on();"));
    EXPECT_TRUE(Block(backlight, "void SwitchBacklight::suspend()").has("loop->runAction("));
}

TEST(SwitchSc7Source, LockedAudioAndRefcounted5vContracts)
{
    const CodeText apeDown(
        Block(SourceText("../../SwitchAudio/SwitchAudioClocks.cpp"), "bool SwitchAudio::apePartitionOff()"));
    EXPECT_TRUE(apeDown.has("switch_pmc_partition_off(kPartitionAudId)"));
    const std::string audioSrc = SourceText("../../SwitchAudio/SwitchAudio.cpp");
    const CodeText audioSuspend(Block(audioSrc, "void SwitchAudio::systemSuspend()"));
    const CodeText audioResume(Block(audioSrc, "void SwitchAudio::systemResume(bool darkWake)"));
    EXPECT_TRUE(audioSuspend.has("apeGate.drainAndSuspend();"));
    EXPECT_TRUE(audioResume.has("apeGate.resume();"));

    const std::string backlight = SourceText("../../SwitchBrightness/SwitchBacklight.cpp");
    EXPECT_TRUE(Block(backlight, "void SwitchBacklight::powerOff()").has("switch_wlan_display_power(false);"));
    EXPECT_TRUE(Block(backlight, "void SwitchBacklight::powerOff()").has("switch_joycon_display_power(false);"));
    EXPECT_TRUE(Block(backlight, "void SwitchBacklight::powerOff()").has("switch_emc_display_power(false);"));

    const CodeText jcDisplay(
        Block(SourceText("../../SwitchJoyCon/SwitchJoyConRail.cpp"), "void SwitchJoyConRail::displayPower(bool on)"));
    EXPECT_TRUE(jcDisplay.has("!side->cfg->left"));
    const std::string jcSrc = SourceText("../../SwitchJoyCon/SwitchJoyConRail.cpp");
    EXPECT_TRUE(CodeText(jcSrc).has("pinWrite(cfg->muxCts, PIN_PULL_UP | PIN_INPUT | PIN_TRISTATE);"));
    EXPECT_TRUE(Block(jcSrc, "void SwitchJoyConRail::setCharging(").has("switch_5v_rail_vote("));
    EXPECT_TRUE(Block(SourceText("../../SwitchPower/SwitchThermal.cpp"), "void SwitchThermal::setDrive(")
                    .has("switch_5v_rail_vote(SWITCH_5V_FAN"));
}

}  // namespace
