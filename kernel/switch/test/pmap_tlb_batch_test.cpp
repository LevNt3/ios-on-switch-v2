// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>
#include <switch/pmap_tlb_batch.h>

#include <cstdint>

extern "C" switch_pmap_tlb_action_t switch_pmap_tlb_batch_c_smoke(uint16_t hw_asid, bool is_global, uint32_t hw_pages,
                                                                  uint32_t user_threshold, uint32_t global_threshold);

namespace {

constexpr uint32_t kPageRatio = 4u;
constexpr uint32_t kUserThreshold = 64u;
constexpr uint32_t kGlobalThreshold = 256u;

TEST(SwitchPmapTlbBatch, ZeroPagesSkipsWithoutMutatingState)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 5u, false, 0u, kUserThreshold, kGlobalThreshold), SWITCH_TLB_SKIP);
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 0u, true, 0u, kUserThreshold, kGlobalThreshold), SWITCH_TLB_SKIP);
    EXPECT_EQ(batch.nasids, 0u);
    EXPECT_EQ(batch.global_pages, 0u);
    EXPECT_EQ(batch.overflow_pages, 0u);
    EXPECT_FALSE(batch.flushed_all);
}

TEST(SwitchPmapTlbBatch, SingleUserAsidEscalatesAboveThresholdAndThenSkips)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);

    for (uint32_t vm_page = 0u; vm_page < 16u; ++vm_page) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 7u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_VA);
    }
    EXPECT_EQ(batch.nasids, 1u);
    EXPECT_EQ(batch.asids[0], 7u);
    EXPECT_EQ(batch.counts[0], 64u);
    EXPECT_FALSE(batch.flushed_all);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 7u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_ASID);
    EXPECT_EQ(batch.counts[0], UINT16_MAX);
    EXPECT_FALSE(batch.flushed_all);

    for (uint32_t extra = 0u; extra < 32u; ++extra) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 7u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_SKIP);
    }
}

TEST(SwitchPmapTlbBatch, MultiAsidTrackingIsIndependent)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);

    for (uint16_t asid = 1u; asid <= SWITCH_PMAP_TLB_BATCH_MAX_ASIDS; ++asid) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, asid, false, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_VA);
    }
    EXPECT_EQ(batch.nasids, SWITCH_PMAP_TLB_BATCH_MAX_ASIDS);
    EXPECT_EQ(batch.overflow_pages, 0u);

    for (uint32_t vm_page = 1u; vm_page < 16u; ++vm_page) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 3u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_VA);
    }
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 3u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_ASID);
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 3u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_SKIP);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 12u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_VA);
    EXPECT_FALSE(batch.flushed_all);
}

TEST(SwitchPmapTlbBatch, GlobalAndNestedPagesEscalateToFlushAll)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);

    for (uint32_t vm_page = 0u; vm_page < 32u; ++vm_page) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 0u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_VA);
    }
    for (uint32_t vm_page = 0u; vm_page < 32u; ++vm_page) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 42u, true, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_VA);
    }
    EXPECT_EQ(batch.global_pages, 256u);
    EXPECT_EQ(batch.nasids, 0u);
    EXPECT_FALSE(batch.flushed_all);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 42u, true, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_ALL);
    EXPECT_TRUE(batch.flushed_all);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 0u, true, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_SKIP);
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 9u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_SKIP);
}

TEST(SwitchPmapTlbBatch, OverflowPastSixteenAsidsEscalatesToFlushAll)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);

    for (uint16_t asid = 1u; asid <= SWITCH_PMAP_TLB_BATCH_MAX_ASIDS; ++asid) {
        EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, asid, false, kPageRatio, kUserThreshold, kGlobalThreshold),
                  SWITCH_TLB_VA);
    }
    EXPECT_EQ(batch.nasids, SWITCH_PMAP_TLB_BATCH_MAX_ASIDS);

    for (uint32_t vm_page = 0u; vm_page < 64u; ++vm_page) {
        const uint16_t overflow_asid = static_cast<uint16_t>(100u + vm_page);
        EXPECT_EQ(
            switch_pmap_tlb_batch_record(&batch, overflow_asid, false, kPageRatio, kUserThreshold, kGlobalThreshold),
            SWITCH_TLB_VA);
    }
    EXPECT_EQ(batch.overflow_pages, 256u);
    EXPECT_FALSE(batch.flushed_all);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 200u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_ALL);
    EXPECT_TRUE(batch.flushed_all);
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 1u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_SKIP);
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 201u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_SKIP);
}

TEST(SwitchPmapTlbBatch, ImmediateEscalationAndLargeCountsDoNotOverflow)
{
    struct switch_pmap_tlb_batch batch;
    switch_pmap_tlb_batch_init(&batch);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 4u, false, UINT32_MAX, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_ASID);
    EXPECT_EQ(batch.counts[0], UINT16_MAX);
    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 4u, false, kPageRatio, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_SKIP);

    EXPECT_EQ(switch_pmap_tlb_batch_record(&batch, 0u, true, UINT32_MAX, kUserThreshold, kGlobalThreshold),
              SWITCH_TLB_ALL);
    EXPECT_TRUE(batch.flushed_all);

    EXPECT_EQ(switch_pmap_tlb_batch_c_smoke(2u, false, kPageRatio, kUserThreshold, kGlobalThreshold), SWITCH_TLB_VA);
}

}  // namespace
