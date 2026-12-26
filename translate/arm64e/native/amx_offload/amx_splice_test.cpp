// SPDX-License-Identifier: MIT
#include <Accelerate/Accelerate.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "switch_amx_abi.h"
#include "translate/arm64e/native/splice_test_harness.h"

namespace {

using namespace switch_test;

constexpr const char *kBundlePath = "translate/arm64e/native/amx_offload/amx_offload_24b119.a64xsplice";

// Mock dynamic loader hooks capturing dlopen/dlsym calls and routing to the real host libSwitchAMX symbols.
struct MockDlState {
    int dlopen_calls = 0;
    int dlsym_calls = 0;
    bool return_null_handle = false;
    std::string last_path;
    int last_mode = 0;
};

MockDlState g_dl;
int g_fake_handle_sentinel = 0x5A17C4;

void *mockDlopen(const char *path, int mode)
{
    ++g_dl.dlopen_calls;
    g_dl.last_path = path ? path : "";
    g_dl.last_mode = mode;
    if (g_dl.return_null_handle)
        return nullptr;
    if (!path || std::strcmp(path, SWITCH_AMX_DYLIB_PATH) != 0)
        return nullptr;
    return &g_fake_handle_sentinel;
}

void *mockDlsym(void *handle, const char *sym)
{
    ++g_dl.dlsym_calls;
    if (handle != &g_fake_handle_sentinel || !sym)
        return nullptr;
    if (std::strcmp(sym, "switch_amx_cblas_sgemm") == 0)
        return reinterpret_cast<void *>(&switch_amx_cblas_sgemm);
    if (std::strcmp(sym, "switch_amx_vdsp_mmul") == 0)
        return reinterpret_cast<void *>(&switch_amx_vdsp_mmul);
    if (std::strcmp(sym, "switch_amx_vimage_box_argb8888") == 0)
        return reinterpret_cast<void *>(&switch_amx_vimage_box_argb8888);
    if (std::strcmp(sym, "switch_amx_vimage_tent_argb8888") == 0)
        return reinterpret_cast<void *>(&switch_amx_vimage_tent_argb8888);
    if (std::strcmp(sym, "switch_amx_bnns_matmul") == 0)
        return reinterpret_cast<void *>(&switch_amx_bnns_matmul);
    if (std::strcmp(sym, "switch_amx_bnns_fc") == 0)
        return reinterpret_cast<void *>(&switch_amx_bnns_fc);
    if (std::strcmp(sym, "switch_amx_bnns_internal_gemm_rm") == 0)
        return reinterpret_cast<void *>(&switch_amx_bnns_internal_gemm_rm);
    if (std::strcmp(sym, "switch_amx_bnns_internal_gemm_cm") == 0)
        return reinterpret_cast<void *>(&switch_amx_bnns_internal_gemm_cm);
    return nullptr;
}

struct FallbackLog {
    int blas_lp64_calls = 0;
    int blas_nl_calls = 0;
    int blas_ilp64_calls = 0;
    int vdsp_calls = 0;
    int box_calls = 0;
    int tent_calls = 0;
    int bnns_mm_calls = 0;
    int bnns_fc_calls = 0;
    int bnns_graph_gemm_calls = 0;
    int bnns_tier0_gemm_calls = 0;

