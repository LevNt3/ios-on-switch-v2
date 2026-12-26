// <switch/pmap_l2_block.h>: ARMv8.0-A 2 MiB L2 block BBM state machine, L3 promotion/demotion, budget, and dual-XNU guards.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <switch/dsc_l2_hot.h>
#include <switch/dsc_l2_hot_24B119.h>
#include <switch/pmap_l2_block.h>
#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::SourceText;

namespace {

constexpr uint64_t kAttrIndxWb = 0ULL << 2;
constexpr uint64_t kBaseVa = 0x180200000ULL;
constexpr uint64_t kBasePa = 0x104000000ULL;
constexpr uint64_t kTablePa = 0x100801000ULL;
constexpr uint64_t kTableTte = kTablePa | SWITCH_PMAP_TTE_TYPE_TABLE;

constexpr uint64_t kL3PteRxGlobal = SWITCH_PMAP_PTE_TYPE_VALID | kAttrIndxWb | SWITCH_PMAP_TTE_BLOCK_AP_RORO |
                                    SWITCH_PMAP_TTE_BLOCK_SH_ISH | SWITCH_PMAP_PTE_AF_BIT | SWITCH_PMAP_PTE_PNX_BIT;
constexpr uint64_t kL3PteRoNonGlobal = kL3PteRxGlobal | SWITCH_PMAP_PTE_NX_BIT | SWITCH_PMAP_PTE_NG_BIT;

struct L2BbmHarness {
    uint64_t tte = SWITCH_PMAP_TTE_EMPTY;
    uint64_t l3_ptes[SWITCH_PMAP_L2_HW_PTES] = {};
    bool tlb_populated = true;
    bool seen_break_barrier = false;
    bool seen_tlbi = false;
    bool seen_tlbi_barrier = false;
    bool seen_make_barrier = false;
    bool conflict_detected = false;
    bool l3_filled_before_break = false;
    uint32_t break_writes = 0;
    uint32_t make_writes = 0;
    uint32_t tlbi_count = 0;
    uint64_t last_tlbi_va = 0;
    std::vector<switch_pmap_hint_phase_t> phases;
    switch_pmap_hint_phase_t cur_phase = SWITCH_PMAP_HINT_PHASE_IDLE;

    void reset(bool populate_tlb = true)
    {
        tlb_populated = populate_tlb;
        seen_break_barrier = false;
        seen_tlbi = false;
        seen_tlbi_barrier = false;
        seen_make_barrier = false;
        conflict_detected = false;
        l3_filled_before_break = false;
        break_writes = 0;
        make_writes = 0;
        tlbi_count = 0;
        last_tlbi_va = 0;
        phases.clear();
        cur_phase = SWITCH_PMAP_HINT_PHASE_IDLE;
    }

    void fillContiguousL3(uint64_t base_pa, uint64_t attrs, bool hinted = false)
    {
        const uint64_t hint = hinted ? SWITCH_PMAP_HINT_BIT : 0ULL;
        for (uint32_t i = 0; i < SWITCH_PMAP_L2_HW_PTES; ++i) {
            l3_ptes[i] = (base_pa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT)) | attrs | hint;
        }
    }

