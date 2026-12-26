// TegraI2C's bus table (kBus), TRM clock bring-up order, and async queue / ISR / DMA / SC7 source invariants.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <regex>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::Block;
using switch_ios::test::Body;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(TegraI2CSource, SingleMasterBusesAreChained)
{
    const std::string table = Between(SourceText("../TegraI2C.cpp"), "constexpr BusInfo kBus[kBuses] = {", "};");
    // One entry per bus: "{base, ..., chained, request, channel},  // name".
    std::vector<std::string> chained;
    const std::regex entry(R"(\{\s*(0x[0-9a-fA-F]+),[^{}]*?,\s*(true|false),[^{}]*\})");
    unsigned buses = 0;
    for (std::sregex_iterator it(table.begin(), table.end(), entry), end; it != end; ++it) {
        ++buses;
        if ((*it)[2] == "true")
            chained.push_back((*it)[1]);
    }
    EXPECT_EQ(buses, 5u) << "the five Tegra210 I2C controllers";
    EXPECT_EQ(chained, (std::vector<std::string>{"0x0000", "0x0400", "0x0500", "0x0700"}))
        << "I2C1-I2C4 are chained; multi-master I2C5 stays unchained";
}

// TRM 5.1.7 "To set up a non-boot device": reset asserted, clock enabled, divisor, 2 us, source, 2 us, reset released;
// the clock is never gated while it is set up.
TEST(TegraI2CSource, AControllerClockComesUpInTheTrmOrder)
{
    const std::string body = Body(SourceText("../TegraI2C.cpp"), "void clockEnable(const BusInfo &info)");
    const std::vector<std::string> steps = {
        "w32(gCar, info.reset, bit);",
        "w32(gCar, info.enable, bit);",
        "w32(gCar, info.source, (r32(gCar, info.source) & ~0xffffu) | divisor);",
        "IODelay(2);",
        "w32(gCar, info.source, (6u << 29) | divisor);",
        "IODelay(2);",
        "w32(gCar, info.reset + 4, bit);",
    };
    size_t at = 0;
    for (const auto &step : steps) {
        const size_t next = body.find(step, at);
        ASSERT_NE(next, std::string::npos) << step << " after " << at << " in\n" << body;
        at = next + step.size();
    }
    EXPECT_EQ(body.find("info.enable + 4"), std::string::npos) << "the clock gated during its set-up";
}

TEST(TegraI2CSource, FilterOnlyIsrWithoutIrqLockOrDmaDoneSource)
{
    const std::string source = SourceText("../TegraI2C.cpp");
    EXPECT_THAT(source, HasSubstr("nub->registerInterrupt(0,"));
    EXPECT_THAT(source, HasSubstr("thread_wakeup("));
    EXPECT_THAT(source, Not(HasSubstr("dmb sy")));
    EXPECT_THAT(source, HasSubstr("dmb oshst"));
    EXPECT_THAT(source, HasSubstr("__atomic_fetch_add(&b.interrupts"));
    EXPECT_THAT(source, Not(HasSubstr("irqLock")));
    EXPECT_THAT(source, Not(HasSubstr("dmaDoneSource")));
    EXPECT_THAT(source, Not(HasSubstr("switch_dcache_clean_invalidate")));
    EXPECT_THAT(source, HasSubstr("switch_dcache_invalidate("));

    const CodeText packet = Block(source, "void launchPacket(");
    EXPECT_TRUE(packet.has("const bool drainAtEnd = (in != nullptr) && (len + 3) / 4 <= kFifoWords;"));
    EXPECT_TRUE(
        packet.before("__atomic_store_n(&b.state, kStateActive | kStateNeedPacket", "w32(b.regs, TX_FIFO, PKT0_I2C);"));
    EXPECT_TRUE(packet.before("w32(b.regs, TX_FIFO, PKT0_I2C);", "w32(b.regs, INT_MASK, mask);"));
    EXPECT_TRUE(packet.before("w32(b.regs, INT_MASK, mask);", "unlockBus(b, s);"));
    EXPECT_TRUE(packet.before("enterThreadCallDelayed(b.timeoutCall, deadline);", "unlockBus(b, s);"));
    EXPECT_FALSE(packet.has("disableIrq("));
    EXPECT_FALSE(packet.has("enableIrq("));

    const CodeText chain = Block(source, "bool launchChain(");
    EXPECT_TRUE(
        chain.before("__atomic_store_n(&b.dmaArmedGen, dmaGen, __ATOMIC_RELEASE);", "tegra_apbdma_start_rx_words("));
    EXPECT_TRUE(chain.has("!tegra_apbdma_start_rx_words("));
    EXPECT_TRUE(chain.before("w32(b.regs, TX_FIFO, PKT0_I2C);", "w32(b.regs, INT_MASK, mask);"));
    EXPECT_TRUE(chain.before("w32(b.regs, INT_MASK, mask);", "unlockBus(b, s);"));
    EXPECT_TRUE(chain.before("enterThreadCallDelayed(b.timeoutCall, deadline);", "unlockBus(b, s);"));

    const CodeText dmaCopy = Block(source, "void finishDmaCopy(");
    EXPECT_EQ(dmaCopy.count("dmaInvalidate("), 1u);
}

