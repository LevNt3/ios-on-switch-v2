// SPDX-License-Identifier: MIT
// compiler/compiler_pool.h: one compile per record however many processes ask, at the class of its most urgent waiter
// (raised while it runs when a more urgent one joins), background for work nobody waits for, and at most two compiles
// above the background class at once. Its waiters are answered at that class, and a parked worker wakes at the
// interactive class: boot 22's compiler answered from a worker already dropped to background, a state compiled in 216 ms
// reaching its client 8.1 s later while the system was busy.
#include "../compiler/compiler_large_stack.h"
#include "../compiler/compiler_persist.h"
#include "../compiler/compiler_pool.h"
#include "../compiler/compiler_warm.h"

#include <gtest/gtest.h>

#include <pthread/qos.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using switch_compiler::Band;
using switch_compiler::Name;
using switch_compiler::Pool;
using switch_compiler::Waiter;
using switch_compiler::Work;

Name nameOf(uint8_t n)
{
    Name name{};
    name[0] = n;
    return name;
}

struct Item : Work {
    uint8_t n = 0;
    uint8_t content = 0;
    Band askedBand = Band::Background;
    bool replay = false;
};

// A pool whose compiles each wait to be let go, and which records what the pool told the hooks
class Harness {
public:
    std::mutex lock;
    std::condition_variable changed;
    std::map<uint8_t, bool> released;
    std::map<uint8_t, bool> holdAfterPrimary;
    std::map<uint8_t, bool> enteredPostPrimary;
    std::map<uint8_t, bool> releasePostPrimary;
    std::map<uint8_t, unsigned> runs;
    std::map<uint64_t, int32_t> completed;
    std::map<uint8_t, Band> startBand, pickedAt, postPrimaryBand;
    std::map<uint64_t, Band> answeredAt;  // the answering thread's class, or a raise on it not yet lowered
    std::map<uintptr_t, Band> liveRaises;
    std::vector<Band> idleBands;
    std::vector<uint8_t> started;
    std::vector<Band> raises;
    std::vector<size_t> idles;  // how many waiters were answered at each idle
    std::vector<uint32_t> registeredWorkers;
    std::vector<std::pair<uint64_t, uint32_t>> served;
    std::map<uint64_t, uint32_t> servedBeforeRun;
    unsigned lowered = 0, running = 0, mostRunning = 0, mostForeground = 0, foreground = 0;
    std::unique_ptr<Pool> pool;
    thread_local static Band band, before;

    explicit Harness(unsigned workers = Pool::kWorkers,
                     std::chrono::milliseconds idleDelay = std::chrono::milliseconds(0))
    {
        Pool::Hooks hooks;
        hooks.setBand = [](Band b) {
            before = band;
            band = b;
        };
        hooks.raise = [this](pthread_t, Band b) -> void * {
            std::lock_guard<std::mutex> l(lock);
            raises.push_back(b);
            liveRaises[raises.size()] = b;
            return reinterpret_cast<void *>(uintptr_t(raises.size()));
        };
        hooks.lower = [this](void *token) {
            std::lock_guard<std::mutex> l(lock);
            lowered++;
            liveRaises.erase(uintptr_t(token));
        };
        hooks.registerWorker = [this](uint32_t slot) {
            std::lock_guard<std::mutex> l(lock);
            registeredWorkers.push_back(slot);
            changed.notify_all();
        };
        hooks.serve = [this](uint64_t id, uint32_t slot) {
            std::lock_guard<std::mutex> l(lock);
            served.emplace_back(id, slot);
            if (!running)
                servedBeforeRun[id] = slot;
            changed.notify_all();
        };
        hooks.complete = [this](const Waiter &w, int32_t result) {
            std::lock_guard<std::mutex> l(lock);
            completed[w.id] = result;
            Band in = band;
            for (const auto &[token, raised] : liveRaises)
                in = std::max(in, raised);
            answeredAt[w.id] = in;
            changed.notify_all();
        };
        hooks.same = [](const Work &a, const Work &b) {
            return static_cast<const Item &>(a).content == static_cast<const Item &>(b).content;
        };
        hooks.idle = [this] {
            std::lock_guard<std::mutex> l(lock);
            idles.push_back(completed.size());
            idleBands.push_back(band);
            changed.notify_all();
        };
        hooks.run = [this](Work &work, const std::function<void(int32_t)> &primary) {
            const Item &item = static_cast<const Item &>(work);
            const uint8_t n = item.n;
            const bool above = !item.replay && item.askedBand > Band::Background;
            {
                std::unique_lock<std::mutex> l(lock);
                runs[n]++;
                startBand[n] = band;
                pickedAt[n] = before;
                started.push_back(n);
                running++;
                foreground += above;
                mostRunning = std::max(mostRunning, running);
                mostForeground = std::max(mostForeground, foreground);
                changed.notify_all();
                changed.wait(l, [&] {
                    return released[n];
                });
                running--;
                foreground -= above;
            }
            primary(int32_t(n));
            {
                std::unique_lock<std::mutex> l(lock);
                postPrimaryBand[n] = band;
                if (holdAfterPrimary[n]) {
                    enteredPostPrimary[n] = true;
                    changed.notify_all();
                    changed.wait(l, [&] {
                        return releasePostPrimary[n];
                    });
                }
            }
            return int32_t(n) + 100;
        };
        pool = std::make_unique<Pool>(std::move(hooks), workers, idleDelay);
    }

