// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "smmu_ram_view_stubs.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include "drivers/TegraSMMU/TegraSMMURamView.h"

namespace {
struct TableFlushCall {
    uint32_t asid;
    std::vector<switch_smmu_table_flush> tables;
};

uint64_t gNextPa = 0x90000000ULL;
unsigned gDmaLive = 0;
unsigned gDmaFrees = 0;
unsigned gFlushAlls = 0;
std::vector<size_t> gDmaSizes;
std::vector<TableFlushCall> gTableFlushes;
std::function<void()> gOnDmaAlloc;

class SmmuRamViewTest : public testing::Test {
protected:
    void SetUp() override
    {
        switch_test_locks_held = 0;
        switch_test_allocs_under_lock = 0;
        switch_test_frees_under_lock = 0;
        switch_test_heap_live = 0;
        gNextPa = 0x90000000ULL;
        gDmaLive = 0;
        gDmaFrees = 0;
        gFlushAlls = 0;
        gDmaSizes.clear();
        gTableFlushes.clear();
        gOnDmaAlloc = nullptr;
    }
};

TEST_F(SmmuRamViewTest, ReserveTablesGuardsBelowRamBaseAndUsesBoundedChunksUnlocked)
{
    TegraSMMURamView view;
    ASSERT_TRUE(view.init(TEGRA_SMMU_ASID_GPU_LOW, TEGRA_SMMU_ASID_GPU_HIGH));
    gDmaSizes.clear();

    EXPECT_TRUE(view.reserveTables(0));
    EXPECT_TRUE(view.reserveTables(0x80000000ULL));
    EXPECT_TRUE(gDmaSizes.empty());
    EXPECT_EQ(switch_test_allocs_under_lock, 0u);

    ASSERT_TRUE(view.reserveTables(0x80000000ULL + 20ULL * TegraSMMUDomain::kSpan));
    EXPECT_EQ(switch_test_allocs_under_lock, 0u);
    EXPECT_EQ(switch_test_frees_under_lock, 0u);
    ASSERT_EQ(gDmaSizes.size(), 2u);
    for (const size_t bytes : gDmaSizes) {
        EXPECT_GE(bytes, 16ULL * 1024);
        EXPECT_LE(bytes, 64ULL * 1024);
    }
    EXPECT_EQ(gDmaSizes[0], 64ULL * 1024);
    EXPECT_EQ(gDmaSizes[1], 16ULL * 1024);
}

TEST_F(SmmuRamViewTest, HoldDropsLockDuringTableAllocationAndFreesRacingLoser)
{
    TegraSMMURamView view;
    ASSERT_TRUE(view.init(TEGRA_SMMU_ASID_GPU_LOW, TEGRA_SMMU_ASID_GPU_HIGH));
    gDmaSizes.clear();
    const uint64_t targetPa = 0x80001000ULL;

    bool injected = false;
    gOnDmaAlloc = [&] {
        if (injected)
            return;
        injected = true;
        EXPECT_EQ(switch_test_locks_held, 0u);
        ASSERT_TRUE(view.hold(targetPa, TegraSMMUDomain::kPage));
    };

    ASSERT_TRUE(view.hold(targetPa, TegraSMMUDomain::kPage));
    EXPECT_TRUE(injected);
    EXPECT_EQ(switch_test_allocs_under_lock, 0u);
    EXPECT_EQ(switch_test_frees_under_lock, 0u);
    EXPECT_GE(gDmaFrees, 1u) << "the losing concurrent chunk must be freed";
    for (const size_t bytes : gDmaSizes) {
        EXPECT_GE(bytes, 16ULL * 1024);
        EXPECT_LE(bytes, 64ULL * 1024);
    }

    view.release(targetPa, TegraSMMUDomain::kPage);
    view.release(targetPa, TegraSMMUDomain::kPage);
}

TEST_F(SmmuRamViewTest, DirectoryInstallSectionPromoteAndSplitUseTargetedTableFlushWithoutGlobalFlushAll)
{
    TegraSMMURamView view;
    const uint64_t lowDirPa = gNextPa;
    ASSERT_TRUE(view.init(TEGRA_SMMU_ASID_GPU_LOW, TEGRA_SMMU_ASID_GPU_HIGH));
    gFlushAlls = 0;
    gTableFlushes.clear();

    const uint64_t base = 0x90000000ULL;
    const uint32_t pdeIdx = static_cast<uint32_t>((base >> 22) & 1023u);
    const uint64_t expectedDirGroups = 1ULL << (pdeIdx / 16u);
    ASSERT_TRUE(view.hold(base, TegraSMMUDomain::kSpan));
    view.commit();
    EXPECT_EQ(gFlushAlls, 0u);
    ASSERT_EQ(gTableFlushes.size(), 1u);
    EXPECT_EQ(gTableFlushes[0].asid, static_cast<uint32_t>(TEGRA_SMMU_ASID_GPU_LOW));
    ASSERT_EQ(gTableFlushes[0].tables.size(), 1u);
    EXPECT_EQ(gTableFlushes[0].tables[0].pa, lowDirPa);
    EXPECT_EQ(gTableFlushes[0].tables[0].groups, expectedDirGroups);
    EXPECT_EQ(gTableFlushes[0].tables[0].iova, SWITCH_SMMU_FLUSH_ASID_TLB);

    gTableFlushes.clear();
    view.release(base + TegraSMMUDomain::kPage, TegraSMMUDomain::kPage);
    view.commit();
    EXPECT_EQ(gFlushAlls, 0u);
    ASSERT_EQ(gTableFlushes.size(), 1u);
    ASSERT_EQ(gTableFlushes[0].tables.size(), 2u);
    EXPECT_EQ(gTableFlushes[0].tables[0].groups, 0x1ULL);
    EXPECT_EQ(gTableFlushes[0].tables[0].iova, static_cast<uint32_t>(base));
    EXPECT_EQ(gTableFlushes[0].tables[1].pa, lowDirPa);
    EXPECT_EQ(gTableFlushes[0].tables[1].groups, expectedDirGroups);
    EXPECT_EQ(gTableFlushes[0].tables[1].iova, SWITCH_SMMU_FLUSH_ASID_TLB);

    gTableFlushes.clear();
    ASSERT_TRUE(view.hold(base + TegraSMMUDomain::kPage, TegraSMMUDomain::kPage));
    view.commit();
    EXPECT_EQ(gFlushAlls, 0u);
    ASSERT_EQ(gTableFlushes.size(), 1u);
    ASSERT_EQ(gTableFlushes[0].tables.size(), 2u);
    EXPECT_EQ(gTableFlushes[0].tables[1].pa, lowDirPa);
    EXPECT_EQ(gTableFlushes[0].tables[1].groups, expectedDirGroups);
    EXPECT_EQ(gTableFlushes[0].tables[1].iova, SWITCH_SMMU_FLUSH_ASID_TLB);
}
}  // namespace

