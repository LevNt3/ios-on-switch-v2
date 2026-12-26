// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "kits/SwitchDMA/SwitchSlab4M.h"

#include <gtest/gtest.h>

#include <vector>

namespace {
class SwitchSlab4MTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        gDma = {};
        switch_dcache_forget();
    }

    void TearDown() override
    {
        EXPECT_EQ(gDma.live, 0);
        EXPECT_EQ(gDma.prepared, 0);
    }
};

TEST_F(SwitchSlab4MTest, AllocEnforcesFourMiBAlignmentMaskAndSize)
{
    switch_dma_buffer buf = {};
    ASSERT_TRUE(switch_slab4m_alloc(&buf));
    EXPECT_EQ(gDma.lastContigMask, kSwitchSlab4MBelow4G);
    EXPECT_EQ(gDma.lastContigOptions, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone);
    EXPECT_EQ(buf.pa, 0x80000000ULL);
    EXPECT_EQ(buf.size, kSwitchSlab4MBytes);
    switch_dma_free(&buf);

    // Rejects invalid size or non-4 MiB-aligned masks without calling the allocator.
    const unsigned before = gDma.contigCalls;
    EXPECT_FALSE(switch_slab4m_alloc(&buf, 0));
    EXPECT_FALSE(switch_slab4m_alloc(&buf, 2u << 20));
    EXPECT_FALSE(switch_slab4m_alloc(&buf, kSwitchSlab4MBytes, kSwitchDMABelow4G));
    EXPECT_EQ(gDma.contigCalls, before);

    // Rejects unaligned physical address returned by allocator without leaking.
    gDma.nextContigPa = 0x80010000ULL;
    EXPECT_FALSE(switch_slab4m_alloc(&buf));
    EXPECT_EQ(buf.memory, nullptr);
    EXPECT_EQ(gDma.live, 0);

    // Cleanly handles allocation failure (no Z_NOFAIL).
    gDma.nextContigPa = 0x84000000ULL;
    gDma.failContiguous = true;
    EXPECT_FALSE(switch_slab4m_alloc(&buf));
    EXPECT_EQ(buf.memory, nullptr);
}

TEST_F(SwitchSlab4MTest, AllocPagesUsesFourMiBContiguousBackingAndFallsBackWhenFragmented)
{
    gDma.nextContigPa = 0x1'0040'0000ULL;
    gDma.extraCapacity = 12288;  // extra tail inside XNU 16 KiB VM page
    switch_dma_pages pages = {};
    ASSERT_TRUE(switch_slab4m_alloc_pages(&pages, (4u << 20) + 4096, kSwitchSlab4M34Bit, kIOMemoryKernelUserShared));
    EXPECT_EQ(gDma.contigCalls, 1u);
    EXPECT_EQ(gDma.scatteredCalls, 0u);
    EXPECT_EQ(gDma.lastContigMask, kSwitchSlab4M34Bit);
    EXPECT_EQ(pages.count, 1025u);
    EXPECT_EQ(pages.pages[0], 0x1'0040'0000ULL);
    EXPECT_EQ(pages.pages[1024], 0x1'0080'0000ULL);
    for (size_t i = pages.size; i < pages.size + gDma.extraCapacity; ++i)
        ASSERT_EQ(pages.va[i], 0u) << "tail byte " << i << " must be zeroed for user-shared mapping";
    switch_dma_pages_free(&pages);

    // Fragmented memory: contiguous 4 MiB fails -> falls back cleanly to scattered 4 KiB pages.
    gDma.extraCapacity = 0;
    gDma.failContiguous = true;
    gDma.scatteredSegments = {{0x92001000ULL, 2ULL << 20}, {0x1'2000'5000ULL, 2ULL << 20}};
    ASSERT_TRUE(switch_slab4m_alloc_pages(&pages, 4u << 20, kSwitchSlab4M34Bit, kIOMemoryKernelUserShared, true));
    EXPECT_EQ(gDma.scatteredCalls, 1u);
    EXPECT_EQ(pages.count, 1024u);
    EXPECT_EQ(pages.pages[0], 0x92001000ULL);
    EXPECT_EQ(pages.pages[512], 0x1'2000'5000ULL);
    switch_dma_pages_free(&pages);

    // With fallback = false, fragmentation returns false without touching scattered allocator.
    EXPECT_FALSE(switch_slab4m_alloc_pages(&pages, 4u << 20, kSwitchSlab4M34Bit, 0, false));
    EXPECT_EQ(gDma.scatteredCalls, 1u);

    // Above kSwitchSlab4MMaxContiguous (16 MiB) skips contiguous attempt and uses scattered pages directly.
    gDma.failContiguous = false;
    gDma.scatteredSegments = {{0x94000000ULL, 20ULL << 20}};
    const unsigned contigBefore = gDma.contigCalls;
    ASSERT_TRUE(switch_slab4m_alloc_pages(&pages, 20u << 20, kSwitchSlab4M34Bit, 0, true));
    EXPECT_EQ(gDma.contigCalls, contigBefore);
    EXPECT_EQ(pages.count, 5120u);
    switch_dma_pages_free(&pages);
}

