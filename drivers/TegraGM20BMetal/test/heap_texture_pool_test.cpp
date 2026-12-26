// SPDX-License-Identifier: MIT
#include "../heap_texture_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

namespace {

struct FakeChain {
    uint32_t tag = 0;
};

using Pool = gm20b::HeapShellPoolT<FakeChain>;
using Shell = gm20b::RecycledHeapShellT<FakeChain>;

void drainAll(Pool &pool, bool resetCaps = true)
{
    std::vector<Shell> drained;
    pool.drain(drained, resetCaps, 0);
    for (Shell &s : drained)
        delete s.chain;
}

TEST(HeapShellPool, UniqueShapesKeepZeroCap)
{
    Pool pool;
    for (uint64_t h = 1; h <= 8; ++h)
        pool.observe(h, false);
    EXPECT_FALSE(pool.canPark(false));
    EXPECT_FALSE(pool.canPark(true));
    Shell s{7, 3, nullptr, 0};
    EXPECT_FALSE(pool.tryPark(std::move(s)));
    EXPECT_EQ(s.tic, 7u);
    EXPECT_EQ(pool.parkedPlain(), 0u);
    EXPECT_EQ(Pool::globalCount().load(), 0u);
}

TEST(HeapShellPool, RepeatedShapeUnlocksBoundedCapAndReusesShells)
{
    Pool pool;
    pool.observe(42, false);
    EXPECT_FALSE(pool.canPark(false));
    pool.observe(42, false);
    EXPECT_TRUE(pool.canPark(false));
    EXPECT_FALSE(pool.canPark(true));

    for (uint32_t i = 1; i <= 4; ++i)
        EXPECT_TRUE(pool.tryPark(Shell{i, i + 100, nullptr, 0}));
    Shell overflow{99, 199, nullptr, 0};
    EXPECT_FALSE(pool.tryPark(std::move(overflow)));
    EXPECT_EQ(overflow.tic, 99u);
    EXPECT_EQ(pool.parkedPlain(), 4u);

    Shell got;
    ASSERT_TRUE(pool.tryTakePlain(got));
    EXPECT_EQ(got.tic, 4u);
    EXPECT_EQ(got.stampSlot, 104u);

    pool.observe(77, true);
    pool.observe(77, true);
    ASSERT_TRUE(pool.canPark(true));
    FakeChain *c0 = new FakeChain{1};
    FakeChain *c4 = new FakeChain{4};
    EXPECT_TRUE(pool.tryPark(Shell{10, 20, c0, 0}));
    EXPECT_TRUE(pool.tryPark(Shell{11, 21, c4, 4}));
    Shell gotChain;
    EXPECT_FALSE(pool.tryTakeChain(3, gotChain));
    ASSERT_TRUE(pool.tryTakeChain(4, gotChain));
    EXPECT_EQ(gotChain.tic, 11u);
    EXPECT_EQ(gotChain.chain, c4);
    EXPECT_EQ(gotChain.storeLevels, 4u);
    delete gotChain.chain;

    drainAll(pool);
    EXPECT_EQ(Pool::globalCount().load(), 0u);
}

TEST(HeapShellPool, GlobalCapBoundsTotalAcrossHeaps)
{
    Pool a, b;
    for (int i = 0; i < 4; ++i) {
        a.observe(1, false);
        b.observe(2, false);
    }
    EXPECT_TRUE(a.tryPark(Shell{1, 1, nullptr, 0}, 3));
    EXPECT_TRUE(a.tryPark(Shell{2, 2, nullptr, 0}, 3));
    EXPECT_TRUE(b.tryPark(Shell{3, 3, nullptr, 0}, 3));
    Shell fourth{4, 4, nullptr, 0};
    EXPECT_FALSE(b.tryPark(std::move(fourth), 3));
    EXPECT_EQ(fourth.tic, 4u);

    drainAll(a);
    drainAll(b);
    EXPECT_EQ(Pool::globalCount().load(), 0u);
}

TEST(HeapShellPool, MildTrimsAndCriticalEmptiesAndResetsCap)
{
    Pool pool;
    for (int i = 0; i < 4; ++i)
        pool.observe(99, false);
    for (uint32_t i = 1; i <= 8; ++i)
        ASSERT_TRUE(pool.tryPark(Shell{i, i, nullptr, 0}));
    ASSERT_EQ(pool.parkedPlain(), 8u);

    std::vector<Shell> mild;
    pool.drain(mild, false, 2);
    EXPECT_EQ(mild.size(), 4u);
    EXPECT_EQ(pool.parkedPlain(), 4u);
    EXPECT_TRUE(pool.canPark(false));

    std::vector<Shell> critical;
    pool.drain(critical, true, 0);
    EXPECT_EQ(critical.size(), 4u);
    EXPECT_EQ(pool.parkedPlain(), 0u);
    EXPECT_FALSE(pool.canPark(false));
    EXPECT_EQ(Pool::globalCount().load(), 0u);
}

TEST(HeapShellPool, ReleaseEpochRaceNeverLeavesShellParkedAfterRelease)
{
    for (int round = 0; round < 64; ++round) {
        gm20b::ReleaseEpoch epoch;
        Pool pool;
        for (int i = 0; i < 4; ++i)
            pool.observe(5, false);

        std::atomic<bool> go{false};
        std::thread producer([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            for (uint32_t i = 1; i <= 8; ++i) {
                const auto stamp = epoch.asked();
                if (pool.tryPark(Shell{i, i, nullptr, 0})) {
                    if (epoch.outlived(stamp)) {
                        std::vector<Shell> late;
                        pool.drain(late, true, 0);
                    }
                }
            }
        });
        std::thread releaser([&] {
            while (!go.load(std::memory_order_acquire)) {
            }
            epoch.releasing();
            std::vector<Shell> drained;
            pool.drain(drained, true, 0);
        });
        go.store(true, std::memory_order_release);
        producer.join();
        releaser.join();
        EXPECT_EQ(pool.parkedPlain(), 0u) << "round " << round;
        EXPECT_EQ(Pool::globalCount().load(), 0u) << "round " << round;
    }
}

}  // namespace
