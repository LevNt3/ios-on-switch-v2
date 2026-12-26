// SPDX-License-Identifier: GPL-2.0-only
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

extern "C" {
#include "translate/arm64e/a64x/a64x.h"
}
#include "translate/arm64e/opt/a64opt.h"

namespace {

// Small RAII MAP_JIT buffer for live Apple Silicon differential execution.
struct JitCode {
    uint8_t *base = nullptr;
    size_t size = 0;

    explicit JitCode(size_t sz) : size(sz)
    {
        void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            base = static_cast<uint8_t *>(p);
        }
    }

    ~JitCode()
    {
        if (base) {
            munmap(base, size);
        }
    }

    void Write(size_t off, const uint32_t *words, size_t nwords)
    {
        pthread_jit_write_protect_np(0);
        memcpy(base + off, words, nwords * sizeof(uint32_t));
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(base + off, nwords * sizeof(uint32_t));
    }

    template <typename Fn> Fn As(size_t off = 0) const
    {
        return reinterpret_cast<Fn>(base + off);
    }
};

uint32_t EncB(int32_t word_off)
{
    return 0x14000000u | (static_cast<uint32_t>(word_off) & 0x03FFFFFFu);
}

uint32_t EncBl(uint64_t pc, uint64_t tgt)
{
    int64_t off = static_cast<int64_t>(tgt - pc) >> 2;
    return 0x94000000u | (static_cast<uint32_t>(off) & 0x03FFFFFFu);
}

uint32_t EncBCond(uint32_t cond, int32_t word_off)
{
    return 0x54000000u | ((static_cast<uint32_t>(word_off) & 0x7FFFFu) << 5) | (cond & 0xFu);
}

uint32_t EncCbz64(uint32_t rt, int32_t word_off)
{
    return 0xB4000000u | ((static_cast<uint32_t>(word_off) & 0x7FFFFu) << 5) | (rt & 31u);
}

uint32_t EncAdrp(uint32_t rd, uint64_t pc, uint64_t target)
{
    int64_t pages = (static_cast<int64_t>(target & ~0xFFFull) - static_cast<int64_t>(pc & ~0xFFFull)) >> 12;
    uint32_t imm = static_cast<uint32_t>(pages) & 0x1FFFFFu;
    return 0x90000000u | ((imm & 3u) << 29) | ((imm >> 2) << 5) | (rd & 31u);
}

uint32_t EncAddImm64(uint32_t rd, uint32_t rn, uint32_t imm12)
{
    return 0x91000000u | ((imm12 & 0xFFFu) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

void AssertStrictlyArmv80(const struct a64opt_fn_out &out)
{
    ASSERT_GT(out.nwords, 0u);
    for (uint32_t i = 0; i < out.nwords; i++) {
        enum a64x_class c = a64x_classify(out.words[i]);
        EXPECT_FALSE(a64x_class_is_baseline(c))
            << "word[" << i << "] = 0x" << std::hex << out.words[i] << " (" << a64x_class_name(c) << ")";
    }
}

struct OptOut {
    a64opt_fn_out out{};

    ~OptOut()
    {
        a64opt_fn_out_free(&out);
    }

    a64opt_fn_out *operator->()
    {
        return &out;
    }

    operator a64opt_fn_out &()
    {
        return out;
    }
};

a64opt_fn_in MakeOptIn(const uint32_t *words, uint32_t nwords, uint64_t orig_va = 0x100000000ull,
                       uint64_t clone_va = 0x100100000ull, bool allow_calls = false)
{
    a64opt_fn_in in{};
    in.words = words;
    in.nwords = nwords;
    in.orig_va = orig_va;
    in.clone_va = clone_va;
    in.allow_calls = allow_calls;
    in.enable_fp16_loop = true;
    in.enable_cold_split = true;
    return in;
}

void OptimizeOk(const a64opt_fn_in &in, OptOut &res)
{
    ASSERT_EQ(a64opt_optimize_fn(&in, &res.out), A64OPT_OK);
    AssertStrictlyArmv80(res.out);
}

#if defined(__aarch64__)
struct DiffJit {
    JitCode jit{32768};
    OptOut res;

    template <size_t N> void Prepare(const uint32_t (&fn)[N])
    {
        ASSERT_NE(jit.base, nullptr);
        const uint64_t orig_va = reinterpret_cast<uint64_t>(jit.base);
        OptimizeOk(MakeOptIn(fn, N, orig_va, orig_va + 4096), res);
        jit.Write(0, fn, N);
        jit.Write(4096, res->words, res->nwords);
    }

    template <typename Fn> Fn Orig() const
    {
        return jit.As<Fn>(0);
    }

    template <typename Fn> Fn Opt() const
    {
        return jit.As<Fn>(4096);
    }
};
#endif

TEST(A64Opt, DeletesPacNopsDeadChecksAndUnusedDiscriminatorSetup)
{
    // Function:
    //   pacibsp
    //   movz x17, #0x1234              ; dead PAC discriminator -> MUST BE DELETED
    //   movk x17, #0x5678, lsl #16     ; dead PAC discriminator -> MUST BE DELETED
    //   pacia x0, x17                  ; PAC NOP -> DELETED
    //   movz x16, #0x99                ; LIVE value used by add x0, x0, x16 -> MUST SURVIVE!
    //   pacia x0, x16                  ; PAC NOP -> DELETED
    //   add x0, x0, x16
    //   autibsp                        ; 4-word dead PAC check head
    //   mov x16, x30
    //   xpaclri
    //   cmp x16, x30
    //   ; wait: standard 4-word dead check: autibsp; eor x16, x30, x30, lsl #1; tbz x16, #62, +8; brk #0xc471
    //   ret
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xD2824691u,  // movz x17, #0x1234
        0xF2AACF11u,  // movk x17, #0x5678, lsl #16
        0xDAC10220u,  // pacia x0, x17
        0xD2801330u,  // movz x16, #0x99
        0xDAC10200u,  // pacia x0, x16
        0x8B100000u,  // add x0, x0, x16
        0xD50323FFu,  // autibsp (dead check word 0)
        0xCA1E07D0u,  // eor x16, x30, x30, lsl #1 (dead check word 1)
        0xB6F00050u,  // tbz x16, #62, +8 (dead check word 2)
        0xD4388E20u,  // brk #0xc471 (dead check word 3)
        0xD65F03C0u,  // ret
    };

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(MakeOptIn(fn, sizeof(fn) / sizeof(fn[0])), res));

    EXPECT_EQ(res->stats.pac_nops_deleted, 3u);
    EXPECT_EQ(res->stats.dead_checks_deleted, 1u);
    EXPECT_EQ(res->stats.pac_disc_deleted, 2u);
    EXPECT_EQ(res->nwords, 3u);

#if defined(__aarch64__)
    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, res->words, res->nwords);
    using Fn = uint64_t (*)(uint64_t);
    EXPECT_EQ(jit.As<Fn>()(100), 100u + 0x99u);
