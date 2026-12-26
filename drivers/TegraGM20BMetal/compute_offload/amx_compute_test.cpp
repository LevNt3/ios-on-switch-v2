// SPDX-License-Identifier: MIT
#include <Accelerate/Accelerate.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#include "switch_amx_abi.h"
#include "switch_amx_neon.h"

namespace {

std::vector<float> randomFloats(size_t n, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> dist(-1.5f, 1.5f);
    std::vector<float> out(n);
    for (float &v : out)
        v = dist(rng);
    return out;
}

std::vector<uint16_t> randomF16(size_t n, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    std::vector<uint16_t> out(n);
    for (uint16_t &v : out)
        v = switch_amx_f32_to_f16(dist(rng));
    return out;
}

void refGemmDouble(bool colMajor, bool transA, bool transB, uint32_t M, uint32_t N, uint32_t K, double alpha,
                   const float *A, uint32_t lda, const float *B, uint32_t ldb, double beta, float *C, uint32_t ldc)
{
    for (uint32_t i = 0; i < M; ++i) {
        for (uint32_t j = 0; j < N; ++j) {
            double acc = 0.0;
            for (uint32_t k = 0; k < K; ++k) {
                double av = 0.0;
                double bv = 0.0;
                if (!colMajor) {
                    av = transA ? A[static_cast<size_t>(k) * lda + i] : A[static_cast<size_t>(i) * lda + k];
                    bv = transB ? B[static_cast<size_t>(j) * ldb + k] : B[static_cast<size_t>(k) * ldb + j];
                } else {
                    av = transA ? A[static_cast<size_t>(i) * lda + k] : A[static_cast<size_t>(k) * lda + i];
                    bv = transB ? B[static_cast<size_t>(k) * ldb + j] : B[static_cast<size_t>(j) * ldb + k];
                }
                acc += av * bv;
            }
            const size_t idx = colMajor ? (static_cast<size_t>(j) * ldc + i) : (static_cast<size_t>(i) * ldc + j);
            const double prev = (beta != 0.0) ? static_cast<double>(C[idx]) : 0.0;
            C[idx] = static_cast<float>(alpha * acc + beta * prev);
        }
    }
}

TEST(AmxCompute, MetalDeviceIsAvailableOnHost)
{
    switch_amx_set_gpu_disabled(false);
    ASSERT_TRUE(switch_amx_gpu_available());
}

TEST(AmxCompute, SgemmMatchesDoubleReferenceAcrossShapesAndLayouts)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    struct Case {
        int order;
        int transA;
        int transB;
        uint32_t M, N, K;
        uint32_t padA, padB, padC;
        float alpha, beta;
    };

    const Case cases[] = {
        {SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, 73, 97, 113, 0, 0, 0, 1.0f, 0.0f},
        {SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_TRANS, SWITCH_CBLAS_NO_TRANS, 85, 67, 91, 5, 7, 11, 1.25f, -0.5f},
        {SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_TRANS, 95, 79, 83, 3, 9, 4, -0.75f, 2.0f},
        {SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_TRANS, SWITCH_CBLAS_TRANS, 65, 69, 77, 1, 2, 3, 0.5f, 1.0f},
        {SWITCH_CBLAS_COL_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, 71, 89, 101, 4, 6, 8, 1.5f, 0.25f},
        {SWITCH_CBLAS_COL_MAJOR, SWITCH_CBLAS_TRANS, SWITCH_CBLAS_NO_TRANS, 81, 63, 75, 2, 3, 5, 1.0f, 0.0f},
        {SWITCH_CBLAS_COL_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_TRANS, 67, 83, 79, 0, 5, 7, -1.0f, 0.5f},
        {SWITCH_CBLAS_COL_MAJOR, SWITCH_CBLAS_TRANS, SWITCH_CBLAS_TRANS, 128, 128, 128, 0, 0, 0, 2.0f, -1.0f},
    };

    uint32_t seed = 100;
    for (const Case &tc : cases) {
        const bool col = (tc.order == SWITCH_CBLAS_COL_MAJOR);
        const bool tA = (tc.transA != SWITCH_CBLAS_NO_TRANS);
        const bool tB = (tc.transB != SWITCH_CBLAS_NO_TRANS);

        const uint32_t aOuter = col ? (tA ? tc.M : tc.K) : (tA ? tc.K : tc.M);
        const uint32_t aInner = col ? (tA ? tc.K : tc.M) : (tA ? tc.M : tc.K);
        const uint32_t bOuter = col ? (tB ? tc.K : tc.N) : (tB ? tc.N : tc.K);
        const uint32_t bInner = col ? (tB ? tc.N : tc.K) : (tB ? tc.K : tc.N);
        const uint32_t cOuter = col ? tc.N : tc.M;
        const uint32_t cInner = col ? tc.M : tc.N;

        const uint32_t lda = aInner + tc.padA;
        const uint32_t ldb = bInner + tc.padB;
        const uint32_t ldc = cInner + tc.padC;

        std::vector<float> A = randomFloats(static_cast<size_t>(aOuter) * lda, seed++);
        std::vector<float> B = randomFloats(static_cast<size_t>(bOuter) * ldb, seed++);
        std::vector<float> C = randomFloats(static_cast<size_t>(cOuter) * ldc, seed++);

        // Plant sentinel values in padding columns, and NaN in active C when beta == 0 to verify BLAS contract.
        constexpr float kGuard = 1337.25f;
        for (uint32_t o = 0; o < cOuter; ++o) {
            if (tc.beta == 0.0f) {
                for (uint32_t i = 0; i < cInner; ++i)
                    C[static_cast<size_t>(o) * ldc + i] = std::numeric_limits<float>::quiet_NaN();
            }
            for (uint32_t i = cInner; i < ldc; ++i)
                C[static_cast<size_t>(o) * ldc + i] = kGuard;
        }
        std::vector<float> refC = C;

        const int handled = switch_amx_cblas_sgemm(tc.order, tc.transA, tc.transB, tc.M, tc.N, tc.K, tc.alpha, A.data(),
                                                   lda, B.data(), ldb, tc.beta, C.data(), ldc);
        ASSERT_EQ(handled, 1);

        refGemmDouble(col, tA, tB, tc.M, tc.N, tc.K, tc.alpha, A.data(), lda, B.data(), ldb, tc.beta, refC.data(), ldc);

        float maxErr = 0.0f;
        for (uint32_t o = 0; o < cOuter; ++o) {
            for (uint32_t i = 0; i < cInner; ++i) {
                const float got = C[static_cast<size_t>(o) * ldc + i];
                const float want = refC[static_cast<size_t>(o) * ldc + i];
                ASSERT_FALSE(std::isnan(got));
                maxErr = std::max(maxErr, std::fabs(got - want));
            }
            for (uint32_t i = cInner; i < ldc; ++i)
                ASSERT_EQ(C[static_cast<size_t>(o) * ldc + i], kGuard) << "padding column clobbered";
        }
        EXPECT_LE(maxErr, 1e-4f) << "M=" << tc.M << " N=" << tc.N << " K=" << tc.K << " col=" << col;
    }

    SwitchAmxStats st{};
    switch_amx_get_stats(&st);
    EXPECT_EQ(st.gpu_dispatches, std::size(cases));
}

TEST(AmxCompute, ZeroCopyPageAlignedBindingsWork)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    constexpr uint32_t N = 128;
    const size_t bytes = static_cast<size_t>(N) * N * sizeof(float);
    const size_t page = static_cast<size_t>(getpagesize());
    const size_t allocBytes = (bytes + page - 1) & ~(page - 1);

    void *pA = nullptr, *pB = nullptr, *pC = nullptr;
    ASSERT_EQ(posix_memalign(&pA, page, allocBytes), 0);
    ASSERT_EQ(posix_memalign(&pB, page, allocBytes), 0);
    ASSERT_EQ(posix_memalign(&pC, page, allocBytes), 0);

    std::vector<float> initA = randomFloats(N * N, 42);
    std::vector<float> initB = randomFloats(N * N, 43);
    std::memcpy(pA, initA.data(), bytes);
    std::memcpy(pB, initB.data(), bytes);
    std::memset(pC, 0, bytes);

    const int handled = switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, N,
                                               N, N, 1.0f, static_cast<float *>(pA), N, static_cast<float *>(pB), N,
                                               0.0f, static_cast<float *>(pC), N);
    ASSERT_EQ(handled, 1);

    std::vector<float> refC(N * N, 0.0f);
    refGemmDouble(false, false, false, N, N, N, 1.0, initA.data(), N, initB.data(), N, 0.0, refC.data(), N);

    float maxErr = 0.0f;
    const auto *gotC = static_cast<const float *>(pC);
    for (size_t i = 0; i < N * N; ++i)
        maxErr = std::max(maxErr, std::fabs(gotC[i] - refC[i]));
    EXPECT_LE(maxErr, 1e-4f);

    SwitchAmxStats st{};
    switch_amx_get_stats(&st);
    EXPECT_GE(st.zero_copy_binds, 3u);
    EXPECT_EQ(st.gpu_dispatches, 1u);

    std::free(pA);
    std::free(pB);
    std::free(pC);
}