bool switch_dma_alloc(switch_dma_buffer *out, size_t size, uint64_t, IOOptionBits)
{
    if (switch_test_locks_held)
        ++switch_test_allocs_under_lock;
    if (gOnDmaAlloc)
        gOnDmaAlloc();
    void *mem = nullptr;
    if (posix_memalign(&mem, 4096, size) != 0)
        return false;
    memset(mem, 0, size);
    out->memory = nullptr;
    out->va = static_cast<uint8_t *>(mem);
    out->pa = gNextPa;
    out->size = size;
    gNextPa += (size + 4095) & ~size_t{4095};
    gDmaSizes.push_back(size);
    ++gDmaLive;
    return true;
}

void switch_dma_free(switch_dma_buffer *buffer)
{
    if (!buffer || !buffer->va)
        return;
    if (switch_test_locks_held)
        ++switch_test_frees_under_lock;
    free(buffer->va);
    *buffer = {};
    --gDmaLive;
    ++gDmaFrees;
}

extern "C" {
void tegra_smmu_flush(uint32_t)
{
    ++gFlushAlls;
}

void switch_smmu_flush_tables(uint32_t asid, const switch_smmu_table_flush *tables, uint32_t count)
{
    gTableFlushes.push_back({asid, std::vector<switch_smmu_table_flush>(tables, tables + count)});
}

uint32_t tegra_smmu_fault_ptb(void)
{
    return 0xe0080004u;
}

int tegra_smmu_attach(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, char *, size_t)
{
    return 0;
}

int tegra_smmu_attach_split(const uint32_t[4], const uint32_t[4], uint32_t, uint32_t, uint32_t, bool, char *, size_t)
{
    return 0;
}
}