#endif
}

TEST(A64Opt, ZeroBranchInlineLseAndJscvtDifferential)
{
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xF8E10009u,  // ldaddal x1, x9, [x0]
        0x1E7E000Au,  // fjcvtzs w10, d0
        0x8B0A0120u,  // add x0, x9, x10
        0xD65F0FFFu,  // retab
    };

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), 0x100000000ull, 0x100080000ull), res));
    EXPECT_EQ(res->stats.inlined_sites, 2u);
    EXPECT_EQ(res->stats.pac_nops_deleted, 1u);
    EXPECT_EQ(res->stats.rewrite1_count, 1u);

#if defined(__aarch64__)
    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, res->words, res->nwords);
    using Fn = uint64_t (*)(uint64_t *, uint64_t, double);
    uint64_t val = 1000;
    uint64_t r = jit.As<Fn>()(&val, 77, 42.75);
    EXPECT_EQ(val, 1077u);
    EXPECT_EQ(r, 1000u + 42u);
#endif
}

TEST(A64Opt, RelocatesAdrpAndSinksColdBrkBlock)
{
#if defined(__aarch64__)
    JitCode arena(128 * 1024);
    ASSERT_NE(arena.base, nullptr);

    const uint64_t data_va = reinterpret_cast<uint64_t>(arena.base) + 0x0000u;
    const uint64_t orig_va = reinterpret_cast<uint64_t>(arena.base) + 0x4000u;
    const uint64_t clone_va = reinterpret_cast<uint64_t>(arena.base) + 0x14000u;

    const uint64_t kMagic = 0x1122334455667788ull;
    uint32_t magic_words[2];
    memcpy(magic_words, &kMagic, sizeof(kMagic));
    arena.Write(0x0000u, magic_words, 2);

    const uint32_t fn[] = {
        0xD503237Fu,                          // 0: pacibsp
        EncCbz64(0, 2),                       // 1: cbz x0, #3 (cold)
        EncB(2),                              // 2: b #4 (hot)
        0xD4200020u,                          // 3: brk #1 (cold!)
        EncAdrp(8, orig_va + 16, data_va),    // 4: adrp x8, data_va
        EncAddImm64(8, 8, data_va & 0xFFFu),  // 5: add x8, x8, pageoff
        0xF9400100u,                          // 6: ldr x0, [x8]
        0xD65F0FFFu,                          // 7: retab
    };

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), orig_va, clone_va), res));
    EXPECT_EQ(res->stats.cold_blocks_sunk, 1u);
    EXPECT_EQ(res->words[res->nwords - 1], 0xD4200020u);

    arena.Write(0x14000u, res->words, res->nwords);
    using Fn = uint64_t (*)(uint64_t);
    EXPECT_EQ(arena.As<Fn>(0x14000u)(1), kMagic);
#endif
}

TEST(A64Opt, RejectsUnsafeCallsAndIndirectBr)
{
    const uint32_t with_bl[] = {
        0xD503237Fu,  // pacibsp
        0x94000100u,  // bl +0x400
        0xD65F0FFFu,  // retab
    };
    a64opt_fn_in in = MakeOptIn(with_bl, 3, 0x100000000ull, 0x100010000ull, false);
    in.enable_fp16_loop = false;
    in.enable_cold_split = false;

    OptOut res;
    EXPECT_EQ(a64opt_optimize_fn(&in, &res.out), A64OPT_REJECT_UNSAFE);

    in.allow_calls = true;
    EXPECT_EQ(a64opt_optimize_fn(&in, &res.out), A64OPT_OK);

    const uint32_t with_br[] = {
        0xD503237Fu,  // pacibsp
        0xD61F0200u,  // br x16
    };
    in.words = with_br;
    in.nwords = 2;
    in.allow_calls = true;
    OptOut res2;
    EXPECT_EQ(a64opt_optimize_fn(&in, &res2.out), A64OPT_REJECT_UNSAFE);
}