TEST(AmxCompute, ZeroCopyReuseForAliasedABAndNonPageMultipleTailSafety)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    constexpr uint32_t N = 128;
    const size_t bytes = static_cast<size_t>(N) * N * sizeof(float);
    const size_t page = static_cast<size_t>(getpagesize());
    const size_t allocBytes = (bytes + page - 1u) & ~(page - 1u);

    void *pA = nullptr, *pC = nullptr;
    ASSERT_EQ(posix_memalign(&pA, page, allocBytes), 0);
    ASSERT_EQ(posix_memalign(&pC, page, allocBytes), 0);
    std::vector<float> initA = randomFloats(N * N, 142);
    std::memcpy(pA, initA.data(), bytes);
    std::memset(pC, 0, bytes);

    const int handledGram = switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_TRANS, N,
                                                   N, N, 1.0f, static_cast<float *>(pA), N, static_cast<float *>(pA), N,
                                                   0.0f, static_cast<float *>(pC), N);
    ASSERT_EQ(handledGram, 1);

    std::vector<float> refGram(N * N, 0.0f);
    refGemmDouble(false, false, true, N, N, N, 1.0, initA.data(), N, initA.data(), N, 0.0, refGram.data(), N);
    float maxErr = 0.0f;
    const auto *gotGram = static_cast<const float *>(pC);
    for (size_t i = 0; i < N * N; ++i)
        maxErr = std::max(maxErr, std::fabs(gotGram[i] - refGram[i]));
    EXPECT_LE(maxErr, 1e-4f);

    SwitchAmxStats st{};
    switch_amx_get_stats(&st);
    EXPECT_EQ(st.gpu_dispatches, 1u);
    EXPECT_EQ(st.zero_copy_binds, 2u);

    std::free(pA);
    std::free(pC);

    // Non-page-multiple span on a page-aligned buffer must stage instead of importing trailing page bytes.
    switch_amx_reset_stats();
    constexpr uint32_t M = 73, N2 = 97, K = 71;
    const size_t cBytes = static_cast<size_t>(M) * N2 * sizeof(float);
    const size_t cAlloc = (cBytes + page - 1u) & ~(page - 1u);
    ASSERT_NE(cBytes % page, 0u);

    void *pC2 = nullptr;
    ASSERT_EQ(posix_memalign(&pC2, page, cAlloc), 0);
    std::memset(pC2, 0xA5, cAlloc);

    std::vector<float> a2 = randomFloats(M * K, 143);
    std::vector<float> b2 = randomFloats(K * N2, 144);
    const int handledTail =
        switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, M, N2, K, 1.0f,
                               a2.data(), K, b2.data(), N2, 0.0f, static_cast<float *>(pC2), N2);
    ASSERT_EQ(handledTail, 1);

    std::vector<float> ref2(M * N2, 0.0f);
    refGemmDouble(false, false, false, M, N2, K, 1.0, a2.data(), K, b2.data(), N2, 0.0, ref2.data(), N2);
    const auto *got2 = static_cast<const float *>(pC2);
    float maxErr2 = 0.0f;
    for (size_t i = 0; i < M * N2; ++i)
        maxErr2 = std::max(maxErr2, std::fabs(got2[i] - ref2[i]));
    EXPECT_LE(maxErr2, 1e-4f);

    const auto *tailBytes = static_cast<const uint8_t *>(pC2);
    for (size_t i = cBytes; i < cAlloc; ++i)
        ASSERT_EQ(tailBytes[i], 0xA5u) << "tail byte clobbered at offset " << i;

    switch_amx_get_stats(&st);
    EXPECT_EQ(st.zero_copy_binds, 0u);
    EXPECT_EQ(st.gpu_dispatches, 1u);
    std::free(pC2);
}

TEST(AmxCompute, AlphaZeroNanSafetyAndBlurPartialOverlap)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    constexpr uint32_t N = 72;
    std::vector<float> nanA(N * N, std::numeric_limits<float>::quiet_NaN());
    std::vector<float> nanB(N * N, std::numeric_limits<float>::quiet_NaN());
    std::vector<float> outC(N * N, 3.0f);
    EXPECT_EQ(switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, N, N, N,
                                     0.0f, nanA.data(), N, nanB.data(), N, 1.0f, outC.data(), N),
              0);

    std::vector<uint16_t> nanH(32 * 32, 0x7E00u);
    std::vector<uint16_t> outH(32 * 36, 0x3C00u);
    SwitchBnnsNDArray dA{}, dB{}, dC{};
    dA.layout = dB.layout = dC.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    dA.size[0] = 32;
    dA.size[1] = 32;
    dA.data = nanH.data();
    dA.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    dB = dA;
    dC.size[0] = 32;
    dC.size[1] = 32;
    dC.stride[0] = 1;
    dC.stride[1] = 36;
    dC.data = outH.data();
    dC.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    int ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 0.0f, &dA, &dB, &dC, nullptr, nullptr, &ret), 1);
    ASSERT_EQ(ret, 0);
    for (uint32_t r = 0; r < 32; ++r) {
        for (uint32_t c = 0; c < 32; ++c)
            EXPECT_EQ(outH[r * 36 + c], 0u);
        for (uint32_t c = 32; c < 36; ++c)
            EXPECT_EQ(outH[r * 36 + c], 0x3C00u);
    }

    // Page-aligned partial ROI overlap where dst lies inside src with LeaveAlphaUnchanged must stage src.
    const size_t page = static_cast<size_t>(getpagesize());
    const size_t imgBytes = 256u * 256u * sizeof(uint32_t);
    void *pImg = nullptr;
    ASSERT_EQ(posix_memalign(&pImg, page, imgBytes), 0);
    std::mt19937 rng(1777);
    auto *imgPx = static_cast<uint32_t *>(pImg);
    for (size_t i = 0; i < 256u * 256u; ++i)
        imgPx[i] = rng();
    std::vector<uint32_t> refIn(imgPx, imgPx + 256u * 256u);
    std::vector<uint32_t> refOut(224u * 256u, 0u);

    vImage_Buffer ovSrc{imgPx, 256, 256, 256 * 4u};
    vImage_Buffer ovDst{imgPx + 16 * 256, 224, 256, 256 * 4u};
    vImage_Buffer refSrc{refIn.data(), 256, 256, 256 * 4u};
    vImage_Buffer refDst{refOut.data(), 224, 256, 256 * 4u};
    const Pixel_8888 bg = {0xFF, 0x10, 0x20, 0x30};
    ptrdiff_t err = -1;
    switch_amx_reset_stats();
    ASSERT_EQ(switch_amx_vimage_box_argb8888(reinterpret_cast<const SwitchVImageBuffer *>(&ovSrc),
                                             reinterpret_cast<const SwitchVImageBuffer *>(&ovDst), nullptr, 0, 8, 15,
                                             15, bg, kvImageEdgeExtend | kvImageLeaveAlphaUnchanged, &err),
              1);
    ASSERT_EQ(err, kvImageNoError);
    ASSERT_EQ(vImageBoxConvolve_ARGB8888(&refSrc, &refDst, nullptr, 0, 8, 15, 15, bg,
                                         kvImageEdgeExtend | kvImageLeaveAlphaUnchanged),
              kvImageNoError);

    SwitchAmxStats st{};
    switch_amx_get_stats(&st);
    EXPECT_EQ(st.zero_copy_binds, 1u);

    int maxDiff = 0;
    for (uint32_t y = 0; y < 224; ++y) {
        for (uint32_t x = 0; x < 256; ++x) {
            const uint32_t got = imgPx[(y + 16) * 256 + x];
            const uint32_t want = refOut[y * 256 + x];
            for (int ch = 0; ch < 4; ++ch) {
                const int g = static_cast<int>((got >> (ch * 8)) & 0xFFu);
                const int w = static_cast<int>((want >> (ch * 8)) & 0xFFu);
                maxDiff = std::max(maxDiff, std::abs(g - w));
            }
        }
    }
    EXPECT_LE(maxDiff, 1);
    std::free(pImg);
}

TEST(AmxCompute, ThresholdBypassAndVdspAndSandboxFallback)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    // Small matrix below 262144 must bypass GPU completely.
    std::vector<float> A = randomFloats(32 * 32, 1);
    std::vector<float> B = randomFloats(32 * 32, 2);
    std::vector<float> C(32 * 32, 0.0f);
    EXPECT_EQ(switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, 32, 32, 32,
                                     1.0f, A.data(), 32, B.data(), 32, 0.0f, C.data(), 32),
              0);
    EXPECT_EQ(switch_amx_vdsp_mmul(A.data(), 1, B.data(), 1, C.data(), 1, 32, 32, 32), 0);

    SwitchAmxStats st{};
    switch_amx_get_stats(&st);
    EXPECT_EQ(st.gpu_dispatches, 0u);

    // Large vDSP_mmul hits GPU and matches reference.
    constexpr size_t M = 75, N = 83, P = 69;
    std::vector<float> vA = randomFloats(M * P, 10);
    std::vector<float> vB = randomFloats(P * N, 11);
    std::vector<float> vC(M * N, 0.0f);
    std::vector<float> refC(M * N, 0.0f);
    ASSERT_EQ(switch_amx_vdsp_mmul(vA.data(), 1, vB.data(), 1, vC.data(), 1, M, N, P), 1);
    refGemmDouble(false, false, false, M, N, P, 1.0, vA.data(), P, vB.data(), N, 0.0, refC.data(), N);
    float maxErr = 0.0f;
    for (size_t i = 0; i < M * N; ++i)
        maxErr = std::max(maxErr, std::fabs(vC[i] - refC[i]));
    EXPECT_LE(maxErr, 1e-4f);

    // Non-unit stride or aliased C == A cleanly returns 0.
    EXPECT_EQ(switch_amx_vdsp_mmul(vA.data(), 2, vB.data(), 1, vC.data(), 1, M, N, P), 0);
    EXPECT_EQ(switch_amx_vdsp_mmul(vA.data(), 1, vB.data(), 1, vA.data(), 1, M, N, P), 0);

    // Sandbox refusal simulation: SGEMM and vDSP return 0 cleanly without crashing.
    switch_amx_set_gpu_disabled(true);
    switch_amx_reset_stats();
    EXPECT_EQ(switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, M, N, P,
                                     1.0f, vA.data(), P, vB.data(), N, 0.0f, vC.data(), N),
              0);
    EXPECT_EQ(switch_amx_vdsp_mmul(vA.data(), 1, vB.data(), 1, vC.data(), 1, M, N, P), 0);
    switch_amx_get_stats(&st);
    EXPECT_EQ(st.gpu_dispatches, 0u);
    EXPECT_EQ(st.cpu_fallbacks, 2u);
    switch_amx_set_gpu_disabled(false);
}

