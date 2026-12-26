// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"
#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;
using ::testing::HasSubstr;

constexpr const char *kSplicePath = "translate/arm64e/native/jsc/jsc_jit_24b119.a64xsplice";

struct FakeAssemblerBuffer {
    uint8_t *m_buffer;
    uint8_t pad0[136];
    uint32_t m_index;
    uint32_t pad1;
    uint64_t m_hash;
    uint64_t pad2;
    uint32_t *m_hashBuffer;
};

static_assert(offsetof(FakeAssemblerBuffer, m_buffer) == 0);
static_assert(offsetof(FakeAssemblerBuffer, m_index) == 144);
static_assert(offsetof(FakeAssemblerBuffer, m_hash) == 152);
static_assert(offsetof(FakeAssemblerBuffer, m_hashBuffer) == 168);

uint32_t expectedRewrite(uint32_t w)
{
    uint32_t out = w;
    if (a64x_rewrite1(w, &out))
        return out;
    return w;
}

std::vector<uint32_t> buildInstructionCorpus()
{
    std::vector<uint32_t> v = {
        // PAC returns
        0xD65F0BFFu,  // retaa
        0xD65F0FFFu,  // retab
        // PAC data processing (PACIA..AUTDZB, XPACI/XPACD)
        0xDAC10000u,  // pacia x0, x0
        0xDAC10420u,  // pacib x0, x1
        0xDAC10A11u,  // pacda x17, x16
        0xDAC10E30u,  // pacdb x16, x17
        0xDAC11000u,  // autia x0, x0
        0xDAC114DEu,  // autib x30, x6
        0xDAC11A30u,  // autda x16, x17
        0xDAC11E30u,  // autdb x16, x17
        0xDAC123F0u,  // paciza x16
        0xDAC127F1u,  // pacizb x17
        0xDAC12BF2u,  // pacdza x18
        0xDAC12FF3u,  // pacdzb x19
        0xDAC133F0u,  // autiza x16
        0xDAC137F1u,  // autizb x17
        0xDAC13BF2u,  // autdza x18
        0xDAC13FF3u,  // autdzb x19
        0xDAC143E9u,  // xpaci x9
        0xDAC147F1u,  // xpacd x17
        // Unallocated near BRAAZ/BLRAAZ (Z=0, Rm != 31): must pass through unchanged
        0xD61F0800u,
        0xD63F0801u,
        // Normal ARMv8.0 instructions & HINT PACs (must pass through unchanged)
        0xD503201Fu,  // nop
        0xD503237Fu,  // pacibsp (HINT)
        0xD50323FFu,  // autibsp (HINT)
        0xD503215Fu,  // pacib1716 (HINT)
        0xD65F03C0u,  // ret
        0xD61F0200u,  // br x16
        0xD63F0220u,  // blr x17
        0x8B010000u,  // add x0, x0, x1
        0xCB020021u,  // sub x1, x1, x2
        0xF9400000u,  // ldr x0, [x0]
        0xF9000020u,  // str x0, [x1]
        0x14000010u,  // b +0x40
        0x94000020u,  // bl +0x80
        0x9A810000u,  // csel x0, x0, x1, eq
        0xDAC00000u,  // rbit x0, x0
        0x4E284800u,  // aese v0.16b, v0.16b
        0x9AC14C00u,  // crc32x w0, w0, x1
        0x1E7E0000u,  // fjcvtzs w0, d0 (non-1:1; handled by XNU stub pool)
    };
    // Authenticated branches across all valid Rn (0..30) and both A/B keys & Z=0/1.
    for (uint32_t rn = 0; rn < 31; rn++) {
        v.push_back(0xD71F0800u | (rn << 5) | ((rn + 1) & 31));                            // braa
        v.push_back(0xD71F0C00u | (rn << 5) | ((rn + 3) & 31));                            // brab
        v.push_back(0xD61F081Fu | (rn << 5));                                              // braaz
        v.push_back(0xD61F0C1Fu | (rn << 5));                                              // brabz
        v.push_back(0xD73F0800u | (rn << 5) | ((rn + 2) & 31));                            // blraa
        v.push_back(0xD73F0C00u | (rn << 5) | ((rn + 5) & 31));                            // blrab
        v.push_back(0xD63F081Fu | (rn << 5));                                              // blraaz
        v.push_back(0xD63F0C1Fu | (rn << 5));                                              // blrabz
        v.push_back(0x9AC03000u | (((rn + 1) & 31) << 16) | (((rn + 2) & 31) << 5) | rn);  // pacga
    }
    // LDAPR / LDAPRH / LDAPRB / LDAPR 64-bit
    for (uint32_t sz = 0; sz < 4; sz++) {
        v.push_back((sz << 30) | 0x38BFC000u | (5u << 5) | 2u);
    }
    // LDRAA / LDRAB: positive, zero, negative in-range, negative out-of-range, writeback in/out of range
    auto enc_ldra = [](uint32_t m, int32_t imm_words, uint32_t wb, uint32_t rn, uint32_t rt) -> uint32_t {
        uint32_t s = (imm_words < 0) ? 1u : 0u;
        uint32_t imm9 = static_cast<uint32_t>(imm_words) & 0x1FFu;
        return 0xF8200400u | (m << 23) | (s << 22) | (imm9 << 12) | (wb << 11) | (rn << 5) | rt;
    };
    v.push_back(enc_ldra(0, 0, 0, 1, 2));
    v.push_back(enc_ldra(1, 7, 0, 3, 4));
    v.push_back(enc_ldra(0, 511, 0, 5, 6));
    v.push_back(enc_ldra(1, -1, 0, 7, 8));
    v.push_back(enc_ldra(0, -32, 0, 9, 10));
    v.push_back(enc_ldra(1, -33, 0, 11, 12));  // out of LDUR range -> passthrough
    v.push_back(enc_ldra(0, 31, 1, 13, 14));   // wb in-range
    v.push_back(enc_ldra(1, -32, 1, 15, 16));  // wb in-range
    v.push_back(enc_ldra(0, 32, 1, 17, 18));   // wb out-of-range -> passthrough
    v.push_back(enc_ldra(1, -33, 1, 19, 20));  // wb out-of-range -> passthrough
    return v;
}