    static void onWriteTte(void *ctx, uint64_t *tte_p, uint64_t val)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BREAKING) {
            if (val != SWITCH_PMAP_TTE_EMPTY) {
                h->conflict_detected = true;
            }
            h->l3_filled_before_break = (h->l3_ptes[0] != 0ULL && h->l3_ptes[SWITCH_PMAP_L2_HW_PTES - 1] != 0ULL);
            h->break_writes++;
        } else if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_MAKING) {
            if (h->tlb_populated || !h->seen_break_barrier || !h->seen_tlbi || !h->seen_tlbi_barrier) {
                h->conflict_detected = true;
            }
            h->make_writes++;
        } else {
            h->conflict_detected = true;
        }
        *tte_p = val;
    }

    static void onDsbIshst(void *ctx)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK) {
            if (h->tte != SWITCH_PMAP_TTE_EMPTY) {
                h->conflict_detected = true;
            }
            h->seen_break_barrier = true;
        } else if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE) {
            h->seen_make_barrier = true;
        } else {
            h->conflict_detected = true;
        }
    }

    static void onTlbi(void *ctx, uint64_t block_va)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (!h->seen_break_barrier || (block_va & SWITCH_PMAP_L2_BLOCK_MASK) != 0ULL) {
            h->conflict_detected = true;
        }
        h->last_tlbi_va = block_va;
        h->tlbi_count++;
        h->seen_tlbi = true;
    }

    static void onDsbIshIsb(void *ctx)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (!h->seen_tlbi) {
            h->conflict_detected = true;
        }
        h->seen_tlbi_barrier = true;
        h->tlb_populated = false;
    }

    static void onPhase(void *ctx, switch_pmap_hint_phase_t phase)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        h->cur_phase = phase;
        h->phases.push_back(phase);
    }

    static constexpr switch_pmap_l2_bbm_ops_t kOps = {
        .write_tte = onWriteTte,
        .dsb_ishst = onDsbIshst,
        .tlbi_l2_block = onTlbi,
        .dsb_ish_isb = onDsbIshIsb,
        .on_phase = onPhase,
    };
};

const std::vector<switch_pmap_hint_phase_t> kExpectedPhases = {
    SWITCH_PMAP_HINT_PHASE_BREAKING,     SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK, SWITCH_PMAP_HINT_PHASE_TLBI,
    SWITCH_PMAP_HINT_PHASE_BARRIER_TLBI, SWITCH_PMAP_HINT_PHASE_MAKING,        SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE,
    SWITCH_PMAP_HINT_PHASE_DONE,
};

TEST(SwitchPmapL2BlockTest, AlignmentAndPhaseHelpers)
{
    EXPECT_TRUE(switch_pmap_l2_block_va_pa_aligned(kBaseVa, kBasePa));
    EXPECT_FALSE(switch_pmap_l2_block_va_pa_aligned(kBaseVa + 0x1000ULL, kBasePa));
    EXPECT_FALSE(switch_pmap_l2_block_va_pa_aligned(kBaseVa, kBasePa + 0x10000ULL));

    EXPECT_TRUE(switch_pmap_l2_block_same_phase(kBaseVa + 0x14000ULL, kBasePa + 0x14000ULL));
    EXPECT_FALSE(switch_pmap_l2_block_same_phase(kBaseVa + 0x14000ULL, kBasePa + 0x18000ULL));
    EXPECT_EQ(switch_pmap_l2_block_va(kBaseVa + 0x1FFFFFULL), kBaseVa);
}

TEST(SwitchPmapL2BlockTest, DescriptorEncodeAndValidate)
{
    const uint64_t rx = switch_pmap_l2_block_encode(kBasePa, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false);
    ASSERT_NE(rx, SWITCH_PMAP_TTE_EMPTY);
    EXPECT_TRUE(switch_pmap_l2_block_is_valid(rx));
    EXPECT_FALSE(switch_pmap_l2_block_is_table(rx));
    EXPECT_TRUE(switch_pmap_l2_block_is_readonly(rx));
    EXPECT_TRUE(switch_pmap_l2_block_is_exec(rx));
    EXPECT_TRUE(switch_pmap_l2_block_desc_valid(rx));
    EXPECT_EQ(switch_pmap_l2_block_pa(rx), kBasePa);
    EXPECT_NE(rx & SWITCH_PMAP_TTE_BLOCK_AF_BIT, 0ULL);
    EXPECT_NE(rx & SWITCH_PMAP_TTE_BLOCK_NG_BIT, 0ULL);
    EXPECT_NE(rx & SWITCH_PMAP_TTE_BLOCK_PNX_BIT, 0ULL);
    EXPECT_EQ(rx & SWITCH_PMAP_TTE_BLOCK_NX_BIT, 0ULL);
    EXPECT_EQ(rx & SWITCH_PMAP_TTE_BLOCK_WIRED_BIT, 0ULL);

    const uint64_t ro = switch_pmap_l2_block_encode(kBasePa, false, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, true);
    ASSERT_NE(ro, SWITCH_PMAP_TTE_EMPTY);
    EXPECT_TRUE(switch_pmap_l2_block_is_valid(ro));
    EXPECT_TRUE(switch_pmap_l2_block_is_readonly(ro));
    EXPECT_FALSE(switch_pmap_l2_block_is_exec(ro));
    EXPECT_TRUE(switch_pmap_l2_block_desc_valid(ro));
    EXPECT_NE(ro & SWITCH_PMAP_TTE_BLOCK_NX_BIT, 0ULL);
    EXPECT_NE(ro & SWITCH_PMAP_TTE_BLOCK_WIRED_BIT, 0ULL);

    EXPECT_EQ(switch_pmap_l2_block_encode(0ULL, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false),
              SWITCH_PMAP_TTE_EMPTY);
    EXPECT_EQ(switch_pmap_l2_block_encode(kBasePa + 0x4000ULL, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false),
              SWITCH_PMAP_TTE_EMPTY);
    EXPECT_EQ(switch_pmap_l2_block_encode(1ULL << 50, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false),
              SWITCH_PMAP_TTE_EMPTY);

    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(SWITCH_PMAP_TTE_EMPTY));
    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(kTableTte));
    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(rx & ~SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT));
    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(rx & ~SWITCH_PMAP_TTE_BLOCK_AF_BIT));
    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(rx & ~SWITCH_PMAP_TTE_BLOCK_PNX_BIT));
    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(rx | 0x4000ULL));
    EXPECT_FALSE(switch_pmap_l2_block_desc_valid(rx & ~SWITCH_PMAP_TTE_BLOCK_PA_MASK));
}