    int last_order = 0;
    int last_ta = 0;
    int last_tb = 0;
    int64_t last_M = 0;
    int64_t last_N = 0;
    int64_t last_K = 0;
    float last_alpha = 0.0f;
    float last_beta = 0.0f;
    const void *last_A = nullptr;
    const void *last_B = nullptr;
    void *last_C = nullptr;
    const void *last_ws_out = nullptr;
    int64_t last_lda = 0;
    int64_t last_ldb = 0;
    int64_t last_ldc = 0;
    uint32_t last_flags = 0;
};

FallbackLog g_fb;

void mockOrigSgemm(int order, int ta, int tb, int M, int N, int K, float alpha, const float *A, int lda, const float *B,
                   int ldb, float beta, float *C, int ldc)
{
    ++g_fb.blas_lp64_calls;
    g_fb.last_order = order;
    g_fb.last_ta = ta;
    g_fb.last_tb = tb;
    g_fb.last_M = M;
    g_fb.last_N = N;
    g_fb.last_K = K;
    g_fb.last_alpha = alpha;
    g_fb.last_beta = beta;
    g_fb.last_A = A;
    g_fb.last_B = B;
    g_fb.last_C = C;
    g_fb.last_lda = lda;
    g_fb.last_ldb = ldb;
    g_fb.last_ldc = ldc;
}

void mockOrigSgemmNewLapack(int order, int ta, int tb, int M, int N, int K, float alpha, const float *A, int lda,
                            const float *B, int ldb, float beta, float *C, int ldc)
{
    ++g_fb.blas_nl_calls;
    g_fb.last_M = M;
    g_fb.last_N = N;
    g_fb.last_K = K;
    g_fb.last_ldb = ldb;
    g_fb.last_ldc = ldc;
    g_fb.last_B = B;
    g_fb.last_C = C;
    (void)order;
    (void)ta;
    (void)tb;
    (void)alpha;
    (void)A;
    (void)lda;
    (void)beta;
}

void mockOrigSgemmIlp64(int order, int ta, int tb, int64_t M, int64_t N, int64_t K, float alpha, const float *A,
                        int64_t lda, const float *B, int64_t ldb, float beta, float *C, int64_t ldc)
{
    ++g_fb.blas_ilp64_calls;
    g_fb.last_M = M;
    g_fb.last_N = N;
    g_fb.last_K = K;
    g_fb.last_lda = lda;
    g_fb.last_ldb = ldb;
    g_fb.last_ldc = ldc;
    g_fb.last_alpha = alpha;
    g_fb.last_beta = beta;
    g_fb.last_A = A;
    g_fb.last_B = B;
    g_fb.last_C = C;
    (void)order;
    (void)ta;
    (void)tb;
}

void mockOrigVdspMmul(const float *A, ptrdiff_t IA, const float *B, ptrdiff_t IB, float *C, ptrdiff_t IC, size_t M,
                      size_t N, size_t P)
{
    ++g_fb.vdsp_calls;
    g_fb.last_A = A;
    g_fb.last_B = B;
    g_fb.last_C = C;
    g_fb.last_M = static_cast<int64_t>(M);
    g_fb.last_N = static_cast<int64_t>(N);
    g_fb.last_K = static_cast<int64_t>(P);
    g_fb.last_lda = IA;
    g_fb.last_ldb = IB;
    g_fb.last_ldc = IC;
}

ptrdiff_t recordBlurFallback(int &counter, const SwitchVImageBuffer *src, const SwitchVImageBuffer *dst, uint32_t kh,
                             uint32_t kw, uint32_t flags, ptrdiff_t ret)
{
    ++counter;
    g_fb.last_A = src;
    g_fb.last_C = const_cast<SwitchVImageBuffer *>(dst);
    g_fb.last_M = kh;
    g_fb.last_N = kw;
    g_fb.last_flags = flags;
    return ret;
}

ptrdiff_t mockOrigBox(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dst, void *, size_t, size_t, uint32_t kh,
                      uint32_t kw, const uint8_t *, uint32_t flags)
{
    return recordBlurFallback(g_fb.box_calls, src, dst, kh, kw, flags, 4242);
}

ptrdiff_t mockOrigTent(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dst, void *, size_t, size_t,
                       uint32_t kh, uint32_t kw, const uint8_t *, uint32_t flags)
{
    return recordBlurFallback(g_fb.tent_calls, src, dst, kh, kw, flags, 4343);
}

int mockOrigBnnsMatMul(bool ta, bool tb, float alpha, const SwitchBnnsNDArray *A, const SwitchBnnsNDArray *B,
                       const SwitchBnnsNDArray *C, void *ws, const void *fp)
{
    ++g_fb.bnns_mm_calls;
    g_fb.last_ta = ta ? 1 : 0;
    g_fb.last_tb = tb ? 1 : 0;
    g_fb.last_alpha = alpha;
    g_fb.last_A = A;
    g_fb.last_B = B;
    g_fb.last_C = const_cast<SwitchBnnsNDArray *>(C);
    (void)ws;
    (void)fp;
    return 77;
}

int mockOrigBnnsFc(const SwitchBnnsFCParams *lp, const void *fp)
{
    ++g_fb.bnns_fc_calls;
    g_fb.last_A = lp;
    g_fb.last_B = fp;
    return 88;
}

// Exact Darwin ARM64 register + stack ABI for libBNNS 0x248c99140 (unused x7 puts A_ptr at [sp, #0x00]).
using BnnsGraphGemmFn = int (*)(uint32_t target, uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K,
                                const SwitchBnnsInternalMatrixLayout *A_layout, uint64_t unused_x7, const void *A_ptr,
                                size_t A_bytes, uint64_t A_is_packed, const SwitchBnnsInternalMatrixLayout *B_layout,
                                const void *B_ptr, size_t B_bytes, uint32_t B_is_packed, uint32_t C_dtype, void *C_ptr,
                                size_t C_bytes, size_t ldc, uint64_t bias_dtype, const void *bias_ptr,
                                size_t bias_bytes, uint32_t min_compute_dtype, uint32_t single_threaded,
                                size_t *workspace_size_out, void *workspace_ptr, size_t workspace_bytes);

// Exact Darwin ARM64 register + stack ABI for libBNNS 0x248b71c40 (alpha/beta in s0/s1).
using BnnsTier0GemmFn = int (*)(uint32_t target, uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K,
                                float alpha, float beta, const SwitchBnnsInternalMatrixLayout *A_layout,
                                uint64_t unused_x7, const void *A_ptr, size_t A_bytes, uint64_t A_is_packed,
                                const SwitchBnnsInternalMatrixLayout *B_layout, const void *B_ptr, size_t B_bytes,
                                uint32_t B_is_packed, uint32_t C_dtype, void *C_ptr, size_t C_bytes, size_t ldc,
                                uint64_t bias_dtype, const void *bias_ptr, size_t bias_bytes, uint32_t compute_flags,
                                uint32_t pad, size_t *workspace_size_out, void *workspace_ptr, size_t workspace_bytes);

int recordBnnsGemmFallback(int &counter, uint32_t target, uint32_t transA, uint32_t transB, size_t M, size_t N,
                           size_t K, const void *A_ptr, const void *B_ptr, void *C_ptr, size_t ldc, uint32_t C_dtype,
                           size_t *workspace_size_out, size_t ws_val, int ret)
{
    ++counter;
    g_fb.last_order = static_cast<int>(target);
    g_fb.last_ta = static_cast<int>(transA);
    g_fb.last_tb = static_cast<int>(transB);
    g_fb.last_M = static_cast<int64_t>(M);
    g_fb.last_N = static_cast<int64_t>(N);
    g_fb.last_K = static_cast<int64_t>(K);
    g_fb.last_A = A_ptr;
    g_fb.last_B = B_ptr;
    g_fb.last_C = C_ptr;
    g_fb.last_ldc = static_cast<int64_t>(ldc);
    g_fb.last_ws_out = workspace_size_out;
    g_fb.last_flags = C_dtype;
    if (workspace_size_out)
        *workspace_size_out = ws_val;
    return ret;
}

int mockOrigBnnsGraphGemm(uint32_t target, uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K,
                          const SwitchBnnsInternalMatrixLayout *, uint64_t, const void *A_ptr, size_t, uint64_t,
                          const SwitchBnnsInternalMatrixLayout *, const void *B_ptr, size_t, uint32_t, uint32_t C_dtype,
                          void *C_ptr, size_t, size_t ldc, uint64_t, const void *, size_t, uint32_t, uint32_t,
                          size_t *workspace_size_out, void *, size_t)
{
    return recordBnnsGemmFallback(g_fb.bnns_graph_gemm_calls, target, transA, transB, M, N, K, A_ptr, B_ptr, C_ptr, ldc,
                                  C_dtype, workspace_size_out, 4096u, 91);
}

int mockOrigBnnsTier0Gemm(uint32_t target, uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K, float alpha,
                          float beta, const SwitchBnnsInternalMatrixLayout *, uint64_t, const void *A_ptr, size_t,
                          uint64_t, const SwitchBnnsInternalMatrixLayout *, const void *B_ptr, size_t, uint32_t,
                          uint32_t C_dtype, void *C_ptr, size_t, size_t ldc, uint64_t, const void *, size_t, uint32_t,
                          uint32_t, size_t *workspace_size_out, void *, size_t)
{
    g_fb.last_alpha = alpha;
    g_fb.last_beta = beta;
    return recordBnnsGemmFallback(g_fb.bnns_tier0_gemm_calls, target, transA, transB, M, N, K, A_ptr, B_ptr, C_ptr, ldc,
                                  C_dtype, workspace_size_out, 8192u, 92);
}

std::vector<float> makeRandomFloats(size_t n, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<float> out(n);
    for (float &v : out)
        v = d(rng);
    return out;
}

struct AmxSpliceBundle : SpliceBundleFixture {
    void SetUp() override
    {
        openBundleFile(kBundlePath);
    }
};

TEST_F(AmxSpliceBundle, OpensCleanlyIsPureArmv80AndFitsReal24B119DscAdrpRange)
{
    EXPECT_EQ(b.nunits, 4u);
    EXPECT_EQ(b.nentries, 10u);
    for (uint32_t ui = 0; ui < b.nunits; ++ui)
        EXPECT_GT(b.units[ui].text_size, 0u);
    EXPECT_EQ(verifyStrictArmv80(b, false), "");

    // Verify exact 24B119 DSC ADRP+ADD reach from every Accelerate library to libdyld (_dlopen, _dlsym).
    constexpr uint64_t kRealUnitVas[] = {0x2484078d4ull, 0x247b31210ull, 0x24759ee8cull,
                                         0x24914d9e0ull, 0x248c99140ull, 0x248b71c40ull};
    constexpr uint64_t kDyldTargets[] = {0x1804602acull, 0x18046058cull};
    for (uint64_t pc : kRealUnitVas) {
        for (uint64_t tgt : kDyldTargets) {
            uint32_t adrpOut = 0;
            uint32_t addOut = 0;
            EXPECT_TRUE(a64x_splice_patch_adrp(0x90000010u, pc, tgt, &adrpOut))
                << "ADRP out of +-4 GiB range: " << std::hex << pc << " -> " << tgt;
            EXPECT_TRUE(a64x_splice_patch_pageoff12(0x91000210u, tgt, &addOut));
        }
    }
}

TEST_F(AmxSpliceBundle, BlasSpliceGatesThresholdsOffloadsToMetalAndPreservesFallbackArgs)
{
    LoadedUnit unit;
    ASSERT_TRUE(unit.load(b, "blas_24b119",
                          {
                              {"_dlopen+0", reinterpret_cast<const void *>(&mockDlopen)},
                              {"0x18046058c+0", reinterpret_cast<const void *>(&mockDlsym)},
                              {"_cblas_sgemm+4", reinterpret_cast<const void *>(&mockOrigSgemm)},
                              {"_cblas_sgemm$NEWLAPACK+4", reinterpret_cast<const void *>(&mockOrigSgemmNewLapack)},
                              {"_cblas_sgemm$NEWLAPACK$ILP64+4", reinterpret_cast<const void *>(&mockOrigSgemmIlp64)},
                          }));

    using Lp64Fn =
        void (*)(int, int, int, int, int, int, float, const float *, int, const float *, int, float, float *, int);
    using Ilp64Fn = void (*)(int, int, int, int64_t, int64_t, int64_t, float, const float *, int64_t, const float *,
                             int64_t, float, float *, int64_t);

    auto fnSgemm = unit.entry<Lp64Fn>("_cblas_sgemm");
    auto fnNewLapack = unit.entry<Lp64Fn>("_cblas_sgemm$NEWLAPACK");
    auto fnIlp64 = unit.entry<Ilp64Fn>("_cblas_sgemm$NEWLAPACK$ILP64");
    ASSERT_NE(fnSgemm, nullptr);
    ASSERT_NE(fnNewLapack, nullptr);
    ASSERT_NE(fnIlp64, nullptr);

    // 1. Small matrix (< 262144) bypasses dlopen completely and forwards every argument intact.
    g_dl = {};
    g_fb = {};
    float smallA[16]{}, smallB[16]{}, smallC[16]{};
    fnSgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_TRANS, SWITCH_CBLAS_NO_TRANS, 32, 32, 32, 2.25f, smallA, 40, smallB,
            44, -1.5f, smallC, 48);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.blas_lp64_calls, 1);
    EXPECT_EQ(g_fb.last_M, 32);
    EXPECT_EQ(g_fb.last_N, 32);
    EXPECT_EQ(g_fb.last_K, 32);
    EXPECT_EQ(g_fb.last_lda, 40);
    EXPECT_EQ(g_fb.last_ldb, 44);
    EXPECT_EQ(g_fb.last_ldc, 48);
    EXPECT_FLOAT_EQ(g_fb.last_alpha, 2.25f);
    EXPECT_FLOAT_EQ(g_fb.last_beta, -1.5f);
    EXPECT_EQ(g_fb.last_A, smallA);
    EXPECT_EQ(g_fb.last_B, smallB);
    EXPECT_EQ(g_fb.last_C, smallC);

    // 2. Large matrix (>= 262144) executes end-to-end through splice -> dlopen -> Metal GPU SGEMM.
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();
    g_dl = {};
    g_fb = {};
    constexpr int M = 80, N = 72, K = 64;
    std::vector<float> A = makeRandomFloats(M * K, 11);
    std::vector<float> B = makeRandomFloats(K * N, 12);
    std::vector<float> C(M * N, 0.0f);
    std::vector<float> refC(M * N, 0.0f);

    fnSgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, M, N, K, 1.5f, A.data(), K, B.data(),
            N, 0.0f, C.data(), N);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_dl.dlsym_calls, 1);
    EXPECT_EQ(g_dl.last_path, SWITCH_AMX_DYLIB_PATH);
    EXPECT_EQ(g_dl.last_mode, 0x85);
    EXPECT_EQ(g_fb.blas_lp64_calls, 0);

    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, M, N, K, 1.5f, A.data(), K, B.data(), N, 0.0f, refC.data(),
                N);
    float maxErr = 0.0f;
    for (size_t i = 0; i < C.size(); ++i)
        maxErr = std::max(maxErr, std::fabs(C[i] - refC[i]));
    EXPECT_LE(maxErr, 1e-4f);

    // Also verify NEWLAPACK and ILP64 entrypoints compute identically on GPU.
    std::fill(C.begin(), C.end(), 0.0f);
    fnNewLapack(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, M, N, K, 1.5f, A.data(), K,
                B.data(), N, 0.0f, C.data(), N);
    EXPECT_EQ(g_fb.blas_nl_calls, 0);
    for (size_t i = 0; i < C.size(); ++i)
        EXPECT_LE(std::fabs(C[i] - refC[i]), 1e-4f);

    std::fill(C.begin(), C.end(), 0.0f);
    fnIlp64(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, M, N, K, 1.5f, A.data(), K, B.data(),
            N, 0.0f, C.data(), N);
    EXPECT_EQ(g_fb.blas_ilp64_calls, 0);
    for (size_t i = 0; i < C.size(); ++i)
        EXPECT_LE(std::fabs(C[i] - refC[i]), 1e-4f);

    // 3. Absent libSwitchAMX.dylib (dlopen returns NULL) restores every arg and tail-calls original.
    g_dl = {};
    g_dl.return_null_handle = true;
    g_fb = {};
    fnIlp64(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, M, N, K, 3.0f, A.data(), K, B.data(),
            N, 0.5f, C.data(), N);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.blas_ilp64_calls, 1);
    EXPECT_EQ(g_fb.last_M, M);
    EXPECT_EQ(g_fb.last_N, N);
    EXPECT_EQ(g_fb.last_K, K);
    EXPECT_EQ(g_fb.last_ldb, N);
    EXPECT_EQ(g_fb.last_ldc, N);
    EXPECT_FLOAT_EQ(g_fb.last_alpha, 3.0f);
    EXPECT_FLOAT_EQ(g_fb.last_beta, 0.5f);
    g_dl.return_null_handle = false;
}

