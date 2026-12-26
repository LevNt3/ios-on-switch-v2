// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cctype>
#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::Between;
using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::CountKeyword;
using switch_ios::test::RawBlock;
using switch_ios::test::SourceText;

TEST(SwitchShutdownSource, SuspendHooksPagingOffAndHaltRestart)
{
    const std::string suspend = SourceText("../SwitchSuspend.cpp");
    const CodeText start = Block(suspend, "bool SwitchSuspend::start(");
    EXPECT_TRUE(start.has("registerPrioritySleepWakeInterest"));
    EXPECT_TRUE(start.has("setProperty(\"IOPlatformHaltRestartAction\""));
    EXPECT_TRUE(start.before("registerPrioritySleepWakeInterest", "if (blocker)"));
    EXPECT_TRUE(start.before("setProperty(\"IOPlatformHaltRestartAction\"", "if (blocker)"));

    const CodeText msg = Block(suspend, "IOReturn SwitchSuspend::powerMessage(");
    EXPECT_TRUE(msg.has("kIOMessageSystemPagingOff"));
    EXPECT_TRUE(msg.has("switch_shutdown_paging_off();"));
    EXPECT_FALSE(msg.has("pagingOffCall"));
    EXPECT_FALSE(msg.has("thread_call_enter("));

    const CodeText pf = Block(suspend, "IOReturn SwitchSuspend::callPlatformFunction(");
    EXPECT_TRUE(pf.has("IOPlatformHaltRestartAction"));
    EXPECT_TRUE(pf.has("switch_platform_halt_type(p2)"));
    EXPECT_TRUE(pf.has("kPEHaltCPU"));
    EXPECT_TRUE(pf.has("kPERestartCPU"));
    EXPECT_TRUE(pf.has("kPEUPSDelayHaltCPU"));
    EXPECT_TRUE(pf.has("switch_shutdown_devices("));
    const std::string haltBlock = Between(suspend, "if (function->isEqualTo(\"IOPlatformHaltRestartAction\"))",
                                          "if (function->isEqualTo(\"IOPlatformSleepAction\"))");
    EXPECT_EQ(haltBlock.find("p1"), std::string::npos);

    const std::string devices = SourceText("../SwitchSleepDevices.cpp");
    const CodeText runShut = Block(devices, "bool runShutdownDevices(");
    EXPECT_TRUE(runShut.before("switch_backlight_shutdown()", "switch_als_suspend()"));
    EXPECT_TRUE(runShut.before("switch_backlight_shutdown()", "switch_display_audio_shutdown()"));
    EXPECT_TRUE(runShut.before("switch_display_audio_shutdown()", "switch_displayport_shutdown()"));
    EXPECT_TRUE(runShut.before("switch_displayport_shutdown()", "tegra_display_shutdown()"));
    EXPECT_TRUE(runShut.before("tegra_display_shutdown()", "tegra_media_suspend()"));
    EXPECT_TRUE(runShut.before("tegra_media_suspend()", "tegra_gm20b_shutdown()"));
    EXPECT_TRUE(runShut.before("tegra_gm20b_shutdown()", "tegra_host1x_suspend()"));
    EXPECT_TRUE(runShut.before("switch_wlan_shutdown()", "switch_usb_shutdown()"));
    EXPECT_TRUE(runShut.before("switch_bluetooth_shutdown()", "tegra_apbdma_suspend()"));
    EXPECT_TRUE(runShut.before("switch_audio_shutdown()", "tegra_apbdma_suspend()"));
    EXPECT_TRUE(runShut.has("switch_sensors_suspend();"));
    EXPECT_TRUE(runShut.has("tegra_se_suspend();"));
    EXPECT_TRUE(runShut.has("switch_buttons_suspend();"));
    EXPECT_TRUE(runShut.before("switch_usb_shutdown();", "switch_battery_shutdown();"));
    EXPECT_TRUE(runShut.before("switch_block_shutdown();", "tegra_apbdma_suspend();"));
}

TEST(SwitchShutdownSource, JournalAndNvramStopWritingAtPagingOff)
{
    const std::string devices = SourceText("../SwitchSleepDevices.cpp");
    const CodeText pagingOff = Block(devices, "extern \"C\" void switch_shutdown_paging_off(");
    EXPECT_TRUE(pagingOff.has("switch_block_paging_off()"));
    EXPECT_TRUE(pagingOff.has("switch_power_journal_shutdown()"));

    const CodeText sleep = Block(devices, "SwitchSleepWakeFlags switch_sleep_devices()");
    EXPECT_TRUE(sleep.has("switch_nvram_flush()"));
    EXPECT_FALSE(sleep.has("PESyncNVRAM()"));

    const std::string wake = SourceText("../SwitchWake.cpp");
    const CodeText onceCall = Block(wake, "thread_call_t onceCall(");
    EXPECT_TRUE(onceCall.has("THREAD_CALL_OPTIONS_ONCE"));
    const CodeText jsuspend = Block(wake, "extern \"C\" void switch_power_journal_suspend(");
    EXPECT_TRUE(jsuspend.has("gJournalPaused"));
    EXPECT_TRUE(jsuspend.has("gFlushCall"));
    EXPECT_TRUE(jsuspend.has("gShotCall"));
    EXPECT_TRUE(jsuspend.has("thread_call_cancel_wait(call)"));
    EXPECT_TRUE(jsuspend.has("thread_call_cancel_wait(shot)"));
    const CodeText jstop = Block(wake, "extern \"C\" void switch_power_journal_shutdown(");
    EXPECT_TRUE(jstop.has("gFlushCall"));
    EXPECT_TRUE(jstop.has("gShotCall"));
    EXPECT_TRUE(jstop.has("thread_call_cancel_wait(call)"));
    EXPECT_TRUE(jstop.has("thread_call_cancel_wait(shot)"));
    EXPECT_TRUE(jstop.has("writeJournal(true, true)"));
    const CodeText wj = Block(wake, "void writeJournal(");
    EXPECT_TRUE(wj.has("gJournalStopped"));
    EXPECT_TRUE(wj.has("gJournalPaused"));

    const std::string nvram = SourceText("../../SwitchNVRAM/SwitchNVRAM.cpp");
    const CodeText writeSlot = Block(nvram, "int SwitchNVRAM::writeSlot(");
    EXPECT_TRUE(writeSlot.has("F_FULLFSYNC"));
    const CodeText flush = Block(nvram, "int SwitchNVRAM::flush(");
    EXPECT_TRUE(flush.has("flushing = true"));
}

