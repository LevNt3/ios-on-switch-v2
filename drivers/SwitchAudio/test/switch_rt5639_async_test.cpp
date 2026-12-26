// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "../SwitchRT5639Async.h"

namespace {

using namespace switch_audio;
using testing::ElementsAre;

struct WireOp {
    bool isWrite = false;
    uint8_t reg = 0;
    uint16_t value = 0;
};

struct ReadResult {
    uint16_t tag = 0;
    uint16_t value = 0;
    bool ok = false;
};

struct BarrierResult {
    uint16_t tag = 0;
    bool ok = false;
};

struct FakeRt5639Bus {
    struct Host {
        FakeRt5639Bus *bus = nullptr;

        bool submitRead(uint8_t reg) const
        {
            if (bus->failNextSubmit > 0) {
                --bus->failNextSubmit;
                return false;
            }
            bus->wire.push_back({false, reg, 0});
            bus->hasInFlight = true;
            return true;
        }

        bool submitWrite(uint8_t reg, uint16_t value) const
        {
            if (bus->failNextSubmit > 0) {
                --bus->failNextSubmit;
                return false;
            }
            bus->wire.push_back({true, reg, value});
            bus->hasInFlight = true;
            return true;
        }

        void driveLdo(bool on) const
        {
            bus->ldoHistory.push_back(on);
        }

        void armProbeTimer(uint32_t ms) const
        {
            bus->timerArmed = true;
            bus->armedMs = ms;
            bus->timerArms.push_back(ms);
        }

        void cancelProbeTimer() const
        {
            bus->timerArmed = false;
            bus->armedMs = 0;
        }

        void enqueueProbeRegs(bool capture) const
        {
            bus->probeInitCapture.push_back(capture);
            bus->queue->enqueueWrite(0x00, 0x0000);
            bus->queue->enqueueWrite(kRt5639PrivateBase + 0x77, 0x9f00);
            if (capture)
                bus->queue->enqueueWrite(0x1c, 0x2f80);
        }

        void onReadComplete(uint16_t tag, uint16_t value, bool ok) const
        {
            bus->reads.push_back({tag, value, ok});
        }

        void onBarrier(uint16_t tag, bool ok) const
        {
            bus->barriers.push_back({tag, ok});
        }

        void onProbeComplete(bool ok) const
        {
            bus->probeDone.push_back(ok);
        }

        void onProbeFailed(uint16_t vendorId, int error) const
        {
            bus->probeFailedVendor = vendorId;
            bus->probeFailedError = error;
            ++bus->probeFailedCalls;
        }

        void onLost(const char *what, uint8_t reg, int error) const
        {
            bus->lostWhat = what;
            bus->lostReg = reg;
            bus->lostError = error;
            ++bus->lostCalls;
        }

        void onQueueDrained() const
        {
            ++bus->drainCalls;
        }
    };

    SwitchRT5639Queue<Host> *queue = nullptr;
    std::vector<WireOp> wire;
    std::vector<bool> ldoHistory;
    std::vector<uint32_t> timerArms;
    std::vector<bool> probeInitCapture;
    std::vector<bool> probeDone;
    std::vector<ReadResult> reads;
    std::vector<BarrierResult> barriers;
    std::string lostWhat;
    uint8_t lostReg = 0;
    int lostError = 0;
    uint32_t lostCalls = 0;
    uint16_t probeFailedVendor = 0;
    int probeFailedError = 0;
    uint32_t probeFailedCalls = 0;
    uint32_t drainCalls = 0;
    uint32_t armedMs = 0;
    uint32_t failNextSubmit = 0;
    bool timerArmed = false;
    bool hasInFlight = false;
};

class SwitchRt5639AsyncTest : public testing::Test {
protected:
    FakeRt5639Bus bus_;
    SwitchRT5639Queue<FakeRt5639Bus::Host> queue_;

    void SetUp() override
    {
        bus_.queue = &queue_;
        queue_.init(FakeRt5639Bus::Host{&bus_});
    }

    void completeWire(int status, uint16_t readValue = 0)
    {
        ASSERT_TRUE(bus_.hasInFlight);
        bus_.hasInFlight = false;
        queue_.onI2cComplete(status, readValue);
    }

