// SPDX-License-Identifier: MIT
// made_ahead.h: a product published after a release began is drained by its producer; one published before every
// release since is left to the releases; and, from two threads at once, no product outlives both the release's drain and
// the producer's check.
#include "../made_ahead.h"

#include <gtest/gtest.h>
#include <atomic>
#include <thread>
#include <vector>

namespace {

TEST(ReleaseEpoch, AProductAskedForBeforeAReleaseIsDrainedByItsProducer)
{
    gm20b::ReleaseEpoch epoch;
    const gm20b::ReleaseEpoch::Stamp asked = epoch.asked();
    epoch.releasing();
    int published = 0, drained = 0;
    epoch.handOver(
        asked,
        [&] {
            published++;
        },
        [&] {
            drained++;
        });
    EXPECT_EQ(published, 1);
    EXPECT_EQ(drained, 1);
}

TEST(ReleaseEpoch, AProductAskedForAfterTheLastReleaseIsLeftInThePool)
{
    gm20b::ReleaseEpoch epoch;
    epoch.releasing();
    const gm20b::ReleaseEpoch::Stamp asked = epoch.asked();
    int drained = 0;
    epoch.handOver(
        asked, [] {},
        [&] {
            drained++;
        });
    EXPECT_EQ(drained, 0);
    EXPECT_FALSE(epoch.outlived(asked));
}

// A pool of one slot, a release that drains it and a producer that publishes into it, released into the window together
// round after round by two threads that live through every round: afterwards no slot holds a product. The drains are
// relaxed exchanges, weaker than TakePool's pops, so the fences alone keep the product from outliving both.
TEST(ReleaseEpoch, NoProductOutlivesBothTheDrainAndTheCheck)
{
    constexpr int kRounds = 200000;

    struct Round {
        gm20b::ReleaseEpoch epoch;
        gm20b::ReleaseEpoch::Stamp asked = 0;
        std::atomic<int> slot{0}, arrived{0};
    };

    std::vector<Round> rounds(kRounds);
    for (Round &r : rounds)
        r.asked = r.epoch.asked();
    const auto meet = [](Round &r) {
        r.arrived.fetch_add(1, std::memory_order_acq_rel);
        while (r.arrived.load(std::memory_order_acquire) < 2) {
        }
    };
    std::thread release([&] {
        for (Round &r : rounds) {
            meet(r);
            r.epoch.releasing();
            r.slot.exchange(0, std::memory_order_relaxed);
        }
    });
    for (Round &r : rounds) {
        meet(r);
        r.epoch.handOver(
            r.asked,
            [&] {
                r.slot.store(1, std::memory_order_relaxed);
            },
            [&] {
                r.slot.exchange(0, std::memory_order_relaxed);
            });
    }
    release.join();
    int outlived = 0;
    for (const Round &r : rounds)
        outlived += r.slot.load(std::memory_order_relaxed);
    EXPECT_EQ(outlived, 0) << "of " << kRounds << " rounds";
}

}  // namespace