TEST_F(AmxSpliceBundle, VdspAndVImageBlurSplicesEndToEnd)
{
    LoadedUnit vdspUnit;
    ASSERT_TRUE(vdspUnit.load(b, "vdsp_24b119",
                              {
                                  {"_dlopen+0", reinterpret_cast<const void *>(&mockDlopen)},
                                  {"0x18046058c+0", reinterpret_cast<const void *>(&mockDlsym)},
                                  {"_vDSP_mmul+4", reinterpret_cast<const void *>(&mockOrigVdspMmul)},
                              }));

    using VdspFn =
        void (*)(const float *, ptrdiff_t, const float *, ptrdiff_t, float *, ptrdiff_t, size_t, size_t, size_t);
    auto fnMmul = vdspUnit.entry<VdspFn>("_vDSP_mmul");
    ASSERT_NE(fnMmul, nullptr);

    g_dl = {};
    g_fb = {};
    constexpr size_t M = 64, N = 64, P = 64;
    std::vector<float> A = makeRandomFloats(M * P, 21);
    std::vector<float> B = makeRandomFloats(P * N, 22);
    std::vector<float> C(M * N, 0.0f);
    std::vector<float> refC(M * N, 0.0f);

    // Non-unit stride bypasses dlopen directly.
    fnMmul(A.data(), 2, B.data(), 1, C.data(), 1, M, N, P);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.vdsp_calls, 1);
    EXPECT_EQ(g_fb.last_K, static_cast<int64_t>(P));

    // Unit-stride large matrix executes on Metal GPU and matches Apple vDSP_mmul.
    switch_amx_set_gpu_disabled(false);
    g_dl = {};
    g_fb = {};
    fnMmul(A.data(), 1, B.data(), 1, C.data(), 1, M, N, P);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.vdsp_calls, 0);
    vDSP_mmul(A.data(), 1, B.data(), 1, refC.data(), 1, M, N, P);
    for (size_t i = 0; i < C.size(); ++i)
        EXPECT_LE(std::fabs(C[i] - refC[i]), 1e-4f);

    LoadedUnit blurUnit;
    ASSERT_TRUE(blurUnit.load(b, "vimage_blur_24b119",
                              {
                                  {"_dlopen+0", reinterpret_cast<const void *>(&mockDlopen)},
                                  {"0x18046058c+0", reinterpret_cast<const void *>(&mockDlsym)},
                                  {"_vImageBoxConvolve_ARGB8888+4", reinterpret_cast<const void *>(&mockOrigBox)},
                                  {"_vImageTentConvolve_ARGB8888+4", reinterpret_cast<const void *>(&mockOrigTent)},
                              }));

    using BlurFn = ptrdiff_t (*)(const SwitchVImageBuffer *, const SwitchVImageBuffer *, void *, size_t, size_t,
                                 uint32_t, uint32_t, const uint8_t *, uint32_t);
    auto fnBox = blurUnit.entry<BlurFn>("_vImageBoxConvolve_ARGB8888");
    auto fnTent = blurUnit.entry<BlurFn>("_vImageTentConvolve_ARGB8888");
    ASSERT_NE(fnBox, nullptr);
    ASSERT_NE(fnTent, nullptr);

    std::mt19937 rng(303);
    std::vector<uint32_t> img(256 * 256);
    for (uint32_t &px : img)
        px = rng();
    std::vector<uint32_t> out(256 * 256, 0);
    std::vector<uint32_t> ref(256 * 256, 0);
    SwitchVImageBuffer sb{img.data(), 256, 256, 256 * 4u};
    SwitchVImageBuffer db{out.data(), 256, 256, 256 * 4u};

    // kvImageGetTempBufferSize must bypass dlopen and return Apple's query result.
    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnBox(&sb, &db, nullptr, 0, 0, 15, 15, nullptr, kvImageEdgeExtend | kvImageGetTempBufferSize), 4242);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.box_calls, 1);

    // Large tent blur executes on Metal GPU and matches Apple vImageTentConvolve_ARGB8888 within 1 LSB.
    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnTent(&sb, &db, nullptr, 0, 0, 15, 15, nullptr, kvImageEdgeExtend), kvImageNoError);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.tent_calls, 0);

    vImage_Buffer vSrc{img.data(), 256, 256, 256 * 4u};
    vImage_Buffer vRef{ref.data(), 256, 256, 256 * 4u};
    ASSERT_EQ(vImageTentConvolve_ARGB8888(&vSrc, &vRef, nullptr, 0, 0, 15, 15, nullptr, kvImageEdgeExtend),
              kvImageNoError);
    int maxDiff = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        for (int ch = 0; ch < 4; ++ch) {
            const int g = static_cast<int>((out[i] >> (ch * 8)) & 0xFFu);
            const int w = static_cast<int>((ref[i] >> (ch * 8)) & 0xFFu);
            maxDiff = std::max(maxDiff, std::abs(g - w));
        }
    }
    EXPECT_LE(maxDiff, 1);
}

