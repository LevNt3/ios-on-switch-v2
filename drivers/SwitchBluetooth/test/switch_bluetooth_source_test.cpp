// Guards on SwitchBluetooth.cpp for what switch_bluetooth_rx_test and switch_bluetooth_rx_dma_test assume but cannot
// see (their UART models run no driver code): PIO mode's RX trigger ("more than 16") with hardware flow control on, and
// DMA mode programmed as modelled, through SwitchBluetoothRxDma.h's framing and transfer lengths. (The APB DMA word
// transfer itself is checked by //drivers/TegraAPBDMA/test.)
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <sstream>
#include <string>

#include "bazel/testing/source_text.h"

namespace {

using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(SwitchBluetoothSource, PioProgramsTheTrigger)
{
    const std::string source = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(source, Not(HasSubstr("FCR_RX_TRIG_8")));
    std::istringstream lines(source);
    unsigned writes = 0;
    for (std::string line; std::getline(lines, line);)
        if (line.find("FCR_RX_TRIG_16 | FCR_TX_TRIG_16") != std::string::npos)
            ++writes;
    EXPECT_EQ(writes, 3u) << "setupUart, resetRxFifoLocked and leaving RX DMA mode";
    EXPECT_THAT(source, HasSubstr("FCR_RX_TRIG_16 = 3u << 6"));
    EXPECT_THAT(source, HasSubstr("MCR_CTS_EN | MCR_RTS_EN | MCR_RTS"));  // flow control holds the chip at a full FIFO
}

TEST(SwitchBluetoothSource, DmaModeUsesTheHeaderAsModelled)
{
    const std::string source = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(source, HasSubstr("#include \"SwitchBluetoothRxDma.h\""));
    EXPECT_THAT(source, HasSubstr("switch_bt_h4_frame_byte(&rxFrame, byte)"));
    EXPECT_THAT(source, HasSubstr("rxDmaLength = switch_bt_rx_dma_length(&rxFrame);"));
    EXPECT_THAT(source, HasSubstr("FCR_ENABLE | FCR_DMA | FCR_RX_TRIG_1 | FCR_TX_TRIG_16"));
    EXPECT_THAT(source, HasSubstr("FCR_RX_TRIG_1 = 0u << 6"));
    EXPECT_THAT(source, HasSubstr("IER_RX_DMA = IER_RLSI | IER_RTOIE | IER_EORD"));
    EXPECT_THAT(source, HasSubstr("tegra_apbdma_start_rx_words(rxDma"));
}

// The rails learn the address bluetoothd reads before launchd starts it, so pairing a seated Joy-Con never replaces a
// HID device gamecontrollerd has already prepared.
TEST(SwitchBluetoothSource, RailsLearnTheAddressBeforeLaunchd)
{
    const std::string source = SourceText("../SwitchBluetooth.cpp");
    const size_t hook = source.find("extern \"C\" void switch_bluetooth_data_mounted(void)");
    ASSERT_NE(hook, std::string::npos);
    const std::string body = source.substr(hook, source.find("\n}\n", hook) - hook);
    const size_t staged = body.find("publishAddressBytes(staged);"), announce = body.find("announceAddressToRails();");
    ASSERT_NE(staged, std::string::npos);
    ASSERT_NE(announce, std::string::npos);
    EXPECT_LT(staged, announce);
    EXPECT_EQ(body.find("return;"), body.rfind("return;")) << "only the switch-no-bt return";
}

// iOS 27's BlueTool stand-in runs under the original's seatbelt profile with the original's entitlements: iOS 17's set
// (Apple's 21H461 BlueTool without its sandbox profile) and seatbelt-profiles ["BlueTool"]. Without a profile 24B119's
// sandbox applies the original's learned one (Protobox) instead, so the 17 file must not leak into the 27 build.
TEST(SwitchBluetoothSource, BlueTool27RunsUnderTheOriginalsProfile)
{
    const std::string ios17 = SourceText("../BlueTool/BlueTool.entitlements");
    const std::string ios27 = SourceText("../BlueTool/BlueTool27.entitlements");
    std::istringstream keys(ios17);
    for (std::string line; std::getline(keys, line);)
        if (line.find("<key>") != std::string::npos)
            EXPECT_THAT(ios27, HasSubstr(line));
    EXPECT_THAT(ios27, HasSubstr("<key>seatbelt-profiles</key>\n\t<array>\n\t\t<string>BlueTool</string>"));
    EXPECT_THAT(ios17, Not(HasSubstr("seatbelt-profiles")));
    EXPECT_THAT(ios17, Not(HasSubstr("com.apple.private.sandbox.profile")));
}

TEST(SwitchBluetoothSource, ClientAndCoexPathsNeverBlockOnController)
{
    const std::string source = SourceText("../SwitchBluetooth.cpp");
    for (const char *fn : {
             "errno_t SwitchBluetooth::ctlConnect(",
             "errno_t SwitchBluetooth::ctlSend(",
             "errno_t SwitchBluetooth::clientSend(",
             "errno_t SwitchBluetooth::clientCommand(",
             "bool SwitchBluetooth::answerHere(",
             "void SwitchBluetooth::coexSync(",
             "void SwitchBluetooth::ctlRcvd(",
         }) {
        SCOPED_TRACE(fn);
        const auto block = switch_ios::test::Block(source, fn);
        EXPECT_FALSE(block.has("waitCommandsDone("));
        EXPECT_FALSE(block.has("injectSync("));
        EXPECT_FALSE(block.has("transmit("));
        EXPECT_FALSE(block.has("IOLockSleep"));
        EXPECT_FALSE(block.has("thread_block("));
        EXPECT_FALSE(block.has("IOSleep("));
        EXPECT_FALSE(block.has("bringUp("));
    }
    const auto coex = switch_ios::test::Block(source, "void SwitchBluetooth::coexSync(");
    EXPECT_FALSE(coex.has("sendGate"));
}

TEST(SwitchBluetoothSource, EventDrivenWorkLoopNoSleepsOrLocks)
{
    const std::string source = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(source, Not(HasSubstr("IOSleep(")));
    EXPECT_THAT(source, Not(HasSubstr("IODelay(")));
    EXPECT_THAT(source, Not(HasSubstr("IOLockAlloc(")));
    EXPECT_THAT(source, Not(HasSubstr("IOLockLock(")));
    EXPECT_THAT(source, Not(HasSubstr("IOLockSleep")));
    EXPECT_THAT(source, Not(HasSubstr("thread_block(")));
    EXPECT_THAT(source, Not(HasSubstr("thread_call_allocate(")));
    EXPECT_THAT(source, HasSubstr("thread_call_allocate_with_options("));
    EXPECT_THAT(source, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));
}

