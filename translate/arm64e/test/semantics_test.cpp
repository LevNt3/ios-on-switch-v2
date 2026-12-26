// The stubs against the instructions they replace, executed side by side on Apple silicon (which has LSE, FP16, FCMA,
// JSCVT and RDM). Each harness keeps process-wide state (JIT pages, signal handlers, counters), so each run gets a
// process of its own.
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>
#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
#endif

extern "C" {
int lse_semantics_main(int argc, char **argv);
int fp_semantics_main(int argc, char **argv);
void fp_semantics_counts(uint64_t out[4]);
#include "../a64x/a64x.h"
}

namespace {

int runLse(std::initializer_list<const char *> args)
{
    char *argv[8] = {const_cast<char *>("lse_semantics")};
    int argc = 1;
    for (const char *a : args)
        argv[argc++] = const_cast<char *>(a);
    return lse_semantics_main(argc, argv);
}

int runFp(std::initializer_list<const char *> args)
{
    char *argv[8] = {const_cast<char *>("fp_semantics")};
    int argc = 1;
    for (const char *a : args)
        argv[argc++] = const_cast<char *>(a);
    return fp_semantics_main(argc, argv);
}

TEST(LseStubs, SystematicEncodingsMatchTheInstruction)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        EXPECT_EQ(0, runLse({"--gen", "6"}));
    });
}

TEST(LseStubs, RandomEncodingsMatchTheInstruction)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        EXPECT_EQ(0, runLse({"--random", "3000", "4"}));
    });
}

TEST(LseStubs, ACorruptedStubIsCaught)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        setenv("A64X_TEST_BREAK", "1", 1);
        EXPECT_NE(0, runLse({"--gen", "1"}));
    });
}

TEST(LseInline, SystematicEncodingsMatchTheInstruction)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        EXPECT_EQ(0, runLse({"--inline-gen", "6"}));
    });
}

TEST(LseInline, RandomEncodingsMatchTheInstruction)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        EXPECT_EQ(0, runLse({"--inline-random", "3000", "4"}));
    });
}

TEST(LseInline, SplitFailPathCasMatchesTheInstruction)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        EXPECT_EQ(0, runLse({"--split-cas-gen", "6"}));
    });
}

TEST(LseInline, TinyNonLseAndNoRedzoneCompactFrames)
{
    uint32_t buf[A64X_STUB_MAX];
    // SB -> DSB SY + ISB (2 words)
    EXPECT_EQ(a64x_inline_tiny(0xD50330FFu, 0, 0, buf, A64X_STUB_MAX), 2);
    EXPECT_EQ(buf[0], 0xD503379Fu);
    EXPECT_EQ(buf[1], 0xD5033FDFu);
    EXPECT_EQ(a64x_inline_tiny_len(0xD50330FFu), 2);
    // Far writeback LDRA (ldraa x0, [x1, #-504]!) and non-writeback LDRA (ldraa x0, [x1, #-504]) -> 2 words, no scratch
    EXPECT_EQ(a64x_inline_tiny(0xF87C1C20u, 0, 0, buf, A64X_STUB_MAX), 2);
    EXPECT_EQ(a64x_inline_tiny(0xF87C1420u, 0, 0, buf, A64X_STUB_MAX), 2);
    EXPECT_EQ(a64x_inline_tiny(0xF87C143Fu, 1u << 16, 0, buf, A64X_STUB_MAX), -1);  // xzr target left to trap
    // Scalar FNEG h0, h1 -> 3 words with dead V reg (NEON path), -1 without (4-word GPR path)
    EXPECT_EQ(a64x_inline_tiny(0x1EE14020u, 0, 1u << 16, buf, A64X_STUB_MAX), 3);
    EXPECT_EQ(a64x_inline_tiny(0x1EE14020u, 1u << 16, 0, buf, A64X_STUB_MAX), -1);
    EXPECT_EQ(a64x_inline_tiny(0x1EE14020u, 0, 0, buf, A64X_STUB_MAX), -1);

    // A64X_STUB_NO_REDZONE: kernel spills use 16B GPR / 32B Q frames instead of 144B / 160B.
    uint32_t user_st[A64X_STUB_MAX], kern_st[A64X_STUB_MAX];
    int nu = a64x_stub_ex(0xC8E1FC02u, 0x100000, 0x200000, 0, 0, 0, user_st, A64X_STUB_MAX);
    int nk = a64x_stub_ex(0xC8E1FC02u, 0x100000, 0x200000, 0, 0, A64X_STUB_NO_REDZONE, kern_st, A64X_STUB_MAX);
    ASSERT_GT(nu, 0);
    ASSERT_EQ(nu, nk);
    auto stp_imm = [](uint32_t w) -> int32_t {
        return static_cast<int32_t>(((w >> 15) & 0x7Fu) << 25) >> 25;
    };
    EXPECT_EQ(stp_imm(user_st[0]) * 8, -144);
    EXPECT_EQ(stp_imm(kern_st[0]) * 8, -16);
}

