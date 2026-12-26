// SPDX-License-Identifier: BSD-2-Clause-Patent
// Source guards for TegraSPI's hot path, async queue, posted APB readback, and init ordering.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::Body;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(TegraSPISource, HotPathHasNoIrqLockDmbSyOrHardIrqCas)
{
    const std::string spi = SourceText("../TegraSPI.cpp");
    EXPECT_THAT(spi, Not(HasSubstr("irqLock")));
    EXPECT_THAT(spi, Not(HasSubstr("dmb sy")));
    EXPECT_THAT(spi, Not(HasSubstr("IOWorkLoop")));
    EXPECT_THAT(spi, Not(HasSubstr("IOFilterInterruptEventSource")));
    EXPECT_THAT(spi, HasSubstr("registerInterrupt(0,"));
    EXPECT_THAT(spi, HasSubstr("switch_mmio_write32_publish(b.regs, COMMAND1, cmd | CMD1_PIO);"));
    EXPECT_THAT(spi, HasSubstr("ensureCleanFifos(b)"));

    const std::string isr = Body(spi, "void spiInterrupt(");
    ASSERT_FALSE(isr.empty());
    EXPECT_THAT(isr, Not(HasSubstr("__atomic_compare_exchange")));
    const size_t clearTrans = isr.find("TRANS_STATUS, trans");
    const size_t readBack = isr.find("(void)switch_mmio_read32(b.regs, TRANS_STATUS);");
    const size_t publishDone = isr.find("kDone, __ATOMIC_RELEASE");
    ASSERT_NE(clearTrans, std::string::npos);
    ASSERT_NE(readBack, std::string::npos);
    ASSERT_NE(publishDone, std::string::npos);
    EXPECT_LT(clearTrans, readBack);
    EXPECT_LT(readBack, publishDone);

    const std::string timeout = Body(spi, "void handleTimeout(");
    ASSERT_FALSE(timeout.empty());
    EXPECT_THAT(timeout, HasSubstr("b.irqNub->disableInterrupt(0);"));
    EXPECT_THAT(timeout, Not(HasSubstr("__atomic_compare_exchange")));
}

TEST(TegraSPISource, AsyncQueueNeverHoldsIOLockAcrossTransfers)
{
    const std::string header = SourceText("../TegraSPI.h");
    EXPECT_THAT(header, HasSubstr("typedef void (*tegra_spi_callback)(void *ctx, int status);"));
    EXPECT_THAT(header, HasSubstr("struct tegra_spi_request"));
    EXPECT_THAT(header, HasSubstr("int tegra_spi_submit_async(unsigned bus, struct tegra_spi_request *req);"));

    const std::string spi = SourceText("../TegraSPI.cpp");
    EXPECT_THAT(spi, HasSubstr("IOSimpleLockLockDisableInterrupt(b.qLock)"));
    EXPECT_THAT(spi, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));

    EXPECT_FALSE(Block(spi, "extern \"C\" int tegra_spi_submit_async(").has("IOLockLock("));
    EXPECT_FALSE(Block(spi, "int submitRequest(").has("IOLockLock("));
    EXPECT_FALSE(Block(spi, "extern \"C\" int tegra_spi_transfer(").has("IOLockLock("));

    const CodeText launch = Block(spi, "void launchActiveBlock(");
    EXPECT_TRUE(launch.before("switch_mmio_write32_publish(b.regs, COMMAND1, cmd | CMD1_PIO);",
                              "IOSimpleLockUnlockEnableInterrupt(b.qLock, s);"));
    EXPECT_TRUE(launch.before("thread_call_enter_delayed(b.timeoutCall, deadline);",
                              "IOSimpleLockUnlockEnableInterrupt(b.qLock, s);"));

    const CodeText complete = Block(spi, "void completeCallEntry(");
    EXPECT_TRUE(complete.has("switch_bus_drain_done("));
    const CodeText drain =
        Block(SourceText("../../../kits/SwitchLock/SwitchBusQueue.h"), "void switch_bus_drain_done(");
    EXPECT_TRUE(drain.before("unlockBus(b, s);", "cb(ctx, status);"));
}

TEST(TegraSPISource, InitPublishesAtomicallyAndDoesNotLeakMappings)
{
    const std::string spi = SourceText("../TegraSPI.cpp");

    const CodeText setup = Block(spi, "IOLock *setupLock()");
    EXPECT_TRUE(setup.has("switch_lazy_lock(gSetupLock)"));

    const CodeText map = Block(spi, "bool mapRegisters()");
    EXPECT_TRUE(map.has("if (!gCar) gCar = switch_mmio_map(kCarPA, kCarSize);"));
    EXPECT_TRUE(map.has("if (!gPinmux) gPinmux = switch_mmio_map(kPinmuxPA, kPinmuxSize);"));
    EXPECT_TRUE(map.has("__atomic_store_n(&gSpi, switch_mmio_map(kSpiPA, kSpiSize), __ATOMIC_RELEASE);"));

    const CodeText bringUp = Block(spi, "int bringUp(");
    EXPECT_TRUE(bringUp.has("__atomic_store_n(&b.irqNub, nub, __ATOMIC_RELEASE);"));

    const CodeText init = Block(spi, "extern \"C\" int tegra_spi_init(");
    EXPECT_TRUE(init.has("__atomic_load_n(&b.initialized, __ATOMIC_ACQUIRE)"));
    EXPECT_TRUE(init.has("__atomic_store_n(&b.ready, true, __ATOMIC_RELEASE);"));
    EXPECT_TRUE(init.has("__atomic_store_n(&b.initialized, true, __ATOMIC_RELEASE);"));
}

TEST(TegraSPISource, SuspendDrainsThreadCallsBeforeClockGateAndTimeoutReadsLocked)
{
    const std::string spi = SourceText("../TegraSPI.cpp");

    const CodeText timeoutRead(switch_ios::test::Between(
        Body(spi, "void handleTimeout("), "const uint32_t myGen = b.wireGen;", "if ((trans & TRANS_RDY)"));
    EXPECT_TRUE(timeoutRead.before("switch_mmio_read32(b.regs, TRANS_STATUS)", "unlockBus(b, s);"));
    EXPECT_TRUE(timeoutRead.before("switch_mmio_read32(b.regs, INTR_MASK)", "unlockBus(b, s);"));

    const CodeText suspend = Block(spi, "extern \"C\" void tegra_spi_suspend(");
    EXPECT_TRUE(suspend.before("thread_call_cancel_wait(b.timeoutCall)", "thread_call_cancel_wait(b.pumpCall)"));
    EXPECT_TRUE(suspend.before("thread_call_cancel_wait(b.pumpCall)", "thread_call_cancel_wait(b.completeCall)"));
    EXPECT_TRUE(suspend.before("thread_call_cancel_wait(b.completeCall)", "b.irqNub->disableInterrupt(0);"));
    EXPECT_TRUE(suspend.before("b.irqNub->disableInterrupt(0);", "info.enable + 4"));

    const CodeText resume = Block(spi, "extern \"C\" void tegra_spi_resume(");
    EXPECT_TRUE(resume.has("b.doneHead != nullptr"));
    EXPECT_TRUE(resume.has("thread_call_enter(b.completeCall)"));
}