TEST(SwitchBluetoothSource, RailLinkKeysPatchRepliesAndClearOnOtaNotification)
{
    const std::string source = SourceText("../SwitchBluetooth.cpp");
    const auto cmd = switch_ios::test::Block(source, "errno_t SwitchBluetooth::clientCommand(");
    EXPECT_TRUE(cmd.has("OP_LINK_KEY_REPLY"));
    EXPECT_TRUE(cmd.has("patchRailLinkKey(params, length)"));
    const auto ev = switch_ios::test::Block(source, "void SwitchBluetooth::linkEvent(");
    EXPECT_TRUE(ev.has("SWITCH_BT_EV_LINK_KEY_NOTIFICATION"));
    EXPECT_TRUE(ev.has("clearRailLinkKey(p)"));
}

TEST(SwitchBluetoothSource, LockFreeWorkSignalReplacesSignalInterrupt)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    const std::string hdr = SourceText("../../../kits/SwitchLock/SwitchWorkSignal.h");
    const std::string impl = SourceText("../../../kits/SwitchLock/SwitchWorkSignal.cpp");

    EXPECT_THAT(hdr, HasSubstr("class SwitchWorkSignal"));
    EXPECT_THAT(hdr, HasSubstr("__atomic_fetch_or"));
    EXPECT_THAT(hdr, HasSubstr("signalWorkAvailable()"));
    EXPECT_THAT(impl, HasSubstr("__atomic_exchange_n"));
    EXPECT_THAT(impl, HasSubstr("signalWorkAvailable()"));

    EXPECT_THAT(bt, HasSubstr("#include \"../../kits/SwitchLock/SwitchWorkSignal.h\""));
    EXPECT_THAT(bt, Not(HasSubstr("signalInterrupt(")));
    EXPECT_THAT(bt, Not(HasSubstr("actionDue")));

    const auto filter = switch_ios::test::Block(bt, "bool SwitchBluetooth::filter(");
    EXPECT_TRUE(filter.has("workSignal->trigger("));
    EXPECT_TRUE(filter.has("return false;"));
    EXPECT_FALSE(filter.has("return true;"));
}