constexpr uint64_t kSite = 0x100000, kLaid = 0x200000;
constexpr uint32_t kX16X17 = (1u << 16) | (1u << 17), kDmbIsh = 0xD5033BBF;

std::vector<uint32_t> stubOf(uint32_t insn, uint32_t dead, bool shared = false)
{
    uint32_t st[A64X_STUB_MAX];
    const int n = a64x_stub_v(insn, kSite, kLaid, dead, 0, shared, st, A64X_STUB_MAX);
    return n > 0 ? std::vector<uint32_t>(st, st + n) : std::vector<uint32_t>();
}

int64_t branchOffset(uint32_t w)
{
    if ((w & 0xFC000000u) == 0x14000000u)
        return static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 4);
    if ((w & 0x7E000000u) == 0x34000000u)
        return static_cast<int64_t>(static_cast<int32_t>(w << 8) >> 13) * 4;
    return 0;
}

// The words a stub runs until its branch back: every CBZ/CBNZ falls through (the compare matched, the store-exclusive
// succeeded), or with failCompare the first one is taken (CAS/CASP: the compare failed).
std::vector<uint32_t> pathOf(const std::vector<uint32_t> &st, bool failCompare)
{
    std::vector<uint32_t> out;
    bool take = failCompare;
    for (size_t k = 0; k < st.size() && out.size() < 64;) {
        const uint32_t w = st[k];
        const uint64_t to = kLaid + 4 * k + static_cast<uint64_t>(branchOffset(w));
        out.push_back(w);
        if ((w & 0xFC000000u) == 0x14000000u) {
            if (to == kSite + 4)
                break;
            k = (to - kLaid) / 4;
        } else if ((w & 0x7E000000u) == 0x34000000u && take) {
            take = false;
            k = (to - kLaid) / 4;
        } else {
            k++;
        }
    }
    return out;
}

bool storeExclusive(uint32_t w)
{
    return (w & 0x3FE00000u) == 0x08000000u || (w & 0xBFE00000u) == 0x88200000u;
}

// LD<op> and SWP (A = bit 23, R = bit 22), CAS and CASP (A = bit 22, R = bit 15) in every size and order, with
// aliasing registers.
std::vector<uint32_t> lseForms()
{
    std::vector<uint32_t> out;
    const uint32_t regs[][3] = {{1, 2, 3}, {4, 4, 5}, {8, 31, 9}, {6, 7, 7}, {12, 13, 31}};
    for (const auto &r : regs) {
        for (uint32_t ar = 0; ar < 4; ar++) {
            for (uint32_t size = 0; size < 4; size++) {
                for (uint32_t op = 0; op < 9; op++)
                    out.push_back((size << 30) | 0x38200000u | (ar << 22) | (r[0] << 16) | ((op == 8 ? 1u : 0u) << 15) |
                                  ((op & 7) << 12) | (r[2] << 5) | r[1]);
                out.push_back((size << 30) | 0x08A07C00u | ((ar >> 1) << 22) | ((ar & 1) << 15) | (r[0] << 16) |
                              (r[2] << 5) | r[1]);
            }
            for (uint32_t x = 0; x < 2; x++)
                out.push_back((x << 30) | 0x08207C00u | ((ar >> 1) << 22) | ((ar & 1) << 15) | (10u << 16) |
                              (r[2] << 5) | 12u);
        }
    }
    return out;
}

