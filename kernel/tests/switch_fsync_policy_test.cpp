// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include <switch/fsync_policy.h>

namespace {

TEST(SwitchFsyncPolicy, DowngradesAllTiersToBarriersByDefault)
{
    const switch_fsync_config_t def = {};
    EXPECT_TRUE(switch_fsync_should_downgrade(-1, false, &def));  // THROTTLE_LEVEL_NONE
    EXPECT_TRUE(switch_fsync_should_downgrade(0, false, &def));   // TIER0 (foreground)
    EXPECT_TRUE(switch_fsync_should_downgrade(1, false, &def));   // TIER1 (standard)
    EXPECT_TRUE(switch_fsync_should_downgrade(2, false, &def));   // TIER2 (IOPOL_UTILITY)
    EXPECT_TRUE(switch_fsync_should_downgrade(3, false, &def));   // TIER3 (IOPOL_THROTTLE)
    EXPECT_TRUE(switch_fsync_should_downgrade(0, true, &def));    // Darwin BG
    EXPECT_TRUE(switch_fsync_should_downgrade(0, false, nullptr));
}

TEST(SwitchFsyncPolicy, BackgroundOnlyModePreservesForegroundFullfsync)
{
    const switch_fsync_config_t bg_only = {.background_only_barrier = true};
    EXPECT_FALSE(switch_fsync_should_downgrade(-1, false, &bg_only));
    EXPECT_FALSE(switch_fsync_should_downgrade(0, false, &bg_only));
    EXPECT_FALSE(switch_fsync_should_downgrade(1, false, &bg_only));
    EXPECT_TRUE(switch_fsync_should_downgrade(2, false, &bg_only));
    EXPECT_TRUE(switch_fsync_should_downgrade(3, false, &bg_only));
    EXPECT_TRUE(switch_fsync_should_downgrade(0, true, &bg_only));
}

TEST(SwitchFsyncPolicy, StrictBootArgDisablesAllDowngrades)
{
    const switch_fsync_config_t strict = {.strict_fullfsync = true};
    EXPECT_FALSE(switch_fsync_should_downgrade(0, false, &strict));
    EXPECT_FALSE(switch_fsync_should_downgrade(2, false, &strict));
    EXPECT_FALSE(switch_fsync_should_downgrade(3, true, &strict));
}

TEST(SwitchFsyncPolicy, WaitFlagMergePrefersFullFileIntegrity)
{
    EXPECT_EQ(switch_fsync_merge_wait(0, SWITCH_FSYNC_WAIT_DATA), SWITCH_FSYNC_WAIT_DATA);
    EXPECT_EQ(switch_fsync_merge_wait(SWITCH_FSYNC_WAIT_DATA, SWITCH_FSYNC_WAIT_FILE), SWITCH_FSYNC_WAIT_FILE);
    EXPECT_EQ(switch_fsync_merge_wait(SWITCH_FSYNC_WAIT_FILE, SWITCH_FSYNC_WAIT_DATA), SWITCH_FSYNC_WAIT_FILE);
    EXPECT_EQ(switch_fsync_merge_wait(SWITCH_FSYNC_WAIT_DATA, SWITCH_FSYNC_WAIT_DATA), SWITCH_FSYNC_WAIT_DATA);
}

TEST(SwitchFsyncGroup, RecursionGuardBypassesSameThread)
{
    switch_fsync_group_t g = {};
    switch_fsync_batch_t b = {};
    EXPECT_EQ(switch_fsync_group_enter(&g, 0x100, 0xA, SWITCH_FSYNC_WAIT_FILE, &b), SWITCH_FSYNC_ROLE_LEADER);
    EXPECT_EQ(switch_fsync_group_enter(&g, 0x100, 0xB, SWITCH_FSYNC_WAIT_FILE, &b), SWITCH_FSYNC_ROLE_BYPASS);
    EXPECT_FALSE(switch_fsync_group_complete_leader(&g, b.gen, 0));
    EXPECT_EQ(g.active_refs, 0u);
}

TEST(SwitchFsyncGroup, FollowersCoalesceIntoNextGenerationAndVerifyDurabilityOrdering)
{
    struct Harness {
        std::mutex mtx;
        std::condition_variable cv;
        switch_fsync_group_t g = {};
        std::atomic<uint32_t> leader_commits{0};
        std::atomic<uint32_t> multi_vnode_commits{0};
        std::atomic<uint32_t> coalesced_followers{0};
        std::atomic<uint32_t> prepared_count{0};
        std::atomic<bool> hold_first_commit{true};
        std::atomic<bool> first_commit_entered{false};
        std::atomic<bool> durability_violation{false};
        std::atomic<uint64_t> prepare_seq{0};
        std::atomic<uint64_t> batch2_commit_start_seq{0};
    } h;

    auto run_fsync = [&](uintptr_t tid, uintptr_t vtag, int waitfor) -> int {
        std::unique_lock<std::mutex> lk(h.mtx);
        switch_fsync_batch_t batch = {};
        const switch_fsync_role_t role = switch_fsync_group_enter(&h.g, tid, vtag, waitfor, &batch);
        EXPECT_NE(role, SWITCH_FSYNC_ROLE_BYPASS);

        uint64_t my_prep_done = 0;
        if (role == SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN) {
            lk.unlock();
            my_prep_done = h.prepare_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
            h.prepared_count.fetch_add(1, std::memory_order_release);
            lk.lock();

            uint64_t target_gen = 0;
            if (!switch_fsync_group_join_after_prepare(&h.g, tid, vtag, waitfor, &target_gen, &batch)) {
                for (;;) {
                    const switch_fsync_wait_poll_t poll =
                        switch_fsync_group_poll_waiter(&h.g, target_gen, tid, vtag, waitfor, &batch);
                    if (poll == SWITCH_FSYNC_WAIT_COMPLETED_OK) {
                        const uint64_t commit_seq = h.batch2_commit_start_seq.load(std::memory_order_acquire);
                        if (commit_seq < my_prep_done) {
                            h.durability_violation.store(true, std::memory_order_relaxed);
                        }
                        h.coalesced_followers.fetch_add(1, std::memory_order_relaxed);
                        return 0;
                    }
                    if (poll == SWITCH_FSYNC_WAIT_BECOME_LEADER) {
                        break;
                    }
                    h.cv.wait(lk);
                }
            }
        }
        lk.unlock();

        const uint32_t n = h.leader_commits.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (batch.multi_vnode) {
            h.multi_vnode_commits.fetch_add(1, std::memory_order_relaxed);
        }
        if (n == 1) {
            h.first_commit_entered.store(true, std::memory_order_release);
            while (h.hold_first_commit.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        } else if (n == 2) {
            h.batch2_commit_start_seq.store(h.prepare_seq.load(std::memory_order_acquire), std::memory_order_release);
        }

        lk.lock();
        const bool wake = switch_fsync_group_complete_leader(&h.g, batch.gen, 0);
        lk.unlock();
        if (wake) {
            h.cv.notify_all();
        }
        return 0;
    };

    constexpr uint32_t kFollowers = 6u;
    std::thread leader(run_fsync, 1, 0x1000, SWITCH_FSYNC_WAIT_DATA);
    while (!h.first_commit_entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::vector<std::thread> followers;
    for (uint32_t i = 0; i < kFollowers; ++i) {
        const int wf = (i == 3) ? SWITCH_FSYNC_WAIT_FILE : SWITCH_FSYNC_WAIT_DATA;
        followers.emplace_back(run_fsync, 10 + i, 0x2000 + i * 0x10, wf);
    }

    // Wait until all 6 followers have prepared and entered the gen-2 wait queue.
    for (;;) {
        std::lock_guard<std::mutex> lk(h.mtx);
        if (h.g.next_waiters == kFollowers) {
            EXPECT_EQ(h.g.next_waitfor, SWITCH_FSYNC_WAIT_FILE);
            EXPECT_TRUE(h.g.next_multi_vnode);
            break;
        }
    }
    h.hold_first_commit.store(false, std::memory_order_release);

    leader.join();
    for (auto &t : followers) {
        t.join();
    }

    EXPECT_FALSE(h.durability_violation.load());
    EXPECT_EQ(h.leader_commits.load(), 2u);
    EXPECT_EQ(h.multi_vnode_commits.load(), 1u);
    EXPECT_EQ(h.coalesced_followers.load(), kFollowers - 1u);
    EXPECT_EQ(h.g.active_refs, 0u);
    EXPECT_EQ(h.g.next_waiters, 0u);
}

TEST(SwitchFsyncGroup, LeaderErrorForcesFollowersToFallbackDirect)
{
    switch_fsync_group_t g = {};
    switch_fsync_batch_t b1 = {}, b2 = {};
    ASSERT_EQ(switch_fsync_group_enter(&g, 1, 0x10, SWITCH_FSYNC_WAIT_FILE, &b1), SWITCH_FSYNC_ROLE_LEADER);
    ASSERT_EQ(switch_fsync_group_enter(&g, 2, 0x20, SWITCH_FSYNC_WAIT_FILE, &b2), SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN);
    ASSERT_EQ(switch_fsync_group_enter(&g, 3, 0x30, SWITCH_FSYNC_WAIT_FILE, &b2), SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN);

    uint64_t gen2 = 0, gen3 = 0;
    EXPECT_FALSE(switch_fsync_group_join_after_prepare(&g, 2, 0x20, SWITCH_FSYNC_WAIT_FILE, &gen2, &b2));
    EXPECT_FALSE(switch_fsync_group_join_after_prepare(&g, 3, 0x30, SWITCH_FSYNC_WAIT_FILE, &gen3, &b2));
    EXPECT_EQ(gen2, 2u);
    EXPECT_EQ(gen3, 2u);

    EXPECT_TRUE(switch_fsync_group_complete_leader(&g, b1.gen, 0));

    // Thread 2 becomes leader of gen 2 and fails with EIO (5).
    EXPECT_EQ(switch_fsync_group_poll_waiter(&g, gen2, 2, 0x20, SWITCH_FSYNC_WAIT_FILE, &b2),
              SWITCH_FSYNC_WAIT_BECOME_LEADER);
    EXPECT_TRUE(b2.multi_vnode);
    EXPECT_TRUE(switch_fsync_group_complete_leader(&g, b2.gen, 5));

    // Thread 3 must fall back to its own direct VNOP_FSYNC instead of trusting thread 2's error.
    EXPECT_EQ(switch_fsync_group_poll_waiter(&g, gen3, 3, 0x30, SWITCH_FSYNC_WAIT_FILE, &b2),
              SWITCH_FSYNC_WAIT_FALLBACK_DIRECT);
    EXPECT_EQ(g.active_refs, 0u);
    EXPECT_EQ(g.next_waiters, 0u);
}

TEST(SwitchFsyncGroup, LateWaiterStillFallsBackIfLaterGenerationSucceedsAfterOwnGenFailed)
{
    switch_fsync_group_t g = {};
    switch_fsync_batch_t b1 = {}, b2 = {}, b3 = {};
    ASSERT_EQ(switch_fsync_group_enter(&g, 1, 0x10, SWITCH_FSYNC_WAIT_FILE, &b1), SWITCH_FSYNC_ROLE_LEADER);
    ASSERT_EQ(switch_fsync_group_enter(&g, 2, 0x20, SWITCH_FSYNC_WAIT_FILE, &b2), SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN);
    ASSERT_EQ(switch_fsync_group_enter(&g, 3, 0x30, SWITCH_FSYNC_WAIT_FILE, &b2), SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN);

    uint64_t gen2 = 0, gen3 = 0;
    EXPECT_FALSE(switch_fsync_group_join_after_prepare(&g, 2, 0x20, SWITCH_FSYNC_WAIT_FILE, &gen2, &b2));
    EXPECT_FALSE(switch_fsync_group_join_after_prepare(&g, 3, 0x30, SWITCH_FSYNC_WAIT_FILE, &gen3, &b2));
    EXPECT_TRUE(switch_fsync_group_complete_leader(&g, b1.gen, 0));

    // Thread 2 runs gen 2 and fails.
    EXPECT_EQ(switch_fsync_group_poll_waiter(&g, gen2, 2, 0x20, SWITCH_FSYNC_WAIT_FILE, &b2),
              SWITCH_FSYNC_WAIT_BECOME_LEADER);
    EXPECT_TRUE(switch_fsync_group_complete_leader(&g, b2.gen, 5));

    // Before thread 3 wakes up, thread 4 runs gen 3 (single-vnode) and succeeds.
    ASSERT_EQ(switch_fsync_group_enter(&g, 4, 0x40, SWITCH_FSYNC_WAIT_FILE, &b3), SWITCH_FSYNC_ROLE_LEADER);
    EXPECT_EQ(b3.gen, 3u);
    EXPECT_TRUE(switch_fsync_group_complete_leader(&g, b3.gen, 0));

    // Thread 3's target_gen (2) failed: it must still fall back even though gen 3 succeeded.
    EXPECT_EQ(switch_fsync_group_poll_waiter(&g, gen3, 3, 0x30, SWITCH_FSYNC_WAIT_FILE, &b2),
              SWITCH_FSYNC_WAIT_FALLBACK_DIRECT);
    EXPECT_EQ(g.active_refs, 0u);
    EXPECT_EQ(g.next_waiters, 0u);
}

}  // namespace