TEST(SwitchBluetoothSource, ApbDmaChecksGenerationAndInterruptCount)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");

    const auto fillTx = switch_ios::test::Block(bt, "bool SwitchBluetooth::fillTx(");
    EXPECT_TRUE(fillTx.has("txDmaIrqsAtStart = tegra_apbdma_interrupts(txDma);"));
    EXPECT_TRUE(fillTx.has("txDmaGen = tegra_apbdma_generation(txDma);"));

    const auto armRx = switch_ios::test::Block(bt, "void SwitchBluetooth::armRxDmaLocked(");
    EXPECT_TRUE(armRx.has("rxDmaIrqsAtStart = tegra_apbdma_interrupts(rxDma);"));
    EXPECT_TRUE(armRx.has("rxDmaGen = tegra_apbdma_generation(rxDma);"));

    const auto txDone = switch_ios::test::Block(bt, "void SwitchBluetooth::txDone(");
    EXPECT_TRUE(txDone.has("tegra_apbdma_generation(self->txDma) == self->txDmaGen"));
    EXPECT_TRUE(txDone.has("tegra_apbdma_interrupts(self->txDma) != self->txDmaIrqsAtStart"));

    const auto rxDone = switch_ios::test::Block(bt, "void SwitchBluetooth::rxDone(");
    EXPECT_TRUE(rxDone.has("tegra_apbdma_generation(self->rxDma) == self->rxDmaGen"));
    EXPECT_TRUE(rxDone.has("tegra_apbdma_interrupts(self->rxDma) != self->rxDmaIrqsAtStart"));

    const auto rxIdle = switch_ios::test::Block(bt, "bool SwitchBluetooth::rxDmaIdleLocked(");
    EXPECT_TRUE(rxIdle.has("tegra_apbdma_interrupts(rxDma) != rxDmaIrqsAtStart"));

    const auto resumeRx = switch_ios::test::Block(bt, "bool SwitchBluetooth::resumeRx(");
    EXPECT_TRUE(resumeRx.has("tegra_apbdma_interrupts(rxDma) != rxDmaIrqsAtStart"));
}

TEST(SwitchBluetoothSource, NoIODelayOrDmaStopInPrimaryIrqOrHwLock)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    for (const char *fn : {
             "bool SwitchBluetooth::filter(",
             "void SwitchBluetooth::rxDone(",
             "void SwitchBluetooth::txDone(",
             "bool SwitchBluetooth::leaveRxDmaLocked(",
         }) {
        SCOPED_TRACE(fn);
        const auto block = switch_ios::test::Block(bt, fn);
        EXPECT_FALSE(block.has("tegra_apbdma_stop("));
        EXPECT_FALSE(block.has("IODelay("));
    }

    const auto leave = switch_ios::test::Block(bt, "bool SwitchBluetooth::leaveRxDmaLocked(");
    EXPECT_TRUE(leave.has("switch_mmio_read32(uart, SPR)"));
    EXPECT_FALSE(leave.has("switch_mmio_read32(uart, LSR)"));
    EXPECT_TRUE(leave.has("rxDmaStopPending = true;"));

    const auto complete = switch_ios::test::Block(bt, "void SwitchBluetooth::completeRxDmaStop(");
    EXPECT_TRUE(complete.has("tegra_apbdma_stop(rxDma);"));
    const auto txFail = switch_ios::test::Block(bt, "void SwitchBluetooth::finishTxDmaFailure(");
    EXPECT_TRUE(txFail.has("tegra_apbdma_stop(txDma);"));
}