struct JscJit24B119 : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kSplicePath);
    }
};

TEST_F(JscJit24B119, PackedUnitIsArmv80AndMatchesExpectedTargets)
{
    ASSERT_EQ(b.nunits, 1u);
    ASSERT_EQ(b.ninplace, 1u);

    const a64x_splice_unit &u = b.units[0];
    EXPECT_STREQ(a64x_splice_str(&b, u.name_off), "jsc_jit_24b119");
    EXPECT_EQ(u.nentries, 3u);
    EXPECT_EQ(u.nimports, 4u);
    EXPECT_EQ(verifyStrictArmv80(b, false), "");

    const a64x_splice_inplace &ip = b.inplace[0];
    EXPECT_STREQ(a64x_splice_str(&b, ip.sym_off), "_jitCagePtr");
    EXPECT_EQ(ip.nwords, 1u);
    EXPECT_EQ(readU32(b.code + ip.stock_off), 0xD503237Fu);
    EXPECT_EQ(readU32(b.code + ip.patch_off), 0xD65F03C0u);
}

TEST_F(JscJit24B119, PutIntegralUncheckedRewritesAll1To1Arm64eEncodingsAndMaintainsHash)
{
    LoadedUnit unit;
    const auto dummy = reinterpret_cast<const void *>(&slurp);
    ASSERT_TRUE(unit.load(
        b, "jsc_jit_24b119",
        {{0x19addf4d0ULL, dummy}, {0x19addf7f0ULL, dummy}, {0x19addf77cULL, dummy}, {0x19addf80cULL, dummy}}));

    using PutFn = void (*)(FakeAssemblerBuffer *, uint32_t);
    auto put = reinterpret_cast<PutFn>(unit.entryByVa(0x19adaa9a0ULL));
    ASSERT_NE(put, nullptr);

    const std::vector<uint32_t> corpus = buildInstructionCorpus();
    std::vector<uint32_t> code_buf(corpus.size(), 0xDEADBEEFu);
    std::vector<uint32_t> hash_buf(corpus.size(), 0xCAFEBABEu);

    FakeAssemblerBuffer ab{};
    ab.m_buffer = reinterpret_cast<uint8_t *>(code_buf.data());
    ab.m_index = 0;
    ab.m_hash = 0;
    ab.m_hashBuffer = hash_buf.data();

    for (size_t i = 0; i < corpus.size(); i++) {
        const uint32_t in = corpus[i];
        const uint32_t want = expectedRewrite(in);
        put(&ab, in);
        EXPECT_EQ(ab.m_index, static_cast<uint32_t>((i + 1) * 4));
        EXPECT_EQ(code_buf[i], want) << "corpus[" << i << "] in=0x" << std::hex << in;
        EXPECT_EQ(hash_buf[i], want >> 23) << "corpus[" << i << "] hash mismatch";
        EXPECT_EQ(ab.m_hash, static_cast<uint64_t>(want >> 23));
    }
}