TEST_F(SwitchSlab4MTest, SlabCarvingAlignmentRefcountingAndDeferredRelease)
{
    SwitchSlab4M slab;
    ASSERT_TRUE(slab.init(kSwitchSlab4MBelow4G));
    EXPECT_TRUE(slab.valid());
    EXPECT_EQ(slab.freeGranules(), 64u);
    EXPECT_EQ(slab.refs, 1u);

    SwitchSlab4MSlice setup = {}, firmware = {}, aligned = {};
    ASSERT_TRUE(slab.allocSlice(16u << 10, &setup));
    ASSERT_TRUE(slab.allocSlice(200u << 10, &firmware));
    ASSERT_TRUE(slab.allocSlice(1u << 20, &aligned, 1u << 20));

    EXPECT_EQ(setup.offset, 0u);
    EXPECT_EQ(setup.size, 64u << 10);
    EXPECT_EQ(firmware.offset, 64u << 10);
    EXPECT_EQ(firmware.size, 256u << 10);
    EXPECT_EQ(aligned.offset, 1u << 20);
    EXPECT_EQ(aligned.pa % (1u << 20), 0u);
    EXPECT_TRUE(slab.contains(setup.pa, setup.size));
    EXPECT_TRUE(slab.contains(firmware.pa, firmware.size));
    EXPECT_TRUE(slab.contains(aligned.pa, aligned.size));
    EXPECT_EQ(slab.liveSlices, 3u);
    EXPECT_EQ(slab.refs, 4u);

    // Invalid alignments and oversized requests are rejected cleanly.
    SwitchSlab4MSlice bad = {};
    EXPECT_FALSE(slab.allocSlice(0, &bad));
    EXPECT_FALSE(slab.allocSlice(kSwitchSlab4MBytes + 1, &bad));
    EXPECT_FALSE(slab.allocSlice(64u << 10, &bad, 32u << 10));
    EXPECT_FALSE(slab.allocSlice(64u << 10, &bad, 3 * (64u << 10)));

    // Dropping the owner ref while slices are live keeps the backing buffer alive until the final slice frees.
    slab.release();
    EXPECT_EQ(gDma.live, 1);
    EXPECT_FALSE(slab.allocSlice(64u << 10, &bad)) << "must refuse new slices after owner release";

    EXPECT_FALSE(slab.freeSlice(&setup));
    EXPECT_FALSE(slab.freeSlice(&setup)) << "double-free rejected";
    EXPECT_EQ(gDma.live, 1);

    EXPECT_FALSE(slab.freeSlice(&firmware));
    EXPECT_EQ(gDma.live, 1);

    EXPECT_TRUE(slab.freeSlice(&aligned)) << "final slice drops last reference and frees backing DMA";
    EXPECT_EQ(gDma.live, 0);
    EXPECT_FALSE(slab.valid());
}

TEST_F(SwitchSlab4MTest, BoundedPoolPacksBuffersReclaimsExcessIdleAndRespectsCap)
{
    SwitchSlab4MPool<2> pool;
    pool.configure(kSwitchSlab4M34Bit);

    SwitchSlab4MSlice a = {}, b = {}, c = {}, d = {};
    ASSERT_TRUE(pool.alloc(1500u << 10, &a));  // 1.5 MiB -> 24 granules in slab 0
    ASSERT_TRUE(pool.alloc(2u << 20, &b));     // 2 MiB -> 32 granules in slab 0 (same 4 MiB slab!)
    EXPECT_EQ(pool.activeSlabs(), 1u);
    EXPECT_EQ(a.slab, b.slab) << "both persistent buffers share one 4 MiB slab";

    ASSERT_TRUE(pool.alloc(3u << 20, &c));  // opens slab 1
    EXPECT_EQ(pool.activeSlabs(), 2u);
    EXPECT_NE(c.slab, a.slab);

    // Pool is bounded at 2 slabs: a 3rd 3 MiB allocation fails cleanly so caller falls back to 4 KiB.
    EXPECT_FALSE(pool.alloc(3u << 20, &d));
    EXPECT_EQ(pool.activeSlabs(), 2u);

    // Releasing slab 1's slice leaves 1 idle slab (kept warm when keepIdle = 1).
    switch_dma_buffer reclaimed = {};
    ASSERT_TRUE(pool.free(&c, 1, &reclaimed));
    EXPECT_EQ(reclaimed.memory, nullptr);
    EXPECT_EQ(pool.activeSlabs(), 2u);

    // Releasing slab 0's slices leaves 2 idle slabs -> excess slab detached via reclaimed for lock-free teardown.
    ASSERT_TRUE(pool.free(&a, 1, &reclaimed));
    EXPECT_EQ(reclaimed.memory, nullptr);
    ASSERT_TRUE(pool.free(&b, 1, &reclaimed));
    EXPECT_NE(reclaimed.memory, nullptr);
    EXPECT_EQ(pool.activeSlabs(), 1u);
    switch_dma_free(&reclaimed);

    pool.releaseAll();
    EXPECT_EQ(pool.activeSlabs(), 0u);
    EXPECT_EQ(gDma.live, 0);
}

TEST_F(SwitchSlab4MTest, ExternalSlabSupportsPureHostSuballocationWithoutKernelMemory)
{
    std::vector<uint8_t> backing(kSwitchSlab4MBytes, 0);
    SwitchSlab4M slab;
    EXPECT_FALSE(slab.initExternal(backing.data(), 0x80001000ULL)) << "unaligned PA rejected";
    ASSERT_TRUE(slab.initExternal(backing.data(), 0x84000000ULL));

    SwitchSlab4MSlice s = {};
    ASSERT_TRUE(slab.allocSlice(kSwitchSlab4MBytes, &s));
    EXPECT_EQ(s.pa, 0x84000000ULL);
    EXPECT_EQ(slab.freeGranules(), 0u);
    EXPECT_FALSE(slab.freeSlice(&s));
    EXPECT_EQ(slab.freeGranules(), 64u);
    slab.release();
    EXPECT_FALSE(slab.valid());
}
}  // namespace