    void fireProbeTimer()
    {
        ASSERT_TRUE(bus_.timerArmed);
        bus_.timerArmed = false;
        bus_.armedMs = 0;
        queue_.probeTimerFired();
    }
};

TEST_F(SwitchRt5639AsyncTest, ColdProbeArms400MsTimerThenReadsVendorIdAndInitRegs)
{
    queue_.beginProbe(false, true);
    EXPECT_TRUE(queue_.isProbing());
    EXPECT_TRUE(queue_.probeTimerPending());
    EXPECT_THAT(bus_.ldoHistory, ElementsAre(true));
    EXPECT_THAT(bus_.timerArms, ElementsAre(kRt5639LdoSettleMS));
    EXPECT_TRUE(bus_.wire.empty());

    fireProbeTimer();
    ASSERT_EQ(bus_.wire.size(), 1u);
    EXPECT_FALSE(bus_.wire[0].isWrite);
    EXPECT_EQ(bus_.wire[0].reg, kRt5639VendorId2Reg);

    completeWire(0, kRt5639VendorId2);
    EXPECT_THAT(bus_.probeInitCapture, ElementsAre(true));
    EXPECT_EQ(queue_.probePhase(), Rt5639ProbePhase::kInitRegs);

    // 4 wire ops: reg 0x00, PRIV_INDEX 0x77, PRIV_DATA 0x9f00, capture reg 0x1c.
    while (bus_.hasInFlight)
        completeWire(0);

    EXPECT_EQ(queue_.probePhase(), Rt5639ProbePhase::kReady);
    EXPECT_FALSE(queue_.busy());
    EXPECT_THAT(bus_.probeDone, ElementsAre(true));
    EXPECT_EQ(bus_.drainCalls, 1u);
    ASSERT_EQ(bus_.wire.size(), 5u);
    EXPECT_TRUE(bus_.wire[1].isWrite);
    EXPECT_EQ(bus_.wire[1].reg, 0x00u);
    EXPECT_EQ(bus_.wire[2].reg, kRt5639PrivIndex);
    EXPECT_EQ(bus_.wire[2].value, 0x0077u);
    EXPECT_EQ(bus_.wire[3].reg, kRt5639PrivData);
    EXPECT_EQ(bus_.wire[3].value, 0x9f00u);
    EXPECT_EQ(bus_.wire[4].reg, 0x1cu);
    EXPECT_EQ(bus_.wire[4].value, 0x2f80u);
}

TEST_F(SwitchRt5639AsyncTest, WarmResumeProbeSkips400MsTimerWhenVendorIdMatches)
{
    queue_.beginProbe(true, false);
    EXPECT_TRUE(queue_.isProbing());
    EXPECT_FALSE(queue_.probeTimerPending());
    EXPECT_TRUE(bus_.ldoHistory.empty());
    EXPECT_TRUE(bus_.timerArms.empty());
    ASSERT_EQ(bus_.wire.size(), 1u);
    EXPECT_EQ(bus_.wire[0].reg, kRt5639VendorId2Reg);

    completeWire(0, kRt5639VendorId2);
    while (bus_.hasInFlight)
        completeWire(0);

    EXPECT_EQ(queue_.probePhase(), Rt5639ProbePhase::kReady);
    EXPECT_THAT(bus_.probeDone, ElementsAre(true));
    EXPECT_TRUE(bus_.timerArms.empty());
    EXPECT_THAT(bus_.probeInitCapture, ElementsAre(false));
    EXPECT_EQ(bus_.wire.size(), 4u);
}

TEST_F(SwitchRt5639AsyncTest, WarmResumeProbeFallsBackToLdoSettleOnInitialNack)
{
    queue_.beginProbe(true, false);
    ASSERT_EQ(bus_.wire.size(), 1u);

    completeWire(-6, 0);
    EXPECT_EQ(queue_.probePhase(), Rt5639ProbePhase::kWaitLdo);
    EXPECT_THAT(bus_.ldoHistory, ElementsAre(true));
    EXPECT_THAT(bus_.timerArms, ElementsAre(kRt5639LdoSettleMS));
    EXPECT_FALSE(queue_.lost());

    fireProbeTimer();
    ASSERT_EQ(bus_.wire.size(), 2u);
    EXPECT_EQ(bus_.wire[1].reg, kRt5639VendorId2Reg);

    completeWire(0, kRt5639VendorId2);
    while (bus_.hasInFlight)
        completeWire(0);

    EXPECT_EQ(queue_.probePhase(), Rt5639ProbePhase::kReady);
    EXPECT_THAT(bus_.probeDone, ElementsAre(true));
}

TEST_F(SwitchRt5639AsyncTest, AbsentCodecDropsLdoMarksLostAndRejectsLaterOps)
{
    queue_.beginProbe(false, false);
    fireProbeTimer();
    ASSERT_EQ(bus_.wire.size(), 1u);

    completeWire(-6, 0x1234);
    EXPECT_TRUE(queue_.lost());
    EXPECT_EQ(queue_.probePhase(), Rt5639ProbePhase::kFailed);
    EXPECT_THAT(bus_.ldoHistory, ElementsAre(true, false));
    EXPECT_EQ(bus_.probeFailedCalls, 1u);
    EXPECT_EQ(bus_.probeFailedVendor, 0x1234u);
    EXPECT_EQ(bus_.probeFailedError, -6);
    EXPECT_THAT(bus_.probeDone, ElementsAre(false));
    EXPECT_FALSE(queue_.enqueueWrite(0x01, 0x0909));
    EXPECT_FALSE(queue_.enqueueUpdate(0x61, 1u, 1u));
    EXPECT_FALSE(queue_.enqueueRead(0xbf, 1));
}

TEST_F(SwitchRt5639AsyncTest, UpdateSkipsRedundantWriteAndMergesChangedBits)
{
    ASSERT_TRUE(queue_.enqueueUpdate(0x61, 0x00ff, 0x0055));
    ASSERT_EQ(bus_.wire.size(), 1u);
    EXPECT_FALSE(bus_.wire[0].isWrite);
    EXPECT_EQ(bus_.wire[0].reg, 0x61u);

    // Masked bits already equal 0x0055: no write issued.
    completeWire(0, 0x1255);
    EXPECT_EQ(bus_.wire.size(), 1u);
    EXPECT_FALSE(queue_.busy());
    EXPECT_EQ(bus_.drainCalls, 1u);

    // Masked bits differ: read phase followed by merged write 0x12aa.
    ASSERT_TRUE(queue_.enqueueUpdate(0x61, 0x00ff, 0x00aa));
    ASSERT_EQ(bus_.wire.size(), 2u);
    EXPECT_FALSE(bus_.wire[1].isWrite);
    completeWire(0, 0x1255);
    ASSERT_EQ(bus_.wire.size(), 3u);
    EXPECT_TRUE(bus_.wire[2].isWrite);
    EXPECT_EQ(bus_.wire[2].reg, 0x61u);
    EXPECT_EQ(bus_.wire[2].value, 0x12aau);
    completeWire(0);
    EXPECT_FALSE(queue_.busy());
    EXPECT_EQ(bus_.drainCalls, 2u);
}

TEST_F(SwitchRt5639AsyncTest, TransientErrorRetriesOnceAndSecondFailureMarksLost)
{
    ASSERT_TRUE(queue_.enqueueWrite(0x01, 0x0909));
    ASSERT_EQ(bus_.wire.size(), 1u);

    completeWire(-6);
    EXPECT_FALSE(queue_.lost());
    ASSERT_EQ(bus_.wire.size(), 2u);
    EXPECT_TRUE(bus_.wire[1].isWrite);
    EXPECT_EQ(bus_.wire[1].reg, 0x01u);
    EXPECT_EQ(bus_.wire[1].value, 0x0909u);

    completeWire(0);
    EXPECT_FALSE(queue_.lost());
    EXPECT_EQ(bus_.lostCalls, 0u);

    // Two consecutive failures mark the codec lost and fail queued reads and barriers.
    ASSERT_TRUE(queue_.enqueueWrite(0x02, 0x0808));
    ASSERT_TRUE(queue_.enqueueRead(0xbf, 7));
    ASSERT_TRUE(queue_.enqueueBarrier(9));
    completeWire(-6);
    completeWire(-6);

    EXPECT_TRUE(queue_.lost());
    EXPECT_EQ(bus_.lostCalls, 1u);
    EXPECT_EQ(bus_.lostWhat, "write");
    EXPECT_EQ(bus_.lostReg, 0x02u);
    EXPECT_EQ(bus_.lostError, -6);
    ASSERT_EQ(bus_.reads.size(), 1u);
    EXPECT_EQ(bus_.reads[0].tag, 7u);
    EXPECT_FALSE(bus_.reads[0].ok);
    ASSERT_EQ(bus_.barriers.size(), 1u);
    EXPECT_EQ(bus_.barriers[0].tag, 9u);
    EXPECT_FALSE(bus_.barriers[0].ok);
}

TEST_F(SwitchRt5639AsyncTest, CancelPendingWhileInFlightDiscardsStaleCompletionAndRunsNewOps)
{
    ASSERT_TRUE(queue_.enqueueWrite(0x01, 0x1111));
    ASSERT_TRUE(queue_.enqueueWrite(0x02, 0x2222));
    ASSERT_TRUE(queue_.enqueueRead(0xbf, 42));
    ASSERT_EQ(bus_.wire.size(), 1u);
    EXPECT_EQ(bus_.wire[0].reg, 0x01u);

    queue_.cancelPending();
    EXPECT_EQ(queue_.queuedCount(), 0u);

    // Enqueue a post-cancel quiesce write while the cancelled wire transfer is still completing.
    ASSERT_TRUE(queue_.enqueueWrite(0x61, 0x0000));
    EXPECT_EQ(bus_.wire.size(), 1u);

    // Stale completion (even with error) is discarded; the post-cancel write immediately launches.
    completeWire(-6);
    EXPECT_FALSE(queue_.lost());
    EXPECT_TRUE(bus_.reads.empty());
    ASSERT_EQ(bus_.wire.size(), 2u);
    EXPECT_TRUE(bus_.wire[1].isWrite);
    EXPECT_EQ(bus_.wire[1].reg, 0x61u);
    EXPECT_EQ(bus_.wire[1].value, 0x0000u);

    completeWire(0);
    EXPECT_FALSE(queue_.busy());
    EXPECT_EQ(bus_.drainCalls, 1u);
}

}  // namespace