// An acquire+release form's stub runs one DMB ISH, right after the retry branch of its store-exclusive, when it stores;
// a failed compare stores nothing and runs none, and neither does any other form.
TEST(LseStubs, OnlyAcquireReleaseStoresAreFollowedByABarrier)
{
    int al = 0;
    for (uint32_t insn : lseForms()) {
        const bool cas = a64x_classify(insn) == A64X_LSE_CAS || a64x_classify(insn) == A64X_LSE_CASP;
        const bool both = cas ? ((insn >> 22) & 1) && ((insn >> 15) & 1) : ((insn >> 22) & 3) == 3;
        for (uint32_t dead : {0u, kX16X17}) {
            const std::vector<uint32_t> st = stubOf(insn, dead);
            ASSERT_FALSE(st.empty()) << std::hex << insn;
            const std::vector<uint32_t> ok = pathOf(st, false);
            const auto store = std::find_if(ok.begin(), ok.end(), storeExclusive);
            ASSERT_LT(store + 2, ok.end()) << std::hex << insn;
            EXPECT_EQ(std::count(ok.begin(), ok.end(), kDmbIsh), both ? 1 : 0) << std::hex << insn;
            EXPECT_EQ(store[2] == kDmbIsh, both) << std::hex << insn << " dead " << dead;
            if (cas) {
                const std::vector<uint32_t> failed = pathOf(st, true);
                EXPECT_EQ(std::count(failed.begin(), failed.end(), kDmbIsh), 0) << std::hex << insn;
            }
            al += both;
        }
    }
    EXPECT_EQ(al, 2 * 5 * (4 * 10 + 2));
}

struct Golden {
    uint32_t insn;
    std::vector<uint32_t> body;  // the stub without its branch back
};

void expectStub(const Golden &g)
{
    const std::vector<uint32_t> st = stubOf(g.insn, kX16X17);
    ASSERT_EQ(st.size(), g.body.size() + 1) << std::hex << g.insn;
    EXPECT_EQ(std::vector<uint32_t>(st.begin(), st.end() - 1), g.body) << std::hex << g.insn;
    EXPECT_EQ(st.back(), a64x_branch(kLaid + 4 * g.body.size(), kSite + 4)) << std::hex << g.insn;
}

// Shared stubs of iOS 27's (24B119) dyld cache plan, read back from it: the forms without both acquire and release
// stay as expected (with CAS/CASP out-of-line fail paths and 3-register CASP).
TEST(LseStubs, OtherFormsKeepTheirWords)
{
    const uint32_t kRet5 = a64x_branch(kLaid + 4 * 5, kSite + 4);
    const uint32_t kRet7 = a64x_branch(kLaid + 4 * 7, kSite + 4);
    const uint32_t kRet9 = a64x_branch(kLaid + 4 * 9, kSite + 4);
    const Golden forms[] = {
        {0xF8360109, {0xC85F7D09, 0x8B160131, 0xC8107D11, 0x35FFFFB0}},  // ldadd x22, x9, [x8]
        {0xB8690100, {0x885F7D00, 0x0B090011, 0x8810FD11, 0x35FFFFB0}},  // ldaddl w9, w0, [x8]
        {0xF83712A8, {0xC85F7EA8, 0x8A370111, 0xC8107EB1, 0x35FFFFB0}},  // ldclr x23, x8, [x21]
        {0x38288008, {0x085F7C11, 0x08107C08, 0x35FFFFD0, 0x2A1103E8}},  // swpb w8, w8, [x0]
        {0xF8BF8121, {0xC85FFD21, 0xC8107D3F, 0x35FFFFD0}},              // swpa xzr, x1, [x9]
        {0xC8ABFD49,                                                     // casl x11, x9, [x10]
         {0xC85F7D50, 0xCA0B0211, 0xB5000091, 0xC811FD49, 0x35FFFF91, kRet5, 0xD503305F, 0xAA1003EB}},
        {0x08E87E69,  // casab w8, w9, [x19]
         {0x085FFE70, 0x4A080211, 0x12001E31, 0x350000B1, 0x08117E69, 0x35FFFF71, 0x2A1003E8, kRet7, 0xD503305F,
          0x2A1003E8}},
        {0x48207D56,  // casp x0, x1, x22, x23, [x10]
         {0xF8170FE9, 0xC87F4550, 0xCA000209, 0xB50000E9, 0xCA010229, 0xB50000A9, 0xC8295D56, 0x35FFFF49, 0xF84907E9,
          kRet9, 0xC8294550, 0x35FFFEC9, 0xAA1003E0, 0xAA1103E1, 0xF84907E9}},
        {0x38334008,  // ldsmaxb w19, w8, [x0]
         {0xA9B72BE9, 0xD53B4209, 0x13001E6A, 0x085F7C08, 0x13001D11, 0x6B0A023F, 0x1A8AC111, 0x08107C11, 0x35FFFF70,
          0xD51B4209, 0xA8C92BE9}},
    };
    for (const Golden &g : forms)
        expectStub(g);
}

