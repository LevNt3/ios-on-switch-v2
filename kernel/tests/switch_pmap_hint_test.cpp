// <switch/pmap_hint.h>: ARMv8.0-A 64 KiB contiguous PTE BBM state machine and dual-XNU integration guards.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <switch/bolt_arena.h>
#include <switch/pmap_hint.h>
#include <switch/pmap_l2_block.h>
#include "bazel/testing/source_text.h"

using switch_ios::test::Between;
using switch_ios::test::SourceText;

namespace {

constexpr uint64_t kAttrRoRxGlobal = SWITCH_PMAP_PTE_TYPE_VALID | (0ULL << 2) | (0x3ULL << 6) | (0x3ULL << 8) |
                                     SWITCH_PMAP_PTE_AF_BIT | SWITCH_PMAP_PTE_PNX_BIT;
constexpr uint64_t kAttrRoNxNonGlobal = SWITCH_PMAP_PTE_TYPE_VALID | (0ULL << 2) | (0x3ULL << 6) | (0x3ULL << 8) |
                                        SWITCH_PMAP_PTE_AF_BIT | SWITCH_PMAP_PTE_NG_BIT | SWITCH_PMAP_PTE_PNX_BIT |
                                        SWITCH_PMAP_PTE_NX_BIT;

struct BbmHarness {
    alignas(128) uint64_t ptes[SWITCH_PMAP_HINT_HW_PTES] = {};
    uint64_t expected_va = 0;
    bool tlb_populated = false;
    bool seen_break_barrier = false;
    bool seen_tlbi = false;
    bool seen_tlbi_barrier = false;
    bool seen_make_barrier = false;
    bool conflict_detected = false;
    uint32_t break_writes = 0;
    uint32_t make_writes = 0;
    uint32_t tlbi_count = 0;
    uint64_t last_tlbi_va = 0;
    std::vector<switch_pmap_hint_phase_t> phases;
    switch_pmap_hint_phase_t cur_phase = SWITCH_PMAP_HINT_PHASE_IDLE;

    void resetLog(bool populate_tlb = true)
    {
        tlb_populated = populate_tlb;
        seen_break_barrier = false;
        seen_tlbi = false;
        seen_tlbi_barrier = false;
        seen_make_barrier = false;
        conflict_detected = false;
        break_writes = 0;
        make_writes = 0;
        tlbi_count = 0;
        last_tlbi_va = 0;
        phases.clear();
        cur_phase = SWITCH_PMAP_HINT_PHASE_IDLE;
    }

    void fillContiguous(uint64_t base_pa, uint64_t attrs, bool hinted = false)
    {
        const uint64_t hint = hinted ? SWITCH_PMAP_HINT_BIT : 0ULL;
        for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
            ptes[i] = (base_pa + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT)) | attrs | hint;
        }
    }

    static void onWrite(void *ctx, uint64_t *slot, uint64_t val)
    {
        auto *h = static_cast<BbmHarness *>(ctx);
        if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BREAKING) {
            if (val != SWITCH_PMAP_PTE_EMPTY) {
                h->conflict_detected = true;
            }
            h->break_writes++;
        } else if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_MAKING) {
            if (h->tlb_populated || !h->seen_break_barrier || !h->seen_tlbi || !h->seen_tlbi_barrier) {
                h->conflict_detected = true;
            }
            h->make_writes++;
        } else {
            h->conflict_detected = true;
        }
        *slot = val;
    }

    static void onDsbIshst(void *ctx)
    {
        auto *h = static_cast<BbmHarness *>(ctx);
        if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK) {
            for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
                if (h->ptes[i] != SWITCH_PMAP_PTE_EMPTY) {
                    h->conflict_detected = true;
                }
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
        auto *h = static_cast<BbmHarness *>(ctx);
        if (!h->seen_break_barrier || (block_va & SWITCH_PMAP_HINT_MASK) != 0ULL) {
            h->conflict_detected = true;
        }
        h->last_tlbi_va = block_va;
        h->tlbi_count++;
        h->seen_tlbi = true;
    }

    static void onDsbIshIsb(void *ctx)
    {
        auto *h = static_cast<BbmHarness *>(ctx);
        if (!h->seen_tlbi) {
            h->conflict_detected = true;
        }
        h->seen_tlbi_barrier = true;
        h->tlb_populated = false;
    }

    static void onPhase(void *ctx, switch_pmap_hint_phase_t phase)
    {
        auto *h = static_cast<BbmHarness *>(ctx);
        h->cur_phase = phase;
        h->phases.push_back(phase);
    }

    static const switch_pmap_hint_bbm_ops_t kOps;
};

const switch_pmap_hint_bbm_ops_t BbmHarness::kOps = {
    .write_hw_pte = &BbmHarness::onWrite,
    .dsb_ishst = &BbmHarness::onDsbIshst,
    .tlbi_block = &BbmHarness::onTlbi,
    .dsb_ish_isb = &BbmHarness::onDsbIshIsb,
    .on_phase = &BbmHarness::onPhase,
};

const std::vector<switch_pmap_hint_phase_t> kExpectedBbmPhases = {
    SWITCH_PMAP_HINT_PHASE_BREAKING,     SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK, SWITCH_PMAP_HINT_PHASE_TLBI,
    SWITCH_PMAP_HINT_PHASE_BARRIER_TLBI, SWITCH_PMAP_HINT_PHASE_MAKING,        SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE,
    SWITCH_PMAP_HINT_PHASE_DONE,
};