#if defined(__aarch64__)
TEST(A64OptFp16Loop, Lifts8hFmlaDotProductLoopLiveDifferential)
{
    const uint32_t fn[] = {
        0x4F000400u,      // 0: movi v0.4s, #0
        0x3CC10401u,      // 1: ldr q1, [x0], #16
        0x3CC10422u,      // 2: ldr q2, [x1], #16
        0x4E420C20u,      // 3: fmla v0.8h, v1.8h, v2.8h
        0xF1000442u,      // 4: subs x2, x2, #1
        EncBCond(1, -4),  // 5: b.ne #1
        0x3D800060u,      // 6: str q0, [x3]
        0xD65F03C0u,      // 7: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_loop_ops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.inlined_sites, 0u);

    constexpr size_t kVecs = 32;
    alignas(16) _Float16 a[kVecs * 8];
    alignas(16) _Float16 b[kVecs * 8];
    for (size_t i = 0; i < kVecs * 8; i++) {
        a[i] = static_cast<_Float16>((static_cast<int>(i % 13) - 6) * 0.25f);
        b[i] = static_cast<_Float16>((static_cast<int>((i * 5) % 11) - 5) * 0.125f);
    }

    alignas(16) _Float16 ref_out[8] = {};
    alignas(16) _Float16 opt_out[8] = {};
    using DotFn = void (*)(const _Float16 *, const _Float16 *, uint64_t, _Float16 *);
    dj.Orig<DotFn>()(a, b, kVecs, ref_out);
    dj.Opt<DotFn>()(a, b, kVecs, opt_out);

    for (int lane = 0; lane < 8; lane++) {
        float rf = static_cast<float>(ref_out[lane]);
        float of = static_cast<float>(opt_out[lane]);
        EXPECT_NEAR(of, rf, std::fabs(rf) * 0.005f + 0.002f) << "lane " << lane;
    }
}

TEST(A64OptFp16Loop, Lifts4hStreamingFilterLoopWithByElementFmla)
{
    const uint32_t fn[] = {
        0xFD400043u,      // 0: ldr d3, [x2]
        0xFC408400u,      // 1: ldr d0, [x0], #8
        0x0F039000u,      // 2: fmul v0.4h, v0.4h, v3.h[0]
        0x0E431400u,      // 3: fadd v0.4h, v0.4h, v3.4h
        0x2EF8F800u,      // 4: fneg v0.4h, v0.4h
        0xFC008420u,      // 5: str d0, [x1], #8
        0xF1000463u,      // 6: subs x3, x3, #1
        EncBCond(1, -6),  // 7: b.ne #1
        0xD65F03C0u,      // 8: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_loop_ops_lifted, 3u);
    EXPECT_EQ(dj.res->stats.inlined_sites, 0u);

    constexpr size_t kVecs = 16;
    alignas(16) _Float16 src[kVecs * 4];
    alignas(16) _Float16 ref_dst[kVecs * 4] = {};
    alignas(16) _Float16 opt_dst[kVecs * 4] = {};
    alignas(16) _Float16 coeffs[4] = {1.5f16, -0.5f16, 2.0f16, 0.25f16};
    for (size_t i = 0; i < kVecs * 4; i++) {
        src[i] = static_cast<_Float16>((static_cast<int>(i % 17) - 8) * 0.5f);
    }

    using FilterFn = void (*)(const _Float16 *, _Float16 *, const _Float16 *, uint64_t);
    dj.Orig<FilterFn>()(src, ref_dst, coeffs, kVecs);
    dj.Opt<FilterFn>()(src, opt_dst, coeffs, kVecs);

    for (size_t i = 0; i < kVecs * 4; i++) {
        EXPECT_NEAR(static_cast<float>(opt_dst[i]), static_cast<float>(ref_dst[i]), 0.005f) << "idx " << i;
    }
}

TEST(A64OptFp16Loop, MixedIntegerOpFallsBackSoundlyToInlineFp16)
{
    const uint32_t fn[] = {
        0xFD400041u,      // 0: ldr d1, [x2]
        0xFC408400u,      // 1: ldr d0, [x0], #8
        0x0E411400u,      // 2: fadd v0.4h, v0.4h, v1.4h
        0x0E618400u,      // 3: add v0.4h, v0.4h, v1.4h (integer op on v0!)
        0xFC008420u,      // 4: str d0, [x1], #8
        0xF1000463u,      // 5: subs x3, x3, #1
        EncBCond(1, -5),  // 6: b.ne #1
        0xD65F03C0u,      // 7: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 0u);
    EXPECT_EQ(dj.res->stats.inlined_sites, 1u);

    alignas(16) uint16_t src[8] = {0x3C00, 0x4000, 0x4200, 0x4400, 0x3800, 0xBC00, 0x4500, 0x0000};
    alignas(16) uint16_t c4[4] = {0x3800, 0x3C00, 0x0001, 0x4000};
    alignas(16) uint16_t ref_dst[8] = {};
    alignas(16) uint16_t opt_dst[8] = {};
    using MixFn = void (*)(const uint16_t *, uint16_t *, const uint16_t *, uint64_t);
    dj.Orig<MixFn>()(src, ref_dst, c4, 2);
    dj.Opt<MixFn>()(src, opt_dst, c4, 2);
    for (int i = 0; i < 8; i++) {
        EXPECT_EQ(opt_dst[i], ref_dst[i]) << "lane " << i;
    }
}

TEST(A64Opt, ZeroBranchInlineCasalAndSwpalLiveDifferential)
{
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xC8E1FC02u,  // casal x1, x2, [x0]
        0xF8E48069u,  // swpal x4, x9, [x3]
        0x8B090020u,  // add x0, x1, x9
        0xD65F0FFFu,  // retab
    };

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), 0x100000000ull, 0x100040000ull), res));
    EXPECT_EQ(res->stats.inlined_sites, 2u);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, res->words, res->nwords);
    using Fn = uint64_t (*)(uint64_t *, uint64_t, uint64_t, uint64_t *, uint64_t);

    uint64_t a = 10, b = 200;
    EXPECT_EQ(jit.As<Fn>()(&a, 10, 55, &b, 999), 210u);
    EXPECT_EQ(a, 55u);
    EXPECT_EQ(b, 999u);

    EXPECT_EQ(jit.As<Fn>()(&a, 10, 77, &b, 333), 55u + 999u);
    EXPECT_EQ(a, 55u);
    EXPECT_EQ(b, 333u);
}