// Acquire+release forms include one DMB ISH after the store-exclusive retry branch on the success path.
TEST(LseStubs, AcquireReleaseFormsGainOneBarrier)
{
    const uint32_t kRet6 = a64x_branch(kLaid + 4 * 6, kSite + 4);
    const uint32_t kRet10 = a64x_branch(kLaid + 4 * 10, kSite + 4);
    const Golden forms[] = {
        {0xF8E90118, {0xC85FFD18, 0x8B090311, 0xC810FD11, 0x35FFFFB0, kDmbIsh}},  // ldaddal x9, x24, [x8]
        {0x38FF8108, {0x085FFD11, 0x0810FD1F, 0x35FFFFD0, kDmbIsh, 0x2A1103E8}},  // swpalb wzr, w8, [x8]
        {0xC8E8FE60,                                                              // casal x8, x0, [x19]
         {0xC85FFE70, 0xCA080211, 0xB50000B1, 0xC811FE60, 0x35FFFF91, kDmbIsh, kRet6, 0xD503305F, 0xAA1003E8}},
        {0x4862FD02,  // caspal x2, x3, x2, x3, [x8]
         {0xF8170FE9, 0xC87FC510, 0xCA020209, 0xB5000109, 0xCA030229, 0xB50000C9, 0xC8298D02, 0x35FFFF49, kDmbIsh,
          0xF84907E9, kRet10, 0xC829C510, 0x35FFFEA9, 0xAA1003E2, 0xAA1103E3, 0xF84907E9}},
        {0x38F34008,  // ldsmaxalb w19, w8, [x0]
         {0xA9B72BE9, 0xD53B4209, 0x13001E6A, 0x085FFC08, 0x13001D11, 0x6B0A023F, 0x1A8AC111, 0x0810FC11, 0x35FFFF70,
          kDmbIsh, 0xD51B4209, 0xA8C92BE9}},
    };
    for (const Golden &g : forms)
        expectStub(g);
}

TEST(LseStubs, XzrStoresAndSwpAvoidSpills)
{
    const uint32_t stadd = 0xF820003Fu;    // stadd x0, [x1]
    const uint32_t stsetl = 0xF862307Fu;   // stsetl x2, [x3]
    const uint32_t swp_xzr = 0xF820803Fu;  // swp x0, xzr, [x1]
    for (uint32_t insn : {stadd, stsetl}) {
        const std::vector<uint32_t> st = stubOf(insn, kX16X17, true);
        ASSERT_FALSE(st.empty());
        EXPECT_FALSE(a64x_stub_spills(st.data(), static_cast<int>(st.size()))) << std::hex << insn;
        EXPECT_EQ(st.back(), 0xD65F03C0u);
    }
    const std::vector<uint32_t> swp1 = stubOf(swp_xzr, 1u << 16, true);
    ASSERT_FALSE(swp1.empty());
    EXPECT_FALSE(a64x_stub_spills(swp1.data(), static_cast<int>(swp1.size())));
    EXPECT_EQ(swp1.back(), 0xD65F03C0u);
}

TEST(LseStubs, SharedCasAndCaspEmitDualRet)
{
    constexpr uint32_t kRet = 0xD65F03C0u;
    for (uint32_t insn : {0xC8ABFD49u, 0xC8E8FE60u, 0x48207D56u, 0x4862FD02u}) {
        const std::vector<uint32_t> st = stubOf(insn, kX16X17, true);
        ASSERT_FALSE(st.empty()) << std::hex << insn;
        EXPECT_EQ(std::count(st.begin(), st.end(), kRet), 2) << std::hex << insn;
        EXPECT_EQ(st.back(), kRet) << std::hex << insn;
    }
}

TEST(LseStubs, SpillTelemetryAndSbAndRdmNullOut)
{
    const std::vector<uint32_t> no_spill = stubOf(0xF8360109u, kX16X17);
    EXPECT_FALSE(a64x_stub_spills(no_spill.data(), static_cast<int>(no_spill.size())));
    const std::vector<uint32_t> gpr_stp = stubOf(0xF8360109u, 0);
    EXPECT_TRUE(a64x_stub_spills(gpr_stp.data(), static_cast<int>(gpr_stp.size())));
    const std::vector<uint32_t> gpr_str = stubOf(0x48207D56u, kX16X17);
    EXPECT_TRUE(a64x_stub_spills(gpr_str.data(), static_cast<int>(gpr_str.size())));
    const std::vector<uint32_t> q_stp = stubOf(0x6E80C400u, kX16X17);
    EXPECT_TRUE(a64x_stub_spills(q_stp.data(), static_cast<int>(q_stp.size())));
    const std::vector<uint32_t> sb = stubOf(0xD50330FFu, 0, true);
    ASSERT_EQ(sb.size(), 3u);
    EXPECT_EQ(sb[0], 0xD503379Fu);
    EXPECT_EQ(sb[1], 0xD5033FDFu);
    EXPECT_EQ(sb[2], 0xD65F03C0u);
    const int rdm_n = a64x_stub_v(0x6E408400u, kSite, kLaid, 0, 0, false, nullptr, 0);
    EXPECT_GT(rdm_n, 0);
}