TEST(SwitchShutdownSource, PmicAndPanelShutdownContracts)
{
    const std::string pmic = SourceText("../../SwitchPower/SwitchPMIC.cpp");
    const CodeText softReset = Block(pmic, "int pmicSoftReset(");
    EXPECT_TRUE(softReset.has("kSleepEnable"));
    EXPECT_TRUE(softReset.has("IRQTOPM"));
    EXPECT_TRUE(softReset.has("ONOFFIRQM"));
    EXPECT_TRUE(softReset.has("kWakeAlarm1 | kWakeAlarm2"));

    const CodeText halt = Block(pmic, "int haltRestart(");
    EXPECT_TRUE(halt.has("switch_idle_set_c7_paused(true)"));
    EXPECT_TRUE(halt.has("switch_can_sleep_context()"));
    EXPECT_FALSE(halt.has("preemption_enabled()"));
    EXPECT_TRUE(halt.has("switch_shutdown_paging_off()"));
    EXPECT_TRUE(halt.has("switch_shutdown_devices(restart)"));

    const std::string panel = SourceText("../../SwitchBrightness/TegraPanel.cpp");
    const CodeText panelOff = Block(panel, "extern \"C\" int tegra_panel_shutdown_off(");
    EXPECT_FALSE(panelOff.has("lostFrameEnd"));
    EXPECT_FALSE(panelOff.has("panic("));

    const std::string i2c = SourceText("../../TegraI2C/TegraI2C.cpp");
    const CodeText finalXfer = Block(i2c, "extern \"C\" int tegra_i2c_final_transfer(");
    EXPECT_TRUE(finalXfer.has("switch_can_sleep_context()"));
    EXPECT_FALSE(finalXfer.has("preemption_enabled()"));
    EXPECT_TRUE(finalXfer.has("IOLockTryLock(b.lock)"));
    EXPECT_TRUE(finalXfer.has("__atomic_store_n(&b.state, kStateIdle"));
    const CodeText finalCode = Block(switch_ios::test::StripComments(i2c), "extern \"C\" int tegra_i2c_final_transfer(");
    EXPECT_TRUE(finalCode.has("if (canSleep) { IOLockLock(b.lock); } else { (void)IOLockTryLock(b.lock); }"));
    EXPECT_EQ(finalCode.count("IOSleep("), 0u);
    EXPECT_EQ(finalCode.count("IODelay("), 0u);
    const std::string finalRaw = RawBlock(i2c, "extern \"C\" int tegra_i2c_final_transfer(");
    for (const char *loop : {"for", "while", "do", "goto"})
        EXPECT_EQ(CountKeyword(finalRaw, loop), 0u) << loop;

    const CodeText takeFinal = Block(i2c, "void takeBusFinal(");
    EXPECT_TRUE(takeFinal.before("if (!canSleep) {", "cancelThreadCall(b.pumpCall);"));
    EXPECT_TRUE(takeFinal.before("waitBusIdle(b);", "thread_call_cancel_wait(b.pumpCall)"));

    const std::string blk = SourceText("../../NativeSwitchBlock/NativeSwitchBlock.cpp");
    const CodeText blkShut = Block(blk, "void NativeSwitchBlock::shutdown()");
    EXPECT_TRUE(blkShut.before("IOLockUnlock(queueLock);", "__atomic_load_n(&submitInFlight"));
    EXPECT_TRUE(blkShut.before("__atomic_load_n(&submitInFlight", "drainQueueLocked()"));
    const CodeText blkStop = Block(blk, "void NativeSwitchBlock::stop(");
    EXPECT_TRUE(blkStop.before("IOLockUnlock(queueLock);", "__atomic_load_n(&submitInFlight"));
    EXPECT_TRUE(blkStop.before("__atomic_load_n(&submitInFlight", "drainQueueLocked()"));
    const CodeText flushStep = Block(blk, "bool NativeSwitchBlock::flushCacheStep(");
    EXPECT_TRUE(flushStep.has("abortWrites = true;"));

    const std::string devices = SourceText("../SwitchSleepDevices.cpp");
    const CodeText runShut = Block(devices, "bool runShutdownDevices(");
    EXPECT_TRUE(runShut.has("switch_shutdown_enter(\"panel_off\", SWITCH_MARK_HALT_DEV_PANEL);"));
    EXPECT_TRUE(runShut.has("switch_shutdown_enter(\"block_shutdown\", SWITCH_MARK_HALT_DEV_BLOCK);"));
}

}  // namespace