TEST(A64OptFp16Loop, LiftsLoopStartingAtBlockZero)
{
    const uint32_t fn[] = {
        0xFC408401u,      // 0: ldr d1, [x0], #8
        0x0E411400u,      // 1: fadd v0.4h, v0.4h, v1.4h
        0xF1000421u,      // 2: subs x1, x1, #1
        EncBCond(1, -3),  // 3: b.ne #0
        0xD65F03C0u,      // 4: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_loop_ops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.inlined_sites, 0u);

    typedef _Float16 float16x4_t __attribute__((ext_vector_type(4)));
    float16x4_t init = {1.0f16, 2.0f16, 3.0f16, 4.0f16};
    alignas(16) _Float16 vals[16] = {
        0.5f16,  -0.5f16, 1.25f16, 0.25f16, 2.0f16, 1.0f16, -1.0f16, 0.5f16,
        0.25f16, 0.75f16, 0.5f16,  1.5f16,  1.0f16, 0.5f16, 0.25f16, -2.0f16,
    };

    using AccFn = float16x4_t (*)(float16x4_t, const _Float16 *, uint64_t);
    float16x4_t ref = dj.Orig<AccFn>()(init, vals, 4);
    float16x4_t opt = dj.Opt<AccFn>()(init, vals, 4);
    for (int lane = 0; lane < 4; lane++) {
        EXPECT_NEAR(static_cast<float>(opt[lane]), static_cast<float>(ref[lane]), 0.005f) << "lane " << lane;
    }
}

TEST(A64OptFp16Loop, Lifts8hUnrolledLdpStpDupLd1Loop)
{
    const uint32_t fn[] = {
        0x4C407443u,      // 0: ld1 {v3.8h}, [x2]
        0xACC10400u,      // 1: ldp q0, q1, [x0], #32
        0x4E160462u,      // 2: dup v2.8h, v3.h[5]
        0x4E421400u,      // 3: fadd v0.8h, v0.8h, v2.8h
        0x6E421C21u,      // 4: fmul v1.8h, v1.8h, v2.8h
        0xAC810420u,      // 5: stp q0, q1, [x1], #32
        0xF1000463u,      // 6: subs x3, x3, #1
        EncBCond(1, -6),  // 7: b.ne #1
        0xD65F03C0u,      // 8: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_loop_ops_lifted, 2u);
    EXPECT_EQ(dj.res->stats.inlined_sites, 0u);

    constexpr size_t kPairs = 8;
    alignas(16) _Float16 src[kPairs * 16];
    alignas(16) _Float16 ref_dst[kPairs * 16] = {};
    alignas(16) _Float16 opt_dst[kPairs * 16] = {};
    alignas(16) _Float16 scale[8] = {0.5f16, 1.0f16, -2.0f16, 3.0f16, 4.0f16, 1.75f16, -0.25f16, 2.5f16};
    for (size_t i = 0; i < kPairs * 16; i++) {
        src[i] = static_cast<_Float16>((static_cast<int>(i % 15) - 7) * 0.5f);
    }

    using PairFn = void (*)(const _Float16 *, _Float16 *, const _Float16 *, uint64_t);
    dj.Orig<PairFn>()(src, ref_dst, scale, kPairs);
    dj.Opt<PairFn>()(src, opt_dst, scale, kPairs);

    for (size_t i = 0; i < kPairs * 16; i++) {
        EXPECT_NEAR(static_cast<float>(opt_dst[i]), static_cast<float>(ref_dst[i]), 0.005f) << "idx " << i;
    }
}

TEST(A64Opt, NonLeafBlAndBlraaCloningLiveDifferentialAndRangeGate)
{
    JitCode arena(128 * 1024);
    ASSERT_NE(arena.base, nullptr);

    const uint64_t callee_va = reinterpret_cast<uint64_t>(arena.base) + 0x0000u;
    const uint64_t orig_va = reinterpret_cast<uint64_t>(arena.base) + 0x1000u;
    const uint64_t clone_va = reinterpret_cast<uint64_t>(arena.base) + 0x12000u;

    const uint32_t callee[] = {
        0x8B010000u,  // add x0, x0, x1
        0x91001C00u,  // add x0, x0, #7
        0xD65F03C0u,  // ret
    };
    arena.Write(0x0000u, callee, 3);

    const uint32_t caller[] = {
        0xD503237Fu,                     // 0: pacibsp
        0xA9BE4FF4u,                     // 1: stp x20, x19, [sp, #-32]!
        0xA9017BFDu,                     // 2: stp x29, x30, [sp, #16]
        0x910043FDu,                     // 3: add x29, sp, #16
        0xAA0203F3u,                     // 4: mov x19, x2
        EncBl(orig_va + 20, callee_va),  // 5: bl callee_va
        0xAA0003F4u,                     // 6: mov x20, x0
        0xD2800061u,                     // 7: mov x1, #3
        0xD2886431u,                     // 8: movz x17, #0x4321
        0xD73F0A71u,                     // 9: blraa x19, x17
        0x8B140000u,                     // 10: add x0, x0, x20
        0xA9417BFDu,                     // 11: ldp x29, x30, [sp, #16]
        0xA8C24FF4u,                     // 12: ldp x20, x19, [sp], #32
        0xD65F0FFFu,                     // 13: retab
    };

    a64opt_fn_in in = MakeOptIn(caller, sizeof(caller) / sizeof(caller[0]), orig_va, clone_va, true);
    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(in, res));
    EXPECT_EQ(res->stats.pac_nops_deleted, 1u);
    EXPECT_EQ(res->stats.pac_disc_deleted, 1u);
    EXPECT_EQ(res->stats.rewrite1_count, 2u);

    arena.Write(0x12000u, res->words, res->nwords);
    using Cb = uint64_t (*)(uint64_t, uint64_t);
    using CallerFn = uint64_t (*)(uint64_t, uint64_t, Cb);
    Cb cb = arena.As<Cb>(0x0000u);
    EXPECT_EQ(arena.As<CallerFn>(0x12000u)(10, 20, cb), 84u);

    in.clone_va = orig_va + (140ull << 20);
    OptOut res_bad;
    EXPECT_EQ(a64opt_optimize_fn(&in, &res_bad.out), A64OPT_REJECT_RELOC);
}

TEST(A64OptFp16Loop, LiftsMultiBlockDiamond4hLoopLiveDifferential)
{
    const uint32_t fn[] = {
        0x0F000400u,      // 0: movi v0.2s, #0
        EncCbz64(2, 10),  // 1: cbz x2, #11
        0xFC408401u,      // 2: ldr d1, [x0], #8
        0xFC408422u,      // 3: ldr d2, [x1], #8
        0x36000062u,      // 4: tbz w2, #0, #7
        0x0E411400u,      // 5: fadd v0.4h, v0.4h, v1.4h
        EncB(2),          // 6: b #8
        0x0EC21400u,      // 7: fsub v0.4h, v0.4h, v2.4h
        0x2E411C00u,      // 8: fmul v0.4h, v0.4h, v1.4h
        0xF1000442u,      // 9: subs x2, x2, #1
        EncBCond(1, -8),  // 10: b.ne #2
        0xFD000060u,      // 11: str d0, [x3]
        0xD65F03C0u,      // 12: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_multiblock_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_loop_ops_lifted, 3u);
    EXPECT_EQ(dj.res->stats.inlined_sites, 0u);

    constexpr size_t kN = 12;
    alignas(16) _Float16 a[kN * 4];
    alignas(16) _Float16 b[kN * 4];
    for (size_t i = 0; i < kN * 4; i++) {
        a[i] = static_cast<_Float16>(0.75f + static_cast<float>(i % 5) * 0.125f);
        b[i] = static_cast<_Float16>(0.25f + static_cast<float>(i % 7) * 0.0625f);
    }
    alignas(16) _Float16 ref_out[4] = {};
    alignas(16) _Float16 opt_out[4] = {};
    using Fn = void (*)(const _Float16 *, const _Float16 *, uint64_t, _Float16 *);
    dj.Orig<Fn>()(a, b, kN, ref_out);
    dj.Opt<Fn>()(a, b, kN, opt_out);
    for (int lane = 0; lane < 4; lane++) {
        EXPECT_NEAR(static_cast<float>(opt_out[lane]), static_cast<float>(ref_out[lane]), 0.01f) << "lane " << lane;
    }
}

TEST(A64OptFp16Loop, LiftsScalarHdMultiBlockLoopWithFcmpFmaddLiveDifferential)
{
    const uint32_t fn[] = {
        0x1EE703E0u,       // 0: fmov h0, wzr
        0x7C402401u,       // 1: ldr h1, [x0], #2
        0x7C402422u,       // 2: ldr h2, [x1], #2
        0x1EE02028u,       // 3: fcmp h1, #0.0
        EncBCond(11, 3),   // 4: b.lt #7
        0x1FC20020u,       // 5: fmadd h0, h1, h2, h0
        EncB(3),           // 6: b #9
        0x1EE23823u,       // 7: fsub h3, h1, h2
        0x1EE32800u,       // 8: fadd h0, h0, h3
        0x7C002460u,       // 9: str h0, [x3], #2
        0xF1000442u,       // 10: subs x2, x2, #1
        EncBCond(1, -10),  // 11: b.ne #1
        0xD65F03C0u,       // 12: ret
    };

    DiffJit dj;
    ASSERT_NO_FATAL_FAILURE(dj.Prepare(fn));
    EXPECT_EQ(dj.res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_scalar_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_multiblock_loops_lifted, 1u);
    EXPECT_EQ(dj.res->stats.fp16_loop_ops_lifted, 4u);
    EXPECT_LE(dj.res->stats.inlined_sites, 1u);

    constexpr size_t kN = 20;
    _Float16 a[kN], b[kN], ref_dst[kN] = {}, opt_dst[kN] = {};
    for (size_t i = 0; i < kN; i++) {
        a[i] = static_cast<_Float16>((static_cast<int>(i % 9) - 4) * 0.5f);
        b[i] = static_cast<_Float16>((static_cast<int>(i % 7) - 3) * 0.25f);
    }

    using ScalarFn = _Float16 (*)(const _Float16 *, const _Float16 *, uint64_t, _Float16 *);
    _Float16 ref_r = dj.Orig<ScalarFn>()(a, b, kN, ref_dst);
    _Float16 opt_r = dj.Opt<ScalarFn>()(a, b, kN, opt_dst);
    EXPECT_NEAR(static_cast<float>(opt_r), static_cast<float>(ref_r), 0.02f);
    for (size_t i = 0; i < kN; i++) {
        EXPECT_NEAR(static_cast<float>(opt_dst[i]), static_cast<float>(ref_dst[i]), 0.02f) << "idx " << i;
    }
}

TEST(A64OptInline, InlinesStraightAndEarlyReturnTinyLeafCalleesAndRejectsUnsafe)
{
    // Two tiny callees + one unsafe (modifies SP) callee in a lookup map.
    struct CalleeEntry {
        uint64_t va;
        std::vector<uint32_t> words;
    };

    const uint64_t orig_va = 0x100004000ull;
    const uint64_t clone_va = 0x100014000ull;
    const uint64_t c_straight_va = 0x100001000ull;
    const uint64_t c_early_va = 0x100002000ull;
    const uint64_t c_sp_va = 0x100003000ull;

    std::vector<CalleeEntry> table = {
        {c_straight_va,
         {
             0xD503237Fu,  // pacibsp
             0xF9400400u,  // ldr x0, [x0, #8]
             0x8B010000u,  // add x0, x0, x1
             0xD65F0FFFu,  // retab
         }},
        {c_early_va,
         {
             0xD503237Fu,     // pacibsp
             EncCbz64(0, 2),  // cbz x0, #3 (retab)
             0xF9400800u,     // ldr x0, [x0, #16]
             0xD65F0FFFu,     // retab
         }},
        {c_sp_va,
         {
             0xD10043FFu,  // sub sp, sp, #16 (modifies SP -> MUST NOT inline!)
             0x910043FFu,  // add sp, sp, #16
             0xD65F03C0u,  // ret
         }},
    };

    auto lookup = [](void *ctx, uint64_t va, uint32_t *max_w) -> const uint32_t * {
        auto *tab = static_cast<const std::vector<CalleeEntry> *>(ctx);
        for (const auto &e : *tab) {
            if (e.va == va) {
                *max_w = static_cast<uint32_t>(e.words.size());
                return e.words.data();
            }
        }
        return nullptr;
    };

    const uint32_t caller[] = {
        0xD503237Fu, 0xA9BE4FF4u, 0xA9017BFDu,
        0x910043FDu, 0xAA0203F3u, EncBl(orig_va + 20, c_straight_va),
        0xAA0003F4u, 0xAA1303E0u, EncBl(orig_va + 32, c_early_va),
        0x8B140000u, 0xA9417BFDu, 0xA8C24FF4u,
        0xD65F0FFFu,
    };

    a64opt_fn_in in = MakeOptIn(caller, sizeof(caller) / sizeof(caller[0]), orig_va, clone_va, true);
    in.enable_tiny_inline = true;
    in.lookup_callee = lookup;
    in.lookup_ctx = &table;

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(in, res));
    EXPECT_EQ(res->stats.callees_inlined, 2u);
    for (uint32_t i = 0; i < res->nwords; i++) {
        EXPECT_NE(res->words[i] & 0xFC000000u, 0x94000000u) << "unexpected BL left at word " << i;
    }

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, res->words, res->nwords);
    using Fn = uint64_t (*)(const uint64_t *, uint64_t, const uint64_t *);
    uint64_t p[3] = {10, 100, 1000};
    uint64_t q[3] = {20, 200, 2000};
    EXPECT_EQ(jit.As<Fn>()(p, 5, q), 100u + 5u + 2000u);
    EXPECT_EQ(jit.As<Fn>()(p, 5, nullptr), 100u + 5u);

    const uint32_t call_sp[] = {
        0xD503237Fu, 0xA9BF7BFDu, EncBl(orig_va + 8, c_sp_va), 0xA8C17BFDu, 0xD65F0FFFu,
    };
    in.words = call_sp;
    in.nwords = sizeof(call_sp) / sizeof(call_sp[0]);
    OptOut res_sp;
    ASSERT_EQ(a64opt_optimize_fn(&in, &res_sp.out), A64OPT_OK);
    EXPECT_EQ(res_sp->stats.callees_inlined, 0u);

    const uint32_t call_x30_live[] = {
        0xD503237Fu, 0xA9BF7BFDu, EncBl(orig_va + 8, c_straight_va),
        0xAA1E03E0u,  // mov x0, x30
        0xA8C17BFDu, 0xD65F0FFFu,
    };
    in.words = call_x30_live;
    in.nwords = sizeof(call_x30_live) / sizeof(call_x30_live[0]);
    OptOut res_lr;
    ASSERT_EQ(a64opt_optimize_fn(&in, &res_lr.out), A64OPT_OK);
    EXPECT_EQ(res_lr->stats.callees_inlined, 0u);
}

