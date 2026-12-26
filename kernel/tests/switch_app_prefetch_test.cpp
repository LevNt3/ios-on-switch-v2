// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "app_prefetch_model.h"

namespace {

void FillUuid(uint8_t out[SWITCH_APP_PREFETCH_UUID_BYTES], uint8_t seed)
{
    for (size_t i = 0; i < SWITCH_APP_PREFETCH_UUID_BYTES; ++i) {
        out[i] = static_cast<uint8_t>(seed + i);
    }
}

TEST(SwitchAppPrefetchTest, KeyHashingIsDeterministicAndNonZero)
{
    uint8_t cd1[20] = {};
    uint8_t cd2[20] = {};
    EXPECT_EQ(switch_app_key_from_cdhash(cd1, sizeof(cd1)), 0u);
    EXPECT_EQ(switch_app_key_from_cdhash(nullptr, 20), 0u);

    cd1[0] = 0xAB;
    cd1[19] = 0x12;
    cd2[0] = 0xAB;
    cd2[19] = 0x13;
    const uint64_t k1 = switch_app_key_from_cdhash(cd1, sizeof(cd1));
    const uint64_t k2 = switch_app_key_from_cdhash(cd2, sizeof(cd2));
    EXPECT_NE(k1, 0u);
    EXPECT_NE(k2, 0u);
    EXPECT_NE(k1, k2);
    EXPECT_EQ(k1, switch_app_key_from_cdhash(cd1, sizeof(cd1)));

    EXPECT_EQ(switch_app_key_from_fsid_fileid(123, 0), 0u);
    const uint64_t fi1 = switch_app_key_from_fsid_fileid(0x10002ULL, 999);
    const uint64_t fi2 = switch_app_key_from_fsid_fileid(0x10002ULL, 1000);
    EXPECT_NE(fi1, 0u);
    EXPECT_NE(fi1, fi2);
}

TEST(SwitchAppPrefetchTest, PathClassifierMatchesOnlyUserFacingApps)
{
    EXPECT_TRUE(switch_app_path_is_user_app("/Applications/Preferences.app/Preferences"));
    EXPECT_TRUE(switch_app_path_is_user_app("/System/Applications/MobileSafari.app/MobileSafari"));
    EXPECT_TRUE(switch_app_path_is_user_app("/var/containers/Bundle/Application/UUID-1234/MyGame.app/MyGame"));
    EXPECT_TRUE(switch_app_path_is_user_app("/private/var/containers/Bundle/Application/UUID-1234/Notes.app/Notes"));
    EXPECT_TRUE(switch_app_path_is_user_app("/private/preboot/Cryptexes/App/System/Applications/Safari.app/Safari"));

    EXPECT_FALSE(switch_app_path_is_user_app(nullptr));
    EXPECT_FALSE(switch_app_path_is_user_app("relative/Foo.app/Foo"));
    EXPECT_FALSE(switch_app_path_is_user_app("/usr/libexec/backboardd"));
    EXPECT_FALSE(switch_app_path_is_user_app("/System/Library/CoreServices/SpringBoard.app/SpringBoard"));
    EXPECT_FALSE(switch_app_path_is_user_app("/Applications/WidgetHost.app/PlugIns/MyWidget.appex/MyWidget"));
    EXPECT_FALSE(
        switch_app_path_is_user_app("/var/containers/Bundle/Application/UUID/Foo.app/XPCServices/Helper.xpc/Helper"));

    // is_app_default allows custom foreground app paths while still blocking extensions/XPC helpers.
    EXPECT_TRUE(switch_app_should_classify("/custom/location/Game.app/Game", true));
    EXPECT_FALSE(switch_app_should_classify("/custom/location/Game.app/Game", false));
    EXPECT_FALSE(switch_app_should_classify("/custom/Foo.app/PlugIns/Ext.appex/Ext", true));
}

TEST(SwitchAppPrefetchTest, CoalesceSortSplitAndCap)
{
    struct switch_app_run raw[] = {
        {20, 50, 4, 3, 0},  {10, 10, 6, 2, 0}, {10, 14, 6, 2, 0},  // overlaps -> [10, 20)
        {10, 24, 4, 2, 0},                                         // gap=4 -> merges [10, 28)
        {10, 40, 2, 2, 0},                                         // gap=12 -> separate
        {30, 0, 300, 3, 0},                                        // splits: 128 + 128 + 44
        {0, 0, 4, 3, 0},                                           // invalid file_id
        {99, 0, 4, 9, 0},                                          // invalid vol
    };

    struct switch_app_run out[SWITCH_APP_PREFETCH_MAX_RUNS];
    const uint32_t n = switch_app_coalesce_and_sort(raw, static_cast<uint32_t>(sizeof(raw) / sizeof(raw[0])), out,
                                                    SWITCH_APP_PREFETCH_MAX_RUNS);
    ASSERT_EQ(n, 6u);

    EXPECT_EQ(out[0].vol_idx, 2u);
    EXPECT_EQ(out[0].file_id, 10u);
    EXPECT_EQ(out[0].offset_pages, 10u);
    EXPECT_EQ(out[0].page_count, 18u);

    EXPECT_EQ(out[1].vol_idx, 2u);
    EXPECT_EQ(out[1].file_id, 10u);
    EXPECT_EQ(out[1].offset_pages, 40u);
    EXPECT_EQ(out[1].page_count, 2u);

    EXPECT_EQ(out[2].vol_idx, 3u);
    EXPECT_EQ(out[2].file_id, 20u);
    EXPECT_EQ(out[2].offset_pages, 50u);
    EXPECT_EQ(out[2].page_count, 4u);

    EXPECT_EQ(out[3].file_id, 30u);
    EXPECT_EQ(out[3].offset_pages, 0u);
    EXPECT_EQ(out[3].page_count, 128u);
    EXPECT_EQ(out[4].offset_pages, 128u);
    EXPECT_EQ(out[4].page_count, 128u);
    EXPECT_EQ(out[5].offset_pages, 256u);
    EXPECT_EQ(out[5].page_count, 44u);
}

TEST(SwitchAppPrefetchTest, CoalesceEnforcesMaxRunsAndTotalPageBudget)
{
    std::vector<struct switch_app_run> raw(200);
    for (uint32_t i = 0; i < 200; ++i) {
        raw[i].vol_idx = 3u;
        raw[i].file_id = i + 1u;
        raw[i].offset_pages = 0u;
        raw[i].page_count = 64u;
        raw[i].flags = 0u;
    }
    struct switch_app_run out[SWITCH_APP_PREFETCH_MAX_RUNS];
    const uint32_t n =
        switch_app_coalesce_and_sort(raw.data(), static_cast<uint32_t>(raw.size()), out, SWITCH_APP_PREFETCH_MAX_RUNS);
    // 4096 pages / 64 pages = 64 runs max by page budget.
    EXPECT_EQ(n, 64u);

    for (uint32_t i = 0; i < 200; ++i) {
        raw[i].page_count = 4u;
    }
    const uint32_t n2 =
        switch_app_coalesce_and_sort(raw.data(), static_cast<uint32_t>(raw.size()), out, SWITCH_APP_PREFETCH_MAX_RUNS);
    EXPECT_EQ(n2, SWITCH_APP_PREFETCH_MAX_RUNS);
}

TEST(SwitchAppPrefetchTest, ProfileWireCodecRoundTripAndValidation)
{
    uint8_t root_uuid[16];
    uint8_t data_uuid[16];
    uint8_t wrong_uuid[16];
    FillUuid(root_uuid, 0x10);
    FillUuid(data_uuid, 0x40);
    FillUuid(wrong_uuid, 0x90);

    struct switch_app_profile in = {};
    in.app_key = UINT64_C(0x0123456789abcdef);
    in.launch_count = 7u;
    in.run_count = 3u;
    in.runs[0] = {100, 0, 16, 0, 0};
    in.runs[1] = {100, 32, 8, 0, 0};
    in.runs[2] = {55, 4, 64, 3, 0};

    uint8_t buf[SWITCH_APP_PROFILE_MAX_BYTES] = {};
    const size_t wire_len = switch_app_profile_encode(&in, root_uuid, data_uuid, buf, sizeof(buf));
    ASSERT_EQ(wire_len, 72u + 3u * 16u);
    EXPECT_LE(wire_len, SWITCH_APP_PROFILE_MAX_BYTES);

    struct switch_app_profile out = {};
    ASSERT_TRUE(switch_app_profile_decode(buf, wire_len, in.app_key, root_uuid, data_uuid, &out));
    EXPECT_EQ(out.app_key, in.app_key);
    EXPECT_EQ(out.launch_count, 7u);
    EXPECT_EQ(out.run_count, 3u);
    EXPECT_EQ(std::memcmp(out.runs, in.runs, 3u * sizeof(struct switch_app_run)), 0);

    // Wrong key or volume UUID rejected.
    EXPECT_FALSE(switch_app_profile_decode(buf, wire_len, in.app_key ^ 1u, root_uuid, data_uuid, &out));
    EXPECT_FALSE(switch_app_profile_decode(buf, wire_len, in.app_key, wrong_uuid, data_uuid, &out));
    EXPECT_FALSE(switch_app_profile_decode(buf, wire_len, in.app_key, root_uuid, wrong_uuid, &out));

    // Corrupt checksum rejected.
    buf[wire_len - 1u] ^= 0xffu;
    EXPECT_FALSE(switch_app_profile_decode(buf, wire_len, in.app_key, root_uuid, data_uuid, &out));

    // Unsorted runs rejected even with recomputed checksum.
    buf[wire_len - 1u] ^= 0xffu;
    std::swap(in.runs[0], in.runs[1]);
    const size_t bad_len = switch_app_profile_encode(&in, root_uuid, data_uuid, buf, sizeof(buf));
    ASSERT_GT(bad_len, 0u);
    EXPECT_FALSE(switch_app_profile_decode(buf, bad_len, in.app_key, root_uuid, data_uuid, &out));
}

TEST(SwitchAppPrefetchTest, ProfilePathFormatting)
{
    char path[96] = {};
    ASSERT_TRUE(switch_app_profile_path(UINT64_C(0x00fedcba98765432), path, sizeof(path)));
    EXPECT_STREQ(path, "/private/var/Switch/app-prefetch/00fedcba98765432.bin");
    EXPECT_FALSE(switch_app_profile_path(0u, path, sizeof(path)));
    EXPECT_FALSE(switch_app_profile_path(1u, path, 16u));
}

TEST(SwitchAppPrefetchTest, LruEvictsOldestAndPromotesHits)
{
    struct switch_app_lru lru;
    switch_app_lru_init(&lru);

    for (uint32_t i = 1; i <= SWITCH_APP_PREFETCH_LRU_CAP; ++i) {
        struct switch_app_profile p = {};
        p.app_key = i;
        p.launch_count = 1u;
        p.run_count = 1u;
        p.runs[0] = {i, 0, 4, 3, 0};
        ASSERT_NE(switch_app_lru_upsert(&lru, &p), nullptr);
    }
    EXPECT_EQ(lru.count, SWITCH_APP_PREFETCH_LRU_CAP);

    // Promote key 1 to MRU so key 2 becomes the oldest victim.
    ASSERT_NE(switch_app_lru_lookup(&lru, 1u), nullptr);

    struct switch_app_profile extra = {};
    extra.app_key = 999u;
    extra.launch_count = 1u;
    extra.run_count = 1u;
    extra.runs[0] = {999u, 0, 8, 3, 0};
    ASSERT_NE(switch_app_lru_upsert(&lru, &extra), nullptr);

    EXPECT_EQ(lru.count, SWITCH_APP_PREFETCH_LRU_CAP);
    EXPECT_NE(switch_app_lru_lookup(&lru, 1u), nullptr);
    EXPECT_EQ(switch_app_lru_lookup(&lru, 2u), nullptr);
    EXPECT_NE(switch_app_lru_lookup(&lru, 999u), nullptr);

    EXPECT_TRUE(switch_app_should_capture(false, 1u));
    EXPECT_FALSE(switch_app_should_capture(true, 1u));
    EXPECT_FALSE(switch_app_should_capture(true, 7u));
    EXPECT_TRUE(switch_app_should_capture(true, SWITCH_APP_PREFETCH_REFRESH_N));
}

TEST(SwitchAppPrefetchTest, CaptureWindowRecordsCoalescesAndCloses)
{
    struct switch_app_capture_table table;
    switch_app_capture_table_init(&table);

    const uint64_t t0 = 1000000000ULL;
    ASSERT_TRUE(switch_app_capture_begin(&table, 4242, UINT64_C(0xdeadbeef), t0));

    EXPECT_TRUE(switch_app_prefetch_record(&table, 4242, 3u, 777u, 8192u, 8192u, t0 + 100000000ULL));
    EXPECT_TRUE(switch_app_prefetch_record(&table, 4242, 3u, 777u, 16384u, 4096u, t0 + 500000000ULL));
    EXPECT_TRUE(switch_app_prefetch_record(&table, 4242, 0u, 111u, 0u, 16384u, t0 + 1000000000ULL));
    // Unrelated PID ignored.
    EXPECT_FALSE(switch_app_prefetch_record(&table, 9999, 3u, 777u, 0u, 4096u, t0 + 500000000ULL));
    // Past 2s window rejected.
    EXPECT_FALSE(switch_app_prefetch_record(&table, 4242, 3u, 777u, 65536u, 4096u, t0 + 2500000000ULL));

    struct switch_app_profile prof = {};
    ASSERT_TRUE(switch_app_capture_finish(&table, 4242, 1u, &prof));
    EXPECT_EQ(prof.app_key, UINT64_C(0xdeadbeef));
    ASSERT_EQ(prof.run_count, 2u);
    EXPECT_EQ(prof.runs[0].vol_idx, 0u);
    EXPECT_EQ(prof.runs[0].file_id, 111u);
    EXPECT_EQ(prof.runs[0].offset_pages, 0u);
    EXPECT_EQ(prof.runs[0].page_count, 4u);
    EXPECT_EQ(prof.runs[1].vol_idx, 3u);
    EXPECT_EQ(prof.runs[1].file_id, 777u);
    EXPECT_EQ(prof.runs[1].offset_pages, 2u);
    EXPECT_EQ(prof.runs[1].page_count, 3u);
}

}  // namespace