TEST(LseInline, RejectsSpillsAndNonLseAndMatchesStubBody)
{
    constexpr uint32_t kManyDead = (1u << 14) | (1u << 15) | (1u << 16) | (1u << 17) | (1u << 20) | (1u << 21);
    uint32_t buf[A64X_STUB_MAX];
    EXPECT_EQ(a64x_inline_lse(0xF8360109u, 0, buf, A64X_STUB_MAX), -1);  // needs scratch -> refuses spill
    EXPECT_EQ(a64x_inline_lse(0xD503201Fu, kManyDead, buf, A64X_STUB_MAX), -1);
    EXPECT_EQ(a64x_inline_lse(0x8B020020u, kManyDead, buf, A64X_STUB_MAX), -1);
    EXPECT_EQ(a64x_inline_lse(0x48217D56u, kManyDead, buf, A64X_STUB_MAX), -1);  // odd CASP pair

    // Exact inline sizes for common forms
    EXPECT_EQ(a64x_inline_lse(0xF8BF8121u, kManyDead, nullptr, 0), 3);  // swpa xzr, x1, [x9]
    EXPECT_EQ(a64x_inline_lse(0xF8360109u, kManyDead, nullptr, 0), 4);  // ldadd x22, x9, [x8]
    EXPECT_EQ(a64x_inline_lse(0xF8E90118u, kManyDead, nullptr, 0), 5);  // ldaddal x9, x24, [x8]
    EXPECT_EQ(a64x_inline_lse(0x38288008u, kManyDead, nullptr, 0), 4);  // swpb w8, w8, [x0] (aliasing)

    for (uint32_t insn : lseForms()) {
        const enum a64x_class cls = a64x_classify(insn);
        const bool cas = cls == A64X_LSE_CAS || cls == A64X_LSE_CASP;
        const bool both = cas ? ((insn >> 22) & 1) && ((insn >> 15) & 1) : ((insn >> 22) & 3) == 3;
        const int n = a64x_inline_lse(insn, kManyDead, buf, A64X_STUB_MAX);
        ASSERT_GT(n, 0) << std::hex << insn;
        ASSERT_LE(n, A64X_STUB_MAX) << std::hex << insn;
        EXPECT_FALSE(a64x_stub_spills(buf, n)) << std::hex << insn;
        EXPECT_EQ(a64x_inline_lse(insn, kManyDead, nullptr, 0), n);

        const std::vector<uint32_t> st = stubOf(insn, kManyDead);
        ASSERT_FALSE(st.empty()) << std::hex << insn;
        if (!cas) {
            ASSERT_EQ(static_cast<size_t>(n) + 1u, st.size()) << std::hex << insn;
            EXPECT_EQ(std::vector<uint32_t>(buf, buf + n), std::vector<uint32_t>(st.begin(), st.end() - 1))
                << std::hex << insn;
        } else {
            // Inline CAS/CASP drops the trailing return branch and turns the mid-stub return branch into `b end`.
            ASSERT_EQ(static_cast<size_t>(n) + 1u, st.size()) << std::hex << insn;
            int dmb_count = 0;
            for (int i = 0; i < n; i++) {
                EXPECT_FALSE(a64x_class_is_baseline(a64x_classify(buf[i]))) << std::hex << insn;
                EXPECT_NE(buf[i], 0xD65F03C0u) << std::hex << insn;
                dmb_count += buf[i] == kDmbIsh;
            }
            EXPECT_EQ(dmb_count, both ? 1 : 0) << std::hex << insn;
        }
    }
}

// Every sampled form of the class has a stub that matches the instruction; for these classes the classifier is exact
// (no form it flags is unallocated).
void expectExact(enum a64x_class cls, const char *samples)
{
    switch_ios::test::ExpectPassesInFreshProcess([cls, samples] {
        char c[8];
        snprintf(c, sizeof(c), "%d", static_cast<int>(cls));
        EXPECT_EQ(0, runFp({"300", "--gen", samples, c}));
        uint64_t n[4];
        fp_semantics_counts(n);
        EXPECT_GT(n[0], 0u);
        EXPECT_EQ(0u, n[1]) << "mismatching words";
        EXPECT_EQ(0u, n[2]) << "words without a stub";
        EXPECT_EQ(0u, n[3]) << "flagged words this host does not execute";
    });
}