TEST(AmxCompute, BnnsMatMulMatchesAccelerateForFp32AndFp16AndLayouts)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    struct LayoutCase {
        BNNSDataLayout layout;
        bool transA;
        bool transB;
        size_t M, N, K;
        float alpha;
        bool fp16;
    };

    const LayoutCase cases[] = {
        {BNNSDataLayoutRowMajorMatrix, false, false, 73, 67, 81, 1.0f, false},
        {BNNSDataLayoutRowMajorMatrix, false, true, 69, 71, 77, 1.5f, true},
        {BNNSDataLayoutRowMajorMatrix, true, false, 75, 65, 67, -0.5f, true},
        {BNNSDataLayoutColumnMajorMatrix, false, false, 68, 74, 72, 1.0f, false},
        {BNNSDataLayoutColumnMajorMatrix, true, true, 70, 66, 76, 0.75f, true},
        {BNNSDataLayout2DFirstMajor, false, false, 65, 79, 71, 1.25f, true},
        {BNNSDataLayout2DLastMajor, false, true, 72, 68, 70, 1.0f, true},
    };

    auto makeDesc = [](BNNSDataLayout layout, size_t rows, size_t cols, void *data, BNNSDataType dtype) {
        BNNSNDArrayDescriptor d{};
        d.layout = layout;
        d.data = data;
        d.data_type = dtype;
        if (layout == BNNSDataLayoutRowMajorMatrix) {
            d.size[0] = cols;
            d.size[1] = rows;
        } else {
            d.size[0] = rows;
            d.size[1] = cols;
        }
        return d;
    };

    uint32_t seed = 500;
    for (const LayoutCase &tc : cases) {
        const size_t aRows = tc.transA ? tc.K : tc.M;
        const size_t aCols = tc.transA ? tc.M : tc.K;
        const size_t bRows = tc.transB ? tc.N : tc.K;
        const size_t bCols = tc.transB ? tc.K : tc.N;
        const BNNSDataType dtype = tc.fp16 ? BNNSDataTypeFloat16 : BNNSDataTypeFloat32;

        if (!tc.fp16) {
            std::vector<float> A = randomFloats(aRows * aCols, seed++);
            std::vector<float> B = randomFloats(bRows * bCols, seed++);
            std::vector<float> C(tc.M * tc.N, 0.0f);
            std::vector<float> refC(tc.M * tc.N, 0.0f);

            BNNSNDArrayDescriptor dA = makeDesc(tc.layout, aRows, aCols, A.data(), dtype);
            BNNSNDArrayDescriptor dB = makeDesc(tc.layout, bRows, bCols, B.data(), dtype);
            BNNSNDArrayDescriptor dC = makeDesc(tc.layout, tc.M, tc.N, C.data(), dtype);
            BNNSNDArrayDescriptor dRefC = makeDesc(tc.layout, tc.M, tc.N, refC.data(), dtype);

            int ret = -1;
            ASSERT_EQ(switch_amx_bnns_matmul(tc.transA, tc.transB, tc.alpha,
                                             reinterpret_cast<const SwitchBnnsNDArray *>(&dA),
                                             reinterpret_cast<const SwitchBnnsNDArray *>(&dB),
                                             reinterpret_cast<const SwitchBnnsNDArray *>(&dC), nullptr, nullptr, &ret),
                      1);
            ASSERT_EQ(ret, 0);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            ASSERT_EQ(BNNSMatMul(tc.transA, tc.transB, tc.alpha, &dA, &dB, &dRefC, nullptr, nullptr), 0);
#pragma clang diagnostic pop

            float maxErr = 0.0f;
            for (size_t i = 0; i < C.size(); ++i)
                maxErr = std::max(maxErr, std::fabs(C[i] - refC[i]));
            EXPECT_LE(maxErr, 1e-4f) << "layout=" << tc.layout;
        } else {
            std::vector<uint16_t> A = randomF16(aRows * aCols, seed++);
            std::vector<uint16_t> B = randomF16(bRows * bCols, seed++);
            std::vector<uint16_t> C(tc.M * tc.N, 0);
            std::vector<uint16_t> refC(tc.M * tc.N, 0);

            BNNSNDArrayDescriptor dA = makeDesc(tc.layout, aRows, aCols, A.data(), dtype);
            BNNSNDArrayDescriptor dB = makeDesc(tc.layout, bRows, bCols, B.data(), dtype);
            BNNSNDArrayDescriptor dC = makeDesc(tc.layout, tc.M, tc.N, C.data(), dtype);
            BNNSNDArrayDescriptor dRefC = makeDesc(tc.layout, tc.M, tc.N, refC.data(), dtype);

            int ret = -1;
            ASSERT_EQ(switch_amx_bnns_matmul(tc.transA, tc.transB, tc.alpha,
                                             reinterpret_cast<const SwitchBnnsNDArray *>(&dA),
                                             reinterpret_cast<const SwitchBnnsNDArray *>(&dB),
                                             reinterpret_cast<const SwitchBnnsNDArray *>(&dC), nullptr, nullptr, &ret),
                      1);
            ASSERT_EQ(ret, 0);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            ASSERT_EQ(BNNSMatMul(tc.transA, tc.transB, tc.alpha, &dA, &dB, &dRefC, nullptr, nullptr), 0);
#pragma clang diagnostic pop

            float maxErr = 0.0f;
            for (size_t i = 0; i < C.size(); ++i)
                maxErr = std::max(maxErr, std::fabs(switch_amx_f16_to_f32(C[i]) - switch_amx_f16_to_f32(refC[i])));
            // FP16 mantissa quantization is ~1e-2 at magnitudes around ~10.
            EXPECT_LE(maxErr, 2e-2f) << "FP16 layout=" << tc.layout;
        }
    }

    // Verify FP16 NEON fallback runs cleanly when GPU is sandbox-disabled.
    switch_amx_set_gpu_disabled(true);
    std::vector<uint16_t> hA = randomF16(32 * 48, 701);
    std::vector<uint16_t> hB = randomF16(48 * 40, 702);
    std::vector<uint16_t> hC(32 * 40, 0);
    std::vector<uint16_t> hRef(32 * 40, 0);
    BNNSNDArrayDescriptor dA = makeDesc(BNNSDataLayoutRowMajorMatrix, 32, 48, hA.data(), BNNSDataTypeFloat16);
    BNNSNDArrayDescriptor dB = makeDesc(BNNSDataLayoutRowMajorMatrix, 48, 40, hB.data(), BNNSDataTypeFloat16);
    BNNSNDArrayDescriptor dC = makeDesc(BNNSDataLayoutRowMajorMatrix, 32, 40, hC.data(), BNNSDataTypeFloat16);
    BNNSNDArrayDescriptor dRef = makeDesc(BNNSDataLayoutRowMajorMatrix, 32, 40, hRef.data(), BNNSDataTypeFloat16);
    int ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 1.0f, reinterpret_cast<const SwitchBnnsNDArray *>(&dA),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&dB),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&dC), nullptr, nullptr, &ret),
              1);
    ASSERT_EQ(ret, 0);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    ASSERT_EQ(BNNSMatMul(false, false, 1.0f, &dA, &dB, &dRef, nullptr, nullptr), 0);
#pragma clang diagnostic pop
    float maxFp16CpuErr = 0.0f;
    for (size_t i = 0; i < hC.size(); ++i)
        maxFp16CpuErr =
            std::max(maxFp16CpuErr, std::fabs(switch_amx_f16_to_f32(hC[i]) - switch_amx_f16_to_f32(hRef[i])));
    EXPECT_LE(maxFp16CpuErr, 2e-2f);
    switch_amx_set_gpu_disabled(false);
}