TEST(SwitchPmapL2BlockTest, TranslateOffsetsAcrossFull2MiBBlock)
{
    const uint64_t rx = switch_pmap_l2_block_encode(kBasePa, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false);
    for (uint64_t off : {0ULL, 0x1000ULL, 0x4000ULL, 0x10000ULL, 0x123456ULL, SWITCH_PMAP_L2_BLOCK_MASK}) {
        uint64_t pa = 0;
        EXPECT_TRUE(switch_pmap_l2_block_translate(rx, kBaseVa + off, &pa));
        EXPECT_EQ(pa, kBasePa + off);
    }

    uint64_t pa = 0;
    EXPECT_FALSE(switch_pmap_l2_block_translate(SWITCH_PMAP_TTE_EMPTY, kBaseVa, &pa));
    EXPECT_FALSE(switch_pmap_l2_block_translate(kTableTte, kBaseVa, &pa));
    EXPECT_FALSE(switch_pmap_l2_block_translate(rx | 0x1000ULL, kBaseVa, &pa));
}

TEST(SwitchPmapL2BlockTest, BbmInstallReplaceSetNgRemoveStrictOrder)
{
    L2BbmHarness h;
    const uint64_t rx = switch_pmap_l2_block_encode(kBasePa, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false);
    const uint64_t ro = switch_pmap_l2_block_encode(kBasePa, false, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false);

    EXPECT_FALSE(switch_pmap_l2_block_install(&h.tte, kBaseVa + 0x1000ULL, rx, &L2BbmHarness::kOps, &h));
    EXPECT_FALSE(
        switch_pmap_l2_block_install(&h.tte, kBaseVa, rx & ~SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT, &L2BbmHarness::kOps, &h));

    h.reset();
    EXPECT_TRUE(switch_pmap_l2_block_install(&h.tte, kBaseVa, rx, &L2BbmHarness::kOps, &h));
    EXPECT_EQ(h.tte, rx);
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedPhases);
    EXPECT_EQ(h.break_writes, 1u);
    EXPECT_EQ(h.make_writes, 1u);
    EXPECT_EQ(h.tlbi_count, 1u);
    EXPECT_EQ(h.last_tlbi_va, kBaseVa);

    EXPECT_FALSE(switch_pmap_l2_block_install(&h.tte, kBaseVa, rx, &L2BbmHarness::kOps, &h));

    h.reset();
    EXPECT_TRUE(switch_pmap_l2_block_replace(&h.tte, kBaseVa, ro, &L2BbmHarness::kOps, &h));
    EXPECT_EQ(h.tte, ro);
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedPhases);

    EXPECT_FALSE(switch_pmap_l2_block_set_ng(&h.tte, kBaseVa, &L2BbmHarness::kOps, &h));
    h.tte = ro & ~SWITCH_PMAP_TTE_BLOCK_NG_BIT;
    h.reset();
    EXPECT_TRUE(switch_pmap_l2_block_set_ng(&h.tte, kBaseVa, &L2BbmHarness::kOps, &h));
    EXPECT_EQ(h.tte, ro);
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedPhases);

    h.reset();
    EXPECT_TRUE(switch_pmap_l2_block_remove(&h.tte, kBaseVa, &L2BbmHarness::kOps, &h));
    EXPECT_EQ(h.tte, SWITCH_PMAP_TTE_EMPTY);
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedPhases);
    EXPECT_EQ(h.break_writes, 1u);
    EXPECT_EQ(h.make_writes, 0u);
    EXPECT_FALSE(switch_pmap_l2_block_remove(&h.tte, kBaseVa, &L2BbmHarness::kOps, &h));
}