TEST(A64Opt, TinyInlineUnlocksFp16LoopLifting)
{
    const uint64_t orig_va = 0x190010000ull;
    const uint64_t clone_va = 0x190020000ull;
    const uint64_t step_va = 0x19000F000ull;

    const uint32_t step_callee[] = {
        0x91000800u,  // add x0, x0, #2
        0xD65F03C0u,  // ret
    };

    struct LookupCtx {
        uint64_t va;
        const uint32_t *words;
        uint32_t n;
    } lctx = {step_va, step_callee, 2};

    auto lookup = [](void *ctx, uint64_t va, uint32_t *max_w) -> const uint32_t * {
        const auto *c = static_cast<const LookupCtx *>(ctx);
        if (va != c->va)
            return nullptr;
        *max_w = c->n;
        return c->words;
    };

    const uint32_t fn[] = {
        0xA9BF7BFDu, 0x7D400001u,     0x1EE12800u, EncBl(orig_va + 12, step_va),
        0xF1000421u, EncBCond(1, -4), 0xA8C17BFDu, 0xD65F03C0u,
    };

    a64opt_fn_in in = MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), orig_va, clone_va, true);
    in.enable_tiny_inline = true;
    in.lookup_callee = lookup;
    in.lookup_ctx = &lctx;

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(in, res));
    EXPECT_EQ(res->stats.callees_inlined, 1u);
    EXPECT_EQ(res->stats.fp16_loops_lifted, 1u);
    EXPECT_EQ(res->stats.fp16_scalar_loops_lifted, 1u);
    EXPECT_EQ(res->stats.inlined_sites, 0u);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, res->words, res->nwords);
    alignas(16) _Float16 data[4] = {1.5f16, 2.25f16, -0.75f16, 4.0f16};
    using SumInitFn = _Float16 (*)(_Float16, const _Float16 *, uint64_t);
    EXPECT_NEAR(static_cast<float>(jit.As<SumInitFn>()(0.5f16, data, 4)), 7.5f, 0.01f);
}

