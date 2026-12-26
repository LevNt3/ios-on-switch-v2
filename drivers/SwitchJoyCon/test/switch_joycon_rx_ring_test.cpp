// The rail's RX ring takes (SwitchJoyConRxRing.h): new words across the wrap, a channel whose end of count is not
// counted yet at the wrap, and a channel that lapped untaken words.
#include <gtest/gtest.h>

#include <cstdint>

#include "../SwitchJoyConRxRing.h"

namespace {

constexpr uint32_t kWords = 4096;  // a 16 KiB ring

TEST(SwitchJoyConRxRing, TakesTheWordsSinceTheLastTake)
{
    const switch_joycon_rx_take take = switch_joycon_rx_ring_take(kWords, 100, 161 * 4, 0, 100);
    EXPECT_EQ(take.from, 100u);
    EXPECT_EQ(take.count, 61u);
    EXPECT_FALSE(take.overrun);
}

TEST(SwitchJoyConRxRing, TakesAcrossTheWrap)
{
    // 61 words from word 4070: 26 to the end, 35 from the start, the wrap's end of count counted.
    const switch_joycon_rx_take take = switch_joycon_rx_ring_take(kWords, 4070, 35 * 4, 1, 4070);
    EXPECT_EQ(take.from, 4070u);
    EXPECT_EQ(take.count, 61u);
    EXPECT_FALSE(take.overrun);
}

TEST(SwitchJoyConRxRing, ToleratesAnEndOfCountNotCountedYet)
{
    // The counter reloads a little before STATUS shows the end of count, so a take right at the wrap sees 0.
    const switch_joycon_rx_take atWrap = switch_joycon_rx_ring_take(kWords, 4070, 0, 0, 4070);
    EXPECT_EQ(atWrap.count, 26u);
    EXPECT_FALSE(atWrap.overrun);
    const switch_joycon_rx_take after = switch_joycon_rx_ring_take(kWords, 4070, 35 * 4, 0, 4070);
    EXPECT_EQ(after.count, 61u);
    EXPECT_FALSE(after.overrun);
}

TEST(SwitchJoyConRxRing, NothingNewIsNoOverrun)
{
    const switch_joycon_rx_take take = switch_joycon_rx_ring_take(kWords, 500, 500 * 4, 3, 3 * kWords + 500);
    EXPECT_EQ(take.count, 0u);
    EXPECT_FALSE(take.overrun);
}

TEST(SwitchJoyConRxRing, AChannelThatLappedTheTakesIsAnOverrun)
{
    // Exactly one ring since the last take: no new words show, but the extra lap does.
    EXPECT_TRUE(switch_joycon_rx_ring_take(kWords, 500, 500 * 4, 1, 500).overrun);
    // More than a ring: the words that show are the last pass's, the lap before them lost.
    EXPECT_TRUE(switch_joycon_rx_ring_take(kWords, 500, 600 * 4, 1, 500).overrun);
}

struct FakeDmaChannel {
    struct Step {
        uint32_t gen;
        uint32_t interrupts;
        uint32_t moved;
        bool endPending;
    };

    const Step *steps;
    unsigned count;
    mutable unsigned idx = 0;
    mutable bool advanceOnInterrupts = false;
    mutable unsigned irqReads = 0;
    mutable unsigned movedReads = 0;

    const Step &cur() const
    {
        return steps[idx < count ? idx : count - 1];
    }

    static uint32_t readGen(const void *ctx)
    {
        return static_cast<const FakeDmaChannel *>(ctx)->cur().gen;
    }

    static uint32_t readInterrupts(const void *ctx)
    {
        const auto *ch = static_cast<const FakeDmaChannel *>(ctx);
        const uint32_t v = ch->cur().interrupts;
        ++ch->irqReads;
        if (ch->advanceOnInterrupts && ch->idx + 1 < ch->count)
            ++ch->idx;
        return v;
    }

