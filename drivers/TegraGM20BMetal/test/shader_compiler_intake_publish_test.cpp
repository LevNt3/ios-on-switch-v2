// SPDX-License-Identifier: MIT
#include "../compiler/compiler_intake.h"
#include "../compiler/compiler_publish.h"
#include "../compiler/compiler_store.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using switch_compiler::Band;
using switch_compiler::Intake;
using switch_compiler::Publisher;
using switch_compiler::Store;
using switch_compiler::TakenRequest;

struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool entered = false;
    bool released = false;

    void reset()
    {
        std::lock_guard<std::mutex> l(mu);
        entered = false;
        released = false;
    }

    void arriveAndWait()
    {
        std::unique_lock<std::mutex> l(mu);
        entered = true;
        cv.notify_all();
        cv.wait(l, [&] {
            return released;
        });
    }

    bool waitEntered()
    {
        std::unique_lock<std::mutex> l(mu);
        return cv.wait_for(l, std::chrono::seconds(2), [&] {
            return entered;
        });
    }

    void release()
    {
        {
            std::lock_guard<std::mutex> l(mu);
            released = true;
        }
        cv.notify_all();
    }
};

struct PublishHarness {
    std::atomic<uint64_t> mappingGen{1};
    std::atomic<uint64_t> registeredGen{1};
    std::atomic<uint32_t> makeRoomCalls{0};
    std::atomic<uint32_t> registerCalls{0};
    std::atomic<uint32_t> addedCount{0};

    bool publishOnceGenReaches(Publisher &publisher, uint64_t minGen)
    {
        std::string why;
        const bool ok = publisher.publish(
            [&](uint64_t &writtenGen) {
                const uint64_t gen = mappingGen.load(std::memory_order_acquire);
                if (gen < minGen)
                    return Store::Put::Full;
                writtenGen = gen;
                return Store::Put::Added;
            },
            why);
        EXPECT_TRUE(ok) << why;
        return ok;
    }
};

TakenRequest makeTaken(uint64_t id, Band band, size_t bytes = 16)
{
    TakenRequest req;
    req.bytes.assign(bytes, char('a' + (id % 26)));
    req.waiter.id = id;
    req.waiter.client = id;
    req.waiter.band = band;
    req.pid = int32_t(id);
    return req;
}

TEST(ShaderCompilerIntake, SlowBackgroundPrepareDoesNotBlockTakeOrInteractivePrepare)
{
    Gate slowGate;
    std::mutex mu;
    std::condition_variable cv;
    bool fastDone = false;
    Band slowRunBand = Band::Background;
    Band fastRunBand = Band::Background;
    thread_local Band currentBand = Band::Background;

    Intake::Hooks hooks;
    hooks.setBand = [](Band b) {
        currentBand = b;
    };
    hooks.run = [&](TakenRequest &&req) {
        if (req.waiter.id == 1) {
            {
                std::lock_guard<std::mutex> l(mu);
                slowRunBand = currentBand;
            }
            slowGate.arriveAndWait();
            return;
        }
        std::lock_guard<std::mutex> l(mu);
        fastRunBand = currentBand;
        fastDone = true;
        cv.notify_all();
    };

    Intake intake(std::move(hooks), Intake::kWorkers);
    ASSERT_TRUE(intake.enqueue(makeTaken(1, Band::Background)));
    ASSERT_TRUE(slowGate.waitEntered());

    ASSERT_TRUE(intake.enqueue(makeTaken(2, Band::Interactive)));
    {
        std::unique_lock<std::mutex> l(mu);
        ASSERT_TRUE(cv.wait_for(l, std::chrono::seconds(2), [&] {
            return fastDone;
        }));
        EXPECT_EQ(slowRunBand, Band::Utility);
        EXPECT_EQ(fastRunBand, Band::Interactive);
    }
    slowGate.release();
    intake.drain();
}

TEST(ShaderCompilerIntake, QueuedItemsDequeueByHighestBandThenFifo)
{
    Gate firstGate;
    std::mutex mu;
    std::vector<uint64_t> order;

    Intake::Hooks hooks;
    hooks.run = [&](TakenRequest &&req) {
        if (req.waiter.id == 100) {
            firstGate.arriveAndWait();
            return;
        }
        std::lock_guard<std::mutex> l(mu);
        order.push_back(req.waiter.id);
    };

    Intake intake(std::move(hooks), 1);
    ASSERT_TRUE(intake.enqueue(makeTaken(100, Band::Utility)));
    ASSERT_TRUE(firstGate.waitEntered());

    ASSERT_TRUE(intake.enqueue(makeTaken(1, Band::Background)));
    ASSERT_TRUE(intake.enqueue(makeTaken(2, Band::Utility)));
    ASSERT_TRUE(intake.enqueue(makeTaken(3, Band::Interactive)));
    ASSERT_TRUE(intake.enqueue(makeTaken(4, Band::Initiated)));
    ASSERT_TRUE(intake.enqueue(makeTaken(5, Band::Interactive)));

    firstGate.release();
    intake.drain();
    EXPECT_EQ(order, (std::vector<uint64_t>{3, 5, 4, 2, 1}));
}