TEST(A64Opt, RejectsFallthroughOffEndOnTrailingCondBranch)
{
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xF1000400u,  // subs x0, x0, #1
        EncBCond(1, -1),
    };
    a64opt_fn_in in = MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), 0x190010000ull, 0x190020000ull, true);
    OptOut res;
    EXPECT_EQ(a64opt_optimize_fn(&in, &res.out), A64OPT_REJECT_UNSAFE);
}

TEST(A64Opt, AllowLayoutOnlyClonesPureArm64Function)
{
    const uint32_t fn[] = {
        0x91000400u,  // add x0, x0, #1
        0xD65F03C0u,  // ret
    };
    a64opt_fn_in in = MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), 0x190010000ull, 0x190020000ull, false);
    in.enable_fp16_loop = false;
    in.enable_cold_split = false;

    OptOut res;
    EXPECT_EQ(a64opt_optimize_fn(&in, &res.out), A64OPT_REJECT_NO_BENEFIT);

    in.allow_layout_only = true;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(in, res));
    EXPECT_EQ(res->nwords, 2u);
}

TEST(A64Opt, PreservesOutlinedReturnRegistersAcrossPacAndDce)
{
    const uint32_t fn[] = {
        0xAA0803F0u,  // mov x16, x8
        0xD28E41F1u,  // mov x17, #0x720f
        0xDAC11A30u,  // autda x16, x17
        0xAA1003F1u,  // mov x17, x16
        0xDAC147F1u,  // xpacd x17
        0xEB11021Fu,  // cmp x16, x17
        0x54000040u,  // b.eq +8
        0xD4388E40u,  // brk #0xc472
        0xB8800E11u,  // ldrsw x17, [x16, #0]!
        0x8B110210u,  // add x16, x16, x17
        0xD28E41F1u,  // mov x17, #0x720f
        0xDAC10230u,  // pacia x16, x17
        0xD65F03C0u,  // ret
    };

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), 0x18c829d70ull, 0x18ffe5000ull), res));
    EXPECT_EQ(res->stats.dead_checks_deleted, 1u);
    EXPECT_EQ(res->stats.pac_nops_deleted, 1u);
    EXPECT_EQ(res->stats.pac_disc_deleted, 1u);

    bool has_add_x16 = false;
    for (uint32_t i = 0; i < res->nwords; i++) {
        if (res->words[i] == 0x8B110210u) {
            has_add_x16 = true;
        }
    }
    EXPECT_TRUE(has_add_x16);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0x1000u, res->words, res->nwords);

    const uint64_t wrap_va = reinterpret_cast<uint64_t>(jit.base);
    const uint64_t opt_va = wrap_va + 0x1000u;
    const uint32_t wrapper[] = {
        0xA9BF7BFDu,  // stp x29, x30, [sp, #-16]!
        0xAA0003E8u,  // mov x8, x0
        EncBl(wrap_va + 8u, opt_va),
        0xAA1003E0u,  // mov x0, x16
        0xA8C17BFDu,  // ldp x29, x30, [sp], #16
        0xD65F03C0u,  // ret
    };
    jit.Write(0, wrapper, sizeof(wrapper) / sizeof(wrapper[0]));

    int32_t rel_slot = -0x1c5edc;
    using WrapFn = uint64_t (*)(const int32_t *);
    const uint64_t expected = static_cast<uint64_t>(reinterpret_cast<intptr_t>(&rel_slot) + rel_slot);
    EXPECT_EQ(jit.As<WrapFn>(0)(&rel_slot), expected);
}