TEST(SwitchPmapHint, AlignmentAndContigPhaseMath)
{
    EXPECT_TRUE(switch_pmap_hint_va_pa_aligned(0x180000000ULL, 0x90000000ULL));
    EXPECT_FALSE(switch_pmap_hint_va_pa_aligned(0x180004000ULL, 0x90000000ULL));
    EXPECT_FALSE(switch_pmap_hint_va_pa_aligned(0x180000000ULL, 0x90004000ULL));
    EXPECT_TRUE(switch_pmap_hint_same_phase(0x180004000ULL, 0x90004000ULL));
    EXPECT_TRUE(switch_pmap_hint_same_phase(0x18000C000ULL, 0x900FC000ULL));
    EXPECT_FALSE(switch_pmap_hint_same_phase(0x180004000ULL, 0x90008000ULL));
    EXPECT_TRUE(switch_pmap_hint_preempt_safe(0x180000000ULL));
    EXPECT_FALSE(switch_pmap_hint_preempt_safe(0x180004000ULL));
    EXPECT_FALSE(switch_pmap_hint_preempt_safe(0x180008000ULL));
    EXPECT_FALSE(switch_pmap_hint_preempt_safe(0x18000C000ULL));
    EXPECT_EQ(switch_pmap_hint_block_va(0x18001C000ULL), 0x180010000ULL);

    alignas(128) uint64_t block[SWITCH_PMAP_HINT_HW_PTES] = {};
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        EXPECT_EQ(switch_pmap_hint_block_base(&block[i]), &block[0]);
    }

    // Verify 2-bit object phase aligns every 16 KiB VM page inside 64 KiB blocks.
    constexpr uint32_t kShift16K = 14u;
    for (uint64_t va_slot = 0; va_slot < 4; ++va_slot) {
        for (uint64_t obj_slot = 0; obj_slot < 4; ++obj_slot) {
            const uint64_t va_base = 0x180000000ULL + (va_slot << kShift16K);
            const uint64_t obj_base = 0x40000ULL + (obj_slot << kShift16K);
            const uint8_t phase = switch_vm_contig_phase(va_base, obj_base, kShift16K);
            for (uint64_t step = 0; step < 8; ++step) {
                const uint64_t va = va_base + (step << kShift16K);
                const uint64_t off = obj_base + (step << kShift16K);
                EXPECT_EQ(switch_vm_contig_subpage(off, phase, kShift16K), (va >> kShift16K) & 3ULL);
                uint64_t block_off = 0;
                ASSERT_TRUE(switch_vm_contig_block_start(off, phase, kShift16K, &block_off));
                EXPECT_EQ(switch_vm_contig_subpage(block_off, phase, kShift16K), 0u);
                EXPECT_EQ(switch_vm_contig_block_id(off, phase, kShift16K),
                          switch_vm_contig_block_id(block_off, phase, kShift16K));
            }
        }
    }

    // Underflow guard when obj_offset < slot * PAGE_SIZE.
    uint64_t out = 0xdeadbeefULL;
    EXPECT_FALSE(switch_vm_contig_block_start(0x0000ULL, 1u, kShift16K, &out));
    EXPECT_FALSE(switch_vm_contig_block_start(0x4000ULL, 2u, kShift16K, &out));
    EXPECT_TRUE(switch_vm_contig_block_start(0x4000ULL, 3u, kShift16K, &out));
    EXPECT_EQ(out, 0x4000ULL);
    EXPECT_EQ(switch_vm_contig_phase(0x10000ULL, 0x20000ULL, 16u), 0u);
    EXPECT_EQ(switch_vm_contig_subpage(0x20000ULL, 3u, 16u), 0u);
}

TEST(SwitchPmapHint, PromoteAndRejectInvalidBlocks)
{
    BbmHarness h;
    constexpr uint64_t kVa = 0x180040000ULL;
    constexpr uint64_t kPa = 0x90040000ULL;
    h.fillContiguous(kPa, kAttrRoRxGlobal, false);
    h.resetLog();

    uint64_t base_pa = 0;
    ASSERT_TRUE(switch_pmap_hint_block_can_promote(h.ptes, &base_pa));
    EXPECT_EQ(base_pa, kPa);
    EXPECT_FALSE(switch_pmap_hint_block_has_hint(h.ptes));

    ASSERT_TRUE(switch_pmap_hint_promote_block(h.ptes, kVa + 0x4000ULL, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedBbmPhases);
    EXPECT_EQ(h.break_writes, SWITCH_PMAP_HINT_HW_PTES);
    EXPECT_EQ(h.make_writes, SWITCH_PMAP_HINT_HW_PTES);
    EXPECT_EQ(h.tlbi_count, 1u);
    EXPECT_EQ(h.last_tlbi_va, kVa);
    EXPECT_TRUE(switch_pmap_hint_block_valid_hinted(h.ptes, &base_pa));
    EXPECT_EQ(base_pa, kPa);

    // Re-promoting an already-hinted block is a no-op with zero BBM operations.
    h.resetLog();
    EXPECT_FALSE(switch_pmap_hint_promote_block(h.ptes, kVa, &BbmHarness::kOps, &h));
    EXPECT_TRUE(h.phases.empty());
    EXPECT_EQ(h.tlbi_count, 0u);

    auto expectRejected = [&](auto mutate) {
        h.fillContiguous(kPa, kAttrRoRxGlobal, false);
        mutate(h.ptes);
        h.resetLog();
        EXPECT_FALSE(switch_pmap_hint_block_can_promote(h.ptes, nullptr));
        EXPECT_FALSE(switch_pmap_hint_promote_block(h.ptes, kVa, &BbmHarness::kOps, &h));
        EXPECT_TRUE(h.phases.empty());
    };

    expectRejected([](uint64_t *p) {
        for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
            p[i] = ((kPa + 0x4000ULL) + ((uint64_t)i << 12)) | kAttrRoRxGlobal;
        }
    });
    expectRejected([](uint64_t *p) {
        p[7] += 0x1000ULL;
    });
    expectRejected([](uint64_t *p) {
        p[15] = SWITCH_PMAP_PTE_EMPTY;
    });
    expectRejected([](uint64_t *p) {
        p[0] = SWITCH_PMAP_PTE_COMPRESSED_MASK;
    });
    expectRejected([](uint64_t *p) {
        p[3] &= ~SWITCH_PMAP_PTE_AF_BIT;
    });
    expectRejected([](uint64_t *p) {
        p[0] |= SWITCH_PMAP_PTE_WRITEABLE_BIT;
    });
    expectRejected([](uint64_t *p) {
        p[12] |= SWITCH_PMAP_PTE_NG_BIT;
    });
    expectRejected([](uint64_t *p) {
        p[8] |= SWITCH_PMAP_PTE_NX_BIT;
    });
    expectRejected([](uint64_t *p) {
        p[4] |= SWITCH_PMAP_PTE_WIRED_BIT;
    });
    expectRejected([](uint64_t *p) {
        p[2] |= SWITCH_PMAP_HINT_BIT;
    });
    expectRejected([](uint64_t *p) {
        p[1] ^= (1ULL << 2);
    });
    expectRejected([](uint64_t *p) {
        p[1] ^= (1ULL << 8);
    });
}