TEST(SwitchBluetoothSource, Sc7SleepAndWakeGuardsAvoidDeadlocksAndWedging)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");

    const auto setopt = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::ctlSetopt(");
    EXPECT_TRUE(setopt.has("if (self->asleep)"));
    EXPECT_TRUE(setopt.has("error = EAGAIN;"));
    EXPECT_TRUE(setopt.has("self->baudTimer->setTimeoutMS(2);"));
    EXPECT_FALSE(setopt.has("bringUpTimer"));

    const auto disc = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::ctlDisconnect(");
    EXPECT_TRUE(disc.has("if (self->asleep)"));
    EXPECT_TRUE(disc.has("disconnectPendingAfterSleep = true;"));
    EXPECT_TRUE(disc.has("self->baudTimer->cancelTimeout();"));
    EXPECT_FALSE(disc.has("bringUpTimer"));

    const auto startSleep = switch_ios::test::Block(bt, "void SwitchBluetooth::startSleepOnLoop(");
    EXPECT_TRUE(startSleep.has("if (state == kBusy)"));
    EXPECT_TRUE(startSleep.has("resumeBringUp = true;"));

    const auto finishSleep = switch_ios::test::Block(bt, "void SwitchBluetooth::finishSleepOnLoop(");
    EXPECT_TRUE(finishSleep.has("tegra_apbdma_stop(txDma);"));
    EXPECT_TRUE(finishSleep.has("ier = 0;"));
    EXPECT_TRUE(finishSleep.has("switch_mmio_write32(uart, IER, 0);"));
    EXPECT_TRUE(finishSleep.has("setIrqEnabled(false);"));

    const auto finishWake = switch_ios::test::Block(bt, "void SwitchBluetooth::finishWakeOnLoop(");
    EXPECT_TRUE(finishWake.has("setIrqEnabled(true);"));
    EXPECT_TRUE(finishWake.has("if (hciSeq.active)"));
    EXPECT_FALSE(finishWake.has("SWITCH_BT_INJ_NONE"));
    EXPECT_TRUE(finishWake.has("scheduleCoex();"));
    EXPECT_FALSE(finishWake.has("if (afhCheckAt != 0)"));
    EXPECT_TRUE(finishWake.has("if (disconnectPendingAfterSleep)"));
    EXPECT_TRUE(finishWake.has("if (resumeBringUp)"));
}

TEST(SwitchBluetoothSource, DescribeAndTxWaiterSynchronizeUnderHwLock)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");

    const auto desc = switch_ios::test::Block(bt, "void SwitchBluetooth::describe(");
    EXPECT_TRUE(desc.has("IOSimpleLockLockDisableInterrupt(hwLock)"));
    EXPECT_TRUE(desc.has("readLsrLocked()"));
    EXPECT_FALSE(desc.has("switch_mmio_read32(uart, LSR)"));

    const auto txRoom = switch_ios::test::Block(bt, "bool SwitchBluetooth::txHasRoomOrWait(");
    EXPECT_TRUE(txRoom.has("IOSimpleLockLockDisableInterrupt(hwLock)"));
    EXPECT_TRUE(txRoom.has("txWanted = true;"));

    const auto txDrained = switch_ios::test::Block(bt, "bool SwitchBluetooth::txDrainedOrWait(");
    EXPECT_TRUE(txDrained.has("IOSimpleLockLockDisableInterrupt(hwLock)"));
    EXPECT_TRUE(txDrained.has("txWanted = true;"));
}

TEST(SwitchBluetoothSource, BtwakeUsesBooleanAndHostWakeUsesBothEdges)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(bt, Not(HasSubstr("btwakeCount")));
    EXPECT_THAT(bt, HasSubstr("TEGRA_GPIO_EDGE_BOTH"));

    const auto openFn = switch_ios::test::Block(bt, "int btwakeOpen(");
    EXPECT_TRUE(openFn.has("setBtwakeOpen(true)"));
    EXPECT_FALSE(openFn.has("onLoop("));

    const auto closeFn = switch_ios::test::Block(bt, "int btwakeClose(");
    EXPECT_TRUE(closeFn.has("setBtwakeOpen(false)"));
    EXPECT_FALSE(closeFn.has("onLoop("));

    const auto setBtwake = switch_ios::test::Block(bt, "void SwitchBluetooth::setBtwakeOpen(");
    EXPECT_TRUE(setBtwake.has("btwakeOpenState"));
    EXPECT_TRUE(setBtwake.has("workSignal->trigger(kWorkBtwake)"));

    const auto hostWake = switch_ios::test::Block(bt, "void SwitchBluetooth::hostWakeAction(");
    EXPECT_TRUE(hostWake.has("pin(PH5, GPIO_IN)"));
    EXPECT_TRUE(hostWake.has("lpmTimer->cancelTimeout()"));

    const auto lpmTimer = switch_ios::test::Block(bt, "void SwitchBluetooth::lpmTimerFired(");
    EXPECT_FALSE(lpmTimer.has("scheduleBtWakeRelease()"));
    EXPECT_TRUE(lpmTimer.has("remUs < 1000u"));
}