TEST(A64Opt, PreservesNonAapcsRegistersAcrossInlineLse)
{
    auto verify_preserved = [](const uint32_t *fn_words, uint32_t nwords, bool check_x16_x17) {
        OptOut res;
        ASSERT_NO_FATAL_FAILURE(OptimizeOk(MakeOptIn(fn_words, nwords, 0x190010000ull, 0x190020000ull), res));
        EXPECT_EQ(res->stats.inlined_sites, 1u);

        JitCode jit(16384);
        ASSERT_NE(jit.base, nullptr);
        jit.Write(0x1000u, res->words, res->nwords);

        const uint64_t wrap_va = reinterpret_cast<uint64_t>(jit.base);
        const uint64_t opt_va = wrap_va + 0x1000u;
        std::vector<uint32_t> wrap = {
            0xA9BE4FF4u,  // stp x20, x19, [sp, #-32]!
            0xA9017BFDu,  // stp x29, x30, [sp, #16]
            0xAA0203F3u,  // mov x19, x2 (out_regs)
        };
        for (uint32_t r = 9; r <= 17; r++) {
            wrap.push_back(0xD2800000u | (((0x100u + r) & 0xFFFFu) << 5) | r);
        }
        wrap.push_back(EncBl(wrap_va + 4ull * wrap.size(), opt_va));
        for (uint32_t r = 9; r <= 17; r++) {
            wrap.push_back(0xF9000260u | ((r - 9u) << 10) | r);
        }
        wrap.push_back(0xA9417BFDu);
        wrap.push_back(0xA8C24FF4u);
        wrap.push_back(0xD65F03C0u);
        jit.Write(0, wrap.data(), wrap.size());

        uint64_t val = 41;
        uint64_t saved[9] = {};
        using WrapFn = uint64_t (*)(uint64_t *, uint64_t, uint64_t *);
        EXPECT_EQ(jit.As<WrapFn>(0)(&val, 1, saved), 41u);
        EXPECT_EQ(val, 42u);
        for (uint32_t r = 9; r <= 15; r++) {
            EXPECT_EQ(saved[r - 9], 0x100u + r) << "clobbered x" << r;
        }
        if (check_x16_x17) {
            EXPECT_EQ(saved[16 - 9], 0x110u) << "clobbered x16";
            EXPECT_EQ(saved[17 - 9], 0x111u) << "clobbered x17";
        }
    };

    const uint32_t preserve_most_fn[] = {
        0xD503237Fu,  // pacibsp
        0xF8E10000u,  // ldaddal x1, x0, [x0]
        0xD65F0FFFu,  // retab
    };
    verify_preserved(preserve_most_fn, 3, false);

    const uint32_t outlined_fn[] = {
        0xF8E10000u,  // ldaddal x1, x0, [x0]
        0xD65F03C0u,  // ret
    };
    verify_preserved(outlined_fn, 2, true);
}

