// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>

#include "../SwitchAsyncPresent.h"
#include "../SwitchDirectSlotOwner.h"
#include "bazel/testing/source_text.h"

using switch_display::AsyncPresentPipeline;
using switch_display::AsyncPresentStage;
using switch_display::DirectSlotOwner;
using switch_display::SpscQueue;
using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

namespace {

TEST(AsyncPresentPipeline, TwoSlotOverlapAndFullStateTransitions)
{
    AsyncPresentPipeline<uintptr_t> pipe;
    EXPECT_TRUE(pipe.canQueuePrepare());
    EXPECT_TRUE(pipe.canOffer());
    EXPECT_FALSE(pipe.busy());

    const uint64_t g0 = pipe.generation();
    const int s0 = pipe.queuePrepare(0x1000, 10, true);
    ASSERT_NE(s0, AsyncPresentPipeline<uintptr_t>::kNone);
    EXPECT_FALSE(pipe.canQueuePrepare());
    ASSERT_NE(pipe.preparingSlot(), nullptr);
    EXPECT_EQ(pipe.preparingSlot()->stage, AsyncPresentStage::Queued);

    EXPECT_TRUE(pipe.markPreparing(s0, g0));
    EXPECT_EQ(pipe.preparingSlot()->stage, AsyncPresentStage::Preparing);
    EXPECT_FALSE(pipe.markPreparing(s0, g0));
    EXPECT_TRUE(pipe.markPrepared(s0, g0, 4, true));
    EXPECT_TRUE(pipe.hasPrepared());
    EXPECT_EQ(pipe.preparingSlot()->directEntry, 4);

    const int flight0 = pipe.promotePreparedToInFlight();
    EXPECT_EQ(flight0, s0);
    EXPECT_TRUE(pipe.hasInFlight());
    EXPECT_FALSE(pipe.canOffer());
    EXPECT_TRUE(pipe.canQueuePrepare());
    EXPECT_EQ(pipe.inFlightSlot()->stage, AsyncPresentStage::Offered);

    // Swap N+1 prepares on the second slot while swap N is still in flight.
    const int s1 = pipe.queuePrepare(0x2000, 20, false);
    ASSERT_NE(s1, AsyncPresentPipeline<uintptr_t>::kNone);
    EXPECT_NE(s1, flight0);
    EXPECT_TRUE(pipe.ownsRequest(0x1000));
    EXPECT_TRUE(pipe.ownsRequest(0x2000));
    EXPECT_TRUE(pipe.markPrepared(s1, g0, 5, true));
    EXPECT_EQ(pipe.promotePreparedToInFlight(), AsyncPresentPipeline<uintptr_t>::kNone);

    // Swap N completes and latches; swap N+1 promotes immediately.
    EXPECT_TRUE(pipe.markInFlightCompleted());
    EXPECT_EQ(pipe.inFlightSlot()->stage, AsyncPresentStage::Completed);
    EXPECT_TRUE(pipe.markInFlightLatched());
    EXPECT_FALSE(pipe.hasInFlight());
    EXPECT_TRUE(pipe.canOffer());

    const int flight1 = pipe.promotePreparedToInFlight();
    EXPECT_EQ(flight1, s1);
    EXPECT_EQ(pipe.inFlightSlot()->request, 0x2000u);
    EXPECT_TRUE(pipe.markInFlightLatched());
    EXPECT_FALSE(pipe.busy());
}

TEST(AsyncPresentPipeline, DirectVisibleFastPathAndCancelDropsStaleWorkerResults)
{
    AsyncPresentPipeline<uintptr_t> pipe;
    const uint64_t g0 = pipe.generation();
    const int s0 = pipe.queuePrepare(0x1111, 1, true);
    ASSERT_NE(s0, AsyncPresentPipeline<uintptr_t>::kNone);
    EXPECT_TRUE(pipe.markPrepared(s0, g0, 3, true));
    EXPECT_TRUE(pipe.completePreparedDirectVisible());
    EXPECT_FALSE(pipe.busy());

    const int s1 = pipe.queuePrepare(0x2222, 2, true);
    ASSERT_NE(s1, AsyncPresentPipeline<uintptr_t>::kNone);
    const uint64_t g1 = pipe.cancelPreparing();
    EXPECT_GT(g1, g0);
    EXPECT_FALSE(pipe.hasPreparing());
    EXPECT_FALSE(pipe.markPrepared(s1, g0, 3, true));

    const int s2 = pipe.queuePrepare(0x3333, 3, true);
    ASSERT_NE(s2, AsyncPresentPipeline<uintptr_t>::kNone);
    EXPECT_FALSE(pipe.markPrepared(s2, g0, 3, true));
    EXPECT_TRUE(pipe.markPrepared(s2, g1, 3, true));
    const int flight = pipe.promotePreparedToInFlight();
    EXPECT_EQ(flight, s2);
    EXPECT_TRUE(pipe.markInFlightFailed());
    EXPECT_FALSE(pipe.busy());
}

TEST(AsyncPresentSpscQueue, WraparoundAndConcurrentProducerConsumer)
{
    SpscQueue<uint64_t, 8> q;
    EXPECT_TRUE(q.empty());
    for (uint64_t i = 0; i < 8; ++i)
        EXPECT_TRUE(q.push(i));
    EXPECT_FALSE(q.push(99));
    uint64_t out = 0;
    for (uint64_t i = 0; i < 8; ++i) {
        ASSERT_TRUE(q.pop(out));
        EXPECT_EQ(out, i);
    }
    EXPECT_FALSE(q.pop(out));

    constexpr uint64_t kCount = 50000;
    std::thread producer([&] {
        for (uint64_t i = 1; i <= kCount; ++i) {
            while (!q.push(i))
                std::this_thread::yield();
        }
    });
    uint64_t received = 0;
    std::thread consumer([&] {
        uint64_t v = 0;
        for (uint64_t expected = 1; expected <= kCount; ++expected) {
            while (!q.pop(v))
                std::this_thread::yield();
            EXPECT_EQ(v, expected);
            ++received;
        }
    });
    producer.join();
    consumer.join();
    EXPECT_EQ(received, kCount);
    EXPECT_TRUE(q.empty());
}

TEST(LandscapeRunSource, ReevaluatesModeOnStartAndFrameEndWhenVideoIsPaused)
{
    const std::string src = SourceText("../SwitchLandscapeRunDisplay.h");
    const CodeText start = Block(src, "int landscapeRunStart(");
    EXPECT_TRUE(start.has("landscapeRunReevaluate();"));
    const CodeText fe = Block(src, "void landscapeRunFrameEnd()");
    EXPECT_TRUE(fe.has("landscapeRunReevaluate();"));
    const CodeText reeval = Block(src, "void landscapeRunReevaluate()");
    EXPECT_TRUE(reeval.has("planeLandscapeDecide(roles, width, height, d)"));
}

TEST(AsyncPresentDisplaySource, WarmFastPathAndFailureCancelHoldInvariants)
{
    const std::string asyncSrc = SourceText("../SwitchAsyncPresentDisplay.h");
    const CodeText warm = Block(asyncSrc, "bool tryWarmDirectPresent(");
    EXPECT_TRUE(warm.has("directSlotsLent()"));
    EXPECT_TRUE(warm.has("warmDirectSlot("));
    EXPECT_TRUE(
        warm.has("offerDirect(request, surface, memory, stride, allocation, width, height, tiled, kickAt, false, "
                 "&mapNeeded)"));
    const CodeText failed = Block(asyncSrc, "void handleAsyncOfferFailed(");
    EXPECT_TRUE(failed.before("untakeOffer(request);", "cancelAsyncPreparing();"));
    const CodeText dispatch = Block(asyncSrc, "bool dispatchPreparedResult()");
    EXPECT_TRUE(dispatch.has("res.directVisible || directSlotVisible(res.directEntry)"));
    EXPECT_TRUE(dispatch.has("pipelined && asyncPresent->preparedResult.directAllowed"));
    EXPECT_TRUE(dispatch.has("ScopedAsyncResultRefs resGuard{res};"));
    EXPECT_FALSE(dispatch.has("releaseAsyncResultRefs(res);"));
    const CodeText pipeline = Block(asyncSrc, "void tryPipelineNextSwap()");
    EXPECT_TRUE(pipeline.has("presentNotDue(request, true)"));
    EXPECT_TRUE(pipeline.has("warmDirectSlot("));
    EXPECT_TRUE(pipeline.has("pinnedDirectSlot("));
    const CodeText cancel = Block(asyncSrc, "void cancelAsyncPreparing()");
    EXPECT_TRUE(cancel.has("drainStaleResults();"));
    const CodeText drainWorker = Block(asyncSrc, "void drainPresentWorker()");
    EXPECT_TRUE(drainWorker.has("drainStaleResults();"));
    const CodeText stale = Block(asyncSrc, "void drainStaleResults()");
    EXPECT_TRUE(stale.has("AsyncPresentResult::kOfferFailed"));
    EXPECT_TRUE(stale.has("handleAsyncOfferFailed("));
    const CodeText idleRelease = Block(asyncSrc, "void scheduleIdleDirectReadRelease()");
    EXPECT_TRUE(idleRelease.before("publishDirectSlotPins();", "releaseIdleDirectReadsWorker();"));
    EXPECT_TRUE(idleRelease.has("slotOwner.releaseNow()"));
}

// The direct slots have one owner at a time (SwitchDirectSlotOwner.h): the worker only inside a prepare the gate posted
// and has not drained, the gate otherwise. The worker never releases idle reads; the gate's releases wait for the drain
// that hands the slots back and run after it pins what it drained; the kick's synchronous offer never runs while a
// cancelled prepare still holds them.
TEST(AsyncPresentDisplaySource, TheDirectSlotsHaveOneOwnerAtATime)
{
    const std::string asyncSrc = SourceText("../SwitchAsyncPresentDisplay.h");
    const CodeText workerRun = Block(asyncSrc, "void presentWorkerRun()");
    EXPECT_FALSE(workerRun.has("releaseIdleDirectReadsWorker"));
    EXPECT_FALSE(workerRun.has("slotOwner"));
    EXPECT_FALSE(asyncSrc.find("kReleaseIdle") != std::string::npos);
    const CodeText queue = Block(asyncSrc, "bool queueAsyncPrepare(");
    EXPECT_TRUE(queue.before("slotOwner.canPost()", "slotOwner.posted();"));
    EXPECT_TRUE(queue.before("slotOwner.posted();", "toWorker.push(work)"));
    const CodeText drain = Block(asyncSrc, "void drainPresentResults()");
    EXPECT_TRUE(drain.before("slotOwner.drained()", "pipeline.markPrepared("));
    EXPECT_TRUE(drain.before("asyncPresent->hasPreparedResult = true;", "releaseIdleDirectReadsWorker();"));
    const CodeText stale = Block(asyncSrc, "void drainStaleResults()");
    EXPECT_TRUE(stale.before("slotOwner.drained()", "releaseIdleDirectReadsWorker();"));
    EXPECT_TRUE(stale.before("publishDirectSlotPins();", "releaseIdleDirectReadsWorker();"));
    size_t releases = 0;
    for (size_t at = asyncSrc.find("releaseIdleDirectReadsWorker();"); at != std::string::npos;
         at = asyncSrc.find("releaseIdleDirectReadsWorker();", at + 1))
        ++releases;
    EXPECT_EQ(releases, 3u) << "a release of idle reads outside the three gate functions that own the slots";
    const CodeText kick = Block(SourceText("../NativeLegacyDisplay.cpp"), "void kickOnce()");
    EXPECT_TRUE(kick.before("queueAsyncPrepare(request, surface, memory, sourceStride", "directSlotsLent()"));
    EXPECT_TRUE(kick.before("directSlotsLent()", "directFirstPa(memory)"));
    EXPECT_TRUE(kick.before("directSlotsLent()", "offerDirect(request, surface, memory, sourceStride"));
}

TEST(DirectSlotOwner, AReleaseWantedWhileAPrepareIsOutRunsAtTheDrainThatHandsTheSlotsBack)
{
    DirectSlotOwner owner;
    EXPECT_TRUE(owner.gateOwns());
    EXPECT_TRUE(owner.releaseNow());
    owner.posted();
    owner.posted();
    EXPECT_FALSE(owner.gateOwns());
    EXPECT_FALSE(owner.releaseNow());
    EXPECT_FALSE(owner.drained()) << "one prepare is still out";
    EXPECT_FALSE(owner.gateOwns());
    EXPECT_TRUE(owner.drained());
    EXPECT_TRUE(owner.gateOwns());
    EXPECT_FALSE(owner.drained()) << "a drain past the last prepare out";
    owner.posted();
    EXPECT_FALSE(owner.drained()) << "no release was wanted";
    owner.posted();
    owner.unposted();
    EXPECT_TRUE(owner.gateOwns());
    owner.posted();
    EXPECT_FALSE(owner.releaseNow());
    owner.reset();
    EXPECT_TRUE(owner.gateOwns());
    owner.posted();
    EXPECT_FALSE(owner.drained()) << "the reset dropped the wanted release with the worker";
    for (uint32_t i = 0; i < DirectSlotOwner::kMostOut; ++i) {
        EXPECT_TRUE(owner.canPost());
        owner.posted();
    }
    EXPECT_FALSE(owner.canPost()) << "more prepares out than the result queue holds";
}

// A model of the gate and the present worker around the direct slots, on two threads, with the display's rule (the
// call sites themselves are held by TheDirectSlotsHaveOneOwnerAtATime). The gate posts prepares, drains their results,
// wants releases and runs its own offer; the worker's prepare replaces a slot's read. The slots are plain data, so the
// thread sanitizer build reports any overlap, and every build checks that no lease leaks or is released twice.
TEST(DirectSlotOwner, TheGateAndTheWorkerNeverTouchTheSlotsAtOnce)
{
    struct Slots {
        std::atomic<int> inside{0};
        uint64_t read = 0;
        int64_t live = 0;

        void enter()
        {
            EXPECT_EQ(inside.fetch_add(1), 0) << "the gate and the worker touched the slots at once";
        }

        void leave()
        {
            inside.fetch_sub(1);
        }

        void replace(uint64_t lease)
        {
            enter();
            if (read)
                --live;
            read = lease;
            ++live;
            leave();
        }

        void releaseIdle()
        {
            enter();
            if (read) {
                --live;
                read = 0;
            }
            leave();
        }
    } slots;

    DirectSlotOwner owner;
    SpscQueue<uint64_t, 8> toWorker, fromWorker;
    std::atomic<bool> stop{false};
    std::thread worker([&] {
        uint64_t lease = 0;
        while (!stop.load(std::memory_order_acquire) || !toWorker.empty()) {
            if (!toWorker.pop(lease)) {
                std::this_thread::yield();
                continue;
            }
            slots.replace(lease);
            while (!fromWorker.push(lease))
                std::this_thread::yield();
        }
    });
    uint64_t next = 1, drained = 0, posted = 0;
    const auto drain = [&] {
        uint64_t lease = 0;
        while (fromWorker.pop(lease)) {
            ++drained;
            if (owner.drained())
                slots.releaseIdle();
        }
    };
    for (int step = 0; step < 20000; ++step) {
        drain();
        switch (step % 4) {
        case 0:
            if (posted - drained < 4) {
                owner.posted();
                if (toWorker.push(next++))
                    ++posted;
                else
                    owner.unposted();
            }
            break;
        case 1:
        case 3:
            if (owner.releaseNow())
                slots.releaseIdle();
            break;
        default:
            if (owner.gateOwns())
                slots.replace(next++);
            break;
        }
    }
    stop.store(true, std::memory_order_release);
    worker.join();
    drain();
    EXPECT_EQ(drained, posted);
    EXPECT_TRUE(owner.gateOwns());
    EXPECT_EQ(slots.live, slots.read ? 1 : 0) << "a lease leaked or was released twice";
}

TEST(AsyncPresentPipeline, ZeroedStorageResetRestoresDefaultIdleState)
{
    alignas(AsyncPresentPipeline<uintptr_t>) unsigned char raw[sizeof(AsyncPresentPipeline<uintptr_t>)];
    std::memset(raw, 0, sizeof(raw));
    auto *pipe = reinterpret_cast<AsyncPresentPipeline<uintptr_t> *>(raw);
    pipe->reset();
    EXPECT_TRUE(pipe->canQueuePrepare());
    EXPECT_TRUE(pipe->canOffer());
    EXPECT_FALSE(pipe->busy());
    EXPECT_EQ(pipe->preparingIndex(), AsyncPresentPipeline<uintptr_t>::kNone);
    EXPECT_EQ(pipe->inFlightIndex(), AsyncPresentPipeline<uintptr_t>::kNone);
    EXPECT_EQ(pipe->generation(), 1u);
    EXPECT_NE(pipe->queuePrepare(0x1000, 1, false), AsyncPresentPipeline<uintptr_t>::kNone);
}

TEST(AsyncPresentDisplaySource, StartPresentWorkerUsesInPlaceInit)
{
    const std::string asyncSrc = SourceText("../SwitchAsyncPresentDisplay.h");
    const CodeText body = Block(asyncSrc, "void startPresentWorker()");
    EXPECT_TRUE(body.has("asyncPresent->init();"));
    EXPECT_FALSE(body.has("*asyncPresent = {}"));
    EXPECT_FALSE(body.has("bzero(asyncPresent"));
}

}  // namespace