TEST(SwitchBluetoothSource, ClientSendChecksCapacityAtomicallyBeforeMutation)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");

    const auto send = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::clientSend(");
    EXPECT_TRUE(send.has("switch_bt_tx_queue_can_push(&clientTx, needBytes, needItems)"));
    EXPECT_TRUE(send.has("advanceTxFrame("));

    const auto cmd = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::clientCommand(");
    EXPECT_TRUE(cmd.has("switch_bt_tx_queue_can_push(&clientTx, size, 1)"));
}

TEST(SwitchBluetoothSource, LifecycleTeardownAndOffloadWorkerAreComplete)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(bt, Not(HasSubstr("IOMalloc(")));
    EXPECT_THAT(bt, HasSubstr("IOMallocData("));
    EXPECT_THAT(bt, HasSubstr("void SwitchBluetooth::stop(IOService *provider)"));
    EXPECT_THAT(bt, HasSubstr("void SwitchBluetooth::free()"));

    const auto teardown = switch_ios::test::Block(bt, "void SwitchBluetooth::teardown(");
    EXPECT_TRUE(teardown.has("ctl_deregister("));
    EXPECT_TRUE(teardown.has("thread_call_cancel_wait(offloadCall)"));
    EXPECT_TRUE(teardown.has("thread_call_free(offloadCall)"));
    EXPECT_TRUE(teardown.has("tegra_apbdma_stop(rxDma)"));
    EXPECT_TRUE(teardown.has("tegra_apbdma_stop(txDma)"));
    EXPECT_TRUE(teardown.has("tegra_apbdma_free(&rxBuf)"));
    EXPECT_TRUE(teardown.has("tegra_apbdma_free(&txBuf)"));

    const auto startFn = switch_ios::test::Block(bt, "bool SwitchBluetooth::start(");
    EXPECT_TRUE(startFn.has("tegra_apbdma_free(&rxBuf);"));

    const std::string startThread = switch_ios::test::Body(bt, "void startThread(");
    const size_t pubPos = startThread.find("__atomic_store_n(&gDriver, driver, __ATOMIC_RELEASE);");
    const size_t runPos = startThread.find("driver->run();");
    const size_t relPos = startThread.rfind("driver->release();");
    ASSERT_NE(pubPos, std::string::npos);
    ASSERT_NE(runPos, std::string::npos);
    ASSERT_NE(relPos, std::string::npos);
    EXPECT_LT(pubPos, runPos);
    EXPECT_LT(runPos, relPos);

    const auto finishBu = switch_ios::test::Block(bt, "void SwitchBluetooth::finishBringUpSuccess(");
    EXPECT_FALSE(finishBu.has("setProperty("));
    EXPECT_TRUE(finishBu.has("queueBringUpProperties();"));

    const auto failBu = switch_ios::test::Block(bt, "void SwitchBluetooth::failBringUp(");
    EXPECT_FALSE(failBu.has("setProperty("));
    EXPECT_TRUE(failBu.has("queueErrorProperty();"));

    const auto finishRom = switch_ios::test::Block(bt, "void SwitchBluetooth::finishRomDump(");
    EXPECT_FALSE(finishRom.has("kernel_thread_start("));
}

TEST(SwitchBluetoothSource, CoexSnapshotIsLockFreeAndStatsAndTraceAreGated)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    const std::string links = SourceText("../SwitchBluetoothLinks.h");

    EXPECT_THAT(bt, HasSubstr("#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO"));
    EXPECT_THAT(bt, HasSubstr("#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_TRACE) && SWITCH_BT_TRACE"));
    EXPECT_THAT(links, HasSubstr("#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO"));

    const auto snap = switch_ios::test::Block(bt, "bool SwitchBluetooth::coexSnapshot(");
    EXPECT_TRUE(snap.has("IOSimpleLockLockDisableInterrupt(coexLock)"));
    EXPECT_FALSE(snap.has("onLoop("));
    EXPECT_FALSE(snap.has("runAction("));

    const auto coex = switch_ios::test::Block(bt, "extern \"C\" bool switch_bluetooth_coex(");
    EXPECT_TRUE(coex.has("return false;"));
}