TEST(A64Opt, KeepsPacgaOperandsAndExpandsInline)
{
    const uint32_t fn[] = {
        0xD503237Fu,  // pacibsp
        0xD2800008u,  // mov x8, #0
        0x9AC03108u,  // pacga x8, x8, x0
        0x9AC13108u,  // pacga x8, x8, x1
        0xD360FD00u,  // lsr x0, x8, #32
        0xD65F0FFFu,  // retab
    };
    a64opt_fn_in in = MakeOptIn(fn, sizeof(fn) / sizeof(fn[0]), 0x18040e528ull, 0x187fe8000ull, false);
    in.enable_fp16_loop = false;
    in.enable_cold_split = false;

    OptOut res;
    ASSERT_NO_FATAL_FAILURE(OptimizeOk(in, res));
    EXPECT_EQ(res->stats.pac_disc_deleted, 0u);

    JitCode jit(16384);
    ASSERT_NE(jit.base, nullptr);
    jit.Write(0, res->words, res->nwords);
    using HashFn = uint64_t (*)(uint64_t, uint64_t);
    const uint64_t c0 = 0x676E69727453534Eull;  // "NSString"
    const uint64_t c1 = 0x0000007765695649ull;  // "IView\0\0\0"
    const uint64_t expected = a64x_eval_pacga(a64x_eval_pacga(0, c0), c1) >> 32;
    EXPECT_NE(expected, 0u);
    EXPECT_EQ(jit.As<HashFn>(0)(c0, c1), expected);
    EXPECT_NE(jit.As<HashFn>(0)(c0, c1), jit.As<HashFn>(0)(c1, c0));
}
#endif

TEST(A64Opt, RejectsOversizedBasicBlockWithoutOom)
{
    std::vector<uint32_t> fn(2100, 0xD503201Fu);  // nop
    fn[0] = 0xD503237Fu;                          // pacibsp
    fn.back() = 0xD65F0FFFu;                      // retab
    a64opt_fn_in in = MakeOptIn(fn.data(), static_cast<uint32_t>(fn.size()), 0x100004000ull, 0x100004000ull, false);
    a64opt_fn_out out = {};
    EXPECT_EQ(a64opt_optimize_fn(&in, &out), A64OPT_REJECT_UNSAFE);
    a64opt_fn_out_free(&out);
}

}  // namespace