TEST(FpStubs, FcmaFormsMatchTheInstruction)
{
    expectExact(A64X_FCMA, "3000000");
}

TEST(FpStubs, JscvtMatchesTheInstruction)
{
    expectExact(A64X_JSCVT, "3000000");
}

TEST(FpStubs, EvalJscvtMatchesHardwareInstruction)
{
    const auto check = [](uint64_t bits) {
        uint32_t hw_w = 0;
        uint64_t hw_nzcv = 0;
        asm("fmov d0, %[bits]\n"
            "fjcvtzs %w[w], d0\n"
            "mrs %[nzcv], nzcv\n"
            : [w] "=r"(hw_w), [nzcv] "=r"(hw_nzcv)
            : [bits] "r"(bits)
            : "d0", "cc");
        uint32_t sw_w = 0;
        const bool sw_z = a64x_eval_jscvt(bits, &sw_w);
        const bool hw_z = ((hw_nzcv >> 30) & 1u) != 0;
        EXPECT_EQ(sw_w, hw_w) << "bits=0x" << std::hex << bits;
        EXPECT_EQ(sw_z, hw_z) << "bits=0x" << std::hex << bits;
    };
    const uint64_t edges[] = {
        0x0000000000000000ull,  // +0.0
        0x8000000000000000ull,  // -0.0
        0x0000000000000001ull,  // +min subnormal
        0x8000000000000001ull,  // -min subnormal
        0x3FEFFFFFFFFFFFFFull,  // 1 - eps
        0xBFEFFFFFFFFFFFFFull,  // -(1 - eps)
        0x3FF0000000000000ull,  // +1.0
        0xBFF0000000000000ull,  // -1.0
        0x3FF8000000000000ull,  // +1.5
        0xBFF8000000000000ull,  // -1.5
        0x41DFFFFFFFC00000ull,  // +(2^31 - 1)
        0xC1DFFFFFFFC00000ull,  // -(2^31 - 1)
        0x41E0000000000000ull,  // +2^31
        0xC1E0000000000000ull,  // -2^31 (INT32_MIN, Z=1)
        0xC1E0000000100000ull,  // -2^31 - 0.5 (Z=0)
        0x41E0000000200000ull,  // +2^31 + 1
        0xC1E0000000200000ull,  // -2^31 - 1
        0x41F0000000000000ull,  // +2^32
        0xC1F0000000000000ull,  // -2^32
        0x4330000000000000ull,  // +2^52
        0xC330000000000001ull,  // -(2^52 + 1)
        0x43E0000000000000ull,  // +2^63
        0xC3E0000000000000ull,  // -2^63
        0x452FFFFFFFFFFFFFull,  // near +2^84
        0xC52FFFFFFFFFFFFFull,  // near -2^84
        0x4530000000000000ull,  // +2^84
        0xC530000000000000ull,  // -2^84
        0x7FF0000000000000ull,  // +Inf
        0xFFF0000000000000ull,  // -Inf
        0x7FF8000000000000ull,  // qNaN
        0xFFF8000000000001ull,  // -qNaN
        0x7FF0000000000001ull,  // sNaN
    };
    for (uint64_t b : edges)
        check(b);
    uint64_t s = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 10000; i++) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        check(s);
        uint64_t near_exp =
            (static_cast<uint64_t>(1020 + (i % 90)) << 52) | (s & ((1ull << 52) - 1)) | ((s & (1ull << 63)));
        check(near_exp);
    }
}

// FP16 and RDM: the classifier also flags unallocated encodings in these groups (valid code never holds them; data
// in __text is kept away by the island pass). Every form the host executes must match.
void expectMatches(enum a64x_class cls, const char *samples)
{
    switch_ios::test::ExpectPassesInFreshProcess([cls, samples] {
        char c[8];
        snprintf(c, sizeof(c), "%d", static_cast<int>(cls));
        EXPECT_EQ(0, runFp({"200", "--gen", samples, c}));
        uint64_t n[4];
        fp_semantics_counts(n);
        EXPECT_GT(n[0], 50u);
        EXPECT_EQ(0u, n[1]) << "mismatching words";
        EXPECT_EQ(0u, n[2]) << "words without a stub";
    });
}