TEST(SwitchPmapL2BlockTest, DynamicPromotionFromFull512PteL3Table)
{
    for (const bool is_exec : {true, false}) {
        L2BbmHarness h;
        h.tte = kTableTte;
        const uint64_t attrs = is_exec ? kL3PteRxGlobal : (kL3PteRoNonGlobal | SWITCH_PMAP_PTE_WIRED_BIT);
        h.fillContiguousL3(kBasePa, attrs, is_exec);
        h.l3_ptes[13] ^= SWITCH_PMAP_PTE_NG_BIT;

        uint64_t base_pa = 0;
        uint64_t block_tte = 0;
        ASSERT_TRUE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, &base_pa, &block_tte));
        EXPECT_EQ(base_pa, kBasePa);
        EXPECT_TRUE(switch_pmap_l2_block_is_valid(block_tte));
        EXPECT_EQ(switch_pmap_l2_block_is_exec(block_tte), is_exec);
        EXPECT_NE(block_tte & SWITCH_PMAP_TTE_BLOCK_NG_BIT, 0ULL);
        EXPECT_EQ((block_tte & SWITCH_PMAP_TTE_BLOCK_WIRED_BIT) != 0ULL, !is_exec);

        h.reset();
        uint64_t promoted_pa = 0;
        ASSERT_TRUE(switch_pmap_l2_block_promote(&h.tte, kBaseVa, h.l3_ptes, &promoted_pa, &L2BbmHarness::kOps, &h));
        EXPECT_EQ(promoted_pa, kBasePa);
        EXPECT_EQ(h.tte, block_tte);
        EXPECT_FALSE(h.conflict_detected);
        EXPECT_EQ(h.phases, kExpectedPhases);
        EXPECT_EQ(h.tlbi_count, 1u);
    }
}

TEST(SwitchPmapL2BlockTest, PromotionRejectsUnsafeOrFragmentedL3Tables)
{
    L2BbmHarness h;
    h.tte = kTableTte;

    h.fillContiguousL3(kBasePa, (kL3PteRoNonGlobal & ~SWITCH_PMAP_TTE_BLOCK_AP_RO_BIT) | SWITCH_PMAP_PTE_WRITEABLE_BIT);
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa + 0x10000ULL, kL3PteRxGlobal);
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa, kL3PteRxGlobal & ~SWITCH_PMAP_PTE_AF_BIT);
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));
    h.fillContiguousL3(kBasePa, kL3PteRxGlobal & ~SWITCH_PMAP_PTE_PNX_BIT);
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa, kL3PteRxGlobal);
    h.l3_ptes[255] = SWITCH_PMAP_PTE_EMPTY;
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa, kL3PteRxGlobal);
    h.l3_ptes[511] = (kBasePa + SWITCH_PMAP_L2_BLOCK_SIZE) | kL3PteRxGlobal;
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa, kL3PteRxGlobal);
    h.l3_ptes[7] |= SWITCH_PMAP_PTE_NX_BIT;
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa, kL3PteRxGlobal);
    h.l3_ptes[0] |= SWITCH_PMAP_PTE_COMPRESSED_MASK;
    EXPECT_FALSE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, nullptr, nullptr));

    h.fillContiguousL3(kBasePa, kL3PteRxGlobal);
    h.tte = SWITCH_PMAP_TTE_EMPTY;
    EXPECT_FALSE(switch_pmap_l2_block_promote(&h.tte, kBaseVa, h.l3_ptes, nullptr, &L2BbmHarness::kOps, &h));
}