    bool submit(uint8_t n, uint64_t waiter, Band b, bool split = false, uint64_t client = 0)
    {
        return submitAs(n, n, 0, waiter, b, split, client);
    }

    // One name asked with the given content; the run is told apart by item.
    bool submitAs(uint8_t name, uint8_t item, uint8_t content, uint64_t waiter, Band b, bool split = false,
                  uint64_t client = 0)
    {
        auto work = std::make_unique<Item>();
        work->n = item;
        work->content = content;
        work->askedBand = b;
        work->replay = waiter == 0 && client == 0;
        return pool->submit(nameOf(name), std::move(work), Waiter{waiter, client ? client : waiter, b, split});
    }

    void release(uint8_t n)
    {
        std::lock_guard<std::mutex> l(lock);
        released[n] = true;
        changed.notify_all();
    }

    void waitStarted(size_t count)
    {
        std::unique_lock<std::mutex> l(lock);
        changed.wait(l, [&] {
            return started.size() >= count;
        });
    }

    void waitRunning(unsigned count)
    {
        std::unique_lock<std::mutex> l(lock);
        changed.wait(l, [&] {
            return running >= count;
        });
    }

    void waitIdles(size_t count)
    {
        std::unique_lock<std::mutex> l(lock);
        changed.wait(l, [&] {
            return idles.size() >= count;
        });
    }
};

thread_local Band Harness::band = Band::Background;
thread_local Band Harness::before = Band::Background;

TEST(ShaderCompilerPool, IdenticalRequestsFromSeveralProcessesAreOneCompile)
{
    Harness h;
    EXPECT_TRUE(h.submit(1, 11, Band::Initiated));
    h.waitRunning(1);
    EXPECT_FALSE(h.submit(1, 12, Band::Initiated));
    EXPECT_FALSE(h.submit(1, 13, Band::Utility));
    h.release(1);
    h.pool->drain();
    EXPECT_EQ(h.runs[1], 1u);
    EXPECT_EQ(h.completed[11], 1);
    EXPECT_EQ(h.completed[12], 1);
    EXPECT_EQ(h.completed[13], 1);
    EXPECT_EQ(h.pool->stats().joined, 2u);
}

TEST(ShaderCompilerPool, AnotherContentUnderARunningJobsNameIsItsOwnCompile)
{
    Harness h;
    EXPECT_TRUE(h.submitAs(1, 1, 0xA, 11, Band::Initiated));
    h.waitRunning(1);
    EXPECT_TRUE(h.submitAs(1, 2, 0xB, 12, Band::Initiated));
    EXPECT_FALSE(h.submitAs(1, 3, 0xB, 13, Band::Initiated));
    EXPECT_FALSE(h.submitAs(1, 4, 0xA, 14, Band::Initiated));
    h.release(1);
    h.release(2);
    h.pool->drain();
    EXPECT_EQ(h.runs[1], 1u);
    EXPECT_EQ(h.runs[2], 1u);
    EXPECT_EQ(h.runs[3], 0u);
    EXPECT_EQ(h.runs[4], 0u);
    EXPECT_EQ(h.completed[11], 1);
    EXPECT_EQ(h.completed[12], 2);
    EXPECT_EQ(h.completed[13], 2);
    EXPECT_EQ(h.completed[14], 1);
    EXPECT_EQ(h.pool->stats().jobs, 2u);
    EXPECT_EQ(h.pool->stats().joined, 2u);
}

TEST(ShaderCompilerPool, AWaitedRequestRunsAtItsWaitersClassAndAnUnwaitedOneInTheBackground)
{
    EXPECT_EQ(switch_compiler::bandOf(QOS_CLASS_USER_INTERACTIVE, true), Band::Interactive);
    EXPECT_EQ(switch_compiler::bandOf(QOS_CLASS_UTILITY, true), Band::Utility);
    EXPECT_EQ(switch_compiler::bandOf(QOS_CLASS_UNSPECIFIED, true), Band::Interactive);  // a fixed-priority waiter
    EXPECT_EQ(switch_compiler::bandOf(QOS_CLASS_USER_INTERACTIVE, false), Band::Background);
    Harness h;
    h.submit(1, 11, switch_compiler::bandOf(QOS_CLASS_USER_INITIATED, true));
    h.submit(2, 12, switch_compiler::bandOf(QOS_CLASS_USER_INTERACTIVE, false));
    {
        auto replay = std::make_unique<Item>();
        replay->n = 3;
        replay->replay = true;
        h.pool->submit(nameOf(3), std::move(replay), Waiter{0, 0, Band::Background, false, false, true});
    }
    h.release(1);
    h.release(2);
    h.release(3);
    h.pool->drain();
    EXPECT_EQ(h.startBand[1], Band::Initiated);
    EXPECT_EQ(h.startBand[2], Band::Utility) << "live client background lane stays off DarwinBG";
    EXPECT_EQ(h.startBand[3], Band::Background) << "boot replay runs in DarwinBG";
    EXPECT_EQ(switch_compiler::qosOf(Band::Initiated), uint32_t(QOS_CLASS_USER_INITIATED));
}