TEST(AmxCompute, BnnsFullyConnectedWithBiasAndReluMatchesReference)
{
    switch_amx_set_gpu_disabled(false);

    constexpr uint32_t B = 64, IN = 96, OUT = 80;
    std::vector<float> inp = randomFloats(B * IN, 801);
    std::vector<float> w = randomFloats(OUT * IN, 802);
    std::vector<float> bias = randomFloats(OUT, 803);
    std::vector<float> out(B * OUT, 0.0f);

    SwitchBnnsFCParams params{};
    params.i_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    params.i_desc.size[0] = IN;
    params.i_desc.size[1] = B;
    params.i_desc.data = inp.data();
    params.i_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

    params.w_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    params.w_desc.size[0] = IN;
    params.w_desc.size[1] = OUT;
    params.w_desc.data = w.data();
    params.w_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

    params.o_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    params.o_desc.size[0] = OUT;
    params.o_desc.size[1] = B;
    params.o_desc.data = out.data();
    params.o_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

    params.bias.layout = SWITCH_BNNS_LAYOUT_VECTOR;
    params.bias.size[0] = OUT;
    params.bias.data = bias.data();
    params.bias.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

    params.activation.function = SWITCH_BNNS_ACT_RELU;

    int ret = -1;
    ASSERT_EQ(switch_amx_bnns_fc(&params, nullptr, &ret), 1);
    ASSERT_EQ(ret, 0);

    float maxErr = 0.0f;
    for (uint32_t b = 0; b < B; ++b) {
        for (uint32_t o = 0; o < OUT; ++o) {
            double acc = static_cast<double>(bias[o]);
            for (uint32_t i = 0; i < IN; ++i)
                acc += static_cast<double>(inp[b * IN + i]) * static_cast<double>(w[o * IN + i]);
            if (acc < 0.0)
                acc = 0.0;
            maxErr = std::max(maxErr, std::fabs(out[b * OUT + o] - static_cast<float>(acc)));
        }
    }
    EXPECT_LE(maxErr, 1e-4f);
}

TEST(AmxCompute, VImageBoxAndTentBlurMatchAppleAccelerateWithinOneLsb)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    struct BlurCase {
        bool tent;
        uint32_t srcW, srcH, dstW, dstH;
        uint32_t offX, offY;
        uint32_t kw, kh;
        uint32_t padSrcPx, padDstPx;
        vImage_Flags flags;
    };

    const BlurCase cases[] = {
        {false, 256, 256, 256, 256, 0, 0, 9, 9, 0, 0, kvImageEdgeExtend},
        {false, 300, 260, 256, 220, 17, 13, 15, 21, 7, 5, kvImageEdgeExtend},
        {false, 256, 256, 256, 256, 0, 0, 11, 11, 3, 3, kvImageBackgroundColorFill},
        {false, 256, 256, 256, 256, 0, 0, 13, 13, 0, 0, kvImageTruncateKernel},
        {false, 256, 256, 256, 256, 0, 0, 19, 19, 0, 0, kvImageEdgeExtend | kvImageLeaveAlphaUnchanged},
        {true, 256, 256, 256, 256, 0, 0, 9, 9, 0, 0, kvImageEdgeExtend},
        {true, 280, 270, 240, 230, 11, 15, 25, 17, 4, 6, kvImageEdgeExtend},
        {true, 256, 256, 256, 256, 0, 0, 15, 15, 0, 0, kvImageBackgroundColorFill | kvImageLeaveAlphaUnchanged},
        {true, 256, 256, 256, 256, 0, 0, 51, 51, 0, 0, kvImageEdgeExtend},
        {true, 256, 256, 256, 256, 0, 0, 11, 11, 0, 0, kvImageTruncateKernel},
    };

    const Pixel_8888 bg = {0xFF, 0x34, 0x78, 0xBC};
    uint32_t seed = 900;

    for (const BlurCase &tc : cases) {
        const uint32_t srcStride = tc.srcW + tc.padSrcPx;
        const uint32_t dstStride = tc.dstW + tc.padDstPx;
        std::mt19937 rng(seed++);
        std::vector<uint32_t> srcData(static_cast<size_t>(tc.srcH) * srcStride);
        for (uint32_t &px : srcData)
            px = rng();

        constexpr uint32_t kGuardPx = 0xDEADBEEFu;
        std::vector<uint32_t> dstData(static_cast<size_t>(tc.dstH) * dstStride, kGuardPx);
        std::vector<uint32_t> refData(static_cast<size_t>(tc.dstH) * dstStride, kGuardPx);

        vImage_Buffer srcBuf{srcData.data(), tc.srcH, tc.srcW, srcStride * 4u};
        vImage_Buffer dstBuf{dstData.data(), tc.dstH, tc.dstW, dstStride * 4u};
        vImage_Buffer refBuf{refData.data(), tc.dstH, tc.dstW, dstStride * 4u};

        ptrdiff_t err = -1;
        const int handled =
            tc.tent ? switch_amx_vimage_tent_argb8888(reinterpret_cast<const SwitchVImageBuffer *>(&srcBuf),
                                                      reinterpret_cast<const SwitchVImageBuffer *>(&dstBuf), nullptr,
                                                      tc.offX, tc.offY, tc.kh, tc.kw, bg, tc.flags, &err)
                    : switch_amx_vimage_box_argb8888(reinterpret_cast<const SwitchVImageBuffer *>(&srcBuf),
                                                     reinterpret_cast<const SwitchVImageBuffer *>(&dstBuf), nullptr,
                                                     tc.offX, tc.offY, tc.kh, tc.kw, bg, tc.flags, &err);
        ASSERT_EQ(handled, 1);
        ASSERT_EQ(err, kvImageNoError);

        const vImage_Error refErr =
            tc.tent
                ? vImageTentConvolve_ARGB8888(&srcBuf, &refBuf, nullptr, tc.offX, tc.offY, tc.kh, tc.kw, bg, tc.flags)
                : vImageBoxConvolve_ARGB8888(&srcBuf, &refBuf, nullptr, tc.offX, tc.offY, tc.kh, tc.kw, bg, tc.flags);
        ASSERT_EQ(refErr, kvImageNoError);

        int maxDiff = 0;
        for (uint32_t y = 0; y < tc.dstH; ++y) {
            for (uint32_t x = 0; x < tc.dstW; ++x) {
                const uint32_t got = dstData[static_cast<size_t>(y) * dstStride + x];
                const uint32_t want = refData[static_cast<size_t>(y) * dstStride + x];
                for (int ch = 0; ch < 4; ++ch) {
                    const int g = static_cast<int>((got >> (ch * 8)) & 0xFFu);
                    const int w = static_cast<int>((want >> (ch * 8)) & 0xFFu);
                    maxDiff = std::max(maxDiff, std::abs(g - w));
                }
            }
            for (uint32_t x = tc.dstW; x < dstStride; ++x)
                ASSERT_EQ(dstData[static_cast<size_t>(y) * dstStride + x], kGuardPx) << "row padding clobbered";
        }
        EXPECT_LE(maxDiff, 1) << "tent=" << tc.tent << " kw=" << tc.kw << " kh=" << tc.kh << " flags=" << tc.flags;
    }

    // Verify kvImageGetTempBufferSize always returns 0 (falls back to Apple's query).
    uint32_t dummy[16]{};
    SwitchVImageBuffer b{dummy, 256, 256, 256 * 4u};
    ptrdiff_t err = -1;
    EXPECT_EQ(switch_amx_vimage_box_argb8888(&b, &b, nullptr, 0, 0, 15, 15, bg,
                                             kvImageEdgeExtend | kvImageGetTempBufferSize, &err),
              0);

    // Verify in-place blur (src == dest) with LeaveAlphaUnchanged and non-zero ROI offset.
    std::mt19937 rngInPlace(999);
    std::vector<uint32_t> ipBuf(256 * 256);
    for (uint32_t &px : ipBuf)
        px = rngInPlace();
    std::vector<uint32_t> ipRefIn = ipBuf;
    std::vector<uint32_t> ipRefOut(240 * 240, 0);
    vImage_Buffer ipSrc{ipBuf.data(), 256, 256, 256 * 4u};
    vImage_Buffer ipDst{ipBuf.data(), 240, 240, 256 * 4u};
    vImage_Buffer ipRefSrc{ipRefIn.data(), 256, 256, 256 * 4u};
    vImage_Buffer ipRefDst{ipRefOut.data(), 240, 240, 240 * 4u};
    ASSERT_EQ(switch_amx_vimage_box_argb8888(reinterpret_cast<const SwitchVImageBuffer *>(&ipSrc),
                                             reinterpret_cast<const SwitchVImageBuffer *>(&ipDst), nullptr, 7, 9, 13,
                                             13, bg, kvImageEdgeExtend | kvImageLeaveAlphaUnchanged, &err),
              1);
    ASSERT_EQ(err, kvImageNoError);
    ASSERT_EQ(vImageBoxConvolve_ARGB8888(&ipRefSrc, &ipRefDst, nullptr, 7, 9, 13, 13, bg,
                                         kvImageEdgeExtend | kvImageLeaveAlphaUnchanged),
              kvImageNoError);
    int ipMaxDiff = 0;
    for (uint32_t y = 0; y < 240; ++y) {
        for (uint32_t x = 0; x < 240; ++x) {
            const uint32_t gpx = ipBuf[y * 256 + x];
            const uint32_t wpx = ipRefOut[y * 240 + x];
            for (int ch = 0; ch < 4; ++ch) {
                const int g = static_cast<int>((gpx >> (ch * 8)) & 0xFFu);
                const int w = static_cast<int>((wpx >> (ch * 8)) & 0xFFu);
                ipMaxDiff = std::max(ipMaxDiff, std::abs(g - w));
            }
        }
    }
    EXPECT_LE(ipMaxDiff, 1);
}