TEST(TegraI2CSource, AsyncQueueNeverHoldsIOLockAcrossTransfers)
{
    const std::string header = SourceText("../TegraI2C.h");
    EXPECT_THAT(header, HasSubstr("typedef void (*tegra_i2c_callback)(void *ctx, int status);"));
    EXPECT_THAT(header, HasSubstr("struct tegra_i2c_request"));
    EXPECT_THAT(header, HasSubstr("int tegra_i2c_submit_async(unsigned bus, struct tegra_i2c_request *req);"));

    const std::string source = SourceText("../TegraI2C.cpp");
    EXPECT_THAT(source, HasSubstr("IOSimpleLockLockDisableInterrupt(b.qLock)"));
    EXPECT_THAT(source, HasSubstr("THREAD_CALL_OPTIONS_ONCE"));

    EXPECT_FALSE(Block(source, "extern \"C\" int tegra_i2c_submit_async(").has("IOLockLock("));
    EXPECT_FALSE(Block(source, "int submitRequest(").has("IOLockLock("));
    EXPECT_FALSE(Block(source, "extern \"C\" int tegra_i2c_transfer(").has("IOLockLock("));

    const CodeText complete = Block(source, "void completeCallEntry(");
    EXPECT_TRUE(complete.has("switch_bus_drain_done("));
    const CodeText drain =
        Block(SourceText("../../../kits/SwitchLock/SwitchBusQueue.h"), "void switch_bus_drain_done(");
    EXPECT_TRUE(drain.before("unlockBus(b, s);", "cb(ctx, status);"));
}

TEST(TegraI2CSource, PrimaryIrqReadsBackIntStatusBeforeCompletion)
{
    const std::string source = SourceText("../TegraI2C.cpp");
    const CodeText isr = Block(source, "void handleBusInterrupt(");
    EXPECT_GE(isr.count("(void)r32(b.regs, INT_STATUS);"), 5u);
    EXPECT_TRUE(isr.before("w32(b.regs, INT_STATUS, status); (void)r32(b.regs, INT_STATUS); finishErrorLocked(",
                           "completeBitLocked("));
    EXPECT_TRUE(isr.has("w32(b.regs, INT_STATUS, status); (void)r32(b.regs, INT_STATUS); completeBitLocked("));
}

TEST(TegraI2CSource, DmaGenerationTokenGuardsStaleCallbacks)
{
    const std::string source = SourceText("../TegraI2C.cpp");
    const CodeText dma = Block(source, "void dmaEnded(");
    EXPECT_TRUE(dma.has("__atomic_fetch_add(&b->interrupts, 1u, __ATOMIC_RELAXED);"));
    EXPECT_TRUE(dma.has("__atomic_load_n(&b->dmaArmedGen, __ATOMIC_ACQUIRE)"));
    EXPECT_TRUE(dma.has("b->activeDmaGen != gen"));
    EXPECT_TRUE(dma.before("__atomic_store_n(&b->dmaArmedGen, 0u, __ATOMIC_RELEASE);", "completeBitLocked("));

    EXPECT_TRUE(
        Block(source, "void finishErrorLocked(").has("__atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);"));
    EXPECT_TRUE(Block(source, "void handleTimeout(").has("__atomic_store_n(&b.dmaArmedGen, 0u, __ATOMIC_RELEASE);"));
}