TEST(ShaderCompilerPool, AMoreUrgentWaiterRaisesARunningCompileUntilItsRecordIsIn)
{
    Harness h;
    h.submit(3, 31, Band::Background);
    h.waitRunning(1);
    h.submit(3, 32, Band::Interactive);
    h.submit(3, 33, Band::Utility);  // below the raise already lent: nothing more
    {
        std::lock_guard<std::mutex> l(h.lock);
        ASSERT_EQ(h.raises.size(), 1u);
        EXPECT_EQ(h.raises[0], Band::Interactive);
    }
    h.release(3);
    h.pool->drain();
    EXPECT_EQ(h.lowered, 1u);
    EXPECT_EQ(h.completed[32], 3);
}

TEST(ShaderCompilerPool, ASplitWaiterIsAnsweredAfterTheSplitAndARecordWaiterAfterTheRecord)
{
    Harness h;
    h.submit(4, 41, Band::Initiated);
    h.submit(4, 42, Band::Initiated, true);
    h.release(4);
    h.pool->drain();
    EXPECT_EQ(h.completed[41], 4);
    EXPECT_EQ(h.completed[42], 104);
    EXPECT_EQ(h.runs[4], 1u);
}

TEST(ShaderCompilerPool, AtMostTwoCompilesAboveBackgroundAndOneBackgroundStartAtOnce)
{
    Harness h;
    for (uint8_t n = 10; n < 14; ++n)
        h.submit(n, n, Band::Interactive);
    h.submit(20, 20, Band::Background);
    h.submit(21, 21, Band::Background);
    h.waitRunning(3);
    {
        std::lock_guard<std::mutex> l(h.lock);
        EXPECT_EQ(h.foreground, 2u);
        EXPECT_EQ(h.running, 3u);
    }
    for (uint8_t n : {10, 11, 12, 13, 20, 21})
        h.release(n);
    h.pool->drain();
    EXPECT_EQ(h.mostForeground, 2u);
    EXPECT_LE(h.mostRunning, Pool::kWorkers);
    EXPECT_EQ(h.completed.size(), 6u);
}

TEST(ShaderCompilerPool, AClientWithNothingRunningGoesBeforeOneThatHasACompileRunning)
{
    Harness h;
    h.submit(1, 1, Band::Interactive, false, 100);
    h.submit(2, 2, Band::Interactive, false, 101);
    h.waitRunning(2);
    h.submit(10, 10, Band::Interactive, false, 7);
    h.submit(11, 11, Band::Interactive, false, 7);
    h.submit(12, 12, Band::Interactive, false, 7);
    h.submit(20, 20, Band::Interactive, false, 8);
    h.release(1);
    h.waitStarted(3);
    h.release(2);
    h.waitStarted(4);
    {
        std::lock_guard<std::mutex> l(h.lock);
        ASSERT_GE(h.started.size(), 4u);
        EXPECT_EQ(h.started[2], 10);
        EXPECT_EQ(h.started[3], 20);
    }
    for (uint8_t n : {10, 11, 12, 20})
        h.release(n);
    h.pool->drain();
}

// The compiler gives its freed heap back when the pool goes idle: once the last queued or running job's waiters are
// answered, never while another job is still in the pool
TEST(ShaderCompilerPool, ThePoolIsIdleOnceItsLastJobsWaitersAreAnswered)
{
    Harness h;
    h.submit(1, 11, Band::Interactive);
    h.submit(2, 12, Band::Interactive);
    h.waitRunning(2);
    h.release(1);
    {
        std::unique_lock<std::mutex> l(h.lock);
        h.changed.wait(l, [&] {
            return h.completed.count(11) != 0;
        });
        EXPECT_TRUE(h.idles.empty());
    }
    h.release(2);
    h.pool->drain();
    h.waitIdles(1);
    h.submit(3, 13, Band::Utility);
    h.release(3);
    h.pool->drain();
    h.waitIdles(2);
    std::lock_guard<std::mutex> l(h.lock);
    ASSERT_EQ(h.idles.size(), 2u);
    EXPECT_EQ(h.idles[0], 2u);
    EXPECT_EQ(h.idles[1], 3u);
}

TEST(ShaderCompilerPool, AWaitersAnswerLeavesItsWorkerAtTheWaitersClass)
{
    Harness h;
    h.submit(5, 51, Band::Interactive);
    h.release(5);
    h.pool->drain();
    std::lock_guard<std::mutex> l(h.lock);
    ASSERT_EQ(h.completed.count(51), 1u);
    EXPECT_EQ(h.answeredAt[51], Band::Interactive) << "answered from a worker below its waiter's class";
}

// A raise lent by a more urgent waiter lasts until that waiter is answered
TEST(ShaderCompilerPool, ARaiseIsLoweredOnlyOnceItsWaiterIsAnswered)
{
    Harness h;
    h.submit(6, 61, Band::Background);
    h.waitRunning(1);
    h.submit(6, 62, Band::Interactive);
    h.release(6);
    h.pool->drain();
    std::lock_guard<std::mutex> l(h.lock);
    ASSERT_EQ(h.raises.size(), 1u);
    EXPECT_EQ(h.lowered, 1u);
    EXPECT_EQ(h.answeredAt[62], Band::Interactive) << "the raise was lowered before its waiter was answered";
}