TEST(FpStubs, Fp16FormsMatchTheInstruction)
{
    expectMatches(A64X_FP16, "3000000");
}

TEST(FpStubs, RdmFormsMatchTheInstruction)
{
    expectMatches(A64X_RDM, "3000000");
}

// The min forms of the FP16 across-lanes and scalar pairwise reductions differ from the max forms only in bit 23.
TEST(FpStubs, Fp16MinReductionsMatchTheInstruction)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        // FMINV h, FMINNMV h, FMINP h, FMINNMP h
        EXPECT_EQ(0, runFp({"2000", "0eb0fa66", "4eb0c8d3", "5eb0f97a", "5eb0c927"}));
        uint64_t n[4];
        fp_semantics_counts(n);
        EXPECT_EQ(4u, n[0]);
    });
}

TEST(PacgaStubs, EncodingsInlineTinyAndHashSpread)
{
    auto enc_pacga = [](uint32_t rd, uint32_t rn, uint32_t rm) -> uint32_t {
        return 0x9AC03000u | (rm << 16) | (rn << 5) | rd;
    };
    uint32_t buf[A64X_STUB_MAX];
    // pacga x8, x8, x10 (libobjc namedClassTableHash): 3-word inline sequence, 0 scratch regs.
    EXPECT_EQ(a64x_inline_tiny(enc_pacga(8, 8, 10), 0, 0, buf, A64X_STUB_MAX), 3);
    // pacga x0, xzr, x1: 2-word inline sequence.
    EXPECT_EQ(a64x_inline_tiny(enc_pacga(0, 31, 1), 0, 0, buf, A64X_STUB_MAX), 2);
    // pacga x0, x1, x0 (rd == rm) needs 1 scratch reg: inlines only when one is dead.
    EXPECT_EQ(a64x_inline_tiny(enc_pacga(0, 1, 0), 1u << 16, 0, buf, A64X_STUB_MAX), 3);
    EXPECT_EQ(a64x_inline_tiny(enc_pacga(0, 1, 0), 0, 0, buf, A64X_STUB_MAX), -1);
    // a64x_stub_gprs tracks x30 so BL shared stubs are rejected when pacga touches LR.
    EXPECT_NE(a64x_stub_gprs(enc_pacga(30, 1, 2)) & (1u << 30), 0u);
    EXPECT_NE(a64x_stub_gprs(enc_pacga(0, 30, 2)) & (1u << 30), 0u);
    EXPECT_NE(a64x_stub_gprs(enc_pacga(0, 1, 30)) & (1u << 30), 0u);

    // Every generated stub word must classify as ARMv8.0 (A64X_OK).
    const uint32_t forms[] = {
        enc_pacga(0, 1, 2),  enc_pacga(0, 0, 1),  enc_pacga(0, 1, 0),  enc_pacga(0, 0, 0),   enc_pacga(0, 31, 1),
        enc_pacga(0, 31, 0), enc_pacga(0, 1, 31), enc_pacga(0, 0, 31), enc_pacga(0, 31, 31), enc_pacga(31, 1, 2),
    };
    for (uint32_t w : forms) {
        for (uint32_t dead : {0u, (1u << 16) | (1u << 17)}) {
            for (uint32_t flags : {0u, A64X_STUB_SHARED, A64X_STUB_NO_REDZONE}) {
                int n = a64x_stub_ex(w, kSite, kLaid, dead, 0, flags, buf, A64X_STUB_MAX);
                ASSERT_GT(n, 0) << std::hex << w;
                for (int i = 0; i < n; i++) {
                    EXPECT_EQ(a64x_classify(buf[i]), A64X_OK) << std::hex << w << " word " << i << ": " << buf[i];
                }
            }
        }
    }

    // Chained hashing (libobjc namedClassTableHash pattern) must spread distinct class names without collisions.
    std::set<uint32_t> hashes;
    for (int i = 0; i < 200; i++) {
        char name[48];
        int len = snprintf(name, sizeof(name), "SBSwitcherClass_%03d_Extension", i) + 1;
        uint64_t h = 0;
        for (int off = 0; off < len; off += 8) {
            uint64_t chunk = 0;
            int take = std::min(8, len - off);
            memcpy(&chunk, name + off, static_cast<size_t>(take));
            h = a64x_eval_pacga(h, chunk);
            EXPECT_EQ(h & 0xFFFFFFFFull, 0ull);
        }
        hashes.insert(static_cast<uint32_t>(h >> 32));
    }
    EXPECT_EQ(hashes.size(), 200u);
}