TEST(SwitchPmapL2BlockTest, SplitDemotePreservesAll512SiblingPages)
{
    for (const bool is_exec : {true, false}) {
        L2BbmHarness h;
        const uint64_t blk =
            switch_pmap_l2_block_encode(kBasePa, is_exec, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, !is_exec);
        h.tte = blk;
        h.reset();

        ASSERT_TRUE(switch_pmap_l2_block_demote(&h.tte, kBaseVa, kTableTte, h.l3_ptes, 0ULL, &L2BbmHarness::kOps, &h));
        EXPECT_EQ(h.tte, kTableTte);
        EXPECT_TRUE(h.l3_filled_before_break);
        EXPECT_FALSE(h.conflict_detected);
        EXPECT_EQ(h.phases, kExpectedPhases);
        EXPECT_EQ(h.tlbi_count, 1u);

        const uint64_t expected_attrs = switch_pmap_l2_block_to_pte_attrs(blk);
        for (uint32_t i = 0; i < SWITCH_PMAP_L2_HW_PTES; ++i) {
            const uint64_t expected_pa = kBasePa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT);
            EXPECT_EQ(h.l3_ptes[i] & SWITCH_PMAP_PTE_PA_MASK, expected_pa);
            EXPECT_EQ(h.l3_ptes[i] & ~SWITCH_PMAP_PTE_PA_MASK, expected_attrs);
            EXPECT_EQ(h.l3_ptes[i] & SWITCH_PMAP_HINT_BIT, 0ULL);
            EXPECT_NE(h.l3_ptes[i] & SWITCH_PMAP_PTE_NG_BIT, 0ULL);
            EXPECT_EQ((h.l3_ptes[i] & SWITCH_PMAP_PTE_NX_BIT) == 0ULL, is_exec);
        }

        h.l3_ptes[37] |= SWITCH_PMAP_PTE_NX_BIT;
        h.l3_ptes[100] = SWITCH_PMAP_PTE_EMPTY;
        for (uint32_t i = 0; i < SWITCH_PMAP_L2_HW_PTES; ++i) {
            if (i == 37 || i == 100) {
                continue;
            }
            const uint64_t expected_pa = kBasePa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT);
            EXPECT_EQ(h.l3_ptes[i], expected_pa | expected_attrs);
        }

        EXPECT_FALSE(switch_pmap_l2_block_demote(&h.tte, kBaseVa, kTableTte, h.l3_ptes, 0ULL, &L2BbmHarness::kOps, &h));
        h.tte = blk;
        EXPECT_FALSE(switch_pmap_l2_block_demote(&h.tte, kBaseVa, blk, h.l3_ptes, 0ULL, &L2BbmHarness::kOps, &h));
    }
}