// A worker that has never run a job, and one parked after a job, pick the next job at the interactive class and only
// then take its band; the idle housekeeping runs at the background class
TEST(ShaderCompilerPool, AParkedWorkerPicksItsNextJobAtTheInteractiveClass)
{
    Harness h(1);
    h.submit(7, 71, Band::Utility);
    h.release(7);
    h.pool->drain();
    h.waitIdles(1);
    h.submit(8, 81, Band::Background);
    h.release(8);
    h.pool->drain();
    h.waitIdles(2);
    {
        auto replay = std::make_unique<Item>();
        replay->n = 9;
        replay->replay = true;
        h.pool->submit(nameOf(9), std::move(replay), Waiter{0, 0, Band::Background, false, false, true});
    }
    h.release(9);
    h.pool->drain();
    h.waitIdles(3);
    std::lock_guard<std::mutex> l(h.lock);
    EXPECT_EQ(h.pickedAt[7], Band::Interactive) << "a new worker picked its first job below the interactive class";
    EXPECT_EQ(h.pickedAt[8], Band::Interactive) << "a parked worker picked its next job below the interactive class";
    EXPECT_EQ(h.pickedAt[9], Band::Interactive) << "a parked worker picked a replay job below the interactive class";
    EXPECT_EQ(h.startBand[7], Band::Utility);
    EXPECT_EQ(h.startBand[8], Band::Utility);
    EXPECT_EQ(h.startBand[9], Band::Background);
    ASSERT_EQ(h.idleBands.size(), 3u);
    EXPECT_EQ(h.idleBands[0], Band::Background);
    EXPECT_EQ(h.idleBands[1], Band::Background);
    EXPECT_EQ(h.idleBands[2], Band::Background);
}

// Boot 22's queue waits: an urgent request arriving while every worker sits parked after its jobs is picked up at the
// interactive class, never by a worker still at the background class its last job left it in
TEST(ShaderCompilerPool, AForegroundRequestToAllParkedWorkersIsPickedAtTheInteractiveClass)
{
    Harness h;
    h.submit(1, 11, Band::Interactive);
    h.submit(2, 12, Band::Interactive);
    h.submit(3, 13, Band::Background);
    h.waitRunning(3);
    for (uint8_t n : {1, 2, 3})
        h.release(n);
    h.pool->drain();
    h.waitIdles(1);
    h.submit(4, 14, Band::Interactive);
    h.release(4);
    h.pool->drain();
    std::lock_guard<std::mutex> l(h.lock);
    EXPECT_EQ(h.pickedAt[4], Band::Interactive) << "a parked worker picked an urgent job below the interactive class";
    EXPECT_EQ(h.startBand[4], Band::Interactive);
    EXPECT_EQ(h.answeredAt[14], Band::Interactive);
}

TEST(ShaderCompilerPool, WorkersRegisterSlotsAndServeWaitersBeforeCompileStarts)
{
    Harness h;
    h.submit(1, 101, Band::Interactive);
    h.waitRunning(1);
    h.release(1);
    h.pool->drain();
    std::lock_guard<std::mutex> l(h.lock);
    std::vector<uint32_t> slots = h.registeredWorkers;
    std::sort(slots.begin(), slots.end());
    ASSERT_EQ(slots.size(), size_t(Pool::kWorkers));
    for (uint32_t i = 0; i < Pool::kWorkers; ++i)
        EXPECT_EQ(slots[i], i + 1);
    ASSERT_EQ(h.servedBeforeRun.count(101), 1u);
    EXPECT_GE(h.servedBeforeRun[101], 1u);
    EXPECT_LE(h.servedBeforeRun[101], Pool::kWorkers);
}

TEST(ShaderCompilerPool, JoiningARunningWarmOrSameBandJobCallsServeWithItsWorkerSlot)
{
    Harness h;
    // Warm/replay job has waiter.id == 0: no serve at start, yet a joining real waiter must bind to its worker slot.
    EXPECT_TRUE(h.submit(2, 0, Band::Background));
    h.waitRunning(1);
    EXPECT_FALSE(h.submit(2, 201, Band::Default));
    // A second waiter at the same band (no QoS raise needed) must still bind its id to the running worker slot.
    EXPECT_FALSE(h.submit(2, 202, Band::Default));
    {
        std::lock_guard<std::mutex> l(h.lock);
        uint32_t slot201 = 0, slot202 = 0;
        for (const auto &[id, slot] : h.served) {
            if (id == 201)
                slot201 = slot;
            if (id == 202)
                slot202 = slot;
        }
        ASSERT_NE(slot201, 0u);
        EXPECT_EQ(slot201, slot202);
        EXPECT_EQ(h.raises.size(), 1u) << "only the Background->Default jump needed a QoS raise";
    }
    h.release(2);
    h.pool->drain();
    EXPECT_EQ(h.completed[201], 2);
    EXPECT_EQ(h.completed[202], 2);
}

