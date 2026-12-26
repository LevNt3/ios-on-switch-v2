// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
#include "translate/arm64e/opt/bolt_pack.h"
}

namespace {

uint32_t enc_b(int32_t words)
{
    return 0x14000000u | (static_cast<uint32_t>(words) & 0x3FFFFFFu);
}

uint32_t enc_bl(int32_t words)
{
    return 0x94000000u | (static_cast<uint32_t>(words) & 0x3FFFFFFu);
}

uint32_t enc_cbz_x0(int32_t words)
{
    return 0xB4000000u | ((static_cast<uint32_t>(words) & 0x7FFFFu) << 5);
}

uint32_t enc_tbz_x0_bit0(int32_t words)
{
    return 0x36000000u | ((static_cast<uint32_t>(words) & 0x3FFFu) << 5);
}

constexpr uint32_t kRet = 0xD65F03C0u;
constexpr uint32_t kBrk = 0xD4200000u;
constexpr uint32_t kAddX0 = 0x91000400u; /* add x0, x0, #1 */
constexpr uint32_t kMovX0 = 0xD2800020u; /* mov x0, #1 */

TEST(BoltPack, FrameworkTierOrdering)
{
    EXPECT_EQ(bolt_framework_tier("/usr/lib/libobjc.A.dylib"), 16u);
    EXPECT_EQ(bolt_framework_tier("/usr/lib/system/libsystem_malloc.dylib"), 16u);
    EXPECT_EQ(bolt_framework_tier("/usr/lib/system/libdispatch.dylib"), 16u);
    EXPECT_EQ(bolt_framework_tier("/usr/lib/swift/libswiftCore.dylib"), 16u);
    EXPECT_EQ(bolt_framework_tier("/System/Library/Frameworks/QuartzCore.framework/QuartzCore"), 10u);
    EXPECT_EQ(bolt_framework_tier("/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox"), 10u);
    EXPECT_EQ(bolt_framework_tier("/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore"), 10u);
    EXPECT_EQ(bolt_framework_tier("/System/Library/Frameworks/JavaScriptCore.framework/JavaScriptCore"), 6u);
    EXPECT_EQ(bolt_framework_tier("/System/Library/AccessibilityBundles/SwiftUI.axbundle/SwiftUI"), 1u);
    EXPECT_EQ(bolt_framework_tier(nullptr), 1u);
}

TEST(BoltPack, C3ClustersCallChainsDeterministicallyByDensity)
{
    /* Chain A: 0 -> 1 -> 2 (dense hot chain). Chain B: 3 -> 4 (colder). Unrelated huge node 5. */
    const struct bolt_node nodes[] = {
        {0x180100000ull, 64, 16, 10000}, {0x180200000ull, 64, 16, 9500}, {0x180300000ull, 64, 16, 9000},
        {0x180400000ull, 128, 10, 1000}, {0x180500000ull, 128, 10, 900}, {0x180600000ull, 4096, 1, 200},
    };
    const struct bolt_edge edges[] = {
        {0, 1, 9500},
        {1, 2, 9000},
        {3, 4, 900},
        {5, 0, 10}, /* weak edge (< 10%) must not pull 0 into 5 */
    };

    uint32_t order1[6] = {}, order2[6] = {};
    struct bolt_cluster_stats st = {};
    ASSERT_TRUE(bolt_cluster_order(nodes, 6, edges, 4, order1, &st));
    ASSERT_TRUE(bolt_cluster_order(nodes, 6, edges, 4, order2, &st));

    EXPECT_EQ(memcmp(order1, order2, sizeof(order1)), 0);
    EXPECT_EQ(st.merges, 3u);
    EXPECT_EQ(st.clusters_final, 3u);
    EXPECT_EQ(st.intra_cluster_weight, 9500u + 9000u + 900u);

    /* Densest chain 0 -> 1 -> 2 lands first, then 3 -> 4, then huge cold 5. */
    EXPECT_EQ(order1[0], 0u);
    EXPECT_EQ(order1[1], 1u);
    EXPECT_EQ(order1[2], 2u);
    EXPECT_EQ(order1[3], 3u);
    EXPECT_EQ(order1[4], 4u);
    EXPECT_EQ(order1[5], 5u);
}

TEST(BoltPack, C3RespectsMaxClusterSizeCap)
{
    const struct bolt_node nodes[] = {
        {0x180100000ull, 96u << 10, 16, 5000},
        {0x180200000ull, 64u << 10, 16, 4900},
    };
    const struct bolt_edge edges[] = {{0, 1, 4900}};
    uint32_t order[2] = {};
    struct bolt_cluster_stats st = {};
    ASSERT_TRUE(bolt_cluster_order(nodes, 2, edges, 1, order, &st));
    EXPECT_EQ(st.merges, 0u);
    EXPECT_EQ(st.clusters_final, 2u);
}

TEST(BoltPack, ProfileLoadParsesNodesEdgesAndMergesDuplicates)
{
    char tmpl[] = "/tmp/bolt_prof_test_XXXXXX";
    int fd = mkstemp(tmpl);
    ASSERT_GE(fd, 0);
    const char *body = "# sample BOLT PMU profile\n"
                       "0x180100000 500\n"
                       "180100000 250\n"
                       "B 0x180400040 80\n"
                       "b 180400040 20\n"
                       "B 0x180400080 64\n"
                       "E 0x180100000 0x180100040 1200\n"
                       "e 180100000 180100040 300\n"
                       "0x180200000 42\n";
    ASSERT_EQ(write(fd, body, strlen(body)), static_cast<ssize_t>(strlen(body)));
    close(fd);

    struct bolt_profile prof = {};
    ASSERT_TRUE(bolt_profile_load(tmpl, &prof));
    unlink(tmpl);

    EXPECT_EQ(bolt_profile_node_weight(&prof, 0x180100000ull), 750u);
    EXPECT_EQ(bolt_profile_node_weight(&prof, 0x180200000ull), 42u);
    EXPECT_EQ(bolt_profile_node_weight(&prof, 0x180300000ull), 0u);
    EXPECT_EQ(bolt_profile_bucket_weight(&prof, 0x180400040ull, 0x1804000c0ull), 164u);
    EXPECT_EQ(bolt_profile_bucket_weight(&prof, 0x180400040ull, 0x180400050ull), 25u);
    EXPECT_EQ(bolt_profile_bucket_weight(&prof, 0x180400050ull, 0x180400080ull), 75u);
    EXPECT_EQ(bolt_profile_bucket_weight(&prof, 0x1804000c0ull, 0x180400100ull), 0u);
    EXPECT_EQ(bolt_profile_edge_weight(&prof, 0x180100000ull, 0x180100040ull), 1500u);
    EXPECT_EQ(bolt_profile_edge_weight(&prof, 0x180100040ull, 0x180100000ull), 0u);
    bolt_profile_free(&prof);
}

TEST(BoltPack, HotColdSplitRelocatesBranchesAndRejectsColdCallsOrOutOfRange)
{
    /* Hot: [0] cbz x0, +3 (to cold@3), [1] add x0, x0, #1, [2] ret. Cold: [3] mov x0, #1, [4] brk #0. */
    const uint32_t fn[] = {enc_cbz_x0(3), kAddX0, kRet, kMovX0, kBrk};
    const uint32_t split = bolt_find_cold_split(fn, 5, 1);
    ASSERT_EQ(split, 3u);

    uint32_t hot_out[6] = {}, cold_out[4] = {};
    uint32_t hn = 0, cn = 0;
    const uint64_t hot_va = 0x2CF200000ull;
    const uint64_t cold_va = 0x2CF1F0000ull; /* -64 KiB (within CBZ +-1 MiB) */
    ASSERT_TRUE(bolt_split_hot_cold(fn, 5, split, hot_va, cold_va, hot_out, &hn, cold_out, &cn));
    EXPECT_EQ(hn, 3u);
    EXPECT_EQ(cn, 2u);
    EXPECT_EQ(hot_out[1], kAddX0);
    EXPECT_EQ(hot_out[2], kRet);
    EXPECT_EQ(cold_out[0], kMovX0);
    EXPECT_EQ(cold_out[1], kBrk);

    /* Verify relocated CBZ hits cold_va exactly. */
    int32_t imm = static_cast<int32_t>(((hot_out[0] >> 5) & 0x7FFFFu) << 13) >> 13;
    EXPECT_EQ(hot_va + static_cast<uint64_t>(static_cast<int64_t>(imm) * 4), cold_va);

    /* Out-of-range TBZ (> +-32 KiB) must cleanly decline splitting. */
    const uint32_t fn_tbz[] = {enc_tbz_x0_bit0(3), kAddX0, kRet, kMovX0, kBrk};
    EXPECT_FALSE(bolt_split_hot_cold(fn_tbz, 5, 3, hot_va, cold_va, hot_out, &hn, cold_out, &cn));

    /* Cold block containing a BL must decline splitting so libunwind clone-map stays exact. */
    const uint32_t fn_cold_bl[] = {enc_cbz_x0(3), kAddX0, kRet, enc_bl(100), kBrk};
    EXPECT_FALSE(bolt_split_hot_cold(fn_cold_bl, 5, 3, hot_va, cold_va, hot_out, &hn, cold_out, &cn));

    /* Fall-through from hot into cold appends a single B cold_va. */
    const uint32_t fn_fall[] = {enc_cbz_x0(2), kAddX0, kRet, kBrk};
    const uint32_t fn_fall2[] = {enc_cbz_x0(2), kAddX0, kMovX0, kBrk};
    ASSERT_EQ(bolt_find_cold_split(fn_fall, 4, 1), 3u);
    ASSERT_TRUE(bolt_split_hot_cold(fn_fall2, 4, 2, hot_va, cold_va, hot_out, &hn, cold_out, &cn));
    EXPECT_EQ(hn, 3u);
    EXPECT_EQ(hot_out[2],
              enc_b(static_cast<int32_t>((static_cast<int64_t>(cold_va) - static_cast<int64_t>(hot_va + 8)) / 4)));
}

TEST(BoltPack, ArenaTableValidationRejectsOverlapAndMisalignment)
{
    struct switch_bolt_arena_table tbl = {};
    const uint64_t hdr_va = 0x1800BB000ull;
    tbl.magic = SWITCH_BOLT_ARENA_MAGIC;
    tbl.version = SWITCH_BOLT_ARENA_VERSION;
    tbl.count = 2;
    tbl.hdr_unslid_va = hdr_va;
    tbl.entries[0] = {0x187FD0000ull, 0x30000ull, SWITCH_BOLT_ARENA_FLAG_HINT64, 120, 0x2A000ull};
    tbl.entries[1] = {0x2CF200000ull, 0x400000ull, SWITCH_BOLT_ARENA_FLAG_L2_2M | SWITCH_BOLT_ARENA_FLAG_HINT64, 900,
                      0x3C0000ull};
    EXPECT_TRUE(bolt_arena_table_valid(&tbl, hdr_va));
    EXPECT_FALSE(bolt_arena_table_valid(&tbl, hdr_va + 4096));

    /* Misaligned L2 block fails. */
    tbl.entries[1].unslid_va = 0x2CF210000ull;
    EXPECT_FALSE(bolt_arena_table_valid(&tbl, hdr_va));
    tbl.entries[1].unslid_va = 0x2CF200000ull;

    /* Overlapping entries fail. */
    tbl.entries[1].unslid_va = 0x187FE0000ull;
    tbl.entries[1].flags = SWITCH_BOLT_ARENA_FLAG_HINT64;
    EXPECT_FALSE(bolt_arena_table_valid(&tbl, hdr_va));
}

}  // namespace