TEST(SwitchBluetoothSource, RxDmaUsesOutwardInvalidateAndDeliverIsBounded)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(bt, Not(HasSubstr("switch_dcache_clean_invalidate(")));

    const auto takeRx = switch_ios::test::Block(bt, "bool SwitchBluetooth::takeRxDmaLocked(");
    EXPECT_TRUE(takeRx.has("switch_dcache_invalidate_aligned_lines("));
    EXPECT_TRUE(takeRx.has("switch_dcache_sync()"));

    const auto deliver = switch_ios::test::Block(bt, "void SwitchBluetooth::deliver(");
    EXPECT_TRUE(deliver.has("kDeliverMaxBytes"));
    EXPECT_TRUE(deliver.has("kDeliverMaxRounds"));
    EXPECT_TRUE(deliver.has("signalDeliver();"));
}

TEST(SwitchBluetoothSource, CarMappingStagedCasAndApcfStackFix)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    const std::string hci = SourceText("../SwitchBluetoothHci.h");

    EXPECT_THAT(bt, HasSubstr("volatile uint8_t *mapCar()"));
    EXPECT_THAT(bt, HasSubstr("kStagedReading"));
    const auto ensureStaged = switch_ios::test::Block(bt, "int ensureStagedAddressLoaded(");
    EXPECT_TRUE(ensureStaged.has("__atomic_compare_exchange_n(&gStagedState"));

    const auto apcf = switch_ios::test::Block(hci, "SWITCH_BT_HCI_FN bool switch_bt_hci_seq_start_apcf(");
    EXPECT_FALSE(apcf.has("cmds[SWITCH_LE_MAX_COMMANDS]"));
    EXPECT_TRUE(apcf.has("switch_le_filter_program(f, s->apcf_cmds, SWITCH_LE_MAX_COMMANDS)"));
}