TEST(ShaderCompilerPool, LiveClientAsyncCompileBypassesRunningBootReplay)
{
    Harness h;
    {
        auto work = std::make_unique<Item>();
        work->n = 1;
        EXPECT_TRUE(h.pool->submit(nameOf(1), std::move(work), Waiter{0, 0, Band::Background, false, false, true}));
    }
    h.waitRunning(1);

    EXPECT_TRUE(h.submit(2, 201, Band::Background, false, 42));
    h.waitStarted(2);
    h.release(2);
    {
        std::unique_lock<std::mutex> l(h.lock);
        h.changed.wait(l, [&] {
            return h.completed.count(201) != 0;
        });
        EXPECT_EQ(h.completed[201], 2);
        EXPECT_EQ(h.running, 1u) << "boot replay still running while live client async compile finished";
    }

    h.release(1);
    h.pool->drain();
}

TEST(ShaderCompilerPool, BootReplayYieldsWhileLiveClientCompilesAreActive)
{
    Harness h;
    EXPECT_TRUE(h.submit(1, 101, Band::Background, false, 10));
    h.waitRunning(1);

    {
        auto replay = std::make_unique<Item>();
        replay->n = 2;
        EXPECT_TRUE(h.pool->submit(nameOf(2), std::move(replay), Waiter{0, 0, Band::Background, false, false, true}));
    }
    EXPECT_TRUE(h.submit(3, 102, Band::Background, false, 11));
    h.release(1);
    h.waitStarted(2);
    {
        std::lock_guard<std::mutex> l(h.lock);
        ASSERT_GE(h.started.size(), 2u);
        EXPECT_EQ(h.started[1], 3u) << "live client async compile must preempt queued boot replay";
    }
    h.release(3);
    h.waitStarted(3);
    {
        std::lock_guard<std::mutex> l(h.lock);
        ASSERT_GE(h.started.size(), 3u);
        EXPECT_EQ(h.started[2], 2u) << "boot replay runs once live client work finishes";
    }
    h.release(2);
    h.pool->drain();
    EXPECT_EQ(h.completed[101], 1);
    EXPECT_EQ(h.completed[102], 3);
}

TEST(ShaderCompilerPool, LiveClientAsyncJoinPromotesRunningAndQueuedBootReplay)
{
    Harness h;
    {
        auto replay = std::make_unique<Item>();
        replay->n = 1;
        EXPECT_TRUE(h.pool->submit(nameOf(1), std::move(replay), Waiter{0, 0, Band::Background, false, false, true}));
    }
    h.waitRunning(1);
    EXPECT_FALSE(h.submit(1, 301, Band::Background, false, 50));
    EXPECT_FALSE(h.submit(1, 302, Band::Background, false, 51));
    {
        std::lock_guard<std::mutex> l(h.lock);
        ASSERT_EQ(h.raises.size(), 1u);
        EXPECT_EQ(h.raises[0], Band::Utility);
    }
    h.release(1);
    h.pool->drain();
    EXPECT_EQ(h.completed[301], 1);
    EXPECT_EQ(h.completed[302], 1);

    EXPECT_TRUE(h.submit(10, 401, Band::Interactive, false, 60));
    h.waitRunning(1);
    {
        auto replay = std::make_unique<Item>();
        replay->n = 11;
        EXPECT_TRUE(h.pool->submit(nameOf(11), std::move(replay), Waiter{0, 0, Band::Background, false, false, true}));
    }
    EXPECT_FALSE(h.submit(11, 402, Band::Background, false, 61));
    h.waitRunning(2);
    h.release(10);
    h.release(11);
    h.pool->drain();
    EXPECT_EQ(h.completed[401], 10);
    EXPECT_EQ(h.completed[402], 11);
}

TEST(ShaderCompilerPool, PostPrimaryBackgroundWorkCannotExhaustForegroundWorkers)
{
    Harness h;
    {
        std::lock_guard<std::mutex> l(h.lock);
        h.holdAfterPrimary[1] = true;
    }
    EXPECT_TRUE(h.submit(1, 101, Band::Background, false, 10));
    h.waitStarted(1);
    h.release(1);
    {
        std::unique_lock<std::mutex> l(h.lock);
        ASSERT_TRUE(h.changed.wait_for(l, std::chrono::seconds(2), [&] {
            return h.enteredPostPrimary[1];
        }));
    }

    EXPECT_TRUE(h.submit(2, 102, Band::Background, false, 11));
    EXPECT_TRUE(h.submit(3, 103, Band::Background, false, 12));
    EXPECT_TRUE(h.submit(4, 104, Band::Background, false, 13));
    {
        auto replay = std::make_unique<Item>();
        replay->n = 5;
        replay->replay = true;
        EXPECT_TRUE(h.pool->submit(nameOf(5), std::move(replay), Waiter{0, 0, Band::Background, false, false, true}));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::lock_guard<std::mutex> l(h.lock);
        EXPECT_EQ(h.started, (std::vector<uint8_t>{1}))
            << "Lane::Background must stay held until finish() so post-primary work never claims extra workers";
    }

    EXPECT_TRUE(h.submit(10, 201, Band::Initiated, false, 20));
    EXPECT_TRUE(h.submit(11, 202, Band::Interactive, false, 21));
    h.waitStarted(3);
    h.release(10);
    h.release(11);
    {
        std::unique_lock<std::mutex> l(h.lock);
        ASSERT_TRUE(h.changed.wait_for(l, std::chrono::seconds(2), [&] {
            return h.completed.count(201) != 0 && h.completed.count(202) != 0;
        }));
    }

    {
        std::lock_guard<std::mutex> l(h.lock);
        h.releasePostPrimary[1] = true;
    }
    h.changed.notify_all();
    for (uint8_t n : {2, 3, 4, 5})
        h.release(n);
    h.pool->drain();
    EXPECT_EQ(h.completed[101], 1);
    EXPECT_EQ(h.completed[102], 2);
    EXPECT_EQ(h.completed[103], 3);
    EXPECT_EQ(h.completed[104], 4);
}

