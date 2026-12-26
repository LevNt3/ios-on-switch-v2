// TegraAPBDMA's interface stays what its users were written against (the UART channels, I2C3), and
// the word transfers (UART-D and I2C3 once, the rails' ring) are programmed as Linux's tegra20-apb-dma.c programs
// DMA_DEV_TO_MEM with a 4-byte slave width and maxburst 1 (no register model here: the source is checked).
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <type_traits>

#include "../TegraAPBDMA.h"
#include "bazel/testing/source_text.h"

// The fixed channels and request lines (tegra210.dtsi dmas = <&apbdma N>).
static_assert(TEGRA_APBDMA_CH_UARTB_RX == 0);
static_assert(TEGRA_APBDMA_CH_UARTC_RX == 1);
static_assert(TEGRA_APBDMA_CH_UARTD_TX == 2);
static_assert(TEGRA_APBDMA_CH_UARTD_RX == 3);
static_assert(TEGRA_APBDMA_CH_I2C3_RX == 4);
static_assert(TEGRA_APBDMA_REQ_UARTB == 9);
static_assert(TEGRA_APBDMA_REQ_UARTC == 10);
static_assert(TEGRA_APBDMA_REQ_UARTD == 19);
static_assert(TEGRA_APBDMA_REQ_I2C3 == 23);  // tegra210.dtsi i2c@7000c500 dmas

// The calls the UART drivers use, with the signatures they were written against.
static_assert(std::is_same_v<decltype(&tegra_apbdma_start_rx_words),
                             bool (*)(tegra_apbdma_channel *, uint32_t, unsigned, uint32_t, uint32_t)>);
static_assert(std::is_same_v<decltype(&tegra_apbdma_start_rx_words_ring),
                             void (*)(tegra_apbdma_channel *, uint32_t, unsigned, uint32_t, uint32_t)>);
static_assert(std::is_same_v<decltype(&tegra_apbdma_start_once),
                             void (*)(tegra_apbdma_channel *, uint32_t, unsigned, uint32_t, uint32_t)>);
static_assert(std::is_same_v<decltype(&tegra_apbdma_alloc), bool (*)(uint32_t, tegra_apbdma_buffer *)>);
static_assert(std::is_same_v<decltype(&tegra_apbdma_free), void (*)(tegra_apbdma_buffer *)>);
static_assert(std::is_same_v<decltype(&tegra_apbdma_generation), uint32_t (*)(const tegra_apbdma_channel *)>);
static_assert(
    std::is_same_v<decltype(&tegra_apbdma_open),
                   tegra_apbdma_channel *(*)(unsigned, IOWorkLoop *, tegra_apbdma_handler, void *, char *, size_t)>);

using switch_ios::test::Body;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

TEST(TegraAPBDMA, RxWordsProgrammedAsLinux)
{
    const std::string source = SourceText("../TegraAPBDMA.cpp");
    const std::string rx = Body(source, "bool startRxWords(");
    // APB 32-bit with the address fixed, AHB 32-bit single-word bursts, flow-controlled on the request line, no DIR bit
    // (device to memory).
    EXPECT_THAT(rx, HasSubstr("APBSEQ_BUS_WIDTH_32 | APBSEQ_WRAP_WORD_1"));
    EXPECT_THAT(rx, HasSubstr("AHBSEQ_INTR_ENB | AHBSEQ_BUS_WIDTH_32 | AHBSEQ_BURST_1"));
    EXPECT_THAT(rx, HasSubstr("CSR_IE_EOC | once | CSR_FLOW"));
    EXPECT_THAT(rx, Not(HasSubstr("CSR_DIR")));
    EXPECT_THAT(rx, HasSubstr("validTransferSize("));
    EXPECT_THAT(rx, HasSubstr("switch_mmio_write32_publish(ch->regs, CSR, csr | CSR_ENB)"));
    EXPECT_THAT(source, HasSubstr("APBSEQ_BUS_WIDTH_32 = 2u << 28"));
    // A transfer once; the ring the same, continuous.
    EXPECT_THAT(Body(source, "bool tegra_apbdma_start_rx_words("), HasSubstr("return startRxWords("));
    EXPECT_THAT(Body(source, "bool tegra_apbdma_start_rx_words("), HasSubstr("CSR_ONCE)"));
    EXPECT_THAT(Body(source, "void tegra_apbdma_start_rx_words_ring("), HasSubstr("size, 0)"));
}

TEST(TegraAPBDMA, SuspendLockingChannelGenerationAndFastIrq)
{
    const std::string source = SourceText("../TegraAPBDMA.cpp");

    const std::string suspend = Body(source, "extern \"C\" void tegra_apbdma_suspend(");
    const size_t lockPos = suspend.find("IOSimpleLockLockDisableInterrupt(gHwLock)");
    const size_t suspendedPos = suspend.find("__atomic_store_n(&gSuspended, true, __ATOMIC_RELEASE)");
    const size_t resetPos = suspend.find("switch_car_reset_assert(kClock)");
    const size_t clockOffPos = suspend.find("switch_car_clock_disable(kClock)");
    ASSERT_NE(lockPos, std::string::npos);
    ASSERT_NE(suspendedPos, std::string::npos);
    ASSERT_NE(resetPos, std::string::npos);
    ASSERT_NE(clockOffPos, std::string::npos);
    EXPECT_LT(lockPos, suspendedPos);
    EXPECT_LT(suspendedPos, resetPos);
    EXPECT_LT(resetPos, clockOffPos);

    const std::string stop = Body(source, "void stopChannelHwLocked(");
    const size_t busyWaitPos = stop.find("switch_mmio_wait32(ch->regs, STATUS, STATUS_BUSY, 0");
    const size_t clearEocPos = stop.find("STATUS_ISE_EOC");
    ASSERT_NE(busyWaitPos, std::string::npos);
    ASSERT_NE(clearEocPos, std::string::npos);
    EXPECT_LT(busyWaitPos, clearEocPos);

    const std::string irq = Body(source, "void dmaInterrupt(");
    EXPECT_THAT(irq, HasSubstr("__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE)"));
    EXPECT_THAT(irq, Not(HasSubstr("hwClocked()")));
    EXPECT_THAT(irq, Not(HasSubstr("switch_car_")));
    EXPECT_THAT(irq, HasSubstr("__atomic_fetch_add(&ch->interrupts, 1u, __ATOMIC_RELEASE)"));
    const size_t unlockIrqPos = irq.find("IOSimpleLockUnlockEnableInterrupt(ch->lock");
    const size_t callHandlerPos = irq.find("handler(context)");
    ASSERT_NE(unlockIrqPos, std::string::npos);
    ASSERT_NE(callHandlerPos, std::string::npos);
    EXPECT_LT(unlockIrqPos, callHandlerPos);

    const std::string open = Body(source, "tegra_apbdma_channel *tegra_apbdma_open(");
    const size_t openUnlockPos = open.find("IOLockUnlock(lock)");
    const size_t nubPos = open.find("switch_interrupt_nub(");
    ASSERT_NE(openUnlockPos, std::string::npos);
    ASSERT_NE(nubPos, std::string::npos);
    EXPECT_LT(openUnlockPos, nubPos);

    const std::string once = Body(source, "bool startOnce(");
    EXPECT_THAT(once, HasSubstr("validTransferSize("));
    EXPECT_THAT(once, HasSubstr("switch_mmio_write32_publish(ch->regs, CSR, csr | CSR_ENB)"));
}