    static uint32_t readMoved(const void *ctx, bool *endPending)
    {
        const auto *ch = static_cast<const FakeDmaChannel *>(ctx);
        const Step &s = ch->cur();
        if (endPending)
            *endPending = s.endPending;
        const uint32_t v = s.moved;
        ++ch->movedReads;
        if (!ch->advanceOnInterrupts && ch->idx + 1 < ch->count)
            ++ch->idx;
        return v;
    }
};

TEST(SwitchJoyConRxRing, SnapshotRetriesCrossCpuWrapWithoutPhantomOverrun)
{
    // Race: CPU2 reads pre-wrap moved=4092*4 (irq0=0), then CPU0 takes wrap IRQ (irq1=1, moved=12*4).
    // Naive take(4096, 4070, 4092*4, 1, 4070) falsely reports overrun=true; snapshot must retry and succeed.
    EXPECT_TRUE(switch_joycon_rx_ring_take(kWords, 4070, 4092 * 4, 1, 4070).overrun);

    const FakeDmaChannel::Step steps[] = {
        {7, 0, 4092 * 4, false},  // attempt 0: pre-wrap moved, then CPU0 wraps before irq1
        {7, 1, 12 * 4, false},    // attempt 1: stable post-wrap state
    };
    FakeDmaChannel ch = {steps, 2};
    const switch_joycon_rx_snapshot snap =
        switch_joycon_rx_ring_snapshot(kWords, 4070, 4070, 0, 7, &ch, &FakeDmaChannel::readGen,
                                       &FakeDmaChannel::readInterrupts, &FakeDmaChannel::readMoved);
    EXPECT_TRUE(snap.valid);
    EXPECT_FALSE(snap.take.overrun);
    EXPECT_EQ(snap.take.from, 4070u);
    EXPECT_EQ(snap.take.count, 38u);  // 26 to end + 12 from start
    EXPECT_EQ(snap.laps, 1u);
}

TEST(SwitchJoyConRxRing, SnapshotRetriesWrapBetweenWordTransferAndEoc)
{
    // Race: WORD_TRANSFER read pre-wrap (4094*4) right before hardware wrapped and latched STATUS_ISE_EOC=true.
    // Re-read sees moved2=4*4 < 4094*4 and retries into the stable post-wrap state.
    const FakeDmaChannel::Step steps[] = {
        {3, 0, 4094 * 4, true},  // torn: pre-wrap moved with EOC already latched
        {3, 0, 4 * 4, true},     // moved2 < moved -> triggers retry
        {3, 0, 4 * 4, true},     // attempt 1: post-wrap moved + EOC pending
        {3, 0, 4 * 4, true},     // moved2 == moved -> stable
    };
    FakeDmaChannel ch = {steps, 4};
    const switch_joycon_rx_snapshot snap =
        switch_joycon_rx_ring_snapshot(kWords, 4070, 4070, 0, 3, &ch, &FakeDmaChannel::readGen,
                                       &FakeDmaChannel::readInterrupts, &FakeDmaChannel::readMoved);
    EXPECT_TRUE(snap.valid);
    EXPECT_FALSE(snap.take.overrun);
    EXPECT_EQ(snap.take.count, 30u);  // 26 to end + 4 from start
    EXPECT_EQ(snap.laps, 1u);
}

TEST(SwitchJoyConRxRing, SnapshotAbortsOnGenerationChangeAndStillDetectsTrueOverrun)
{
    const FakeDmaChannel::Step genMoved[] = {
        {5, 0, 100 * 4, false},
        {6, 0, 0, false},
    };
    FakeDmaChannel stopped = {genMoved, 2};
    const switch_joycon_rx_snapshot invalid =
        switch_joycon_rx_ring_snapshot(kWords, 50, 50, 0, 5, &stopped, &FakeDmaChannel::readGen,
                                       &FakeDmaChannel::readInterrupts, &FakeDmaChannel::readMoved);
    EXPECT_FALSE(invalid.valid);

    // Genuine +1 ring overrun with stable generation and interrupts.
    const FakeDmaChannel::Step lapped[] = {
        {9, 1, 600 * 4, false},
    };
    FakeDmaChannel overrun = {lapped, 1};
    const switch_joycon_rx_snapshot snap =
        switch_joycon_rx_ring_snapshot(kWords, 500, 500, 0, 9, &overrun, &FakeDmaChannel::readGen,
                                       &FakeDmaChannel::readInterrupts, &FakeDmaChannel::readMoved);
    EXPECT_TRUE(snap.valid);
    EXPECT_TRUE(snap.take.overrun);
}

}  // namespace