TEST(SwitchPmapL2BlockTest, BudgetBoundsAndFallback)
{
    switch_pmap_l2_budget_t b{};
    const uint64_t min_free = 256ULL << 20;
    switch_pmap_l2_budget_init(&b, SWITCH_PMAP_L2_DSC_DEFAULT_CAP_BYTES, min_free, SWITCH_PMAP_L2_DSC_MAX_CHUNKS);
    EXPECT_EQ(b.cap_bytes, 128ULL << 20);
    EXPECT_EQ(b.rx_soft_cap_bytes, 96ULL << 20);

    uint64_t free_ram = 1024ULL << 20;
    for (uint32_t i = 0; i < 48u; ++i) {
        ASSERT_TRUE(switch_pmap_l2_budget_can_wire(&b, SWITCH_PMAP_L2_BLOCK_SIZE, true, false, free_ram));
        switch_pmap_l2_budget_commit(&b, SWITCH_PMAP_L2_BLOCK_SIZE, true);
        free_ram -= SWITCH_PMAP_L2_BLOCK_SIZE;
    }
    EXPECT_FALSE(switch_pmap_l2_budget_can_wire(&b, SWITCH_PMAP_L2_BLOCK_SIZE, true, false, free_ram));

    for (uint32_t i = 0; i < 8u; ++i) {
        ASSERT_TRUE(switch_pmap_l2_budget_can_wire(&b, SWITCH_PMAP_L2_BLOCK_SIZE, false, true, free_ram));
        switch_pmap_l2_budget_commit(&b, SWITCH_PMAP_L2_BLOCK_SIZE, false);
        free_ram -= SWITCH_PMAP_L2_BLOCK_SIZE;
    }
    EXPECT_EQ(b.ro_wired_bytes, 16ULL << 20);

    for (uint32_t i = 0; i < 8u; ++i) {
        ASSERT_TRUE(switch_pmap_l2_budget_can_wire(&b, SWITCH_PMAP_L2_BLOCK_SIZE, true, true, free_ram));
        switch_pmap_l2_budget_commit(&b, SWITCH_PMAP_L2_BLOCK_SIZE, true);
        free_ram -= SWITCH_PMAP_L2_BLOCK_SIZE;
    }
    EXPECT_EQ(b.wired_bytes, 128ULL << 20);
    EXPECT_EQ(b.chunk_count, 64u);
    EXPECT_FALSE(switch_pmap_l2_budget_can_wire(&b, SWITCH_PMAP_L2_BLOCK_SIZE, true, true, free_ram));

    switch_pmap_l2_budget_t low{};
    switch_pmap_l2_budget_init(&low, 1024ULL << 20, min_free, SWITCH_PMAP_L2_DSC_MAX_CHUNKS);
    EXPECT_EQ(low.cap_bytes, SWITCH_PMAP_L2_DSC_MAX_CAP_BYTES);
    EXPECT_TRUE(switch_pmap_l2_budget_can_wire(&low, SWITCH_PMAP_L2_BLOCK_SIZE, true, true,
                                               min_free + SWITCH_PMAP_L2_BLOCK_SIZE));
    EXPECT_FALSE(switch_pmap_l2_budget_can_wire(&low, SWITCH_PMAP_L2_BLOCK_SIZE, true, true,
                                                min_free + SWITCH_PMAP_L2_BLOCK_SIZE - 0x1000ULL));
}