TEST(ShaderCompilerPool, ReplayWorkerRaisesOutOfBackgroundBeforePostPrimaryWork)
{
    Harness h;
    {
        auto replay = std::make_unique<Item>();
        replay->n = 1;
        replay->replay = true;
        EXPECT_TRUE(h.pool->submit(nameOf(1), std::move(replay), Waiter{0, 0, Band::Background, false, false, true}));
    }
    h.waitStarted(1);
    h.release(1);
    h.pool->drain();
    std::lock_guard<std::mutex> l(h.lock);
    EXPECT_EQ(h.startBand[1], Band::Background);
    EXPECT_EQ(h.postPrimaryBand[1], Band::Utility)
        << "replay workers must leave DarwinBG before remember() and finish() acquire locks";
}

TEST(ShaderCompilerPool, IdleHookDebouncesBackToBackJobs)
{
    Harness h(Pool::kWorkers, std::chrono::milliseconds(80));
    for (uint8_t n = 1; n <= 3; ++n) {
        h.submit(n, n, Band::Utility);
        h.release(n);
        h.pool->drain();
        if (n < 3)
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    {
        std::lock_guard<std::mutex> l(h.lock);
        EXPECT_TRUE(h.idles.empty()) << "idle hook must not fire between back-to-back jobs inside the grace window";
    }
    h.waitIdles(1);
    std::lock_guard<std::mutex> l(h.lock);
    ASSERT_EQ(h.idles.size(), 1u);
    EXPECT_EQ(h.idles[0], 3u);
}

TEST(LargeStackWorker, FloorsBackgroundAndPropagatesRaiseOverridesCleanly)
{
    std::mutex mu;
    std::condition_variable cv;
    std::vector<qos_class_t> selfQos;
    std::vector<std::pair<pthread_t, qos_class_t>> startedOverrides;
    std::vector<uintptr_t> endedOverrides;
    uintptr_t nextToken = 1;

    switch_compiler::LargeStackHooks hooks;
    hooks.setSelfQos = [&](qos_class_t qos) {
        std::lock_guard<std::mutex> l(mu);
        selfQos.push_back(qos);
    };
    hooks.startOverride = [&](pthread_t t, qos_class_t qos) -> void * {
        std::lock_guard<std::mutex> l(mu);
        startedOverrides.emplace_back(t, qos);
        return reinterpret_cast<void *>(nextToken++);
    };
    hooks.endOverride = [&](void *token) {
        std::lock_guard<std::mutex> l(mu);
        endedOverrides.push_back(uintptr_t(token));
    };

    switch_compiler::LargeStackWorker worker(std::move(hooks), 1u << 20);

    bool inTask = false, releaseTask = false;
    pthread_t callerThread{};
    std::thread caller([&] {
        callerThread = pthread_self();
        ASSERT_TRUE(worker.run(
            [&] {
                std::unique_lock<std::mutex> l(mu);
                inTask = true;
                cv.notify_all();
                cv.wait(l, [&] {
                    return releaseTask;
                });
            },
            QOS_CLASS_BACKGROUND));
    });

    {
        std::unique_lock<std::mutex> l(mu);
        ASSERT_TRUE(cv.wait_for(l, std::chrono::seconds(2), [&] {
            return inTask;
        }));
        ASSERT_GE(selfQos.size(), 2u);
        EXPECT_EQ(selfQos[0], QOS_CLASS_USER_INTERACTIVE);
        EXPECT_EQ(selfQos[1], QOS_CLASS_UTILITY) << "live client tasks must floor at UTILITY, never BACKGROUND";
    }

    const uint64_t raiseId = worker.raise(callerThread, QOS_CLASS_USER_INTERACTIVE);
    EXPECT_NE(raiseId, 0u);
    {
        std::lock_guard<std::mutex> l(mu);
        ASSERT_EQ(startedOverrides.size(), 1u);
        EXPECT_TRUE(pthread_equal(startedOverrides[0].first, worker.workerThread()));
        EXPECT_EQ(startedOverrides[0].second, QOS_CLASS_USER_INTERACTIVE);
        EXPECT_TRUE(endedOverrides.empty());
    }

    {
        std::lock_guard<std::mutex> l(mu);
        releaseTask = true;
    }
    cv.notify_all();
    caller.join();
    worker.lower(raiseId);

    {
        std::lock_guard<std::mutex> l(mu);
        ASSERT_EQ(endedOverrides.size(), 1u) << "override must be released when the task finishes";
        EXPECT_EQ(endedOverrides[0], 1u);
    }

    const uint64_t preId = worker.raise(pthread_self(), QOS_CLASS_USER_INITIATED);
    size_t qosBefore = 0;
    {
        std::lock_guard<std::mutex> l(mu);
        qosBefore = selfQos.size();
    }
    ASSERT_TRUE(worker.run([] {}, QOS_CLASS_BACKGROUND));
    worker.lower(preId);
    {
        std::lock_guard<std::mutex> l(mu);
        ASSERT_GT(selfQos.size(), qosBefore);
        EXPECT_EQ(selfQos[qosBefore], QOS_CLASS_USER_INITIATED);
        qosBefore = selfQos.size();
    }
    ASSERT_TRUE(worker.run([] {}, QOS_CLASS_BACKGROUND));
    {
        std::lock_guard<std::mutex> l(mu);
        ASSERT_GT(selfQos.size(), qosBefore);
        EXPECT_EQ(selfQos[qosBefore], QOS_CLASS_UTILITY);
    }
}

TEST(LargeStackWorker, HigherQosWaiterBoostsActiveTaskAndRunsBeforeLowerWaiter)
{
    std::mutex mu;
    std::condition_variable cv;
    std::vector<qos_class_t> overrides;
    unsigned ended = 0;
    uintptr_t nextToken = 1;

    switch_compiler::LargeStackHooks hooks;
    hooks.setSelfQos = [](qos_class_t) {};
    hooks.startOverride = [&](pthread_t, qos_class_t qos) -> void * {
        std::lock_guard<std::mutex> l(mu);
        overrides.push_back(qos);
        cv.notify_all();
        return reinterpret_cast<void *>(nextToken++);
    };
    hooks.endOverride = [&](void *) {
        std::lock_guard<std::mutex> l(mu);
        ++ended;
    };

    switch_compiler::LargeStackWorker worker(std::move(hooks), 1u << 20);
    bool firstEntered = false, releaseFirst = false;
    std::vector<std::string> order;

    std::thread first([&] {
        ASSERT_TRUE(worker.run(
            [&] {
                std::unique_lock<std::mutex> l(mu);
                order.push_back("first");
                firstEntered = true;
                cv.notify_all();
                cv.wait(l, [&] {
                    return releaseFirst;
                });
            },
            QOS_CLASS_UTILITY));
    });
    {
        std::unique_lock<std::mutex> l(mu);
        ASSERT_TRUE(cv.wait_for(l, std::chrono::seconds(2), [&] {
            return firstEntered;
        }));
    }

    std::thread low([&] {
        ASSERT_TRUE(worker.run(
            [&] {
                std::lock_guard<std::mutex> l(mu);
                order.push_back("default");
            },
            QOS_CLASS_DEFAULT));
    });
    {
        std::unique_lock<std::mutex> l(mu);
        ASSERT_TRUE(cv.wait_for(l, std::chrono::seconds(2), [&] {
            return overrides.size() >= 1u;
        }));
    }

    std::thread high([&] {
        ASSERT_TRUE(worker.run(
            [&] {
                std::lock_guard<std::mutex> l(mu);
                order.push_back("interactive");
            },
            QOS_CLASS_USER_INTERACTIVE));
    });
    {
        std::unique_lock<std::mutex> l(mu);
        ASSERT_TRUE(cv.wait_for(l, std::chrono::seconds(2), [&] {
            return overrides.size() >= 2u;
        }));
        EXPECT_EQ(overrides[0], QOS_CLASS_DEFAULT);
        EXPECT_EQ(overrides[1], QOS_CLASS_USER_INTERACTIVE);
        releaseFirst = true;
    }
    cv.notify_all();
    first.join();
    low.join();
    high.join();

    EXPECT_EQ(ended, overrides.size());
    EXPECT_EQ(order, (std::vector<std::string>{"first", "interactive", "default"}));
}

TEST(WarmGate, DefersStartupWaitsForLiveQuiescenceAndBacksOffOnBusyCpu)
{
    const uint32_t nearMax = std::numeric_limits<uint32_t>::max() - 5;
    EXPECT_TRUE(switch_compiler::cpuBusyAbove({nearMax, 0, 0, 100, true}, {nearMax + 30, 0, 0, 170, true}, 25));
    EXPECT_FALSE(switch_compiler::cpuBusyAbove({nearMax, 0, 0, 100, true}, {nearMax + 20, 0, 0, 180, true}, 25));

    switch_compiler::WarmConfig cfg;
    cfg.startupDelayNs = 25ull * NSEC_PER_MSEC;
    cfg.quiescenceNs = 35ull * NSEC_PER_MSEC;
    cfg.busyBackoffInitialNs = 20ull * NSEC_PER_MSEC;
    cfg.busyBackoffMaxNs = 50ull * NSEC_PER_MSEC;
    cfg.minPacingNs = 15ull * NSEC_PER_MSEC;
    cfg.busyCpuPercent = 25;

    std::atomic<bool> cpuBusy{false};
    std::atomic<uint32_t> cpuSamples{0};
    uint32_t tickUser = 0, tickIdle = 0;
    auto sampleCpu = [&]() -> switch_compiler::CpuSample {
        cpuSamples.fetch_add(1, std::memory_order_relaxed);
        if (cpuBusy.load(std::memory_order_acquire)) {
            tickUser += 80;
            tickIdle += 20;
        } else {
            tickUser += 5;
            tickIdle += 95;
        }
        return {tickUser, 0, 0, tickIdle, true};
    };

    const uint64_t createdAt = switch_compiler::WarmGate::defaultNowNs();
    switch_compiler::WarmGate gate(cfg, switch_compiler::WarmGate::defaultNowNs, sampleCpu);
    ASSERT_TRUE(gate.waitStartup());
    EXPECT_GE(switch_compiler::WarmGate::defaultNowNs() - createdAt, cfg.startupDelayNs);

    gate.noteLiveJobBegin();
    std::atomic<bool> ready{false};
    std::thread waiter([&] {
        ready.store(gate.waitReady(), std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    EXPECT_FALSE(ready.load(std::memory_order_acquire));
    const uint64_t endedAt = switch_compiler::WarmGate::defaultNowNs();
    gate.noteLiveJobEnd();
    waiter.join();
    EXPECT_TRUE(ready.load(std::memory_order_acquire));
    EXPECT_GE(switch_compiler::WarmGate::defaultNowNs() - endedAt, cfg.quiescenceNs);

    cpuBusy.store(true, std::memory_order_release);
    const uint32_t samplesBefore = cpuSamples.load(std::memory_order_relaxed);
    std::atomic<bool> cpuReady{false};
    std::thread busyWaiter([&] {
        cpuReady.store(gate.waitReady(), std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(cpuReady.load(std::memory_order_acquire));
    EXPECT_GT(cpuSamples.load(std::memory_order_relaxed), samplesBefore + 1);
    cpuBusy.store(false, std::memory_order_release);
    busyWaiter.join();
    EXPECT_TRUE(cpuReady.load(std::memory_order_acquire));

    const uint64_t paceStart = switch_compiler::WarmGate::defaultNowNs();
    EXPECT_TRUE(gate.paceAfterCompile(25ull * NSEC_PER_MSEC));
    EXPECT_GE(switch_compiler::WarmGate::defaultNowNs() - paceStart, 25ull * NSEC_PER_MSEC);

    gate.noteLiveJobBegin();
    std::atomic<bool> stoppedRes{true};
    std::thread stopWaiter([&] {
        stoppedRes.store(gate.waitReady(), std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    gate.stop();
    stopWaiter.join();
    EXPECT_FALSE(stoppedRes.load(std::memory_order_acquire));
}

TEST(Persister, LaterBatchesAndSoonPullsArmedTimerForward)
{
    std::mutex mu;
    std::condition_variable cv;
    uint32_t calls = 0;
    uint64_t firstAt = 0;
    switch_compiler::Persister persister(
        [&] {
            std::lock_guard<std::mutex> l(mu);
            if (!firstAt)
                firstAt = switch_compiler::WarmGate::defaultNowNs();
            ++calls;
            cv.notify_all();
        },
        20 * int64_t(NSEC_PER_MSEC), 5000 * int64_t(NSEC_PER_MSEC));

    persister.later();
    persister.later();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    {
        std::lock_guard<std::mutex> l(mu);
        EXPECT_EQ(calls, 0u) << "later() must wait its warm batch window instead of syncing every 2 s";
    }

    const uint64_t soonAt = switch_compiler::WarmGate::defaultNowNs();
    persister.soon();
    {
        std::unique_lock<std::mutex> l(mu);
        ASSERT_TRUE(cv.wait_for(l, std::chrono::seconds(3), [&] {
            return calls == 1u;
        })) << "soon() must pull an armed later() timer forward";
        EXPECT_LT(firstAt - soonAt, 3000ull * NSEC_PER_MSEC);
    }

    std::mutex warmMu;
    std::condition_variable warmCv;
    uint32_t warmCalls = 0;
    switch_compiler::Persister warmOnly(
        [&] {
            std::lock_guard<std::mutex> l(warmMu);
            ++warmCalls;
            warmCv.notify_all();
        },
        10 * int64_t(NSEC_PER_MSEC), 35 * int64_t(NSEC_PER_MSEC));
    warmOnly.later();
    warmOnly.later();
    {
        std::unique_lock<std::mutex> l(warmMu);
        ASSERT_TRUE(warmCv.wait_for(l, std::chrono::seconds(5), [&] {
            return warmCalls >= 1u;
        }));
        EXPECT_EQ(warmCalls, 1u);
    }
}

TEST(WarmReplayPlan, DeduplicatesPlainSupersededByFullAndPrioritizesPrimary)
{
    const auto d = [](uint8_t v) {
        std::array<uint8_t, 32> out{};
        out[0] = v;
        return out;
    };
    const std::vector<switch_compiler::ReplayEntry> entries = {
        {d(1), {}, true, false},  {d(10), d(1), true, true},  {d(2), {}, true, false},
        {d(3), {}, false, false}, {d(4), {}, true, false},    {d(40), d(4), true, true},
        {d(5), {}, true, false},  {d(50), d(5), false, true}, {d(2), {}, true, false},
    };
    EXPECT_EQ(switch_compiler::planReplayOrder(entries), (std::vector<size_t>{2, 6, 1, 5}));
}

}  // namespace
