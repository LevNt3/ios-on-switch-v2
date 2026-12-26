// Host test of drivers/NativeSwitchBlock/SwitchSdRing.h: bounded lock-free MPSC ring layout, capacity checks, FIFO
// ordering, full-ring rejection, non-spinning kBusy window, intrusive drainInto, 64-bit counter wrap-around, and
// multi-producer wake/sleep stress without drops or duplicates.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../SwitchSdRing.h"
#include "bazel/testing/require.h"

namespace {

struct TestNode {
    TestNode *next = nullptr;
    uint32_t producer = 0;
    uint32_t seq = 0;
};

template <uint32_t Capacity>
void runMultiProducerStress(uint32_t producers, uint32_t itemsPerProducer, uint64_t startPos = 0)
{
    const auto ringOwner = std::make_unique<SwitchSdFixedRing<TestNode, Capacity>>();
    SwitchSdFixedRing<TestNode, Capacity> &ring = *ringOwner;
    if (startPos != 0)
        ring.resetAt(startPos);

    std::vector<std::vector<TestNode>> nodes(producers);
    for (uint32_t p = 0; p < producers; ++p) {
        nodes[p].resize(itemsPerProducer);
        for (uint32_t i = 0; i < itemsPerProducer; ++i) {
            nodes[p][i].next = nullptr;
            nodes[p][i].producer = p;
            nodes[p][i].seq = i;
        }
    }

    std::mutex wakeMutex;
    std::condition_variable wakeCv;
    std::atomic<uint32_t> remainingProducers{producers};
    std::atomic<bool> producersDone{false};
    std::atomic<bool> startFlag{false};

    std::vector<std::thread> threads;
    threads.reserve(producers);
    for (uint32_t p = 0; p < producers; ++p) {
        threads.emplace_back([&, p]() {
            while (!startFlag.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (uint32_t i = 0; i < itemsPerProducer; ++i) {
                bool wake = false;
                while (!ring.tryPush(&nodes[p][i], &wake))
                    std::this_thread::yield();
                if (wake) {
                    const std::lock_guard<std::mutex> lock(wakeMutex);
                    wakeCv.notify_one();
                }
            }
            if (remainingProducers.fetch_sub(1, std::memory_order_acq_rel) == 1u) {
                const std::lock_guard<std::mutex> lock(wakeMutex);
                producersDone.store(true, std::memory_order_release);
                wakeCv.notify_one();
            }
        });
    }

    const uint64_t totalItems = static_cast<uint64_t>(producers) * itemsPerProducer;
    std::vector<uint32_t> expectedSeq(producers, 0);
    uint64_t consumed = 0;

    startFlag.store(true, std::memory_order_release);

    while (consumed < totalItems) {
        TestNode *head = nullptr;
        TestNode *tail = nullptr;
        const uint32_t drained = ring.drainInto(head, tail, 64);
        if (drained > 0) {
            uint32_t seen = 0;
            const TestNode *last = nullptr;
            for (const TestNode *n = head; n; n = n->next) {
                REQUIRE(n->producer < producers);
                REQUIRE(n->seq == expectedSeq[n->producer]);
                ++expectedSeq[n->producer];
                ++seen;
                last = n;
            }
            REQUIRE(seen == drained);
            REQUIRE(last == tail);
            REQUIRE(tail->next == nullptr);
            consumed += drained;
            continue;
        }
        std::unique_lock<std::mutex> lock(wakeMutex);
        if (ring.hasReady())
            continue;
        const bool woke = wakeCv.wait_for(lock, std::chrono::seconds(5), [&]() {
            return ring.hasReady() || producersDone.load(std::memory_order_acquire);
        });
        REQUIRE(woke);
    }

    for (std::thread &t : threads)
        t.join();

    REQUIRE(consumed == totalItems);
    for (uint32_t p = 0; p < producers; ++p)
        REQUIRE(expectedSeq[p] == itemsPerProducer);
    REQUIRE(ring.empty());
    REQUIRE(!ring.hasReady());
    REQUIRE(ring.approxCount() == 0u);
    TestNode *extra = nullptr;
    REQUIRE(ring.tryPop(&extra) == SwitchSdRingPop::kEmpty);
    REQUIRE(extra == nullptr);
}

}  // namespace

TEST(SdRing, InitValidationLayoutAndDetach)
{
    static_assert(alignof(SwitchSdRing<TestNode>) <= 8, "SwitchSdRing must not over-align OSObject");
    static_assert(offsetof(SwitchSdRing<TestNode>, dequeuePos) - offsetof(SwitchSdRing<TestNode>, enqueuePos) >= 64,
                  "enqueuePos and dequeuePos must sit on distinct 64-byte cache lines");
    static_assert(SwitchSdRing<TestNode>::isValidCapacity(2));
    static_assert(SwitchSdRing<TestNode>::isValidCapacity(kSwitchSdRingDefaultCapacity));
    static_assert(!SwitchSdRing<TestNode>::isValidCapacity(0));
    static_assert(!SwitchSdRing<TestNode>::isValidCapacity(1));
    static_assert(!SwitchSdRing<TestNode>::isValidCapacity(3));
    static_assert(!SwitchSdRing<TestNode>::isValidCapacity(1000));

    std::vector<SwitchSdRing<TestNode>::Slot> storage(8);
    SwitchSdRing<TestNode> ring;
    TestNode node = {};
    TestNode *out = nullptr;
    bool wake = true;

    ring.init(nullptr, 8);
    EXPECT_EQ(ring.size(), 0u);
    EXPECT_TRUE(ring.empty());
    EXPECT_FALSE(ring.hasReady());
    EXPECT_FALSE(ring.tryPush(&node, &wake));
    EXPECT_FALSE(wake);
    EXPECT_EQ(ring.tryPop(&out), SwitchSdRingPop::kEmpty);
    EXPECT_EQ(ring.detachIfEmpty(), nullptr);

    ring.init(storage.data(), 3);
    EXPECT_EQ(ring.size(), 0u);
    ring.init(storage.data(), 1);
    EXPECT_EQ(ring.size(), 0u);

    ring.init(storage.data(), 8);
    EXPECT_EQ(ring.size(), 8u);
    EXPECT_TRUE(ring.empty());
    EXPECT_FALSE(ring.hasReady());
    EXPECT_FALSE(ring.tryPush(nullptr, &wake));
    EXPECT_FALSE(wake);

    REQUIRE(ring.tryPush(&node, &wake));
    EXPECT_TRUE(wake);
    EXPECT_FALSE(ring.empty());
    EXPECT_TRUE(ring.hasReady());
    EXPECT_EQ(ring.detachIfEmpty(), nullptr);
    // Null output pointer must never drop an item.
    EXPECT_EQ(ring.tryPop(nullptr), SwitchSdRingPop::kEmpty);
    EXPECT_TRUE(ring.hasReady());
    EXPECT_EQ(ring.tryPop(&out), SwitchSdRingPop::kItem);
    EXPECT_EQ(out, &node);
    EXPECT_TRUE(ring.empty());
    EXPECT_EQ(ring.detachIfEmpty(), storage.data());
    EXPECT_EQ(ring.size(), 0u);
}

TEST(SdRing, FifoFullRejectionAndWakeTransition)
{
    SwitchSdFixedRing<TestNode, 4> ring;
    TestNode nodes[6] = {};
    for (uint32_t i = 0; i < 6; ++i)
        nodes[i].seq = i;

    bool wake = false;
    REQUIRE(ring.tryPush(&nodes[0], &wake));
    EXPECT_TRUE(wake);
    REQUIRE(ring.tryPush(&nodes[1], &wake));
    EXPECT_FALSE(wake);
    REQUIRE(ring.tryPush(&nodes[2], &wake));
    EXPECT_FALSE(wake);
    REQUIRE(ring.tryPush(&nodes[3], &wake));
    EXPECT_FALSE(wake);
    EXPECT_EQ(ring.approxCount(), 4u);

    // Ring is full: push must fail cleanly without corrupting state.
    wake = true;
    EXPECT_FALSE(ring.tryPush(&nodes[4], &wake));
    EXPECT_FALSE(wake);
    EXPECT_EQ(ring.approxCount(), 4u);

    // Pop two, push two more, verify exact FIFO order.
    EXPECT_EQ(ring.pop(), &nodes[0]);
    EXPECT_EQ(ring.pop(), &nodes[1]);
    EXPECT_EQ(ring.approxCount(), 2u);
    REQUIRE(ring.tryPush(&nodes[4], &wake));
    EXPECT_FALSE(wake);
    REQUIRE(ring.tryPush(&nodes[5], &wake));
    EXPECT_FALSE(wake);
    EXPECT_FALSE(ring.tryPush(&nodes[0], &wake));

    for (uint32_t i = 2; i < 6; ++i) {
        TestNode *out = nullptr;
        ASSERT_EQ(ring.tryPop(&out), SwitchSdRingPop::kItem);
        EXPECT_EQ(out, &nodes[i]);
    }
    EXPECT_TRUE(ring.empty());
    EXPECT_EQ(ring.pop(), nullptr);

    // Empty-to-nonempty transition sets shouldWake again.
    REQUIRE(ring.tryPush(&nodes[0], &wake));
    EXPECT_TRUE(wake);
    EXPECT_EQ(ring.pop(), &nodes[0]);
}

TEST(SdRing, DrainIntoAndReset)
{
    SwitchSdFixedRing<TestNode, 8> ring;
    TestNode nodes[6] = {};
    for (uint32_t i = 0; i < 6; ++i) {
        nodes[i].seq = i;
        REQUIRE(ring.tryPush(&nodes[i]));
    }

    TestNode *head = nullptr;
    TestNode *tail = nullptr;
    SwitchSdRingPop status = SwitchSdRingPop::kEmpty;

    EXPECT_EQ(ring.drainInto(head, tail, 0, &status), 0u);
    EXPECT_EQ(head, nullptr);
    EXPECT_EQ(tail, nullptr);

    EXPECT_EQ(ring.drainInto(head, tail, 4, &status), 4u);
    EXPECT_EQ(status, SwitchSdRingPop::kItem);
    ASSERT_NE(head, nullptr);
    ASSERT_NE(tail, nullptr);
    EXPECT_EQ(tail->next, nullptr);

    // Second drain appends the remaining 2 items onto the same intrusive list.
    EXPECT_EQ(ring.drainInto(head, tail, ~0u, &status), 2u);
    EXPECT_EQ(status, SwitchSdRingPop::kEmpty);
    EXPECT_TRUE(ring.empty());

    uint32_t count = 0;
    for (const TestNode *n = head; n; n = n->next, ++count)
        EXPECT_EQ(n, &nodes[count]);
    EXPECT_EQ(count, 6u);
    EXPECT_EQ(tail, &nodes[5]);

    REQUIRE(ring.tryPush(&nodes[0]));
    REQUIRE(ring.tryPush(&nodes[1]));
    ring.reset();
    EXPECT_TRUE(ring.empty());
    EXPECT_FALSE(ring.hasReady());
    EXPECT_EQ(ring.approxCount(), 0u);
}

TEST(SdRing, BusyWindowReturnsImmediatelyWithoutSpin)
{
    SwitchSdFixedRing<TestNode, 8> ring;
    TestNode a = {};
    TestNode b = {};
    TestNode c = {};
    REQUIRE(ring.tryPush(&a));

    // Simulate producer B claiming slot 1 (enqueuePos 1 -> 2) and getting preempted before storing slot[1].seq = 2,
    // while producer C already claims and commits slot 2.
    const uint64_t posB = __atomic_fetch_add(&ring.ring.enqueuePos, 1ULL, __ATOMIC_RELAXED);
    REQUIRE(posB == 1ULL);
    REQUIRE(ring.tryPush(&c));

    // drainInto must consume `a` in O(1), stop cleanly at uncommitted slot 1, and report kBusy.
    TestNode *head = nullptr;
    TestNode *tail = nullptr;
    SwitchSdRingPop status = SwitchSdRingPop::kEmpty;
    EXPECT_EQ(ring.drainInto(head, tail, ~0u, &status), 1u);
    EXPECT_EQ(status, SwitchSdRingPop::kBusy);
    EXPECT_EQ(head, &a);
    EXPECT_EQ(tail, &a);
    EXPECT_FALSE(ring.empty());
    EXPECT_FALSE(ring.hasReady());

    // Subsequent tryPop also returns kBusy immediately.
    TestNode *out = nullptr;
    EXPECT_EQ(ring.tryPop(&out), SwitchSdRingPop::kBusy);
    EXPECT_EQ(out, nullptr);

    // Producer B resumes and commits slot 1: dequeuePos == posB so wakeup handoff triggers, and both B and C drain.
    ring.ring.slots[posB & ring.ring.mask].item = &b;
    __atomic_store_n(&ring.ring.slots[posB & ring.ring.mask].seq, posB + 1ULL, __ATOMIC_SEQ_CST);
    EXPECT_EQ(__atomic_load_n(&ring.ring.dequeuePos, __ATOMIC_SEQ_CST), posB);
    EXPECT_TRUE(ring.hasReady());

    EXPECT_EQ(ring.drainInto(head, tail, ~0u, &status), 2u);
    EXPECT_EQ(status, SwitchSdRingPop::kEmpty);
    EXPECT_EQ(a.next, &b);
    EXPECT_EQ(b.next, &c);
    EXPECT_EQ(c.next, nullptr);
    EXPECT_EQ(tail, &c);
    EXPECT_TRUE(ring.empty());
}

TEST(SdRing, IndexAndUint64SequenceWrapAround)
{
    SwitchSdFixedRing<TestNode, 8> ring;
    TestNode pool[16] = {};
    for (uint32_t i = 0; i < 16; ++i)
        pool[i].seq = i;

    // Thousands of index wraps on a small 8-slot ring.
    uint32_t nextIn = 0;
    uint32_t nextOut = 0;
    for (uint32_t round = 0; round < 2000; ++round) {
        const uint32_t burst = (round % 7u) + 1u;
        for (uint32_t i = 0; i < burst; ++i) {
            REQUIRE(ring.tryPush(&pool[nextIn % 16u]));
            ++nextIn;
        }
        for (uint32_t i = 0; i < burst; ++i) {
            TestNode *out = nullptr;
            REQUIRE(ring.tryPop(&out) == SwitchSdRingPop::kItem);
            REQUIRE(out == &pool[nextOut % 16u]);
            ++nextOut;
        }
    }
    EXPECT_TRUE(ring.empty());

    // Exact 64-bit sequence counter wrap across UINT64_MAX -> 0.
    ring.resetAt(UINT64_MAX - 5ULL);
    for (uint32_t cycle = 0; cycle < 8; ++cycle) {
        for (uint32_t i = 0; i < 8; ++i) {
            bool wake = false;
            REQUIRE(ring.tryPush(&pool[i], &wake));
            EXPECT_EQ(wake, i == 0u);
        }
        EXPECT_FALSE(ring.tryPush(&pool[8]));
        EXPECT_EQ(ring.approxCount(), 8u);
        for (uint32_t i = 0; i < 8; ++i) {
            TestNode *out = nullptr;
            REQUIRE(ring.tryPop(&out) == SwitchSdRingPop::kItem);
            REQUIRE(out == &pool[i]);
        }
        EXPECT_TRUE(ring.empty());
    }
}

TEST(SdRing, DefaultCapacity2048FillsAndDrains)
{
    const auto ringOwner = std::make_unique<SwitchSdFixedRing<TestNode>>();
    SwitchSdFixedRing<TestNode> &ring = *ringOwner;
    EXPECT_EQ(ring.size(), 2048u);
    std::vector<TestNode> nodes(2049);
    for (uint32_t i = 0; i < 2048; ++i) {
        nodes[i].seq = i;
        REQUIRE(ring.tryPush(&nodes[i]));
    }
    EXPECT_FALSE(ring.tryPush(&nodes[2048]));

    TestNode *head = nullptr;
    TestNode *tail = nullptr;
    SwitchSdRingPop status = SwitchSdRingPop::kBusy;
    EXPECT_EQ(ring.drainInto(head, tail, ~0u, &status), 2048u);
    EXPECT_EQ(status, SwitchSdRingPop::kEmpty);
    uint32_t idx = 0;
    for (const TestNode *n = head; n; n = n->next, ++idx)
        EXPECT_EQ(n->seq, idx);
    EXPECT_EQ(idx, 2048u);
    EXPECT_EQ(tail, &nodes[2047]);
}

TEST(SdRing, MultiProducerStress200kItemsDefaultRing)
{
    // 8 producers x 25,000 items = 200,000 items into a 2048-slot ring.
    runMultiProducerStress<kSwitchSdRingDefaultCapacity>(8, 25000);
}

TEST(SdRing, MultiProducerStressSmallRingBackpressureAndWrap)
{
    // 8 producers x 25,000 items = 200,000 items through a tiny 64-slot ring to force constant wrap-around and
    // full-ring rejection retries.
    runMultiProducerStress<64>(8, 25000);
}

TEST(SdRing, MultiProducerWrapAcrossUint64Max)
{
    runMultiProducerStress<64>(4, 10000, UINT64_MAX - 1024ULL);
}