TEST(AmxCompute, MixedFp16ToFp32AndFp16FcAndNeonFallbackAccuracy)
{
    switch_amx_set_gpu_disabled(false);

    // Mixed FP16 x FP16 -> FP32 BNNSMatMul on GPU and NEON fallback.
    constexpr uint32_t M = 68, N = 72, K = 66;
    std::vector<uint16_t> hA = randomF16(M * K, 1101);
    std::vector<uint16_t> hB = randomF16(K * N, 1102);
    std::vector<float> fC_gpu(M * N, 0.0f);
    std::vector<float> fC_cpu(M * N, 0.0f);
    std::vector<float> fRef(M * N, 0.0f);

    SwitchBnnsNDArray dA{}, dB{}, dC{};
    dA.layout = dB.layout = dC.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    dA.size[0] = K;
    dA.size[1] = M;
    dA.data = hA.data();
    dA.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    dB.size[0] = N;
    dB.size[1] = K;
    dB.data = hB.data();
    dB.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    dC.size[0] = N;
    dC.size[1] = M;
    dC.data = fC_gpu.data();
    dC.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

    int ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 1.25f, &dA, &dB, &dC, nullptr, nullptr, &ret), 1);
    ASSERT_EQ(ret, 0);

    switch_amx_set_gpu_disabled(true);
    dC.data = fC_cpu.data();
    ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 1.25f, &dA, &dB, &dC, nullptr, nullptr, &ret), 1);
    ASSERT_EQ(ret, 0);
    switch_amx_set_gpu_disabled(false);

    for (uint32_t i = 0; i < M; ++i) {
        for (uint32_t j = 0; j < N; ++j) {
            double acc = 0.0;
            for (uint32_t k = 0; k < K; ++k)
                acc += static_cast<double>(switch_amx_f16_to_f32(hA[i * K + k])) *
                       static_cast<double>(switch_amx_f16_to_f32(hB[k * N + j]));
            fRef[i * N + j] = static_cast<float>(1.25 * acc);
        }
    }
    float maxGpuErr = 0.0f, maxCpuErr = 0.0f;
    for (size_t i = 0; i < fRef.size(); ++i) {
        maxGpuErr = std::max(maxGpuErr, std::fabs(fC_gpu[i] - fRef[i]));
        maxCpuErr = std::max(maxCpuErr, std::fabs(fC_cpu[i] - fRef[i]));
    }
    EXPECT_LE(maxGpuErr, 1e-4f);
    EXPECT_LE(maxCpuErr, 1e-4f);

    // FP16 FullyConnected with bias + ReLU on GPU and NEON fallback.
    std::vector<uint16_t> fcIn = randomF16(M * K, 1103);
    std::vector<uint16_t> fcW = randomF16(N * K, 1104);
    std::vector<uint16_t> fcBias = randomF16(N, 1105);
    std::vector<uint16_t> fcOutGpu(M * N, 0);
    std::vector<uint16_t> fcOutCpu(M * N, 0);

    SwitchBnnsFCParams fc{};
    fc.i_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    fc.i_desc.size[0] = K;
    fc.i_desc.size[1] = M;
    fc.i_desc.data = fcIn.data();
    fc.i_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    fc.w_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    fc.w_desc.size[0] = K;
    fc.w_desc.size[1] = N;
    fc.w_desc.data = fcW.data();
    fc.w_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    fc.o_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
    fc.o_desc.size[0] = N;
    fc.o_desc.size[1] = M;
    fc.o_desc.data = fcOutGpu.data();
    fc.o_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    fc.bias.layout = SWITCH_BNNS_LAYOUT_VECTOR;
    fc.bias.size[0] = N;
    fc.bias.data = fcBias.data();
    fc.bias.data_type = SWITCH_BNNS_DTYPE_FLOAT16;
    fc.activation.function = SWITCH_BNNS_ACT_RELU;

    ret = -1;
    ASSERT_EQ(switch_amx_bnns_fc(&fc, nullptr, &ret), 1);
    ASSERT_EQ(ret, 0);

    switch_amx_set_gpu_disabled(true);
    fc.o_desc.data = fcOutCpu.data();
    ret = -1;
    ASSERT_EQ(switch_amx_bnns_fc(&fc, nullptr, &ret), 1);
    ASSERT_EQ(ret, 0);
    switch_amx_set_gpu_disabled(false);

    float maxFcDiff = 0.0f;
    for (size_t i = 0; i < fcOutGpu.size(); ++i)
        maxFcDiff =
            std::max(maxFcDiff, std::fabs(switch_amx_f16_to_f32(fcOutGpu[i]) - switch_amx_f16_to_f32(fcOutCpu[i])));
    EXPECT_LE(maxFcDiff, 2e-2f);

    std::vector<float> nA = randomFloats(23 * 31, 1201);
    std::vector<float> nB = randomFloats(31 * 19, 1202);
    std::vector<float> nC(23 * 19, 0.0f);
    std::vector<float> nRef(23 * 19, 0.0f);
    switch_amx_neon_sgemm(23, 19, 31, 1.5f, nA.data(), 31, nB.data(), 19, 0.0f, nC.data(), 19, nullptr, 0u);
    refGemmDouble(false, false, false, 23, 19, 31, 1.5, nA.data(), 31, nB.data(), 19, 0.0, nRef.data(), 19);
    for (size_t i = 0; i < nC.size(); ++i)
        EXPECT_LE(std::fabs(nC[i] - nRef[i]), 1e-4f);

    std::vector<uint32_t> cImg(64 * 64, 0xFF204060u);
    std::vector<uint32_t> cOut(64 * 64, 0u);
    ASSERT_TRUE(switch_amx_cpu_blur_argb8888(cImg.data(), 64, 64, 64, cOut.data(), 64, 64, 64, 0, 0, 7, 7, 1,
                                             SWITCH_AMX_EDGE_EXTEND, 0u, 0u));
    EXPECT_EQ(cOut[32 * 64 + 32], 0xFF204060u);
}

TEST(AmxCompute, Batched3DBnnsMatMulAndBroadcastMatchAccelerate)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    // 3DFirstMajor batched FP32 matmul (B=8, M=35, K=37, N=33 => 8*35*37*33 = 341880 >= 262144 => single GPU dispatch).
    constexpr uint32_t B = 8, M = 35, K = 37, N = 33;
    std::vector<float> A = randomFloats(B * M * K, 1301);
    std::vector<float> Bm = randomFloats(B * K * N, 1302);
    std::vector<float> C(B * M * N, 0.0f);
    std::vector<float> refC(B * M * N, 0.0f);

    BNNSNDArrayDescriptor dA{}, dB{}, dC{}, dRef{};
    dA.layout = dB.layout = dC.layout = dRef.layout = BNNSDataLayout3DFirstMajor;
    dA.data_type = dB.data_type = dC.data_type = dRef.data_type = BNNSDataTypeFloat32;
    dA.size[0] = B;
    dA.size[1] = M;
    dA.size[2] = K;
    dA.data = A.data();
    dB.size[0] = B;
    dB.size[1] = K;
    dB.size[2] = N;
    dB.data = Bm.data();
    dC.size[0] = B;
    dC.size[1] = M;
    dC.size[2] = N;
    dC.data = C.data();
    dRef = dC;
    dRef.data = refC.data();

    int ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 1.25f, reinterpret_cast<const SwitchBnnsNDArray *>(&dA),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&dB),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&dC), nullptr, nullptr, &ret),
              1);
    ASSERT_EQ(ret, 0);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    ASSERT_EQ(BNNSMatMul(false, false, 1.25f, &dA, &dB, &dRef, nullptr, nullptr), 0);
#pragma clang diagnostic pop

    float maxErr = 0.0f;
    for (size_t i = 0; i < C.size(); ++i)
        maxErr = std::max(maxErr, std::fabs(C[i] - refC[i]));
    EXPECT_LE(maxErr, 1e-4f);

    SwitchAmxStats st{};
    switch_amx_get_stats(&st);
    EXPECT_EQ(st.gpu_dispatches, 1u);

    // 3DFirstMajor x 2DFirstMajor broadcast FP16 on both GPU and NEON fallback.
    std::vector<uint16_t> hA = randomF16(B * M * K, 1303);
    std::vector<uint16_t> hB = randomF16(K * N, 1304);
    std::vector<uint16_t> hC_gpu(B * M * N, 0);
    std::vector<uint16_t> hC_cpu(B * M * N, 0);
    std::vector<uint16_t> hRef(B * M * N, 0);

    BNNSNDArrayDescriptor hdA{}, hdB{}, hdC{}, hdRef{};
    hdA.layout = BNNSDataLayout3DFirstMajor;
    hdA.data_type = BNNSDataTypeFloat16;
    hdA.size[0] = B;
    hdA.size[1] = M;
    hdA.size[2] = K;
    hdA.data = hA.data();
    hdB.layout = BNNSDataLayout2DFirstMajor;
    hdB.data_type = BNNSDataTypeFloat16;
    hdB.size[0] = K;
    hdB.size[1] = N;
    hdB.data = hB.data();
    hdC.layout = BNNSDataLayout3DFirstMajor;
    hdC.data_type = BNNSDataTypeFloat16;
    hdC.size[0] = B;
    hdC.size[1] = M;
    hdC.size[2] = N;
    hdC.data = hC_gpu.data();
    hdRef = hdC;
    hdRef.data = hRef.data();

    ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 1.0f, reinterpret_cast<const SwitchBnnsNDArray *>(&hdA),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&hdB),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&hdC), nullptr, nullptr, &ret),
              1);
    ASSERT_EQ(ret, 0);

    switch_amx_set_gpu_disabled(true);
    hdC.data = hC_cpu.data();
    ret = -1;
    ASSERT_EQ(switch_amx_bnns_matmul(false, false, 1.0f, reinterpret_cast<const SwitchBnnsNDArray *>(&hdA),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&hdB),
                                     reinterpret_cast<const SwitchBnnsNDArray *>(&hdC), nullptr, nullptr, &ret),
              1);
    ASSERT_EQ(ret, 0);
    switch_amx_set_gpu_disabled(false);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    ASSERT_EQ(BNNSMatMul(false, false, 1.0f, &hdA, &hdB, &hdRef, nullptr, nullptr), 0);
