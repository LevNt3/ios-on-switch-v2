// SPDX-License-Identifier: GPL-2.0-only
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include <switch/dma_clean.h>

namespace {

constexpr uint64_t kBasePa = 0x80000000ULL;
constexpr uint32_t kPageShift = 14u;
constexpr uint64_t kPageSize = 1ULL << kPageShift;
constexpr uint32_t kPages = 256u;
constexpr uint32_t kWords = kPages / SWITCH_DMA_PAGES_PER_WORD;

struct TestMap {
    uint64_t words[kWords] = {};
    switch_dma_clean_map_t map = {words, kBasePa, kPages, kPageShift};

    uint64_t Pa(uint32_t idx) const
    {
        return kBasePa + (uint64_t{idx} << kPageShift);
    }
};

TEST(SwitchDmaClean, InitialStateIsDirtyAndConsumeFails)
{
    TestMap t;
    for (uint32_t i = 0; i < kPages; ++i) {
        EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(i)), SWITCH_DMA_DIRTY);
        EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, t.Pa(i)));
    }
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, kBasePa - kPageSize));
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, t.Pa(kPages)));
}

TEST(SwitchDmaClean, ReadOnlyUplLifecycleSkipsPreDmaInvalidateOnReuse)
{
    TestMap t;
    const uint64_t pa = t.Pa(42);

    switch_dma_map_begin_upl_read(&t.map, pa);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_UPL_PENDING);
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, pa));

    EXPECT_TRUE(switch_dma_map_finish_read_unmapped(&t.map, pa));
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_CLEAN);
    // Direct consume without UPL read ownership must refuse.
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, pa));

    // Re-grabbed for a second UPL read: promotes CLEAN -> UPL_CLEAN and consumes once.
    switch_dma_map_begin_upl_read(&t.map, pa);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_UPL_CLEAN);
    EXPECT_TRUE(switch_dma_map_consume_clean(&t.map, pa));
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_UPL_PENDING);
    // Second consume on same UPL must not skip again.
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, pa));

    EXPECT_TRUE(switch_dma_map_finish_read_unmapped(&t.map, pa));
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_CLEAN);
}

TEST(SwitchDmaClean, NonUplBufferNeverBecomesClean)
{
    TestMap t;
    const uint64_t pa = t.Pa(7);
    EXPECT_FALSE(switch_dma_map_finish_read_unmapped(&t.map, pa));
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_DIRTY);
}

TEST(SwitchDmaClean, WritableMapOrPhysWriteClearsAnyState)
{
    TestMap t;
    const uint64_t pa = t.Pa(19);

    switch_dma_map_begin_upl_read(&t.map, pa);
    EXPECT_TRUE(switch_dma_map_finish_read_unmapped(&t.map, pa));
    switch_dma_map_begin_upl_read(&t.map, pa);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_UPL_CLEAN);

    // Simulating cluster_zero / bzero_phys / writable pmap_enter before DMA.
    switch_dma_map_clear(&t.map, pa);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_DIRTY);
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, pa));
    EXPECT_FALSE(switch_dma_map_finish_read_unmapped(&t.map, pa));
}

TEST(SwitchDmaClean, AbortedUplCannotLeakCleanAcrossRegrab)
{
    TestMap t;
    const uint64_t pa = t.Pa(99);

    EXPECT_TRUE(switch_dma_map_mark_scrubbed_unmapped(&t.map, pa));
    switch_dma_map_begin_upl_read(&t.map, pa);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_UPL_CLEAN);

    // UPL aborted before prepareDirect and later re-grabbed for another UPL: conservatively UPL_PENDING.
    switch_dma_map_begin_upl_read(&t.map, pa);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, pa), SWITCH_DMA_UPL_PENDING);
    EXPECT_FALSE(switch_dma_map_consume_clean(&t.map, pa));
}

TEST(SwitchDmaClean, ClearRangeClearsAllOverlappingPagesOnly)
{
    TestMap t;
    for (uint32_t i = 10; i <= 16; ++i) {
        ASSERT_TRUE(switch_dma_map_mark_scrubbed_unmapped(&t.map, t.Pa(i)));
    }
    // Partial start inside page 11 through partial end inside page 14.
    switch_dma_map_clear_range(&t.map, t.Pa(11) + 4096, 3 * kPageSize + 4096);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(10)), SWITCH_DMA_CLEAN);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(11)), SWITCH_DMA_DIRTY);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(12)), SWITCH_DMA_DIRTY);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(13)), SWITCH_DMA_DIRTY);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(14)), SWITCH_DMA_DIRTY);
    EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(15)), SWITCH_DMA_CLEAN);
}

TEST(SwitchDmaClean, InvalRunMarksOnlyCompleteAlignedVmPages)
{
    std::vector<uint64_t> marked;
    const auto mark = [](uint64_t pa, void *ctx) {
        static_cast<std::vector<uint64_t> *>(ctx)->push_back(pa);
    };

    switch_dma_inval_run_t run = {};
    // Split 16 KiB page (8 KiB + 8 KiB) coalesces into one full VM page.
    switch_dma_inval_run_add(&run, kBasePa, 8192, kPageSize, mark, &marked);
    switch_dma_inval_run_add(&run, kBasePa + 8192, 8192, kPageSize, mark, &marked);
    // Partial EOF page (only 4 KiB of page 2) must NOT be marked.
    switch_dma_inval_run_add(&run, kBasePa + 2 * kPageSize, 4096, kPageSize, mark, &marked);
    // Unaligned tail starting at +4 KiB spanning into full page 4.
    switch_dma_inval_run_add(&run, kBasePa + 3 * kPageSize + 4096, kPageSize + 12288, kPageSize, mark, &marked);
    switch_dma_inval_run_flush(&run, kPageSize, mark, &marked);

    ASSERT_EQ(marked.size(), 2u);
    EXPECT_EQ(marked[0], kBasePa);
    EXPECT_EQ(marked[1], kBasePa + 4 * kPageSize);
}

TEST(SwitchDmaClean, ConcurrentWordSharingPreservesIndependentPages)
{
    TestMap t;
    constexpr uint32_t kThreads = 4u;
    constexpr uint32_t kIters = 10000u;
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;

    // Pages 0..3 share word 0 (bits 0..7): concurrent CAS/clear must never corrupt sibling bits.
    for (uint32_t tid = 0; tid < kThreads; ++tid) {
        workers.emplace_back([&, tid]() {
            const uint64_t pa = t.Pa(tid);
            for (uint32_t i = 0; i < kIters; ++i) {
                if (!switch_dma_map_mark_scrubbed_unmapped(&t.map, pa)) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
                switch_dma_map_begin_upl_read(&t.map, pa);
                if (!switch_dma_map_consume_clean(&t.map, pa)) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
                switch_dma_map_clear(&t.map, pa);
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }
    EXPECT_FALSE(failed.load());
    for (uint32_t tid = 0; tid < kThreads; ++tid) {
        EXPECT_EQ(switch_dma_map_load_state(&t.map, t.Pa(tid)), SWITCH_DMA_DIRTY);
    }
}

}  // namespace
