// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <cstdint>

#include <switch/readahead_policy.h>

namespace {

constexpr uint32_t kPage = 16384u;
constexpr uint32_t kBase = 64u * 1024u;

TEST(SwitchReadaheadPolicy, ClampHandlesZeroBoundsAndRounding)
{
    EXPECT_EQ(switch_readahead_clamp_bytes(0, kPage), 0u);
    EXPECT_EQ(switch_readahead_clamp_bytes(16, kPage), 16384u);
    EXPECT_EQ(switch_readahead_clamp_bytes(20, kPage), 32768u);
    EXPECT_EQ(switch_readahead_clamp_bytes(64, kPage), 65536u);
    EXPECT_EQ(switch_readahead_clamp_bytes(128, kPage), 131072u);
    EXPECT_EQ(switch_readahead_clamp_bytes(512, kPage), 131072u);
}

TEST(SwitchReadaheadPolicy, Fixes16KibTailZeroStallOnColdForwardFault)
{
    // Fault at page 2 (32 KiB) when page 1 is already resident: XNU's 32 KiB preheat
    // yields [32 KiB, 48 KiB) (1 page). Policy must widen forward to 64 KiB.
    uint64_t lo = 0, hi = 0;
    ASSERT_TRUE(switch_readahead_rdonly_window(2 * kPage, 2 * kPage, kPage, 0, false, 2, 4, SWITCH_RA_BEHAVIOR_DEFAULT,
                                               kPage, kBase, &lo, &hi));
    EXPECT_EQ(lo, 2u * kPage);
    EXPECT_EQ(hi, 6u * kPage);
}

TEST(SwitchReadaheadPolicy, AlignsColdDemandFaultTo64KibBlock)
{
    // Cold fault at page 5 (80 KiB), XNU picked [64 KiB, 96 KiB) (32 KiB): align to [64 KiB, 128 KiB).
    uint64_t lo = 0, hi = 0;
    ASSERT_TRUE(switch_readahead_rdonly_window(5 * kPage, 4 * kPage, 2 * kPage, 0, false, 0, 0,
                                               SWITCH_RA_BEHAVIOR_DEFAULT, kPage, kBase, &lo, &hi));
    EXPECT_EQ(lo, 4u * kPage);
    EXPECT_EQ(hi, 8u * kPage);

    // Non-power-of-two boot-arg (48 KiB = 3 pages): fault at page 4 aligns to [48 KiB, 96 KiB).
    const uint32_t base48 = switch_readahead_clamp_bytes(48, kPage);
    ASSERT_EQ(base48, 3u * kPage);
    ASSERT_TRUE(switch_readahead_rdonly_window(4 * kPage, 3 * kPage, 2 * kPage, 0, false, 0, 0,
                                               SWITCH_RA_BEHAVIOR_DEFAULT, kPage, base48, &lo, &hi));
    EXPECT_EQ(lo, 3u * kPage);
    EXPECT_EQ(hi, 6u * kPage);
}

TEST(SwitchReadaheadPolicy, WidensWarmAndSequentialFaultsTo128Kib)
{
    uint64_t lo = 0, hi = 0;
    // Sequential run of 2 pages -> 128 KiB forward window.
    ASSERT_TRUE(switch_readahead_rdonly_window(4 * kPage, 4 * kPage, 2 * kPage, 2 * kPage, false, 2, 4,
                                               SWITCH_RA_BEHAVIOR_DEFAULT, kPage, kBase, &lo, &hi));
    EXPECT_EQ(lo, 4u * kPage);
    EXPECT_EQ(hi, 12u * kPage);

    // High hit ratio (pages_used >= 50% of pages_created) -> 128 KiB.
    ASSERT_TRUE(switch_readahead_rdonly_window(10 * kPage, 10 * kPage, kPage, 0, false, 12, 16,
                                               SWITCH_RA_BEHAVIOR_DEFAULT, kPage, kBase, &lo, &hi));
    EXPECT_EQ(lo, 10u * kPage);
    EXPECT_EQ(hi, 18u * kPage);
}

TEST(SwitchReadaheadPolicy, ReverseSequentialGrowsBackwardOnly)
{
    uint64_t lo = 0, hi = 0;
    ASSERT_TRUE(switch_readahead_rdonly_window(10 * kPage, 9 * kPage, 2 * kPage, 2 * kPage, true, 4, 8,
                                               SWITCH_RA_BEHAVIOR_DEFAULT, kPage, kBase, &lo, &hi));
    EXPECT_EQ(hi, 11u * kPage);
    EXPECT_EQ(lo, 3u * kPage);

    // Near offset 0: clamps cleanly at 0 without underflow.
    ASSERT_TRUE(switch_readahead_rdonly_window(2 * kPage, 2 * kPage, kPage, 0, true, 0, 0, SWITCH_RA_BEHAVIOR_RSEQNTL,
                                               kPage, kBase, &lo, &hi));
    EXPECT_EQ(lo, 0u);
    EXPECT_EQ(hi, 3u * kPage);
}

TEST(SwitchReadaheadPolicy, RespectsRandomBehaviorAndAlreadyWideClustersAndDisable)
{
    uint64_t lo = 0, hi = 0;
    EXPECT_FALSE(switch_readahead_rdonly_window(4 * kPage, 4 * kPage, kPage, 0, false, 10, 10,
                                                SWITCH_RA_BEHAVIOR_RANDOM, kPage, kBase, &lo, &hi));
    EXPECT_FALSE(switch_readahead_rdonly_window(4 * kPage, 4 * kPage, 8 * kPage, 3 * kPage, false, 10, 10,
                                                SWITCH_RA_BEHAVIOR_DEFAULT, kPage, kBase, &lo, &hi));
    EXPECT_FALSE(switch_readahead_rdonly_window(4 * kPage, 4 * kPage, kPage, 0, false, 10, 10,
                                                SWITCH_RA_BEHAVIOR_DEFAULT, kPage, 0u, &lo, &hi));
}

TEST(SwitchReadaheadPolicy, VfsInitialRampIs64KibOnRdonlyAnd16KibOnRw)
{
    EXPECT_EQ(switch_readahead_vfs_initial_pages(true, 16, kPage, kBase), 4);
    EXPECT_EQ(switch_readahead_vfs_initial_pages(true, 2, kPage, kBase), 2);
    EXPECT_EQ(switch_readahead_vfs_initial_pages(false, 16, kPage, kBase), 1);
    EXPECT_EQ(switch_readahead_vfs_initial_pages(true, 16, kPage, 0u), 1);
}

}  // namespace