#if defined(__APPLE__) && defined(__aarch64__)
TEST(PacgaStubs, HardwareExecutionMatchesEvalAcrossRegisterForms)
{
    auto enc_pacga = [](uint32_t rd, uint32_t rn, uint32_t rm) -> uint32_t {
        return 0x9AC03000u | (rm << 16) | (rn << 5) | rd;
    };
    void *mem = mmap(nullptr, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    ASSERT_NE(mem, MAP_FAILED);

    struct Form {
        uint32_t rd, rn, rm;
        const char *label;
    };

    const Form forms[] = {
        {0, 1, 2, "rd!=rm,rn"},        {0, 0, 1, "rd==rn"},          {0, 1, 0, "rd==rm"},  {0, 0, 0, "rd==rn==rm"},
        {0, 31, 1, "rn==xzr"},         {0, 31, 0, "rn==xzr,rd==rm"}, {0, 1, 31, "rm==sp"}, {0, 0, 31, "rd==rn,rm==sp"},
        {0, 31, 31, "rn==xzr,rm==sp"}, {31, 1, 2, "rd==xzr"},
    };
    for (const Form &f : forms) {
        const uint32_t insn = enc_pacga(f.rd, f.rn, f.rm);
        for (uint32_t dead : {0u, 1u << 16}) {
            uint32_t st[A64X_STUB_MAX];
            const int sn = a64x_stub_ex(insn, kSite, kLaid, dead, 0, A64X_STUB_SHARED, st, A64X_STUB_MAX);
            ASSERT_GT(sn, 0) << f.label;
            // Wrapper: uint64_t fn(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t *out_sp_and_nzcv)
            // Captures caller SP (x9) and NZCV (flags=0xA0000000), runs stub, stores SP + post-NZCV + x16 sentinel.
            uint32_t code[64];
            int n = 0;
            code[n++] = 0xA9BF7BFDu;        // stp x29, x30, [sp, #-16]!
            code[n++] = 0xAA0303EAu;        // mov x10, x3 (out ptr)
            code[n++] = 0xD2A55540u | 16u;  // movz x16, #0x2aaa, lsl #16 (sentinel to verify spill restore)
            code[n++] = 0x910003E9u;        // mov x9, sp (capture SP seen by stub)
            code[n++] = 0xF9000149u;        // str x9, [x10, #0]
            code[n++] = 0xD2B4000Bu;        // movz x11, #0xa000, lsl #16 (N=1, C=1)
            code[n++] = 0xD51B420Bu;        // msr nzcv, x11
            // Inline stub body without trailing RET
            for (int i = 0; i < sn - 1; i++) {
                code[n++] = st[i];
            }
            code[n++] = 0xD53B420Cu;  // mrs x12, nzcv
            code[n++] = 0xF900054Cu;  // str x12, [x10, #8]
            code[n++] = 0xF9000950u;  // str x16, [x10, #16]
            code[n++] = 0xA8C17BFDu;  // ldp x29, x30, [sp], #16
            code[n++] = 0xD65F03C0u;  // ret

            pthread_jit_write_protect_np(0);
            memcpy(mem, code, static_cast<size_t>(n) * sizeof(uint32_t));
            pthread_jit_write_protect_np(1);
            sys_icache_invalidate(mem, static_cast<size_t>(n) * sizeof(uint32_t));

            using Fn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t *);
            auto fn = reinterpret_cast<Fn>(mem);
            uint64_t out_info[3] = {};
            const uint64_t in_regs[3] = {0x123456789ABCDEF0ull, 0xFEDCBA9876543211ull, 0x0F1E2D3C4B5A6978ull};
            const uint64_t got = fn(in_regs[0], in_regs[1], in_regs[2], out_info);
            const uint64_t xn = f.rn == 31 ? 0ull : in_regs[f.rn];
            const uint64_t xm = f.rm == 31 ? out_info[0] : in_regs[f.rm];
            const uint64_t want = f.rd == 31 ? in_regs[0] : a64x_eval_pacga(xn, xm);
            EXPECT_EQ(got, want) << f.label << " dead=" << dead;
            EXPECT_EQ(out_info[1], 0xA0000000ull) << "NZCV clobbered in " << f.label;
            if (dead == 0u) {
                EXPECT_EQ(out_info[2], 0x2AAA0000ull) << "x16 clobbered without spill in " << f.label;
            }
        }
    }
    munmap(mem, 16384);
}
#endif

}  // namespace