TEST_F(AmxSpliceBundle, BnnsMatMulAndFullyConnectedSplicesEndToEnd)
{
    LoadedUnit bnnsUnit;
    ASSERT_TRUE(bnnsUnit.load(b, "bnns_24b119",
                              {
                                  {"_dlopen+0", reinterpret_cast<const void *>(&mockDlopen)},
                                  {"0x18046058c+0", reinterpret_cast<const void *>(&mockDlsym)},
                                  {"_BNNSMatMul+4", reinterpret_cast<const void *>(&mockOrigBnnsMatMul)},
                                  {"0x248bb5f7c+4", reinterpret_cast<const void *>(&mockOrigBnnsFc)},
                                  {"0x248c99140+4", reinterpret_cast<const void *>(&mockOrigBnnsGraphGemm)},
                                  {"0x248b71c40+4", reinterpret_cast<const void *>(&mockOrigBnnsTier0Gemm)},
                              }));

    using MatMulFn = int (*)(bool, bool, float, const SwitchBnnsNDArray *, const SwitchBnnsNDArray *,
                             const SwitchBnnsNDArray *, void *, const void *);
    using FcFn = int (*)(const SwitchBnnsFCParams *, const void *);

    auto fnMatMul = bnnsUnit.entry<MatMulFn>("_BNNSMatMul");
    auto fnFc = bnnsUnit.entryByVa<FcFn>(0x248bb5f7cull);
    auto fnGraphGemm = bnnsUnit.entryByVa<BnnsGraphGemmFn>(0x248c99140ull);
    auto fnTier0Gemm = bnnsUnit.entryByVa<BnnsTier0GemmFn>(0x248b71c40ull);
    ASSERT_NE(fnMatMul, nullptr);
    ASSERT_NE(fnFc, nullptr);
    ASSERT_NE(fnGraphGemm, nullptr);
    ASSERT_NE(fnTier0Gemm, nullptr);

    // Small FP32 MatMul bypasses dlopen cleanly.
    std::vector<float> sA = makeRandomFloats(16 * 16, 401);
    std::vector<float> sB = makeRandomFloats(16 * 16, 402);
    std::vector<float> sC(16 * 16, 0.0f);
    SwitchBnnsNDArray dA{}, dB{}, dC{};
    dA.layout = dB.layout = dC.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    dA.size[0] = dA.size[1] = dB.size[0] = dB.size[1] = dC.size[0] = dC.size[1] = 16;
    dA.data = sA.data();
    dB.data = sB.data();
    dC.data = sC.data();
    dA.data_type = dB.data_type = dC.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnMatMul(false, true, 1.5f, &dA, &dB, &dC, nullptr, nullptr), 77);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.bnns_mm_calls, 1);
    EXPECT_EQ(g_fb.last_tb, 1);
    EXPECT_FLOAT_EQ(g_fb.last_alpha, 1.5f);

    // Large FP32 MatMul routes through Metal GPU.
    switch_amx_set_gpu_disabled(false);
    std::vector<float> lA = makeRandomFloats(72 * 64, 403);
    std::vector<float> lB = makeRandomFloats(64 * 68, 404);
    std::vector<float> lC(72 * 68, 0.0f);
    std::vector<float> lRef(72 * 68, 0.0f);
    dA.size[0] = 64;
    dA.size[1] = 72;
    dA.data = lA.data();
    dB.size[0] = 68;
    dB.size[1] = 64;
    dB.data = lB.data();
    dC.size[0] = 68;
    dC.size[1] = 72;
    dC.data = lC.data();

    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnMatMul(false, false, 1.0f, &dA, &dB, &dC, nullptr, nullptr), 0);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_mm_calls, 0);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, 72, 68, 64, 1.0f, lA.data(), 64, lB.data(), 68, 0.0f,
                lRef.data(), 68);
    for (size_t i = 0; i < lC.size(); ++i)
        EXPECT_LE(std::fabs(lC[i] - lRef[i]), 1e-4f);

    // Small FP16 MatMul MUST still intercept (never fall into libBNNS's ARMv8.2 FP16 trap storms).
    std::vector<uint16_t> hA(16 * 16, 0x3C00u);  // 1.0 in IEEE FP16
    std::vector<uint16_t> hB(16 * 16, 0x3C00u);
    std::vector<uint16_t> hC(16 * 16, 0);
    dA.size[0] = dA.size[1] = dB.size[0] = dB.size[1] = dC.size[0] = dC.size[1] = 16;
    dA.data = hA.data();
    dB.data = hB.data();
    dC.data = hC.data();
    dA.data_type = dB.data_type = dC.data_type = SWITCH_BNNS_DTYPE_FLOAT16;

    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnMatMul(false, false, 1.0f, &dA, &dB, &dC, nullptr, nullptr), 0);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_mm_calls, 0);
    // 16 * (1.0 * 1.0) == 16.0 == 0x4C00 in IEEE FP16.
    EXPECT_EQ(hC[0], 0x4C00u);

    // FullyConnected splice: small FP32 bypasses, large FP32 offloads to GPU.
    SwitchBnnsFCParams fc{};
    fc.i_desc.layout = fc.w_desc.layout = fc.o_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    fc.i_desc.data_type = fc.w_desc.data_type = fc.o_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT32;
    fc.i_desc.size[0] = 16;
    fc.i_desc.size[1] = 16;
    fc.i_desc.data = sA.data();
    fc.w_desc.size[0] = 16;
    fc.w_desc.size[1] = 16;
    fc.w_desc.data = sB.data();
    fc.o_desc.size[0] = 16;
    fc.o_desc.size[1] = 16;
    fc.o_desc.data = sC.data();

    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnFc(&fc, nullptr), 88);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.bnns_fc_calls, 1);

    std::vector<float> fcIn = makeRandomFloats(64 * 64, 501);
    std::vector<float> fcW = makeRandomFloats(64 * 64, 502);
    std::vector<float> fcOut(64 * 64, 0.0f);
    fc.i_desc.size[0] = 64;
    fc.i_desc.size[1] = 64;
    fc.i_desc.data = fcIn.data();
    fc.w_desc.size[0] = 64;
    fc.w_desc.size[1] = 64;
    fc.w_desc.data = fcW.data();
    fc.o_desc.size[0] = 64;
    fc.o_desc.size[1] = 64;
    fc.o_desc.data = fcOut.data();

    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnFc(&fc, nullptr), 0);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_fc_calls, 0);
    std::vector<float> fcRef(64 * 64, 0.0f);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans, 64, 64, 64, 1.0f, fcIn.data(), 64, fcW.data(), 64, 0.0f,
                fcRef.data(), 64);
    for (size_t i = 0; i < fcOut.size(); ++i)
        EXPECT_LE(std::fabs(fcOut[i] - fcRef[i]), 1e-4f);

    // Internal BNNSGraph row-major choke point (0x248c99140) and tier-0 col-major kernel (0x248b71c40).
    auto makeLayout = [](uint32_t dtype, uint64_t ld) {
        const uint32_t elem = (dtype == SWITCH_BNNS_DTYPE_FLOAT16) ? 2u : 4u;
        return SwitchBnnsInternalMatrixLayout{dtype, 0u, ld * elem, elem, 1u, {0, 0, 0}};
    };

    // 1. Workspace query bypasses dlopen completely and preserves every stack & register arg.
    SwitchBnnsInternalMatrixLayout lA64 = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, 64);
    SwitchBnnsInternalMatrixLayout lB64 = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, 64);
    size_t wsSize = 0;
    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnGraphGemm(0xa, 0, 1, 64, 64, 64, &lA64, 0, fcIn.data(), fcIn.size() * 4u, 0, &lB64, fcW.data(),
                          fcW.size() * 4u, 0, SWITCH_BNNS_DTYPE_FLOAT32, fcOut.data(), fcOut.size() * 4u, 64, 0,
                          nullptr, 0, SWITCH_BNNS_DTYPE_FLOAT32, 0, &wsSize, nullptr, 0),
              91);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.bnns_graph_gemm_calls, 1);
    EXPECT_EQ(wsSize, 4096u);
    EXPECT_EQ(g_fb.last_order, 0xa);
    EXPECT_EQ(g_fb.last_tb, 1);
    EXPECT_EQ(g_fb.last_A, fcIn.data());
    EXPECT_EQ(g_fb.last_B, fcW.data());
    EXPECT_EQ(g_fb.last_C, fcOut.data());
    EXPECT_EQ(g_fb.last_ws_out, &wsSize);

    // 2. Packed weights or small FP32 bypass dlopen cleanly.
    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnGraphGemm(0xa, 0, 0, 64, 64, 64, &lA64, 0, fcIn.data(), fcIn.size() * 4u, 0, &lB64, fcW.data(),
                          fcW.size() * 4u, 1, SWITCH_BNNS_DTYPE_FLOAT32, fcOut.data(), fcOut.size() * 4u, 64, 0,
                          nullptr, 0, SWITCH_BNNS_DTYPE_FLOAT32, 0, nullptr, nullptr, 0),
              91);
    EXPECT_EQ(g_dl.dlopen_calls, 0);
    EXPECT_EQ(g_fb.bnns_graph_gemm_calls, 1);

    // 3. Large FP32 BNNSGraph matmul+bias executes end-to-end through 0x248c99140 splice -> Metal GPU.
    std::vector<float> gBias = makeRandomFloats(64, 601);
    std::fill(fcOut.begin(), fcOut.end(), 0.0f);
    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnGraphGemm(0xa, 0, 1, 64, 64, 64, &lA64, 0, fcIn.data(), fcIn.size() * 4u, 0, &lB64, fcW.data(),
                          fcW.size() * 4u, 0, SWITCH_BNNS_DTYPE_FLOAT32, fcOut.data(), fcOut.size() * 4u, 64,
                          SWITCH_BNNS_DTYPE_FLOAT32, gBias.data(), gBias.size() * 4u, SWITCH_BNNS_DTYPE_FLOAT32, 0,
                          nullptr, nullptr, 0),
              0);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_graph_gemm_calls, 0);
    for (uint32_t r = 0; r < 64; ++r) {
        for (uint32_t c = 0; c < 64; ++c)
            EXPECT_LE(std::fabs(fcOut[r * 64 + c] - (fcRef[r * 64 + c] + gBias[c])), 1e-4f);
    }

    // 4. Small FP16 through 0x248c99140 intercepts (avoids Cortex-A57 FP16 traps/slow path).
    SwitchBnnsInternalMatrixLayout hLay16 = makeLayout(SWITCH_BNNS_DTYPE_FLOAT16, 16);
    std::fill(hC.begin(), hC.end(), 0);
    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnGraphGemm(0xa, 0, 0, 16, 16, 16, &hLay16, 0, hA.data(), hA.size() * 2u, 0, &hLay16, hB.data(),
                          hB.size() * 2u, 0, SWITCH_BNNS_DTYPE_FLOAT16, hC.data(), hC.size() * 2u, 16, 0, nullptr, 0,
                          SWITCH_BNNS_DTYPE_FLOAT16, 0, nullptr, nullptr, 0),
              0);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_graph_gemm_calls, 0);
    EXPECT_EQ(hC[0], 0x4C00u);

    // 5. Direct tier-0 col-major kernel (0x248b71c40): GPU offload with alpha/beta/bias AND fallback arg preservation.
    constexpr size_t tM = 68, tN = 72, tK = 64;
    std::vector<float> tA = makeRandomFloats(tM * tK, 610);
    std::vector<float> tB = makeRandomFloats(tK * tN, 611);
    std::vector<float> tC = makeRandomFloats(tM * tN, 612);
    std::vector<float> tRef = tC;
    std::vector<float> tBias = makeRandomFloats(tM, 613);
    SwitchBnnsInternalMatrixLayout tALay = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, tM);
    SwitchBnnsInternalMatrixLayout tBLay = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, tK);

    g_dl = {};
    g_fb = {};
    EXPECT_EQ(fnTier0Gemm(0xa, 0, 0, tM, tN, tK, 1.5f, -0.5f, &tALay, 0, tA.data(), tA.size() * 4u, 0, &tBLay,
                          tB.data(), tB.size() * 4u, 0, SWITCH_BNNS_DTYPE_FLOAT32, tC.data(), tC.size() * 4u, tM,
                          SWITCH_BNNS_DTYPE_FLOAT32, tBias.data(), tBias.size() * 4u, 0, 0, nullptr, nullptr, 0),
              0);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_tier0_gemm_calls, 0);
    cblas_sgemm(CblasColMajor, CblasNoTrans, CblasNoTrans, static_cast<int>(tM), static_cast<int>(tN),
                static_cast<int>(tK), 1.5f, tA.data(), static_cast<int>(tM), tB.data(), static_cast<int>(tK), -0.5f,
                tRef.data(), static_cast<int>(tM));
    for (size_t col = 0; col < tN; ++col) {
        for (size_t row = 0; row < tM; ++row)
            EXPECT_LE(std::fabs(tC[col * tM + row] - (tRef[col * tM + row] + tBias[row])), 1e-4f);
    }

    // Absent libSwitchAMX (dlopen NULL) on 0x248b71c40 restores alpha/beta/regs/stack intact and calls original.
    g_dl = {};
    g_dl.return_null_handle = true;
    g_fb = {};
    EXPECT_EQ(fnTier0Gemm(0xa, 1, 0, tM, tN, tK, 2.25f, -0.75f, &tALay, 0, tA.data(), tA.size() * 4u, 0, &tBLay,
                          tB.data(), tB.size() * 4u, 0, SWITCH_BNNS_DTYPE_FLOAT32, tC.data(), tC.size() * 4u, tM,
                          SWITCH_BNNS_DTYPE_FLOAT32, tBias.data(), tBias.size() * 4u, 0, 0, nullptr, nullptr, 0),
              92);
    EXPECT_EQ(g_dl.dlopen_calls, 1);
    EXPECT_EQ(g_fb.bnns_tier0_gemm_calls, 1);
    EXPECT_EQ(g_fb.last_order, 0xa);
    EXPECT_EQ(g_fb.last_ta, 1);
    EXPECT_EQ(g_fb.last_tb, 0);
    EXPECT_EQ(g_fb.last_M, static_cast<int64_t>(tM));
    EXPECT_EQ(g_fb.last_N, static_cast<int64_t>(tN));
    EXPECT_EQ(g_fb.last_K, static_cast<int64_t>(tK));
    EXPECT_FLOAT_EQ(g_fb.last_alpha, 2.25f);
    EXPECT_FLOAT_EQ(g_fb.last_beta, -0.75f);
    EXPECT_EQ(g_fb.last_A, tA.data());
    EXPECT_EQ(g_fb.last_B, tB.data());
    EXPECT_EQ(g_fb.last_C, tC.data());
    EXPECT_EQ(g_fb.last_ldc, static_cast<int64_t>(tM));
    g_dl.return_null_handle = false;
}

}  // namespace