TEST(ShaderCompilerIntake, BackpressureCapsPendingBytesWithoutDeadlockingOversizedItem)
{
    Gate firstGate;
    std::mutex mu;
    std::atomic<bool> secondEnqueued{false};
    std::vector<uint64_t> seen;

    Intake::Hooks hooks;
    hooks.run = [&](TakenRequest &&req) {
        if (req.waiter.id == 1)
            firstGate.arriveAndWait();
        std::lock_guard<std::mutex> l(mu);
        seen.push_back(req.waiter.id);
    };

    Intake intake(std::move(hooks), 1, 1024);
    ASSERT_TRUE(intake.enqueue(makeTaken(1, Band::Utility, 16)));
    ASSERT_TRUE(firstGate.waitEntered());

    // Oversized item fits when the queue is empty so take never deadlocks on a large request.
    ASSERT_TRUE(intake.enqueue(makeTaken(2, Band::Utility, 4096)));

    std::thread producer([&] {
        EXPECT_TRUE(intake.enqueue(makeTaken(3, Band::Interactive, 16)));
        secondEnqueued.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(secondEnqueued.load(std::memory_order_acquire));

    firstGate.release();
    producer.join();
    intake.drain();
    EXPECT_TRUE(secondEnqueued.load(std::memory_order_acquire));
    EXPECT_EQ(seen, (std::vector<uint64_t>{1, 2, 3}));
}

TEST(ShaderCompilerPublisher, ForegroundPublishCompletesConcurrentlyDuringSlowCompaction)
{
    Gate makeRoomGate;
    PublishHarness h;

    Publisher publisher({
        [&](std::string &) {
            makeRoomGate.arriveAndWait();
            h.mappingGen.store(2, std::memory_order_release);
            return true;
        },
        [&](std::string &) {
            h.registeredGen.store(h.mappingGen.load(std::memory_order_acquire), std::memory_order_release);
            return true;
        },
        [&] {
            return h.registeredGen.load(std::memory_order_acquire);
        },
        [&] {
            h.addedCount.fetch_add(1, std::memory_order_relaxed);
        },
    });

    std::atomic<bool> fullDone{false};
    std::thread slowFull([&] {
        h.publishOnceGenReaches(publisher, 2);
        fullDone.store(true, std::memory_order_release);
    });

    ASSERT_TRUE(makeRoomGate.waitEntered());

    // Foreground publish fitting into the current mapping must not block on slowFull's compaction.
    std::string fgWhy;
    ASSERT_TRUE(publisher.publish(
        [&](uint64_t &writtenGen) {
            writtenGen = 1;
            return Store::Put::Added;
        },
        fgWhy));
    EXPECT_FALSE(fullDone.load(std::memory_order_acquire));

    makeRoomGate.release();
    slowFull.join();
    EXPECT_TRUE(fullDone.load(std::memory_order_acquire));
    EXPECT_EQ(h.registeredGen.load(std::memory_order_acquire), 2u);
    EXPECT_EQ(h.addedCount.load(std::memory_order_relaxed), 2u);
}

TEST(ShaderCompilerPublisher, ConcurrentFullWaitersCoalesceIntoSingleCompaction)
{
    Gate makeRoomGate;
    PublishHarness h;

    Publisher publisher({
        [&](std::string &) {
            h.makeRoomCalls.fetch_add(1, std::memory_order_relaxed);
            makeRoomGate.arriveAndWait();
            h.mappingGen.store(2, std::memory_order_release);
            return true;
        },
        [&](std::string &) {
            h.registerCalls.fetch_add(1, std::memory_order_relaxed);
            h.registeredGen.store(h.mappingGen.load(std::memory_order_acquire), std::memory_order_release);
            return true;
        },
        [&] {
            return h.registeredGen.load(std::memory_order_acquire);
        },
        nullptr,
    });

    auto fullPublish = [&] {
        h.publishOnceGenReaches(publisher, 2);
    };

    std::thread t1(fullPublish);
    ASSERT_TRUE(makeRoomGate.waitEntered());
    std::thread t2(fullPublish);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    makeRoomGate.release();
    t1.join();
    t2.join();
    EXPECT_EQ(h.makeRoomCalls.load(), 1u);
    EXPECT_EQ(h.registerCalls.load(), 1u);
}

TEST(ShaderCompilerPublisher, WriteOnNewMappingTriggersRegistrationBeforeReturning)
{
    std::atomic<uint64_t> registeredGen{1};
    std::atomic<uint32_t> registerCalls{0};

    Publisher publisher({
        [](std::string &) {
            return false;
        },
        [&](std::string &) {
            registerCalls.fetch_add(1, std::memory_order_relaxed);
            registeredGen.store(2, std::memory_order_release);
            return true;
        },
        [&] {
            return registeredGen.load(std::memory_order_acquire);
        },
        nullptr,
    });

    std::string why;
    ASSERT_TRUE(publisher.publish(
        [](uint64_t &writtenGen) {
            writtenGen = 2;
            return Store::Put::Added;
        },
        why));
    EXPECT_EQ(registerCalls.load(), 1u);
    EXPECT_EQ(registeredGen.load(), 2u);
}

TEST(ShaderCompilerPublisher, StoreMappingGenAdvancesOnMakeRoom)
{
    std::string pattern = std::string(getenv("TEST_TMPDIR") ?: "/tmp") + "/store-gen-XXXXXX";
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    const std::filesystem::path root = pattern;

    Store store;
    gm20b::Digest rules{};
    rules.fill(0x55);
    std::string error;
    ASSERT_TRUE(store.open(root.string(), 0x1234ull, rules, error)) << error;
    const uint64_t gen1 = store.mappingGen();
    EXPECT_EQ(gen1, 1u);

    gm20b::Digest name{};
    name.fill(0x11);
    uint64_t writtenGen = 0;
    ASSERT_EQ(store.put(name, "payload", &writtenGen), Store::Put::Added);
    EXPECT_EQ(writtenGen, gen1);

    ASSERT_TRUE(store.makeRoom(error)) << error;
    const uint64_t gen2 = store.mappingGen();
    EXPECT_GT(gen2, gen1);

    const uint8_t *base = nullptr;
    uint64_t bytes = 0, queriedGen = 0;
    store.mapping(base, bytes, &queriedGen);
    EXPECT_NE(base, nullptr);
    EXPECT_EQ(queriedGen, gen2);

    writtenGen = 0;
    name[0] = 0x22;
    ASSERT_EQ(store.put(name, "payload2", &writtenGen), Store::Put::Added);
    EXPECT_EQ(writtenGen, gen2);

    std::filesystem::remove_all(root);
}

TEST(ShaderCompilerPublisher, BackgroundCompactionCoalescesWithFullAndNoOpFallsThroughToMakeRoom)
{
    Gate bgGate;
    PublishHarness h;

    Publisher publisher({
        [&](std::string &) {
            h.makeRoomCalls.fetch_add(1, std::memory_order_relaxed);
            h.mappingGen.fetch_add(1, std::memory_order_release);
            return true;
        },
        [&](std::string &) {
            h.registerCalls.fetch_add(1, std::memory_order_relaxed);
            h.registeredGen.store(h.mappingGen.load(std::memory_order_acquire), std::memory_order_release);
            return true;
        },
        [&] {
            return h.registeredGen.load(std::memory_order_acquire);
        },
        nullptr,
    });

    const auto runBgCase = [&](bool doCompact, uint64_t minGen) {
        bgGate.reset();
        std::thread bg([&] {
            std::string why;
            EXPECT_TRUE(publisher.compactBackground(
                [&](bool &compacted, std::string &) {
                    bgGate.arriveAndWait();
                    if (doCompact)
                        h.mappingGen.store(minGen, std::memory_order_release);
                    compacted = doCompact;
                    return true;
                },
                why))
                << why;
        });
        ASSERT_TRUE(bgGate.waitEntered());
        std::thread fullWaiter([&] {
            h.publishOnceGenReaches(publisher, minGen);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        bgGate.release();
        bg.join();
        fullWaiter.join();
    };

    // Case 1: background compaction does real work; a concurrent Full waiter coalesces without calling makeRoom.
    runBgCase(true, 2);
    EXPECT_EQ(h.makeRoomCalls.load(), 0u);
    EXPECT_EQ(h.registerCalls.load(), 1u);

    // Case 2: background compaction finds nothing to compact; a waiting Full publisher falls through to makeRoom.
    runBgCase(false, 3);
    EXPECT_EQ(h.makeRoomCalls.load(), 1u);
    EXPECT_EQ(h.registerCalls.load(), 2u);
    EXPECT_EQ(h.registeredGen.load(), 3u);
}

}  // namespace