#if defined(__aarch64__)
struct LoopTestState {
    uint64_t entry;
    uint64_t dst;
    uint64_t src;
    uint64_t src_end_or_len;
    uint64_t hash_buf;
    uint64_t base_buf;
    uint64_t out_dst;
    uint64_t out_src;
    uint64_t out_cnt;
    uint64_t out_w19;
    uint64_t outcome;  // 1 = done, 2 = fail
    uint64_t saved_ok;
};

extern "C" void switch_jsc_loop1_done_stub();
extern "C" void switch_jsc_loop1_fail_stub();
extern "C" void switch_jsc_loop2_done_stub();
extern "C" void switch_jsc_loop2_fail_stub();
extern "C" void switch_jsc_run_loop1(LoopTestState *st);
extern "C" void switch_jsc_run_loop2(LoopTestState *st);

// Assembly harness invoking the raw mid-function Loop 1 / Loop 2 splices with exact JSC live registers,
// verifying every register that copyCompactAndLinkCode keeps live across the loop is untouched.
__asm__(".macro JSC_LOOP_RUNNER idx, r_dst, r_src, r_cnt_in, r_cnt_out, check_x10\n"
        ".text\n"
        ".p2align 2\n"
        "_switch_jsc_run_loop\\idx:\n"
        "  stp x29, x30, [sp, #-112]!\n"
        "  mov x29, sp\n"
        "  stp x19, x20, [sp, #16]\n"
        "  stp x21, x22, [sp, #32]\n"
        "  stp x23, x24, [sp, #48]\n"
        "  stp x25, x26, [sp, #64]\n"
        "  stp x27, x28, [sp, #80]\n"
        "  str x0, [sp, #96]\n"
        "  ldr x9,  [x0, #0]\n"
        "  ldr \\r_dst, [x0, #8]\n"
        "  ldr \\r_src, [x0, #16]\n"
        "  ldr \\r_cnt_in, [x0, #24]\n"
        "  ldr x26, [x0, #32]\n"
        "  ldr x28, [x0, #40]\n"
        "  .if \\check_x10\n"
        "  mov x10, #0x101\n"
        "  .else\n"
        "  mov x13, #0\n"
        "  .endif\n"
        "  mov x20, #0x111\n"
        "  mov x21, #0x222\n"
        "  mov x22, #0x333\n"
        "  mov x23, #0x444\n"
        "  mov x24, #0x555\n"
        "  mov x25, #0x666\n"
        "  mov x27, #0x777\n"
        "  mov x3,  #0x303\n"
        "  mov x19, #0x999\n"
        "  br  x9\n"
        "_switch_jsc_loop\\idx\\()_done_stub:\n"
        "  mov x8, #1\n"
        "  b   Lloop\\idx\\()_epilogue\n"
        "_switch_jsc_loop\\idx\\()_fail_stub:\n"
        "  mov x8, #2\n"
        "Lloop\\idx\\()_epilogue:\n"
        "  ldr x0, [sp, #96]\n"
        "  str \\r_dst, [x0, #48]\n"
        "  str \\r_src, [x0, #56]\n"
        "  str \\r_cnt_out, [x0, #64]\n"
        "  str x19, [x0, #72]\n"
        "  str x8,  [x0, #80]\n"
        "  mov x9, #1\n"
        "  cmp x20, #0x111\n  csel x9, x9, xzr, eq\n"
        "  cmp x21, #0x222\n  csel x9, x9, xzr, eq\n"
        "  cmp x22, #0x333\n  csel x9, x9, xzr, eq\n"
        "  cmp x23, #0x444\n  csel x9, x9, xzr, eq\n"
        "  cmp x24, #0x555\n  csel x9, x9, xzr, eq\n"
        "  cmp x25, #0x666\n  csel x9, x9, xzr, eq\n"
        "  cmp x27, #0x777\n  csel x9, x9, xzr, eq\n"
        "  cmp x3,  #0x303\n  csel x9, x9, xzr, eq\n"
        "  .if \\check_x10\n"
        "  cmp x10, #0x101\n  csel x9, x9, xzr, eq\n"
        "  .endif\n"
        "  str x9,  [x0, #88]\n"
        "  ldp x19, x20, [sp, #16]\n"
        "  ldp x21, x22, [sp, #32]\n"
        "  ldp x23, x24, [sp, #48]\n"
        "  ldp x25, x26, [sp, #64]\n"
        "  ldp x27, x28, [sp, #80]\n"
        "  ldp x29, x30, [sp], #112\n"
        "  ret\n"
        ".endm\n"
        "JSC_LOOP_RUNNER 1, x12, x13, x11, x11, 1\n"
        "JSC_LOOP_RUNNER 2, x10, x11, x12, x13, 0\n");