TEST(SwitchBluetoothSource, ShutdownGuardsPostSleepBtWakeAndBlueToolDeepsleep)
{
    const std::string hdr = SourceText("../SwitchBluetooth.h");
    EXPECT_THAT(hdr, HasSubstr("void switch_bluetooth_shutdown(void);"));

    const std::string bt = SourceText("../SwitchBluetooth.cpp");
    EXPECT_THAT(bt, HasSubstr("#include <sys/reboot.h>"));
    EXPECT_THAT(bt, HasSubstr("extern \"C\" void switch_bluetooth_shutdown(void)"));

    const auto shutdown = switch_ios::test::Block(bt, "void SwitchBluetooth::shutdown()");
    EXPECT_TRUE(shutdown.has("__atomic_exchange_n(&shuttingDown, true, __ATOMIC_ACQ_REL)"));
    EXPECT_TRUE(shutdown.has("setIrqEnabled(false);"));
    EXPECT_TRUE(shutdown.has("switch_mmio_write32(uart, IER, 0);"));
    EXPECT_TRUE(shutdown.has("tegra_apbdma_stop(rxDma);"));
    EXPECT_TRUE(shutdown.has("tegra_apbdma_stop(txDma);"));
    EXPECT_TRUE(shutdown.has("setBtWake(false);"));
    EXPECT_TRUE(shutdown.has("power(false);"));

    const auto shuttingDownHelper = switch_ios::test::Block(bt, "bool systemShuttingDown() const");
    EXPECT_TRUE(shuttingDownHelper.has("shuttingDown"));
    EXPECT_TRUE(shuttingDownHelper.has("get_system_inshutdown()"));
    EXPECT_TRUE(shuttingDownHelper.has("IOPMRootDomainGetWillShutdown()"));

    const auto finishDisc = switch_ios::test::Block(bt, "void SwitchBluetooth::finishClientDisconnect()");
    EXPECT_TRUE(finishDisc.has("systemShuttingDown()"));
    EXPECT_TRUE(finishDisc.has("if (inShutdown)"));
    EXPECT_TRUE(finishDisc.has("setBtWake(false);"));

    const auto disc = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::ctlDisconnect(");
    EXPECT_TRUE(disc.has("systemShuttingDown()"));

    const auto conn = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::ctlConnect(");
    EXPECT_TRUE(conn.has("systemShuttingDown()"));

    const auto bringUp = switch_ios::test::Block(bt, "void SwitchBluetooth::startBringUp(");
    EXPECT_TRUE(bringUp.has("systemShuttingDown()"));

    const auto resumeRx = switch_ios::test::Block(bt, "bool SwitchBluetooth::resumeRx()");
    EXPECT_TRUE(resumeRx.has("asleep"));
    EXPECT_TRUE(resumeRx.has("shuttingDown"));

    const auto clientSend = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::clientSend(");
    EXPECT_TRUE(clientSend.has("shuttingDown"));
    EXPECT_TRUE(clientSend.has("if (asleep)"));

    const std::string finishSleepBody = switch_ios::test::Body(bt, "void SwitchBluetooth::finishSleepOnLoop()");
    const size_t irqOffPos = finishSleepBody.find("setIrqEnabled(false);");
    const size_t deliverPos = finishSleepBody.find("deliver();");
    ASSERT_NE(irqOffPos, std::string::npos);
    ASSERT_NE(deliverPos, std::string::npos);
    EXPECT_LT(irqOffPos, deliverPos);
    EXPECT_THAT(finishSleepBody, HasSubstr("if (!sleepHostWake)"));
    EXPECT_THAT(finishSleepBody, HasSubstr("power(false);"));
    EXPECT_THAT(finishSleepBody, HasSubstr("if (sleepClearTx)"));

    const auto startSleep = switch_ios::test::Block(bt, "void SwitchBluetooth::startSleepOnLoop()");
    EXPECT_TRUE(startSleep.has("sleepClearTx = true;"));
    EXPECT_TRUE(startSleep.has("__atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE)"));
    EXPECT_TRUE(startSleep.has("__atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE)"));

    const auto advanceSleep = switch_ios::test::Block(bt, "void SwitchBluetooth::advanceSleepOnLoop()");
    EXPECT_FALSE(advanceSleep.has("if (sleepHostWake)\n            setBtWake(false);"));
    EXPECT_TRUE(advanceSleep.has("setBtWake(false);"));

    const auto deliver = switch_ios::test::Block(bt, "void SwitchBluetooth::deliver()");
    EXPECT_TRUE(deliver.has("isInternalInjectReply(avail)"));
    EXPECT_TRUE(deliver.has("!asleep && !__atomic_load_n(&shuttingDown"));

    const auto injectDone = switch_ios::test::Block(bt, "void SwitchBluetooth::onInjectComplete(");
    EXPECT_TRUE(injectDone.has("!asleep && !__atomic_load_n(&shuttingDown"));

    const auto linkEv = switch_ios::test::Block(bt, "void SwitchBluetooth::linkEvent(");
    EXPECT_TRUE(linkEv.has("!asleep && !__atomic_load_n(&shuttingDown"));

    const auto schedCoex = switch_ios::test::Block(bt, "void SwitchBluetooth::scheduleCoex(");
    EXPECT_TRUE(schedCoex.has("asleep || __atomic_load_n(&shuttingDown"));

    const auto wake = switch_ios::test::Block(bt, "void SwitchBluetooth::wake()");
    EXPECT_TRUE(wake.has("clock_interval_to_deadline("));
    EXPECT_TRUE(wake.has("commandSleep(&self->wakeDone, deadline, THREAD_UNINT)"));

    const auto cancelUart = switch_ios::test::Block(bt, "void SwitchBluetooth::cancelUartOps(");
    EXPECT_TRUE(cancelUart.has("wasDone == kUartDoneWake"));
    EXPECT_TRUE(cancelUart.has("gate->commandWakeup(&wakeDone, true);"));

    const std::string blueTool = SourceText("../BlueTool/BlueTool.c");
    const auto answerFn = switch_ios::test::Block(blueTool, "static void answer(");
    EXPECT_TRUE(answerFn.has("\"kMsgArgs\""));
    EXPECT_TRUE(answerFn.has("\"script\""));
    EXPECT_TRUE(answerFn.has("\"deepsleep\""));
}

TEST(SwitchBluetoothSource, CtlConnectWaitsForBringUpAndWakeInsteadOfEagain)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");

    const auto conn = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::ctlConnect(");
    EXPECT_TRUE(conn.has("clock_interval_to_deadline(kConnectWaitMs"));
    EXPECT_TRUE(conn.has("commandSleep(&self->connectWait, deadline, THREAD_ABORTSAFE)"));
    EXPECT_TRUE(conn.has("THREAD_INTERRUPTED"));
    EXPECT_TRUE(conn.has("error = EINTR;"));
    EXPECT_TRUE(conn.has("triggeredBringUp"));
    EXPECT_TRUE(conn.has("self->startBringUp(!needFullBringUp, false);"));

    for (const char *fn : {
             "void SwitchBluetooth::finishBringUpSuccess(",
             "void SwitchBluetooth::failBringUp(",
             "void SwitchBluetooth::finishWakeOnLoop(",
             "void SwitchBluetooth::finishClientDisconnect(",
             "void SwitchBluetooth::cancelUartOps(",
             "void SwitchBluetooth::shutdown(",
             "void SwitchBluetooth::teardown(",
         }) {
        SCOPED_TRACE(fn);
        const auto block = switch_ios::test::Block(bt, fn);
        EXPECT_TRUE(block.has("wakeConnectWaiters();"));
    }
}

TEST(SwitchBluetoothSource, WakeProbesControllerAndNotifiesClientWhenChipLost)
{
    const std::string bt = SourceText("../SwitchBluetooth.cpp");

    const auto finishWake = switch_ios::test::Block(bt, "void SwitchBluetooth::finishWakeOnLoop(");
    EXPECT_TRUE(finishWake.has("notifyClientChipLost("));
    EXPECT_TRUE(finishWake.has("kBuWakeProbe"));
    EXPECT_TRUE(finishWake.has("wakeProbeInject = true;"));

    const auto notify = switch_ios::test::Block(bt, "void SwitchBluetooth::notifyClientChipLost(");
    EXPECT_TRUE(notify.has("clientChipLost = true;"));
    EXPECT_TRUE(notify.has("EV_HARDWARE_ERROR"));
    EXPECT_TRUE(notify.has("ctl_enqueuedata("));
    EXPECT_TRUE(notify.has("power(false);"));

    const auto send = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::clientSend(");
    EXPECT_TRUE(send.has("clientChipLost"));
    EXPECT_TRUE(send.has("error = EIO;"));

    const auto setopt = switch_ios::test::Block(bt, "errno_t SwitchBluetooth::ctlSetopt(");
    EXPECT_TRUE(setopt.has("clientChipLost"));
    EXPECT_TRUE(setopt.has("error = EIO;"));

    const auto buDone = switch_ios::test::Block(bt, "void SwitchBluetooth::onBringUpCmdDone(");
    EXPECT_TRUE(buDone.has("case kBuWakeProbe:"));
    EXPECT_TRUE(buDone.has("beginPowerCycle();"));

    EXPECT_THAT(bt, HasSubstr("{0x1c0, PM_PULL_UP | PM_INPUT}"));
    const auto powerFn = switch_ios::test::Block(bt, "void SwitchBluetooth::power(");
    EXPECT_TRUE(
        powerFn.has("switch_mmio_rmw32(pinmux, kPadBtRst, PM_LOW, (on ? PM_PULL_UP : PM_PULL_DOWN) | PM_INPUT);"));

    const auto advSleep = switch_ios::test::Block(bt, "void SwitchBluetooth::advanceSleepOnLoop(");
    EXPECT_TRUE(advSleep.has("switch_wake_bt_gone(sleepHandles[i]);"));
    EXPECT_TRUE(advSleep.has("switch_bt_sleep_le_begin_pause(&sleepLe);"));
    EXPECT_TRUE(advSleep.has("switch_bt_sleep_le_next_pause(&sleepLe, &cmd)"));
    EXPECT_FALSE(advSleep.has("0x0c1a"));

    const auto probeDone = switch_ios::test::Block(bt, "void SwitchBluetooth::onWakeProbeDone(");
    EXPECT_TRUE(probeDone.has("switch_bt_sleep_le_has_paused(&sleepLe)"));
    EXPECT_TRUE(probeDone.has("stepWakeRestoreOnLoop();"));

    const auto linkEv = switch_ios::test::Block(bt, "void SwitchBluetooth::linkEvent(");
    EXPECT_TRUE(linkEv.has("switch_bt_take_accepted_gamepad(&requests, p + 3)"));
    EXPECT_TRUE(linkEv.has("switch_wake_bt_gamepad_connect(handle)"));
}

}  // namespace