#pragma clang diagnostic pop

    float maxHgpu = 0.0f, maxHcpu = 0.0f;
    for (size_t i = 0; i < hRef.size(); ++i) {
        const float want = switch_amx_f16_to_f32(hRef[i]);
        maxHgpu = std::max(maxHgpu, std::fabs(switch_amx_f16_to_f32(hC_gpu[i]) - want));
        maxHcpu = std::max(maxHcpu, std::fabs(switch_amx_f16_to_f32(hC_cpu[i]) - want));
    }
    EXPECT_LE(maxHgpu, 2e-2f);
    EXPECT_LE(maxHcpu, 2e-2f);
}

TEST(AmxCompute, FcExtendedActivationsColMajorWeightsFp16ToF32AndGemvNeon)
{
    switch_amx_set_gpu_disabled(false);

    // Test all extended activations on FP16->FP32 FC with column-major weights (GPU and zero-malloc NEON).
    constexpr uint32_t B = 64, IN = 72, OUT = 68;
    std::vector<uint16_t> hIn = randomF16(B * IN, 1401);
    std::vector<uint16_t> hWCol = randomF16(IN * OUT, 1402);  // col-major: W(o, i) at o + i * OUT
    std::vector<float> fBias = randomFloats(OUT, 1403);

    const uint32_t acts[] = {
        SWITCH_BNNS_ACT_SIGMOID, SWITCH_BNNS_ACT_TANH,       SWITCH_BNNS_ACT_SILU,
        SWITCH_BNNS_ACT_RELU6,   SWITCH_BNNS_ACT_HARD_SWISH, SWITCH_BNNS_ACT_GELU_APPROX_SIGMOID,
    };

    auto applyRefAct = [](double x, uint32_t act) -> double {
        auto sig = [](double z) {
            return 1.0 / (1.0 + std::exp(-z));
        };
        switch (act) {
        case SWITCH_BNNS_ACT_SIGMOID:
            return sig(x);
        case SWITCH_BNNS_ACT_TANH:
            return std::tanh(x);
        case SWITCH_BNNS_ACT_SILU:
            return x * sig(x);
        case SWITCH_BNNS_ACT_RELU6:
            return std::clamp(x, 0.0, 6.0);
        case SWITCH_BNNS_ACT_HARD_SWISH:
            return x * (std::clamp(x + 3.0, 0.0, 6.0) / 6.0);
        case SWITCH_BNNS_ACT_GELU_APPROX_SIGMOID:
            return x * sig(1.702 * x);
        default:
            return x;
        }
    };

    for (uint32_t act : acts) {
        std::vector<float> outGpu(B * OUT, 0.0f);
        std::vector<float> outCpu(B * OUT, 0.0f);

        SwitchBnnsFCParams fc{};
        fc.i_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
        fc.i_desc.size[0] = IN;
        fc.i_desc.size[1] = B;
        fc.i_desc.data = hIn.data();
        fc.i_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT16;

        fc.w_desc.layout = SWITCH_BNNS_LAYOUT_COL_MAJOR;
        fc.w_desc.size[0] = OUT;
        fc.w_desc.size[1] = IN;
        fc.w_desc.data = hWCol.data();
        fc.w_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT16;

        fc.o_desc.layout = SWITCH_BNNS_LAYOUT_ROW_MAJOR;
        fc.o_desc.size[0] = OUT;
        fc.o_desc.size[1] = B;
        fc.o_desc.data = outGpu.data();
        fc.o_desc.data_type = SWITCH_BNNS_DTYPE_FLOAT32;

        fc.bias.layout = SWITCH_BNNS_LAYOUT_VECTOR;
        fc.bias.size[0] = OUT;
        fc.bias.data = fBias.data();
        fc.bias.data_type = SWITCH_BNNS_DTYPE_FLOAT32;
        fc.activation.function = act;

        int ret = -1;
        ASSERT_EQ(switch_amx_bnns_fc(&fc, nullptr, &ret), 1) << "act=" << act;
        ASSERT_EQ(ret, 0);

        switch_amx_set_gpu_disabled(true);
        fc.o_desc.data = outCpu.data();
        ret = -1;
        ASSERT_EQ(switch_amx_bnns_fc(&fc, nullptr, &ret), 1) << "act=" << act;
        ASSERT_EQ(ret, 0);
        switch_amx_set_gpu_disabled(false);

        float maxGpuErr = 0.0f, maxCpuErr = 0.0f;
        for (uint32_t b = 0; b < B; ++b) {
            for (uint32_t o = 0; o < OUT; ++o) {
                double acc = static_cast<double>(fBias[o]);
                for (uint32_t i = 0; i < IN; ++i) {
                    acc += static_cast<double>(switch_amx_f16_to_f32(hIn[b * IN + i])) *
                           static_cast<double>(switch_amx_f16_to_f32(hWCol[i * OUT + o]));
                }
                const float want = static_cast<float>(applyRefAct(acc, act));
                maxGpuErr = std::max(maxGpuErr, std::fabs(outGpu[b * OUT + o] - want));
                maxCpuErr = std::max(maxCpuErr, std::fabs(outCpu[b * OUT + o] - want));
            }
        }
        EXPECT_LE(maxGpuErr, 1e-4f) << "GPU act=" << act;
        EXPECT_LE(maxCpuErr, 1e-4f) << "CPU act=" << act;
    }

    // M=1 GEMV NEON accuracy (both !transB and transB, FP32 and FP16) + explicit pool trim safety.
    constexpr uint32_t K1 = 79, N1 = 53;
    std::vector<float> vA = randomFloats(K1, 1410);
    std::vector<float> vB = randomFloats(K1 * N1, 1411);
    std::vector<float> vC(N1, 0.0f);
    std::vector<float> vRef(N1, 0.0f);
    switch_amx_neon_sgemm(1, N1, K1, 1.0f, vA.data(), K1, vB.data(), N1, 0.0f, vC.data(), N1, nullptr, 0u);
    refGemmDouble(false, false, false, 1, N1, K1, 1.0, vA.data(), K1, vB.data(), N1, 0.0, vRef.data(), N1);
    for (uint32_t j = 0; j < N1; ++j)
        EXPECT_LE(std::fabs(vC[j] - vRef[j]), 1e-4f);

    std::vector<uint16_t> hA1 = randomF16(K1, 1412);
    std::vector<uint16_t> hB1 = randomF16(N1 * K1, 1413);
    std::vector<float> hOut1(N1, 0.0f);
    switch_amx_neon_hgemm_f32out(1, N1, K1, 1.0f, hA1.data(), K1, hB1.data(), K1, 0.0f, hOut1.data(), N1, nullptr,
                                 SWITCH_AMX_GEMM_TRANS_B);
    for (uint32_t j = 0; j < N1; ++j) {
        double acc = 0.0;
        for (uint32_t k = 0; k < K1; ++k)
            acc += static_cast<double>(switch_amx_f16_to_f32(hA1[k])) *
                   static_cast<double>(switch_amx_f16_to_f32(hB1[j * K1 + k]));
        EXPECT_LE(std::fabs(hOut1[j] - static_cast<float>(acc)), 1e-4f);
    }

    switch_amx_trim_pool();
    ASSERT_TRUE(switch_amx_gpu_available());
}