TEST_F(JscJit24B119, LinkBufferLoopsRewriteInlinedArm64eWordsVerifyHashesAndPreserveRegs)
{
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "jsc_jit_24b119",
                          {{0x19addf4d0ULL, reinterpret_cast<const void *>(&switch_jsc_loop1_done_stub)},
                           {0x19addf7f0ULL, reinterpret_cast<const void *>(&switch_jsc_loop1_fail_stub)},
                           {0x19addf77cULL, reinterpret_cast<const void *>(&switch_jsc_loop2_done_stub)},
                           {0x19addf80cULL, reinterpret_cast<const void *>(&switch_jsc_loop2_fail_stub)}}));

    const void *loop1 = unit.entryByVa(0x19addf464ULL);
    const void *loop2 = unit.entryByVa(0x19addf710ULL);
    ASSERT_NE(loop1, nullptr);
    ASSERT_NE(loop2, nullptr);

    // Prepend 4 dummy words so src starts at a non-zero offset from m_buffer (tests x13 - x28 indexing).
    const std::vector<uint32_t> corpus = buildInstructionCorpus();
    constexpr size_t kLead = 4;
    std::vector<uint32_t> src_buf(kLead + corpus.size(), 0xD503201Fu);
    std::vector<uint32_t> hash_buf(kLead + corpus.size(), 0xD503201Fu >> 23);
    for (size_t i = 0; i < corpus.size(); i++) {
        src_buf[kLead + i] = corpus[i];
        hash_buf[kLead + i] = corpus[i] >> 23;
    }

    // Loop 1: happy path
    {
        std::vector<uint32_t> dst_buf(corpus.size(), 0);
        LoopTestState st{};
        st.entry = reinterpret_cast<uint64_t>(loop1);
        st.dst = reinterpret_cast<uint64_t>(dst_buf.data());
        st.src = reinterpret_cast<uint64_t>(src_buf.data() + kLead);
        st.src_end_or_len = reinterpret_cast<uint64_t>(src_buf.data() + kLead + corpus.size());
        st.hash_buf = reinterpret_cast<uint64_t>(hash_buf.data());
        st.base_buf = reinterpret_cast<uint64_t>(src_buf.data());

        switch_jsc_run_loop1(&st);
        EXPECT_EQ(st.outcome, 1u);
        EXPECT_EQ(st.saved_ok, 1u);
        EXPECT_EQ(st.out_dst, reinterpret_cast<uint64_t>(dst_buf.data() + corpus.size()));
        EXPECT_EQ(st.out_src, st.src_end_or_len);
        EXPECT_EQ(st.out_w19, static_cast<uint64_t>(corpus.back() >> 23));
        for (size_t i = 0; i < corpus.size(); i++) {
            EXPECT_EQ(dst_buf[i], expectedRewrite(corpus[i])) << "loop1[" << i << "]";
        }
    }

    // Loop 2: happy path
    {
        std::vector<uint32_t> dst_buf(corpus.size(), 0);
        LoopTestState st{};
        st.entry = reinterpret_cast<uint64_t>(loop2);
        st.dst = reinterpret_cast<uint64_t>(dst_buf.data());
        st.src = reinterpret_cast<uint64_t>(src_buf.data() + kLead);
        st.src_end_or_len = corpus.size() * sizeof(uint32_t);
        st.hash_buf = reinterpret_cast<uint64_t>(hash_buf.data());
        st.base_buf = reinterpret_cast<uint64_t>(src_buf.data());

        switch_jsc_run_loop2(&st);
        EXPECT_EQ(st.outcome, 1u);
        EXPECT_EQ(st.saved_ok, 1u);
        EXPECT_EQ(st.out_dst, reinterpret_cast<uint64_t>(dst_buf.data() + corpus.size()));
        EXPECT_EQ(st.out_src, reinterpret_cast<uint64_t>(src_buf.data() + kLead + corpus.size()));
        EXPECT_EQ(st.out_cnt, corpus.size() * sizeof(uint32_t));
        EXPECT_EQ(st.out_w19, static_cast<uint64_t>(corpus.back() >> 23));
        for (size_t i = 0; i < corpus.size(); i++) {
            EXPECT_EQ(dst_buf[i], expectedRewrite(corpus[i])) << "loop2[" << i << "]";
        }
    }

    // Hash mismatch must branch to the fail crash target immediately.
    hash_buf[kLead + 5] ^= 1u;
    {
        std::vector<uint32_t> dst_buf(corpus.size(), 0xAAAAAAAAu);
        LoopTestState st{};
        st.entry = reinterpret_cast<uint64_t>(loop1);
        st.dst = reinterpret_cast<uint64_t>(dst_buf.data());
        st.src = reinterpret_cast<uint64_t>(src_buf.data() + kLead);
        st.src_end_or_len = reinterpret_cast<uint64_t>(src_buf.data() + kLead + corpus.size());
        st.hash_buf = reinterpret_cast<uint64_t>(hash_buf.data());
        st.base_buf = reinterpret_cast<uint64_t>(src_buf.data());
        switch_jsc_run_loop1(&st);
        EXPECT_EQ(st.outcome, 2u);
        EXPECT_EQ(dst_buf[5], 0xAAAAAAAAu);
    }
    {
        std::vector<uint32_t> dst_buf(corpus.size(), 0xBBBBBBBBu);
        LoopTestState st{};
        st.entry = reinterpret_cast<uint64_t>(loop2);
        st.dst = reinterpret_cast<uint64_t>(dst_buf.data());
        st.src = reinterpret_cast<uint64_t>(src_buf.data() + kLead);
        st.src_end_or_len = corpus.size() * sizeof(uint32_t);
        st.hash_buf = reinterpret_cast<uint64_t>(hash_buf.data());
        st.base_buf = reinterpret_cast<uint64_t>(src_buf.data());
        switch_jsc_run_loop2(&st);
        EXPECT_EQ(st.outcome, 2u);
        EXPECT_EQ(dst_buf[5], 0xBBBBBBBBu);
    }
}
#endif