TEST(SwitchPmapL2BlockTest, DualXnuSourceGuards)
{
    for (const std::string root : {"../xnu-10063.141.1", "../xnu-12377.121.6"}) {
        SCOPED_TRACE(root);
        const std::string pmapH = SourceText(root + "/osfmk/vm/pmap.h");
        const std::string pmapC = SourceText(root + "/osfmk/arm/pmap/pmap.c");
        const std::string vmSr = SourceText(root + "/osfmk/vm/vm_shared_region.c");

        EXPECT_NE(pmapH.find("switch_pmap_enter_l2_block_nested("), std::string::npos);
        EXPECT_NE(pmapH.find("pmap_enter_nested_l2_block("), std::string::npos);
        EXPECT_NE(pmapH.find("switch_pmap_l2_dsc_is_enabled(void)"), std::string::npos);

        EXPECT_NE(pmapC.find("#include <switch/pmap_l2_block.h>"), std::string::npos);
        EXPECT_NE(pmapC.find("switch-no-dsc-l2block"), std::string::npos);
        EXPECT_NE(pmapC.find("lck_rw_init(&switch_pmap_l2_sync_rw"), std::string::npos);
        EXPECT_NE(pmapC.find("lck_rw_lock_shared(&switch_pmap_l2_sync_rw)"), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_split_l2_block_locked("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_try_promote_l3_to_l2_block("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_l2_sync_nested_to_grands("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_enter_l2_block_nested("), std::string::npos);
        EXPECT_NE(pmapC.find("pmap_enter_nested_l2_block("), std::string::npos);

        const std::string verifyFree = Between(pmapC, "pmap_verify_free(ppnum_t ppnum)", "\n#if MACH_ASSERT");
        EXPECT_NE(verifyFree.find("switch_pmap_l2_block_is_mapped(pa)"), std::string::npos);

        const std::string deallocLeaf = Between(pmapC, "pmap_deallocate_all_leaf_tts(", "\n/*\n * We maintain stats");
        EXPECT_NE(deallocLeaf.find("switch_pmap_l2_block_remove_locked("), std::string::npos);

        const std::string removeOpts = Between(pmapC, "pmap_remove_options_internal(", "\nint\npmap_remove_options(");
        EXPECT_NE(removeOpts.find("switch_pmap_split_l2_block_locked("), std::string::npos);

        const std::string protectOpts =
            Between(pmapC, "pmap_protect_options_internal(", "\nvoid\npmap_protect_options(");
        EXPECT_NE(protectOpts.find("switch_pmap_split_l2_block_locked("), std::string::npos);
        EXPECT_NE(protectOpts.find("switch_pmap_l2_block_replace("), std::string::npos);

        const std::string enterOpts =
            Between(pmapC, "pmap_enter_options_internal(", "\nkern_return_t\npmap_enter_options_addr(");
        EXPECT_NE(enterOpts.find("switch_pmap_split_l2_block_locked("), std::string::npos);
        EXPECT_NE(enterOpts.find("switch_pmap_try_promote_l3_to_l2_block("), std::string::npos);

        const std::string changeWiring = Between(pmapC, "pmap_change_wiring_internal(", "\nvoid\npmap_change_wiring(");
        EXPECT_NE(changeWiring.find("switch_pmap_split_l2_block_locked("), std::string::npos);

        const std::string expandFn = Between(pmapC, "pmap_expand(", "\n/*\n *\tRoutine:\tpmap_gc");
        EXPECT_NE(expandFn.find("PMAP_TT_L2_LEVEL"), std::string::npos);

        const std::string fastFault = Between(pmapC, "arm_fast_fault_internal(", "\nkern_return_t\narm_fast_fault(");
        EXPECT_NE(fastFault.find("switch_pmap_l2_block_is_exec("), std::string::npos);

        const std::string trimRange = Between(pmapC, "pmap_trim_range(", "\n/**\n * State machine for multi-step");
        EXPECT_NE(trimRange.find("switch_pmap_l2_block_remove_locked("), std::string::npos);

        const std::string unnestOpts =
            Between(pmapC, "pmap_unnest_options_internal(", "\nkern_return_t\npmap_unnest_options(");
        EXPECT_NE(unnestOpts.find("switch_pmap_l2_block_set_ng_locked("), std::string::npos);
        EXPECT_NE(unnestOpts.find("switch_pmap_l2_sync_and_unlock("), std::string::npos);

        const std::string bbmWrite =
            Between(pmapC, "switch_pmap_l2_bbm_write_tte(", "\nstatic const switch_pmap_l2_bbm_ops_t");
        EXPECT_NE(bbmWrite.find("flush_global = true"), std::string::npos);
        EXPECT_NE(bbmWrite.find("flush_mmu_tlb_async()"), std::string::npos);

        const std::string pageProtect = Between(pmapC, "pmap_page_protect_options_with_flush_range(",
                                                "\nMARK_AS_PMAP_TEXT static void\npmap_page_protect_options_internal(");
        EXPECT_NE(pageProtect.find("switch_pmap_l2_disconnect_pa("), std::string::npos);

        const std::string discBatch =
            Between(pmapC, "pmap_disconnect_batch(", "\nunsigned int\npmap_cache_attributes(");
        EXPECT_NE(discBatch.find("switch_pmap_l2_disconnect_pa("), std::string::npos);

        const std::string isEmpty = Between(pmapC, "pmap_is_empty_internal(", "\nboolean_t\npmap_is_empty(");
        EXPECT_NE(isEmpty.find("return FALSE;"), std::string::npos);

        const std::string queryRes =
            Between(pmapC, "pmap_query_resident_internal(", "\nmach_vm_size_t\npmap_query_resident(");
        EXPECT_NE(queryRes.find("switch_pmap_l2_block_pa("), std::string::npos);

        const std::string queryInfo =
            Between(pmapC, "pmap_query_page_info_internal(", "\nkern_return_t\npmap_query_page_info(");
        EXPECT_NE(queryInfo.find("switch_pmap_l2_block_is_internal("), std::string::npos);

        EXPECT_NE(vmSr.find("#include <switch/pmap_l2_block.h>"), std::string::npos);
        const std::string populateWired =
            Between(vmSr, "switch_shared_region_populate_wired_object(", "\nstatic bool\n");
        EXPECT_FALSE(populateWired.empty());
        EXPECT_NE(populateWired.find("VMP_CS_ALL_TRUE"), std::string::npos);
        EXPECT_NE(populateWired.find("m->vmp_busy = FALSE"), std::string::npos);
        const std::string dscBlock =
            Between(vmSr, "struct switch_dsc_l2_chunk {", "\n/*\n * Establish some mappings of a file");
        EXPECT_FALSE(dscBlock.empty());
        EXPECT_NE(dscBlock.find("switch-dsc-l2block-cap-mb"), std::string::npos);
        EXPECT_NE(dscBlock.find("cpm_allocate("), std::string::npos);
        EXPECT_NE(dscBlock.find("switch_shared_region_populate_wired_object("), std::string::npos);
        EXPECT_NE(dscBlock.find("switch_pmap_enter_l2_block_nested("), std::string::npos);
        EXPECT_NE(dscBlock.find("VM_BEHAVIOR_SEQUENTIAL"), std::string::npos);
        EXPECT_NE(dscBlock.find("VM_SYNC_INVALIDATE | VM_SYNC_CONTIGUOUS"), std::string::npos);
        EXPECT_LT(dscBlock.find("VM_SYNC_INVALIDATE | VM_SYNC_CONTIGUOUS"), dscBlock.find("vm_map_enter(sr_map"));
        EXPECT_NE(dscBlock.find("#if DEVELOPMENT || DEBUG"), std::string::npos);
        EXPECT_EQ(dscBlock.find("Z_NOFAIL"), std::string::npos);
    }

    const std::string ptGeom12377 = SourceText("../xnu-12377.121.6/osfmk/arm/pmap/pmap_pt_geometry.h");
    const std::string pmapTtne =
        Between(ptGeom12377, "pmap_ttne(pmap_t pmap", "\nstatic inline tt_entry_t *\npmap_tt1e(");
    EXPECT_FALSE(pmapTtne.empty());
    EXPECT_NE(pmapTtne.find("cur_level == PMAP_TT_L2_LEVEL"), std::string::npos);
    EXPECT_NE(pmapTtne.find("return TT_ENTRY_NULL;"), std::string::npos);
}

TEST(SwitchPmapL2BlockTest, GlobalNestedEncodingAndHot24B119Table)
{
    const uint64_t rxGlobal =
        switch_pmap_l2_block_encode_ex(kBasePa, true, SWITCH_PMAP_TTE_BLOCK_SH_ISH, kAttrIndxWb, false, false);
    ASSERT_NE(rxGlobal, SWITCH_PMAP_TTE_EMPTY);
    EXPECT_TRUE(switch_pmap_l2_block_desc_valid(rxGlobal));
    EXPECT_EQ(rxGlobal & SWITCH_PMAP_TTE_BLOCK_NG_BIT, 0ULL);

    L2BbmHarness h;
    h.tte = kTableTte;
    h.fillContiguousL3(kBasePa, kL3PteRxGlobal, true);
    uint64_t base_pa = 0;
    uint64_t block_tte = 0;
    ASSERT_TRUE(switch_pmap_l2_block_l3_can_promote(h.l3_ptes, &base_pa, &block_tte));
    EXPECT_EQ(base_pa, kBasePa);
    EXPECT_EQ(block_tte & SWITCH_PMAP_TTE_BLOCK_NG_BIT, 0ULL);

    const struct switch_dsc_l2_hot_table *matched =
        switch_dsc_l2_hot_match(switch_dsc_l2_hot_24B119[0].uuid, switch_dsc_l2_hot_24B119, 1);
    ASSERT_NE(matched, nullptr);
    EXPECT_GE(matched->count, 48u);
    for (uint32_t i = 0; i < matched->count; ++i) {
        EXPECT_EQ(matched->unslid_vas[i] & SWITCH_PMAP_L2_BLOCK_MASK, 0ULL) << i;
        EXPECT_GE(matched->unslid_vas[i], 0x180000000ULL) << i;
    }
    const uint8_t bogus[16] = {};
    EXPECT_EQ(switch_dsc_l2_hot_match(bogus, switch_dsc_l2_hot_24B119, 1), nullptr);
}

}  // namespace