TEST(SwitchPmapHint, UnfoldFullAndSubrangeAndSetNgLifecycle)
{
    BbmHarness h;
    constexpr uint64_t kVa = 0x180080000ULL;
    constexpr uint64_t kPa = 0x90080000ULL;

    // 1. Promote global RO/RX block.
    h.fillContiguous(kPa, kAttrRoRxGlobal, false);
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_promote_block(h.ptes, kVa, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);

    // 2. Unnest nG 0 -> 1 with BBM preserving ARM_PTE_HINT.
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_set_ng_block(h.ptes, kVa + 0x8000ULL, true, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedBbmPhases);
    EXPECT_EQ(h.last_tlbi_va, kVa);
    EXPECT_TRUE(switch_pmap_hint_block_valid_hinted(h.ptes, nullptr));
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        EXPECT_NE(h.ptes[i] & SWITCH_PMAP_PTE_NG_BIT, 0ULL);
        EXPECT_NE(h.ptes[i] & SWITCH_PMAP_HINT_BIT, 0ULL);
    }

    // Re-running set_ng when nG is already 1 is a no-op.
    h.resetLog();
    EXPECT_FALSE(switch_pmap_hint_set_ng_block(h.ptes, kVa, true, &BbmHarness::kOps, &h));
    EXPECT_TRUE(h.phases.empty());

    // 3. Partial 16 KiB unmap in the middle (slots 4..7 cleared, others preserved without HINT).
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_unfold_subrange(h.ptes, kVa, 4u, 4u, nullptr, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedBbmPhases);
    EXPECT_EQ(h.make_writes, 12u);
    EXPECT_FALSE(switch_pmap_hint_block_has_hint(h.ptes));
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        if (i >= 4u && i < 8u) {
            EXPECT_EQ(h.ptes[i], SWITCH_PMAP_PTE_EMPTY);
        } else {
            EXPECT_EQ(h.ptes[i], (kPa + ((uint64_t)i << 12)) | kAttrRoRxGlobal | SWITCH_PMAP_PTE_NG_BIT);
        }
    }

    // 4. Restore slots 4..7 and re-promote cleanly.
    for (uint32_t i = 4u; i < 8u; ++i) {
        h.ptes[i] = (kPa + ((uint64_t)i << 12)) | kAttrRoRxGlobal | SWITCH_PMAP_PTE_NG_BIT;
    }
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_promote_block(h.ptes, kVa, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_TRUE(switch_pmap_hint_block_valid_hinted(h.ptes, nullptr));

    // 5. Partial subrange replacement (e.g. COW) strips HINT even if passed in replacement.
    uint64_t cow[4];
    for (uint32_t i = 0; i < 4u; ++i) {
        cow[i] = (0xA0000000ULL + ((uint64_t)i << 12)) | kAttrRoNxNonGlobal | SWITCH_PMAP_HINT_BIT;
    }
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_unfold_subrange(h.ptes, kVa, 8u, 4u, cow, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_FALSE(switch_pmap_hint_block_has_hint(h.ptes));
    for (uint32_t i = 0; i < 4u; ++i) {
        EXPECT_EQ(h.ptes[8u + i], (0xA0000000ULL + ((uint64_t)i << 12)) | kAttrRoNxNonGlobal);
    }

    // Out-of-bounds subrange returns false without touching PTEs.
    h.fillContiguous(kPa, kAttrRoNxNonGlobal, true);
    h.resetLog();
    EXPECT_FALSE(switch_pmap_hint_unfold_subrange(h.ptes, kVa, 14u, 4u, nullptr, &BbmHarness::kOps, &h));
    EXPECT_TRUE(h.phases.empty());

    // 6. Full unfold and idempotence.
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_unfold_block(h.ptes, kVa + 0xC000ULL, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedBbmPhases);
    EXPECT_FALSE(switch_pmap_hint_block_has_hint(h.ptes));

    h.resetLog();
    EXPECT_FALSE(switch_pmap_hint_unfold_block(h.ptes, kVa, &BbmHarness::kOps, &h));
    EXPECT_TRUE(h.phases.empty());

    // 7. Inconsistent hinted block during set_ng forces HINT off even when preserve_hint=true.
    h.fillContiguous(kPa, kAttrRoRxGlobal, true);
    h.ptes[11] = SWITCH_PMAP_PTE_EMPTY;
    h.resetLog();
    ASSERT_TRUE(switch_pmap_hint_set_ng_block(h.ptes, kVa, true, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_FALSE(switch_pmap_hint_block_has_hint(h.ptes));
    EXPECT_EQ(h.ptes[11], SWITCH_PMAP_PTE_EMPTY);
    EXPECT_NE(h.ptes[0] & SWITCH_PMAP_PTE_NG_BIT, 0ULL);
}

TEST(SwitchPmapHint, InstallInvalidatesTheEmptySlotsBeforeMakingThem)
{
    const uint64_t kVa = 0x280010000ULL;
    const uint64_t kBase = 0x90040000ULL | kAttrRoNxNonGlobal | SWITCH_PMAP_HINT_BIT;

    BbmHarness h;
    h.resetLog(true);
    ASSERT_TRUE(switch_pmap_hint_install_block(h.ptes, kVa, kBase, &BbmHarness::kOps, &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.phases, kExpectedBbmPhases);
    EXPECT_EQ(h.tlbi_count, 1u);
    EXPECT_EQ(h.last_tlbi_va, kVa);
    EXPECT_EQ(h.make_writes, SWITCH_PMAP_HINT_HW_PTES);
    EXPECT_TRUE(switch_pmap_hint_block_valid_hinted(h.ptes, nullptr));
    for (uint32_t i = 0; i < SWITCH_PMAP_HINT_HW_PTES; ++i) {
        EXPECT_EQ(h.ptes[i], kBase + ((uint64_t)i << SWITCH_PMAP_HINT_HW_SHIFT));
    }

    BbmHarness occupied;
    occupied.resetLog(true);
    occupied.ptes[5] = 0x90045000ULL | kAttrRoNxNonGlobal;
    EXPECT_FALSE(switch_pmap_hint_install_block(occupied.ptes, kVa, kBase, &BbmHarness::kOps, &occupied));
    EXPECT_TRUE(occupied.phases.empty());
    EXPECT_EQ(occupied.ptes[0], SWITCH_PMAP_PTE_EMPTY);

    BbmHarness bad;
    bad.resetLog(true);
    EXPECT_FALSE(switch_pmap_hint_install_block(bad.ptes, kVa, kBase & ~SWITCH_PMAP_HINT_BIT, &BbmHarness::kOps, &bad));
    EXPECT_FALSE(switch_pmap_hint_install_block(bad.ptes, kVa, kBase + 0x4000ULL, &BbmHarness::kOps, &bad));
    EXPECT_TRUE(bad.phases.empty());
}

TEST(SwitchPmapHintSource, HintedInstallGoesThroughTheTransitionInBothTrees)
{
    for (const char *tree : {"../xnu-12377.121.6", "../xnu-10063.141.1"}) {
        SCOPED_TRACE(tree);
        const std::string pmapC = SourceText(std::string(tree) + "/osfmk/arm/pmap/pmap.c");
        const std::string install = Between(
            pmapC, "(void)pmap; (void)va; (void)pa; (void)prot; (void)attr; (void)wired;", "#endif /* !XNU_MONITOR */");
        ASSERT_FALSE(install.empty());
        EXPECT_NE(install.find("switch_pmap_hint_install_block("), std::string::npos);
        EXPECT_EQ(install.find("os_atomic_store("), std::string::npos);
        EXPECT_EQ(install.find("write_pte"), std::string::npos);
    }
}

TEST(SwitchPmapHintSource, DualXnuAndSwitchWiring)
{
    for (const char *tree : {"../xnu-12377.121.6", "../xnu-10063.141.1"}) {
        SCOPED_TRACE(tree);
        const std::string root(tree);
        const std::string pmapC = SourceText(root + "/osfmk/arm/pmap/pmap.c");
        const std::string pmapH = SourceText(root + "/osfmk/vm/pmap.h");
        const std::string vmRes = SourceText(root + "/osfmk/vm/vm_resident.c");
        const std::string vmPageH = SourceText(root + "/osfmk/vm/vm_page.h");
        const std::string vmPageout = SourceText(root + "/osfmk/vm/vm_pageout.c");
        const std::string hostC = SourceText(root + "/osfmk/kern/host.c");
        const std::string vmFault = SourceText(root + "/osfmk/vm/vm_fault.c");
        const std::string vmSr = SourceText(root + "/osfmk/vm/vm_shared_region.c");
        const std::string iomd = SourceText(root + "/iokit/Kernel/IOMemoryDescriptor.cpp");

        // Tier 1: pmap_disconnect_batch + split TLBI thresholds (64 user / 256 global).
        EXPECT_NE(pmapH.find("pmap_disconnect_batch"), std::string::npos);
        EXPECT_NE(pmapC.find("#include <switch/pmap_hint.h>"), std::string::npos);
        EXPECT_NE(pmapC.find("#define ARM64_USER_FULL_TLB_FLUSH_THRESHOLD   64"), std::string::npos);
        EXPECT_NE(pmapC.find("#define ARM64_GLOBAL_FULL_TLB_FLUSH_THRESHOLD 256"), std::string::npos);
        EXPECT_NE(pmapC.find("pmap_disconnect_batch("), std::string::npos);

        // Tier 2: unmanaged phys_contiguous 64 KiB alignment + fast path, preserving Batch 1B-1 cppvFsnk removal.
        EXPECT_NE(pmapC.find("switch_pmap_enter_unmanaged_hint64("), std::string::npos);
        EXPECT_NE(iomd.find("IOMemoryDescriptorMapAllocAligned("), std::string::npos);
        EXPECT_NE(iomd.find("alignMask = (64ULL << 10) - 1;"), std::string::npos);
        const std::string readBytes =
            Between(iomd, "IOMemoryDescriptor::readBytes\n", "IOMemoryDescriptor::writeBytes\n");
        EXPECT_EQ(readBytes.find("cppvFsnk"), std::string::npos);

        // Tier 3: BBM transitions, PV unfold, preemption guards, nG flip, and O(1) bounded-split buddy reserve.
        EXPECT_NE(pmapC.find("switch_pmap_hint_unfold_locked("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_hint_promote_locked("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_hint_set_ng_locked("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_pv_unfold_hints("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_pv_unfold_hints_ex("), std::string::npos);
        EXPECT_NE(pmapC.find("switch_pmap_hint_preempt_safe("), std::string::npos);

        // Regression guards: PV unfold never pins/destroys pmaps or drops inflight_disconnect;
        // arm_fast_fault_internal never re-promotes live hinted blocks; arm_clear_fast_fault asserts !HINT.
        EXPECT_EQ(pmapC.find("switch_pmap_try_ref"), std::string::npos);
        EXPECT_EQ(pmapC.find("switch_pmap_drop_ref"), std::string::npos);
        const std::string unfoldEx = Between(pmapC, "switch_pmap_pv_unfold_hints_ex(",
                                             "\nstatic MARK_AS_PMAP_TEXT void\nswitch_pmap_pv_unfold_hints(");
        EXPECT_FALSE(unfoldEx.empty());
        EXPECT_EQ(unfoldEx.find("inflight_disconnect"), std::string::npos);
        EXPECT_EQ(unfoldEx.find("pmap_destroy_internal"), std::string::npos);
        const std::string fastFault = Between(pmapC, "arm_fast_fault_internal(", "\nkern_return_t\narm_fast_fault(");
        EXPECT_FALSE(fastFault.empty());
        EXPECT_EQ(fastFault.find("switch_pmap_hint_promote_locked"), std::string::npos);
        EXPECT_NE(fastFault.find("switch_pmap_pv_fast_fault_needs_unfold_locked("), std::string::npos);
        const std::string clearFf =
            Between(pmapC, "arm_clear_fast_fault(", "\nMARK_AS_PMAP_TEXT kern_return_t\narm_fast_fault_internal(");
        EXPECT_FALSE(clearFf.empty());
        EXPECT_NE(clearFf.find("assert((spte & ARM_PTE_HINT) == 0ULL);"), std::string::npos);
        const std::string discBatch =
            Between(pmapC, "pmap_disconnect_batch(", "\nunsigned int\npmap_cache_attributes(");
        EXPECT_FALSE(discBatch.empty());
        EXPECT_NE(discBatch.find("switch_pmap_pv_unfold_hints_ex(pai, SWITCH_PV_UNFOLD_ALL, 0, true)"),
                  std::string::npos);

        EXPECT_NE(vmRes.find("switch_contig64_queue"), std::string::npos);
        EXPECT_NE(vmRes.find("switch_vm_contig64_ctx_enter("), std::string::npos);
        EXPECT_NE(vmRes.find("switch_vm_contig64_ctx_leave("), std::string::npos);
        EXPECT_NE(vmRes.find("vm_page_wire_count -= switch_vm_contig64_reserve_pages();"), std::string::npos);
        EXPECT_NE(vmRes.find("switch_vm_contig64_reserve_pages(void)"), std::string::npos);
        EXPECT_NE(vmRes.find("switch_vm_contig64_reclaim(unsigned int target_free)"), std::string::npos);
        EXPECT_NE(vmPageH.find("SWITCH_VM_CONTIG64_RESERVE_PAGES()"), std::string::npos);
        EXPECT_NE(vmPageout.find("switch_vm_contig64_reclaim("), std::string::npos);
        EXPECT_NE(hostC.find("SWITCH_VM_CONTIG64_RESERVE_PAGES()"), std::string::npos);
        const std::string availHeader =
            root.find("12377") != std::string::npos ? vmPageH : SourceText(root + "/osfmk/vm/vm_compressor.h");
        EXPECT_NE(availHeader.find("vm_page_free_count + SWITCH_VM_CONTIG64_RESERVE_PAGES()"), std::string::npos);
        EXPECT_NE(vmFault.find("vo_contig_eligible"), std::string::npos);
        EXPECT_NE(vmFault.find("switch_vm_contig64_ctx_enter("), std::string::npos);
        EXPECT_NE(vmSr.find("switch_sr_mark_contig_object("), std::string::npos);
    }

    // W4.3: tiled_fault.c uses pmap_disconnect_batch and relaxed per-page counts + single release on live counter.
    const std::string tiled = SourceText("../switch/vm/tiled_fault.c");
    EXPECT_NE(tiled.find("pmap_disconnect_batch("), std::string::npos);
    EXPECT_NE(tiled.find("__ATOMIC_RELAXED"), std::string::npos);
    EXPECT_NE(tiled.find("__ATOMIC_RELEASE"), std::string::npos);
    EXPECT_EQ(tiled.find("__ATOMIC_SEQ_CST"), std::string::npos);

    // Tier 2: GPU pool BOs >= 64 KiB aligned to 64 KiB.
    const std::string bo = SourceText("../../drivers/TegraGM20B/TegraGM20BUserClientBo.cpp");
    EXPECT_NE(bo.find("kHintBytes = 64ULL << 10"), std::string::npos);

    // Phase 3 B2 + D2a: iOS 27 (xnu-12377) L2 2 MiB nested blocks, BOLT wiring, and user-RAM ARM_PTE_HINT.
    const std::string pmap27 = SourceText("../xnu-12377.121.6/osfmk/arm/pmap/pmap.c");
    const std::string geom27 = SourceText("../xnu-12377.121.6/osfmk/arm/pmap/pmap_pt_geometry.h");
    const std::string sr27 = SourceText("../xnu-12377.121.6/osfmk/vm/vm_shared_region.c");
    const std::string res27 = SourceText("../xnu-12377.121.6/osfmk/vm/vm_resident.c");
    const std::string pmap17 = SourceText("../xnu-10063.141.1/osfmk/arm/pmap/pmap.c");
    const std::string freshMem = SourceText("../switch/iokit/fresh_memory.cpp");

    EXPECT_NE(pmap27.find("#include <switch/pmap_l2_block.h>"), std::string::npos);
    EXPECT_NE(pmap27.find("pmap_enter_nested_l2_block("), std::string::npos);
    EXPECT_NE(pmap27.find("ARM_TTE_BLOCK_NG"), std::string::npos);
    EXPECT_NE(pmap27.find("switch_pmap_l2_block_is_mapped("), std::string::npos);
    EXPECT_NE(pmap27.find("switch_pmap_l2_block_remove_locked("), std::string::npos);
    EXPECT_NE(pmap27.find("switch_pmap_l2_block_set_ng_locked("), std::string::npos);
    EXPECT_NE(pmap27.find("(pmap->type == PMAP_TYPE_USER && !(prot & VM_PROT_EXECUTE))"), std::string::npos);
    EXPECT_NE(geom27.find("if (cur_level == PMAP_TT_L2_LEVEL &&\n"
                          "\t\t\t    (pmap->type == PMAP_TYPE_NESTED || pmap->nested_pmap != NULL)) {\n"
                          "\t\t\t\treturn TT_ENTRY_NULL;"),
              std::string::npos);

    EXPECT_NE(sr27.find("#include <switch/bolt_arena.h>"), std::string::npos);
    EXPECT_NE(sr27.find("switch_shared_region_wire_bolt_arenas("), std::string::npos);
    EXPECT_NE(sr27.find("switch_shared_region_map_bolt_arenas("), std::string::npos);
    EXPECT_NE(sr27.find("pmap_enter_nested_l2_block("), std::string::npos);
    EXPECT_NE(sr27.find("SWITCH_BOLT_WIRED_CAP_BYTES"), std::string::npos);
    EXPECT_NE(sr27.find("switch_bolt_find_rx_mapping("), std::string::npos);
    EXPECT_NE(sr27.find("switch_bolt_plan_arena_ranges("), std::string::npos);
    const std::string srBolt = Between(sr27, "switch_bolt_wire_chunk(", "vm_shared_region_map_file(\n");
    EXPECT_FALSE(srBolt.empty());
    EXPECT_EQ(srBolt.find("Z_NOFAIL"), std::string::npos);
    EXPECT_NE(srBolt.find("switch_bolt_plan_overlaps("), std::string::npos);

    EXPECT_NE(res27.find("switch_contig64_pop_block(blk)"), std::string::npos);
    EXPECT_NE(freshMem.find("kHint64Bytes"), std::string::npos);

    // Deadlock guard in pmap_page_protect_options_with_flush_range on both trees; iOS 17 stays isolated from user-RAM promotion.
    for (const char *tree : {"../xnu-12377.121.6", "../xnu-10063.141.1"}) {
        const std::string pmapC = SourceText(std::string(tree) + "/osfmk/arm/pmap/pmap.c");
        const std::string pageProt =
            Between(pmapC, "pmap_page_protect_options_with_flush_range(", "\nvoid\npmap_page_protect_options(");
        EXPECT_NE(pageProt.find("if (__improbable(flush_range != NULL && switch_hint_managed_test(phys)))"),
                  std::string::npos)
            << tree;

        // cpm_allocate() returns pages with vmp_busy set; every wired shared-cache object must clear vmp_busy
        // through switch_shared_region_populate_wired_object() or vmtc_revalidate_lookup() / vm_fault spin forever.
        const std::string srC = SourceText(std::string(tree) + "/osfmk/vm/vm_shared_region.c");
        const std::string populateFn = Between(srC, "switch_shared_region_populate_wired_object(", "\nstatic bool\n");
        EXPECT_FALSE(populateFn.empty()) << tree;
        EXPECT_NE(populateFn.find("vm_page_insert_wired("), std::string::npos) << tree;
        EXPECT_NE(populateFn.find("assert(!m->vmp_wanted);"), std::string::npos) << tree;
        EXPECT_NE(populateFn.find("m->vmp_busy = FALSE;"), std::string::npos) << tree;
        const size_t firstInsert = srC.find("vm_page_insert_wired(");
        EXPECT_NE(firstInsert, std::string::npos) << tree;
        EXPECT_EQ(srC.find("vm_page_insert_wired(", firstInsert + 1), std::string::npos) << tree;
    }
    EXPECT_NE(pmap17.find("(pmap->type == PMAP_TYPE_USER && !pa_valid(pa) && !(prot & VM_PROT_EXECUTE))"),
              std::string::npos);
}

struct L2BbmHarness {
    uint64_t tte = 0;
    bool tlb_populated = false;
    bool seen_break_barrier = false;
    bool seen_tlbi = false;
    bool seen_tlbi_barrier = false;
    bool seen_make_barrier = false;
    bool conflict_detected = false;
    uint32_t tlbi_count = 0;
    uint64_t last_tlbi_va = 0;
    std::vector<switch_pmap_hint_phase_t> phases;
    switch_pmap_hint_phase_t cur_phase = SWITCH_PMAP_HINT_PHASE_IDLE;

    void reset(bool populated = true)
    {
        tlb_populated = populated;
        seen_break_barrier = false;
        seen_tlbi = false;
        seen_tlbi_barrier = false;
        seen_make_barrier = false;
        conflict_detected = false;
        tlbi_count = 0;
        last_tlbi_va = 0;
        phases.clear();
        cur_phase = SWITCH_PMAP_HINT_PHASE_IDLE;
    }

    static void WriteTte(void *ctx, uint64_t *tte_p, uint64_t val)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_MAKING && h->tlb_populated) {
            h->conflict_detected = true;
        }
        *tte_p = val;
    }

    static void DsbIshst(void *ctx)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BARRIER_BREAK) {
            h->seen_break_barrier = true;
        } else if (h->cur_phase == SWITCH_PMAP_HINT_PHASE_BARRIER_MAKE) {
            h->seen_make_barrier = true;
        }
    }

    static void Tlbi(void *ctx, uint64_t block_va)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (!h->seen_break_barrier || h->tte != SWITCH_PMAP_TTE_EMPTY) {
            h->conflict_detected = true;
        }
        h->seen_tlbi = true;
        h->tlbi_count++;
        h->last_tlbi_va = block_va;
    }

    static void DsbIshIsb(void *ctx)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        if (!h->seen_tlbi) {
            h->conflict_detected = true;
        }
        h->seen_tlbi_barrier = true;
        h->tlb_populated = false;
    }

    static void OnPhase(void *ctx, switch_pmap_hint_phase_t phase)
    {
        auto *h = static_cast<L2BbmHarness *>(ctx);
        h->cur_phase = phase;
        h->phases.push_back(phase);
    }

    static const switch_pmap_l2_bbm_ops_t &Ops()
    {
        static const switch_pmap_l2_bbm_ops_t ops = {
            .write_tte = WriteTte,
            .dsb_ishst = DsbIshst,
            .tlbi_l2_block = Tlbi,
            .dsb_ish_isb = DsbIshIsb,
            .on_phase = OnPhase,
        };
        return ops;
    }
};