TEST(TegraI2CSource, Sc7SuspendAvoidsHoldingIOLocksAndPreservesI2C5Clock)
{
    const std::string source = SourceText("../TegraI2C.cpp");
    const CodeText suspend = Block(source, "extern \"C\" void tegra_i2c_suspend(void)");
    EXPECT_FALSE(suspend.has("IOLockLock("));
    EXPECT_TRUE(suspend.has("b.suspended = true;"));
    EXPECT_TRUE(suspend.before("b.suspended = true;", "waitBusIdle(b);"));
    EXPECT_TRUE(suspend.before("thread_call_cancel_wait(b.timeoutCall)", "thread_call_cancel_wait(b.pumpCall)"));
    EXPECT_TRUE(suspend.before("thread_call_cancel_wait(b.pumpCall)", "thread_call_cancel_wait(b.completeCall)"));
    EXPECT_TRUE(suspend.before("thread_call_cancel_wait(b.completeCall)", "disableIrq(b);"));
    EXPECT_TRUE(suspend.has("b.savedClkSource = r32(gCar, info.source);"));
    EXPECT_TRUE(
        suspend.before("b.savedClkDivisor = r32(b.regs, CLK_DIVISOR);", "w32(gCar, info.enable + 4, 1u << info.bit);"));
    EXPECT_TRUE(suspend.before("w32(b.regs, INT_MASK, 0);", "w32(gCar, info.enable + 4, 1u << info.bit);"));
    EXPECT_TRUE(suspend.before("w32(gCar, info.enable + 4, 1u << info.bit);", "(void)r32(gCar, info.enableState);"));

    const CodeText resume = Block(source, "extern \"C\" void tegra_i2c_resume(void)");
    EXPECT_TRUE(resume.has("if (bus == 5 && !b.owned)"));
    EXPECT_TRUE(resume.has("resumeFirmwareBus(bus, b, info);"));
    EXPECT_TRUE(resume.has("b.suspended = false;"));
    EXPECT_TRUE(resume.has("enterThreadCall(b.pumpCall);"));
    EXPECT_TRUE(resume.has("enterThreadCall(b.completeCall);"));

    const CodeText fwResume = Block(source, "int resumeFirmwareBus(");
    EXPECT_TRUE(fwResume.before("ensureDvfsClockForPwrI2c();", "if (clockRunning(info))"));
    EXPECT_TRUE(fwResume.before("if (clockRunning(info))", "if (b.savedClockValid)"));
    EXPECT_TRUE(fwResume.has("restoreClockSource(info, b.savedClkSource);"));
    EXPECT_FALSE(fwResume.has("padConfig("));

    const CodeText finishOk = Block(source, "void finishSuccessLocked(");
    EXPECT_TRUE(finishOk.has("failStartActive(b, err, true);"));

    const CodeText completeBit = Block(source, "void completeBitLocked(");
    EXPECT_FALSE(completeBit.has("finishDmaCopy("));
    EXPECT_TRUE(completeBit.has("b.pumpOwnsDmaFinish = true;"));

    const CodeText timeoutRead(switch_ios::test::Between(Body(source, "void handleTimeout("),
                                                         "const uint32_t myGen = b.wireGen;", "const LockState s2"));
    EXPECT_TRUE(timeoutRead.before("r32(b.regs, INT_STATUS)", "unlockBus(b, s);"));
    EXPECT_TRUE(timeoutRead.before("r32(b.regs, INT_MASK)", "unlockBus(b, s);"));

    const CodeText finalXfer = Block(source, "extern \"C\" int tegra_i2c_final_transfer(");
    EXPECT_TRUE(finalXfer.has("switch_can_sleep_context()"));
    EXPECT_TRUE(finalXfer.has("ensureBusClockedForFinal(bus, b);"));

    const CodeText takeFinal = Block(source, "void takeBusFinal(");
    EXPECT_TRUE(takeFinal.has("cancelThreadCall(b.pumpCall);"));
    EXPECT_TRUE(takeFinal.before("if (!canSleep) {", "cancelThreadCall(b.pumpCall);"));
    EXPECT_TRUE(takeFinal.before("waitBusIdle(b);", "thread_call_cancel_wait(b.pumpCall)"));
}

TEST(TegraI2CSource, WaitClearUsesMmioHelperOpenDmaSkipsWorkLoopAndInitPublishesAtomically)
{
    const std::string source = SourceText("../TegraI2C.cpp");
    EXPECT_TRUE(Block(source, "bool waitClear(").has("switch_mmio_wait32(b.regs, reg, bits, 0u, us)"));
    EXPECT_THAT(source, Not(HasSubstr("nowUs(")));

    const CodeText openDma = Block(source, "bool openDma(");
    EXPECT_TRUE(openDma.has("tegra_apbdma_open(info.dmaChannel, nullptr, &dmaEnded, &b"));
    EXPECT_FALSE(openDma.has("workLoop()"));

    const CodeText init = Block(source, "extern \"C\" int tegra_i2c_init(");
    EXPECT_TRUE(init.has("__atomic_load_n(&b.setupDone, __ATOMIC_ACQUIRE)"));
    EXPECT_TRUE(init.has("__atomic_store_n(&b.ready, true, __ATOMIC_RELEASE);"));
    EXPECT_TRUE(init.has("__atomic_store_n(&b.setupDone, true, __ATOMIC_RELEASE);"));
}