TEST(AmxCompute, BnnsInternalGemmRowAndColMajorMatchReferenceAndGateFallbacks)
{
    switch_amx_set_gpu_disabled(false);
    switch_amx_reset_stats();

    auto makeLayout = [](uint32_t dtype, uint64_t strideElems) {
        const uint32_t elemBytes = (dtype == SWITCH_BNNS_DTYPE_FLOAT16) ? 2u : 4u;
        SwitchBnnsInternalMatrixLayout l{};
        l.data_type = dtype;
        l.stride_bytes = strideElems * elemBytes;
        l.elem_or_align = elemBytes;
        l.is_linear = 1u;
        return l;
    };

    // 1. Row-major 0x248c99140 path: FP32 across all 4 transpose combos with padding & FP32/FP16 bias.
    struct RmCase {
        uint32_t transA, transB;
        uint32_t M, N, K;
        uint32_t padA, padB, padC;
        uint32_t biasDtype;  // 0 = none, FP32, or FP16
    };

    const RmCase rmCases[] = {
        {0, 0, 73, 67, 81, 0, 0, 0, 0},
        {0, 1, 69, 71, 77, 5, 7, 9, SWITCH_BNNS_DTYPE_FLOAT32},
        {1, 0, 75, 65, 67, 3, 4, 6, SWITCH_BNNS_DTYPE_FLOAT16},
        {1, 1, 68, 72, 70, 2, 5, 3, SWITCH_BNNS_DTYPE_FLOAT32},
    };
    uint32_t seed = 2100;
    for (const RmCase &tc : rmCases) {
        const uint32_t aRows = tc.transA ? tc.K : tc.M;
        const uint32_t aCols = tc.transA ? tc.M : tc.K;
        const uint32_t bRows = tc.transB ? tc.N : tc.K;
        const uint32_t bCols = tc.transB ? tc.K : tc.N;
        const uint32_t lda = aCols + tc.padA;
        const uint32_t ldb = bCols + tc.padB;
        const uint32_t ldc = tc.N + tc.padC;

        std::vector<float> A = randomFloats(static_cast<size_t>(aRows) * lda, seed++);
        std::vector<float> B = randomFloats(static_cast<size_t>(bRows) * ldb, seed++);
        std::vector<float> C(static_cast<size_t>(tc.M) * ldc, std::numeric_limits<float>::quiet_NaN());
        constexpr float kGuard = 987.5f;
        for (uint32_t r = 0; r < tc.M; ++r) {
            for (uint32_t c = tc.N; c < ldc; ++c)
                C[static_cast<size_t>(r) * ldc + c] = kGuard;
        }
        std::vector<float> biasF32 = randomFloats(tc.N, seed++);
        std::vector<uint16_t> biasF16 = randomF16(tc.N, seed++);

        SwitchBnnsInternalMatrixLayout aLay = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, lda);
        SwitchBnnsInternalMatrixLayout bLay = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, ldb);
        SwitchBnnsInternalGemmStackArgs sa{};
        sa.A_ptr = A.data();
        sa.A_bytes = A.size() * sizeof(float);
        sa.B_layout = &bLay;
        sa.B_ptr = B.data();
        sa.B_bytes = B.size() * sizeof(float);
        sa.C_dtype = SWITCH_BNNS_DTYPE_FLOAT32;
        sa.C_ptr = C.data();
        sa.C_bytes = C.size() * sizeof(float);
        sa.ldc = ldc;
        sa.bias_dtype = tc.biasDtype;
        if (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT32) {
            sa.bias_ptr = biasF32.data();
            sa.bias_bytes = biasF32.size() * sizeof(float);
        } else if (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT16) {
            sa.bias_ptr = biasF16.data();
            sa.bias_bytes = biasF16.size() * sizeof(uint16_t);
        }

        int ret = -1;
        ASSERT_EQ(switch_amx_bnns_internal_gemm_rm(tc.transA, tc.transB, tc.M, tc.N, tc.K, &aLay, &sa, &ret), 1);
        ASSERT_EQ(ret, 0);

        std::vector<float> refC(static_cast<size_t>(tc.M) * ldc, 0.0f);
        refGemmDouble(false, tc.transA != 0, tc.transB != 0, tc.M, tc.N, tc.K, 1.0, A.data(), lda, B.data(), ldb, 0.0,
                      refC.data(), ldc);
        float maxErr = 0.0f;
        for (uint32_t r = 0; r < tc.M; ++r) {
            for (uint32_t c = 0; c < tc.N; ++c) {
                float want = refC[static_cast<size_t>(r) * ldc + c];
                if (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT32)
                    want += biasF32[c];
                else if (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT16)
                    want += switch_amx_f16_to_f32(biasF16[c]);
                const float got = C[static_cast<size_t>(r) * ldc + c];
                ASSERT_FALSE(std::isnan(got));
                maxErr = std::max(maxErr, std::fabs(got - want));
            }
            for (uint32_t c = tc.N; c < ldc; ++c)
                ASSERT_EQ(C[static_cast<size_t>(r) * ldc + c], kGuard);
        }
        EXPECT_LE(maxErr, 1e-4f);
    }

    // 2. Column-major 0x248b71c40 path: FP32 + FP16 + FP16->FP32 with alpha, beta, and col-major M-length bias.
    struct CmCase {
        uint32_t inDtype, outDtype, biasDtype;
        uint32_t transA, transB;
        uint32_t M, N, K;
        float alpha, beta;
        bool disableGpu;
    };

    const CmCase cmCases[] = {
        {SWITCH_BNNS_DTYPE_FLOAT32, SWITCH_BNNS_DTYPE_FLOAT32, SWITCH_BNNS_DTYPE_FLOAT32, 0, 1, 71, 67, 79, 1.25f,
         -0.5f, false},
        {SWITCH_BNNS_DTYPE_FLOAT16, SWITCH_BNNS_DTYPE_FLOAT16, SWITCH_BNNS_DTYPE_FLOAT16, 1, 0, 68, 66, 74, 0.75f, 0.5f,
         false},
        {SWITCH_BNNS_DTYPE_FLOAT16, SWITCH_BNNS_DTYPE_FLOAT16, SWITCH_BNNS_DTYPE_FLOAT32, 0, 0, 29, 23, 31, 1.5f,
         -0.25f, true},
        {SWITCH_BNNS_DTYPE_FLOAT16, SWITCH_BNNS_DTYPE_FLOAT32, SWITCH_BNNS_DTYPE_FLOAT16, 1, 1, 66, 70, 68, -1.0f,
         0.75f, false},
        {SWITCH_BNNS_DTYPE_FLOAT16, SWITCH_BNNS_DTYPE_FLOAT32, SWITCH_BNNS_DTYPE_FLOAT32, 0, 1, 19, 17, 25, 1.0f, 0.0f,
         true},
    };
    for (const CmCase &tc : cmCases) {
        switch_amx_set_gpu_disabled(tc.disableGpu);
        const uint32_t aInner = tc.transA ? tc.K : tc.M;
        const uint32_t aOuter = tc.transA ? tc.M : tc.K;
        const uint32_t bInner = tc.transB ? tc.N : tc.K;
        const uint32_t bOuter = tc.transB ? tc.K : tc.N;
        const uint32_t lda = aInner + 3u;
        const uint32_t ldb = bInner + 5u;
        const uint32_t ldc = tc.M + 4u;

        std::vector<float> aF32, bF32, cF32, biasF32;
        std::vector<uint16_t> aF16, bF16, cF16, biasF16;
        if (tc.inDtype == SWITCH_BNNS_DTYPE_FLOAT32) {
            aF32 = randomFloats(static_cast<size_t>(aOuter) * lda, seed++);
            bF32 = randomFloats(static_cast<size_t>(bOuter) * ldb, seed++);
        } else {
            aF16 = randomF16(static_cast<size_t>(aOuter) * lda, seed++);
            bF16 = randomF16(static_cast<size_t>(bOuter) * ldb, seed++);
        }
        std::vector<float> initCF32 = randomFloats(static_cast<size_t>(tc.N) * ldc, seed++);
        if (tc.outDtype == SWITCH_BNNS_DTYPE_FLOAT32) {
            cF32 = initCF32;
        } else {
            cF16.resize(initCF32.size());
            for (size_t i = 0; i < initCF32.size(); ++i)
                cF16[i] = switch_amx_f32_to_f16(initCF32[i]);
        }
        biasF32 = randomFloats(tc.M, seed++);
        biasF16 = randomF16(tc.M, seed++);

        SwitchBnnsInternalMatrixLayout aLay = makeLayout(tc.inDtype, lda);
        SwitchBnnsInternalMatrixLayout bLay = makeLayout(tc.inDtype, ldb);
        SwitchBnnsInternalGemmStackArgs sa{};
        sa.A_ptr = (tc.inDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? static_cast<const void *>(aF32.data()) : aF16.data();
        sa.B_layout = &bLay;
        sa.B_ptr = (tc.inDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? static_cast<const void *>(bF32.data()) : bF16.data();
        sa.C_dtype = tc.outDtype;
        sa.C_ptr = (tc.outDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? static_cast<void *>(cF32.data()) : cF16.data();
        sa.ldc = ldc;
        sa.bias_dtype = tc.biasDtype;
        sa.bias_ptr =
            (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? static_cast<const void *>(biasF32.data()) : biasF16.data();

        int ret = -1;
        ASSERT_EQ(switch_amx_bnns_internal_gemm_cm(tc.transA, tc.transB, tc.M, tc.N, tc.K, tc.alpha, tc.beta, &aLay,
                                                   &sa, &ret),
                  1);
        ASSERT_EQ(ret, 0);

        float maxErr = 0.0f;
        for (uint32_t j = 0; j < tc.N; ++j) {
            for (uint32_t i = 0; i < tc.M; ++i) {
                double acc = 0.0;
                for (uint32_t k = 0; k < tc.K; ++k) {
                    const size_t ai =
                        tc.transA ? (static_cast<size_t>(i) * lda + k) : (static_cast<size_t>(k) * lda + i);
                    const size_t bi =
                        tc.transB ? (static_cast<size_t>(k) * ldb + j) : (static_cast<size_t>(j) * ldb + k);
                    const double av =
                        (tc.inDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? aF32[ai] : switch_amx_f16_to_f32(aF16[ai]);
                    const double bv =
                        (tc.inDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? bF32[bi] : switch_amx_f16_to_f32(bF16[bi]);
                    acc += av * bv;
                }
                const size_t ci = static_cast<size_t>(j) * ldc + i;
                const double oldC = (tc.outDtype == SWITCH_BNNS_DTYPE_FLOAT32)
                                        ? initCF32[ci]
                                        : switch_amx_f16_to_f32(switch_amx_f32_to_f16(initCF32[ci]));
                double v = tc.alpha * acc + (tc.beta != 0.0f ? tc.beta * oldC : 0.0);
                if (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT32)
                    v += (tc.outDtype == SWITCH_BNNS_DTYPE_FLOAT16)
                             ? switch_amx_f16_to_f32(switch_amx_f32_to_f16(biasF32[i]))
                             : biasF32[i];
                else if (tc.biasDtype == SWITCH_BNNS_DTYPE_FLOAT16)
                    v += switch_amx_f16_to_f32(biasF16[i]);
                const float got =
                    (tc.outDtype == SWITCH_BNNS_DTYPE_FLOAT32) ? cF32[ci] : switch_amx_f16_to_f32(cF16[ci]);
                maxErr = std::max(maxErr, std::fabs(got - static_cast<float>(v)));
            }
        }
        const float tol = (tc.outDtype == SWITCH_BNNS_DTYPE_FLOAT16) ? 2e-2f : 2e-4f;
        EXPECT_LE(maxErr, tol);
    }
    switch_amx_set_gpu_disabled(false);

    // 3. Single-row (M == 1) GEMV with stride_bytes == 0 and ldc == 0, plus FP16 alpha == 0 NaN safety.
    std::vector<uint16_t> gA = randomF16(64, 2201);
    std::vector<uint16_t> gB = randomF16(64 * 48, 2202);
    std::vector<uint16_t> gC(48, 0);
    SwitchBnnsInternalMatrixLayout zeroStrA = makeLayout(SWITCH_BNNS_DTYPE_FLOAT16, 0);
    SwitchBnnsInternalMatrixLayout tightB = makeLayout(SWITCH_BNNS_DTYPE_FLOAT16, 48);
    SwitchBnnsInternalGemmStackArgs gSa{};
    gSa.A_ptr = gA.data();
    gSa.B_layout = &tightB;
    gSa.B_ptr = gB.data();
    gSa.C_dtype = SWITCH_BNNS_DTYPE_FLOAT16;
    gSa.C_ptr = gC.data();
    gSa.ldc = 0;  // M == 1 => single row, normalized to N=48.
    int ret = -1;
    ASSERT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 1, 48, 64, &zeroStrA, &gSa, &ret), 1);
    ASSERT_EQ(ret, 0);
    for (uint32_t j = 0; j < 48; ++j) {
        double acc = 0.0;
        for (uint32_t k = 0; k < 64; ++k)
            acc += static_cast<double>(switch_amx_f16_to_f32(gA[k])) *
                   static_cast<double>(switch_amx_f16_to_f32(gB[k * 48 + j]));
        EXPECT_LE(std::fabs(switch_amx_f16_to_f32(gC[j]) - static_cast<float>(acc)), 2e-2f);
    }

    std::vector<uint16_t> nanH(16 * 16, 0x7E00u);
    std::vector<uint16_t> outH(16 * 16, switch_amx_f32_to_f16(2.0f));
    std::vector<uint16_t> biasH(16, switch_amx_f32_to_f16(1.5f));
    SwitchBnnsInternalMatrixLayout hLay = makeLayout(SWITCH_BNNS_DTYPE_FLOAT16, 16);
    SwitchBnnsInternalGemmStackArgs nanSa{};
    nanSa.A_ptr = nanH.data();
    nanSa.B_layout = &hLay;
    nanSa.B_ptr = nanH.data();
    nanSa.C_dtype = SWITCH_BNNS_DTYPE_FLOAT16;
    nanSa.C_ptr = outH.data();
    nanSa.ldc = 16;
    nanSa.bias_dtype = SWITCH_BNNS_DTYPE_FLOAT16;
    nanSa.bias_ptr = biasH.data();
    ret = -1;
    ASSERT_EQ(switch_amx_bnns_internal_gemm_cm(0, 0, 16, 16, 16, 0.0f, 3.0f, &hLay, &nanSa, &ret), 1);
    ASSERT_EQ(ret, 0);
    for (uint16_t v : outH)
        EXPECT_FLOAT_EQ(switch_amx_f16_to_f32(v), 7.5f);

    // 4. Rejections that must fall back (return 0): workspace query, packed, non-linear, BF16, aliasing, misaligned.
    std::vector<float> fBuf(64 * 64, 1.0f);
    SwitchBnnsInternalMatrixLayout fLay = makeLayout(SWITCH_BNNS_DTYPE_FLOAT32, 64);
    SwitchBnnsInternalGemmStackArgs fbSa{};
    fbSa.A_ptr = fBuf.data();
    fbSa.B_layout = &fLay;
    fbSa.B_ptr = fBuf.data();
    fbSa.C_dtype = SWITCH_BNNS_DTYPE_FLOAT32;
    fbSa.C_ptr = fBuf.data();  // aliased with A/B
    fbSa.ldc = 64;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 64, 64, 64, &fLay, &fbSa, &ret), 0);

    std::vector<float> fOut(64 * 64, 0.0f);
    fbSa.C_ptr = fOut.data();
    size_t wsQuery = 0;
    fbSa.workspace_size_out = &wsQuery;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 64, 64, 64, &fLay, &fbSa, &ret), 0);
    fbSa.workspace_size_out = nullptr;

    fbSa.A_is_packed = 1;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 64, 64, 64, &fLay, &fbSa, &ret), 0);
    fbSa.A_is_packed = 0;

    fbSa.B_is_packed = 1;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_cm(0, 0, 64, 64, 64, 1.0f, 0.0f, &fLay, &fbSa, &ret), 0);
    fbSa.B_is_packed = 0;

    SwitchBnnsInternalMatrixLayout nonLin = fLay;
    nonLin.is_linear = 0;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 64, 64, 64, &nonLin, &fbSa, &ret), 0);

    SwitchBnnsInternalMatrixLayout bf16Lay = makeLayout(0x18010u, 64);
    fbSa.B_layout = &bf16Lay;
    fbSa.C_dtype = 0x18010u;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 64, 64, 64, &bf16Lay, &fbSa, &ret), 0);

    fbSa.B_layout = &fLay;
    fbSa.C_dtype = SWITCH_BNNS_DTYPE_FLOAT32;
    SwitchBnnsInternalMatrixLayout unalignedLay = fLay;
    unalignedLay.stride_bytes = 257;
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 64, 64, 64, &unalignedLay, &fbSa, &ret), 0);
    EXPECT_EQ(switch_amx_bnns_internal_gemm_rm(0, 0, 16, 16, 16, &fLay, &fbSa, &ret), 0);
    EXPECT_EQ(switch_amx_bnns_internal_gemm_cm(0, 0, 64, 64, 64, 0.0f, 1.0f, &fLay, &fbSa, &ret), 0);
}

