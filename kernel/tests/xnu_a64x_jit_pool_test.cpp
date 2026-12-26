// SPDX-License-Identifier: GPL-2.0-only
#include <cstdint>
#include <string>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "bazel/testing/source_text.h"
#include "switch/a64x_jit_pool.h"

namespace {

using ::testing::HasSubstr;

TEST(XnuA64xJitPool, RangeBoundsAndAlignment)
{
    constexpr uint64_t base = 0x180000000ull;
    EXPECT_TRUE(a64x_jit_va_in_range(base, base));
    EXPECT_TRUE(a64x_jit_va_in_range(base, base + A64X_JIT_MAX_REACH));
    EXPECT_TRUE(a64x_jit_va_in_range(base, base - A64X_JIT_MAX_REACH));
    EXPECT_FALSE(a64x_jit_va_in_range(base, base + A64X_JIT_MAX_REACH + 4));
    EXPECT_FALSE(a64x_jit_va_in_range(base, base - A64X_JIT_MAX_REACH - 4));
    EXPECT_FALSE(a64x_jit_va_in_range(base + 2, base + 4));
    EXPECT_FALSE(a64x_jit_va_in_range(base, base + 2));
}

TEST(XnuA64xJitPool, SlabSelectionAndCap)
{
    struct a64x_jit_pool_state st = {};
    constexpr uint64_t pc1 = 0x200000000ull;
    constexpr uint64_t pc2 = 0x400000000ull;

    EXPECT_EQ(a64x_jit_pool_find_slab(&st, pc1, 8), -1);
    EXPECT_TRUE(a64x_jit_pool_add_slab(&st, pc1 + 0x100000ull, 0x1000, 16));
    EXPECT_EQ(a64x_jit_pool_find_slab(&st, pc1, 8), 0);
    EXPECT_EQ(a64x_jit_pool_find_slab(&st, pc2, 8), -1);

    st.slabs[0].used_words = 12;
    EXPECT_EQ(a64x_jit_pool_find_slab(&st, pc1, 4), 0);
    EXPECT_EQ(a64x_jit_pool_find_slab(&st, pc1, 5), -1);

    EXPECT_TRUE(a64x_jit_pool_add_slab(&st, pc2 - 0x200000ull, 0x2000, 32));
    EXPECT_EQ(a64x_jit_pool_find_slab(&st, pc2, 16), 1);

    EXPECT_TRUE(a64x_jit_pool_add_slab(&st, pc1 + 0x200000ull, 0x3000, 32));
    EXPECT_TRUE(a64x_jit_pool_add_slab(&st, pc1 + 0x300000ull, 0x4000, 32));
    EXPECT_FALSE(a64x_jit_pool_add_slab(&st, pc1 + 0x400000ull, 0x5000, 32));
    EXPECT_EQ(st.nslabs, A64X_JIT_MAX_SLABS);
}

TEST(XnuA64xJitPool, DedupMatchesPcAndInstruction)
{
    struct a64x_jit_pool_state st = {};
    constexpr uint64_t pc = 0x280001234ull;
    constexpr uint32_t insn_a = 0xF8E00020u;
    constexpr uint32_t insn_b = 0xC8E0FC20u;

    uint64_t stub_va = 0;
    uint32_t nwords = 0;
    EXPECT_FALSE(a64x_jit_pool_find_dedup(&st, pc, insn_a, &stub_va, &nwords));

    a64x_jit_pool_record_dedup(&st, pc, insn_a, 0x281000000ull, 7);
    EXPECT_TRUE(a64x_jit_pool_find_dedup(&st, pc, insn_a, &stub_va, &nwords));
    EXPECT_EQ(stub_va, 0x281000000ull);
    EXPECT_EQ(nwords, 7u);

    // Same PC rewritten by JIT to a different instruction must not alias the old stub.
    EXPECT_FALSE(a64x_jit_pool_find_dedup(&st, pc, insn_b, &stub_va, &nwords));
    a64x_jit_pool_record_dedup(&st, pc, insn_b, 0x28100001Cull, 9);
    EXPECT_TRUE(a64x_jit_pool_find_dedup(&st, pc, insn_b, &stub_va, &nwords));
    EXPECT_EQ(stub_va, 0x28100001Cull);
    EXPECT_EQ(nwords, 9u);
    EXPECT_TRUE(a64x_jit_pool_find_dedup(&st, pc, insn_a, &stub_va, &nwords));
    EXPECT_EQ(stub_va, 0x281000000ull);
}

TEST(XnuA64xJitPool, GapCandidatePicksAlignedClosestSlot)
{
    uint64_t win_lo = 0, win_hi = 0;
    constexpr uint64_t pc = 0x300000000ull;
    a64x_jit_pool_search_window(pc, 0x100000000ull, 0x800000000ull, &win_lo, &win_hi);
    EXPECT_EQ(win_lo, pc - A64X_JIT_MAX_REACH);
    EXPECT_EQ(win_hi, pc + A64X_JIT_MAX_REACH);

    uint64_t cand = 0;
    // Gap above PC chooses lowest aligned address.
    EXPECT_TRUE(a64x_jit_pool_gap_candidate(pc, pc + 0x12000ull, pc + 0x100000ull, win_lo, win_hi, A64X_JIT_SLAB_SIZE,
                                            A64X_JIT_SLAB_SIZE, &cand));
    EXPECT_EQ(cand, pc + 0x20000ull);

    // Gap below PC chooses highest aligned address so it stays closest to PC.
    EXPECT_TRUE(a64x_jit_pool_gap_candidate(pc, pc - 0x200000ull, pc - 0x14000ull, win_lo, win_hi, A64X_JIT_SLAB_SIZE,
                                            A64X_JIT_SLAB_SIZE, &cand));
    EXPECT_EQ(cand, pc - 0x30000ull);

    // Gap smaller than aligned slab is rejected.
    EXPECT_FALSE(a64x_jit_pool_gap_candidate(pc, pc + 0x14000ull, pc + 0x24000ull, win_lo, win_hi, A64X_JIT_SLAB_SIZE,
                                             A64X_JIT_SLAB_SIZE, &cand));

    // Near-zero and near-max windows never underflow or overflow.
    a64x_jit_pool_search_window(0x10000ull, 0x4000ull, 0x40000000ull, &win_lo, &win_hi);
    EXPECT_EQ(win_lo, 0x4000ull);
    a64x_jit_pool_search_window(UINT64_MAX - 0x10000ull, 0x4000ull, UINT64_MAX - 0x4000ull, &win_lo, &win_hi);
    EXPECT_EQ(win_hi, UINT64_MAX - 0x4000ull);
}

TEST(XnuA64xJitPoolSource, KernelInvariantsHold)
{
    const std::string jit = switch_ios::test::SourceText("../switch/translate/a64x_jit.c");
    const std::string vm_map = switch_ios::test::SourceText("../xnu-12377.121.6/osfmk/vm/vm_map.c");
    const std::string copyio = switch_ios::test::SourceText("../xnu-12377.121.6/osfmk/arm64/copyio.c");

    // Never assume registers are dead in dynamically repatched MAP_JIT code, and never use Z_NOFAIL.
    EXPECT_EQ(jit.find("Z_NOFAIL"), std::string::npos);
    EXPECT_THAT(jit, HasSubstr("a64x_stub_v(w, (uint64_t)pc, stub_va, 0, 0, false"));
    const size_t sync_pos = jit.find("SWITCH_UCM_SYNC_I");
    const size_t dedup_pos = jit.find("a64x_jit_pool_record_dedup");
    ASSERT_NE(sync_pos, std::string::npos);
    ASSERT_NE(dedup_pos, std::string::npos);
    EXPECT_LT(sync_pos, dedup_pos);

    // vm_map maps user slabs strictly R-X with CS bypass set before unlocking, and tears down on map destroy.
    const std::string alloc_fn = switch_ios::test::Body(vm_map, "a64x_vm_map_alloc_jit_slab(");
    ASSERT_FALSE(alloc_fn.empty());
    EXPECT_THAT(alloc_fn, HasSubstr("VM_MAP_KERNEL_FLAGS_DATA_SHARED_ANYWHERE("));
    EXPECT_EQ(alloc_fn.find("VM_MAP_KERNEL_FLAGS_ANYWHERE("), std::string::npos);
    EXPECT_THAT(alloc_fn, HasSubstr("VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE"));
    EXPECT_THAT(alloc_fn, HasSubstr("vmkf_keep_map_ilocked = true"));
    EXPECT_THAT(alloc_fn, HasSubstr("entry->vme_resilient_codesign = TRUE"));
    EXPECT_THAT(switch_ios::test::Body(vm_map, "vm_map_destroy_options("), HasSubstr("a64x_jit_pool_destroy(map);"));

    // a64x_pc_is_jit only matches writable user MAP_JIT regions, never kernel R-X stub slabs.
    EXPECT_THAT(switch_ios::test::Body(copyio, "a64x_pc_is_jit("), HasSubstr("entry->max_protection & VM_PROT_WRITE"));
}

}  // namespace