constexpr uint64_t kL2RxBlockAttrs = SWITCH_PMAP_TTE_TYPE_BLOCK | (0x3ULL << 6) | (0x3ULL << 8) |
                                     SWITCH_PMAP_TTE_BLOCK_AF_BIT | SWITCH_PMAP_TTE_BLOCK_PNX_BIT;

TEST(SwitchPmapL2Block, InstallRemoveSetNgAndDemoteFollowStrictBbm)
{
    L2BbmHarness h;
    constexpr uint64_t kVa = 0x182000000ULL;
    constexpr uint64_t kPa = 0x90000000ULL;
    const uint64_t blockTte = kPa | kL2RxBlockAttrs;

    EXPECT_FALSE(switch_pmap_l2_block_install(&h.tte, kVa + 4096ULL, blockTte, &L2BbmHarness::Ops(), &h));
    EXPECT_FALSE(
        switch_pmap_l2_block_install(&h.tte, kVa, (kPa + 4096ULL) | kL2RxBlockAttrs, &L2BbmHarness::Ops(), &h));
    EXPECT_FALSE(switch_pmap_l2_block_install(&h.tte, kVa, kPa | SWITCH_PMAP_TTE_TYPE_TABLE, &L2BbmHarness::Ops(), &h));

    h.reset(false);
    ASSERT_TRUE(switch_pmap_l2_block_install(&h.tte, kVa, blockTte, &L2BbmHarness::Ops(), &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.tte, blockTte);
    EXPECT_TRUE(switch_pmap_l2_block_is_valid(h.tte));
    EXPECT_EQ(switch_pmap_l2_block_pa(h.tte), kPa);
    EXPECT_EQ(h.tlbi_count, 1u);
    EXPECT_EQ(h.last_tlbi_va, kVa);
    EXPECT_FALSE(switch_pmap_l2_block_install(&h.tte, kVa, blockTte, &L2BbmHarness::Ops(), &h));

    h.reset(true);
    ASSERT_TRUE(switch_pmap_l2_block_set_ng(&h.tte, kVa + 0x1234ULL, &L2BbmHarness::Ops(), &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.tte, blockTte | SWITCH_PMAP_TTE_BLOCK_NG_BIT);
    EXPECT_EQ(h.last_tlbi_va, kVa);
    h.reset(true);
    EXPECT_FALSE(switch_pmap_l2_block_set_ng(&h.tte, kVa, &L2BbmHarness::Ops(), &h));
    EXPECT_EQ(h.tlbi_count, 0u);

    std::array<uint64_t, SWITCH_PMAP_L2_HW_PTES> l3 = {};
    constexpr uint64_t kTableTte = 0x81234000ULL | SWITCH_PMAP_TTE_TYPE_TABLE;
    h.reset(true);
    ASSERT_TRUE(
        switch_pmap_l2_block_demote(&h.tte, kVa, kTableTte, l3.data(), kAttrRoRxGlobal, &L2BbmHarness::Ops(), &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.tte, kTableTte);
    for (uint32_t i = 0; i < SWITCH_PMAP_L2_HW_PTES; ++i) {
        EXPECT_EQ(l3[i] & SWITCH_PMAP_PTE_PA_MASK, kPa + (static_cast<uint64_t>(i) << 12));
        EXPECT_NE(l3[i] & SWITCH_PMAP_PTE_NG_BIT, 0ULL);
        EXPECT_EQ(l3[i] & SWITCH_PMAP_HINT_BIT, 0ULL);
    }

    h.tte = blockTte | SWITCH_PMAP_TTE_BLOCK_NG_BIT;
    h.reset(true);
    ASSERT_TRUE(switch_pmap_l2_block_remove(&h.tte, kVa + 0x8000ULL, &L2BbmHarness::Ops(), &h));
    EXPECT_FALSE(h.conflict_detected);
    EXPECT_EQ(h.tte, SWITCH_PMAP_TTE_EMPTY);
    EXPECT_EQ(h.last_tlbi_va, kVa);
    EXPECT_FALSE(switch_pmap_l2_block_remove(&h.tte, kVa, &L2BbmHarness::Ops(), &h));
}

TEST(SwitchBoltArena, TableValidationAcceptsValidAndRejectsCorrupt)
{
    switch_bolt_arena_table tbl = {};
    tbl.magic = SWITCH_BOLT_ARENA_MAGIC;
    tbl.version = SWITCH_BOLT_ARENA_VERSION;
    tbl.count = 2;
    tbl.hdr_unslid_va = 0x1800bb000ULL;
    tbl.entries[0] = {0x182000000ULL, SWITCH_BOLT_L2_BLOCK_BYTES, SWITCH_BOLT_ARENA_FLAG_L2_2M, 42, 1u << 20};
    tbl.entries[1] = {0x184100000ULL, SWITCH_BOLT_HINT64_BYTES * 4, SWITCH_BOLT_ARENA_FLAG_HINT64, 15, 200u << 10};
    EXPECT_TRUE(switch_bolt_arena_table_valid(&tbl, 0x1800bb000ULL));
    EXPECT_FALSE(switch_bolt_arena_table_valid(&tbl, 0x1800bc000ULL));

    auto bad = tbl;
    bad.magic ^= 1ULL;
    EXPECT_FALSE(switch_bolt_arena_table_valid(&bad, 0x1800bb000ULL));

    bad = tbl;
    bad.entries[0].unslid_va += 0x10000ULL;
    EXPECT_FALSE(switch_bolt_arena_table_valid(&bad, 0x1800bb000ULL));

    bad = tbl;
    bad.entries[1].unslid_va = 0x182100000ULL;
    EXPECT_FALSE(switch_bolt_arena_table_valid(&bad, 0x1800bb000ULL));

    bad = tbl;
    bad.entries[1].hot_bytes = bad.entries[1].size + 4;
    EXPECT_FALSE(switch_bolt_arena_table_valid(&bad, 0x1800bb000ULL));

    bad = tbl;
    bad.count = SWITCH_BOLT_ARENA_MAX + 1u;
    EXPECT_FALSE(switch_bolt_arena_table_valid(&bad, 0x1800bb000ULL));
}

TEST(SwitchBoltArena, CoveringPlanPreservesL2AcrossSlidesAndClampsToRxMapping)
{
    constexpr uint64_t kL2 = SWITCH_BOLT_L2_BLOCK_BYTES;
    constexpr uint64_t kH64 = SWITCH_BOLT_HINT64_BYTES;

    {
        const uint64_t rx_lo = 0x2c0000000ULL;
        const uint64_t rx_hi = 0x2f0000000ULL;
        const auto r = switch_bolt_plan_arena_ranges(0x2cf200000ULL, 0x2cf400000ULL, rx_lo, rx_hi, true);
        EXPECT_EQ(r.l2_start, 0x2cf200000ULL);
        EXPECT_EQ(r.l2_end, 0x2cf400000ULL);
        EXPECT_EQ(r.prefix_hint_start, r.prefix_hint_end);
        EXPECT_EQ(r.suffix_hint_start, r.suffix_hint_end);
    }

    for (const uint64_t slide : {0x4000ULL, 0x54000ULL, 0x100000ULL, 0x1fc000ULL}) {
        const uint64_t rx_lo = 0x2c0000000ULL + slide;
        const uint64_t rx_hi = 0x2f0000000ULL + slide;
        const uint64_t start = 0x2cf200000ULL + slide;
        const uint64_t end = start + kL2;
        const auto r = switch_bolt_plan_arena_ranges(start, end, rx_lo, rx_hi, true);
        EXPECT_EQ(r.l2_start, 0x2cf200000ULL);
        EXPECT_EQ(r.l2_end, 0x2cf600000ULL);
        EXPECT_GE(r.l2_start, rx_lo);
        EXPECT_LE(r.l2_end, rx_hi);
        EXPECT_LE(r.l2_start, start);
        EXPECT_GE(r.l2_end, end);
        EXPECT_EQ(r.prefix_hint_start, r.prefix_hint_end);
        EXPECT_EQ(r.suffix_hint_start, r.suffix_hint_end);
    }

    {
        const uint64_t rx_lo = 0x180010000ULL;
        const uint64_t rx_hi = 0x180430000ULL;
        const auto r = switch_bolt_plan_arena_ranges(0x180010000ULL, 0x180430000ULL, rx_lo, rx_hi, true);
        EXPECT_EQ(r.l2_start, 0x180200000ULL);
        EXPECT_EQ(r.l2_end, 0x180400000ULL);
        EXPECT_EQ(r.prefix_hint_start, 0x180010000ULL);
        EXPECT_EQ(r.prefix_hint_end, 0x180200000ULL);
        EXPECT_EQ(r.suffix_hint_start, 0x180400000ULL);
        EXPECT_EQ(r.suffix_hint_end, 0x180430000ULL);
    }

    {
        const uint64_t rx_lo = 0x180004000ULL;
        const uint64_t rx_hi = 0x1801fc000ULL;
        const auto r = switch_bolt_plan_arena_ranges(0x180014000ULL, 0x180114000ULL, rx_lo, rx_hi, true);
        EXPECT_EQ(r.l2_start, r.l2_end);
        EXPECT_EQ(r.prefix_hint_start, 0x180010000ULL);
        EXPECT_EQ(r.prefix_hint_end, 0x180120000ULL);
        EXPECT_GE(r.prefix_hint_start, rx_lo);
        EXPECT_LE(r.prefix_hint_end, rx_hi);
        EXPECT_EQ(r.suffix_hint_start, r.suffix_hint_end);
    }

    {
        const uint64_t rx_lo = 0x2c0004000ULL;
        const uint64_t rx_hi = 0x2d0004000ULL;
        const uint64_t start = 0x2c1004000ULL;
        const auto r = switch_bolt_plan_arena_ranges(start, start + kH64, rx_lo, rx_hi, false);
        EXPECT_EQ(r.l2_start, r.l2_end);
        EXPECT_EQ(r.prefix_hint_start, 0x2c1000000ULL);
        EXPECT_EQ(r.prefix_hint_end, 0x2c1020000ULL);
    }

    {
        const auto empty =
            switch_bolt_plan_arena_ranges(0x200000000ULL, 0x200200000ULL, 0x200010000ULL, 0x200400000ULL, true);
        EXPECT_EQ(empty.l2_start, empty.l2_end);
        EXPECT_EQ(empty.prefix_hint_start, empty.prefix_hint_end);
        EXPECT_EQ(empty.suffix_hint_start, empty.suffix_hint_end);
    }
}

}  // namespace