TEST_F(JscJit24B119, XnuCopyioSupportsSeparatedWxJitPages)
{
    const std::string copyio = switch_ios::test::SourceText("../../../../kernel/xnu-12377.121.6/osfmk/arm64/copyio.c");
    const std::string is_jit = switch_ios::test::Body(copyio, "a64x_pc_is_jit(");
    EXPECT_THAT(is_jit, HasSubstr("entry->used_for_jit"));
    EXPECT_THAT(is_jit, HasSubstr("!entry->vme_resilient_codesign"));
    EXPECT_THAT(is_jit, HasSubstr("entry->max_protection & VM_PROT_WRITE"));
    EXPECT_THAT(is_jit, HasSubstr("entry->protection & VM_PROT_EXECUTE"));

    const std::string cas = switch_ios::test::Body(copyio, "a64x_copyio_cas(");
    EXPECT_THAT(cas, HasSubstr("a64x_cas_jit_rx("));

    const std::string rx_cas = switch_ios::test::Body(copyio, "a64x_cas_jit_rx(");
    EXPECT_THAT(rx_cas, HasSubstr("vm_map_wire_kernel("));
    EXPECT_THAT(rx_cas, HasSubstr("vm_map_unwire("));
    EXPECT_THAT(rx_cas, HasSubstr("a64x_rewrite1("));
    EXPECT_THAT(rx_cas, HasSubstr("a64x_entry_is_stub_slab("));
    EXPECT_THAT(rx_cas, HasSubstr("flush_dcache("));
    EXPECT_THAT(switch_ios::test::Body(copyio, "a64x_entry_is_stub_slab("), HasSubstr("vme_resilient_codesign"));
}

}  // namespace