TEST(AmxCompute, BenchmarkHostMetalThroughput)
{
    switch_amx_set_gpu_disabled(false);
    constexpr uint32_t N = 512;
    std::vector<float> A = randomFloats(N * N, 1234);
    std::vector<float> B = randomFloats(N * N, 1235);
    std::vector<float> C(N * N, 0.0f);

    ASSERT_EQ(switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, N, N, N,
                                     1.0f, A.data(), N, B.data(), N, 0.0f, C.data(), N),
              1);

    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kIters = 10;
    for (int i = 0; i < kIters; ++i) {
        ASSERT_EQ(switch_amx_cblas_sgemm(SWITCH_CBLAS_ROW_MAJOR, SWITCH_CBLAS_NO_TRANS, SWITCH_CBLAS_NO_TRANS, N, N, N,
                                         1.0f, A.data(), N, B.data(), N, 0.0f, C.data(), N),
                  1);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / kIters;
    const double gflops = (2.0 * N * N * N) / (ms * 1e6);
    std::printf("[HOST METAL BENCH] SGEMM %ux%ux%u: %.3f ms/iter (%.1f GFLOP/s)\n", N, N, N, ms, gflops);

    std::vector<uint32_t> img(N * N, 0xFF804020u);
    std::vector<uint32_t> out(N * N, 0u);
    SwitchVImageBuffer sb{img.data(), N, N, N * 4u};
    SwitchVImageBuffer db{out.data(), N, N, N * 4u};
    ptrdiff_t err = 0;
    ASSERT_EQ(switch_amx_vimage_tent_argb8888(&sb, &db, nullptr, 0, 0, 25, 25, nullptr, kvImageEdgeExtend, &err), 1);
    const auto b0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i)
        ASSERT_EQ(switch_amx_vimage_tent_argb8888(&sb, &db, nullptr, 0, 0, 25, 25, nullptr, kvImageEdgeExtend, &err),
                  1);
    const auto b1 = std::chrono::steady_clock::now();
    const double bms = std::chrono::duration<double, std::milli>(b1 - b0).count() / kIters;
    std::printf("[HOST METAL BENCH] TentConvolve_ARGB8888 %ux%u (25x25): %.3f ms/iter\n", N, N, bms);
}

}  // namespace
