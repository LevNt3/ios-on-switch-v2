// SPDX-License-Identifier: MIT
#include "switch_amx_abi.h"

#include "switch_amx_metal.h"
#include "switch_amx_neon.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#define SWITCH_AMX_EXPORT __attribute__((visibility("default")))

static_assert(offsetof(SwitchBnnsInternalMatrixLayout, data_type) == 0x00, "A_layout.data_type");
static_assert(offsetof(SwitchBnnsInternalMatrixLayout, stride_bytes) == 0x08, "A_layout.stride_bytes");
static_assert(offsetof(SwitchBnnsInternalMatrixLayout, elem_or_align) == 0x10, "A_layout.elem_or_align");
static_assert(offsetof(SwitchBnnsInternalMatrixLayout, is_linear) == 0x14, "A_layout.is_linear");
static_assert(sizeof(SwitchBnnsInternalMatrixLayout) == 0x18, "SwitchBnnsInternalMatrixLayout size");

static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, A_ptr) == 0x00, "stack.A_ptr");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, A_bytes) == 0x08, "stack.A_bytes");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, A_is_packed) == 0x10, "stack.A_is_packed");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, B_layout) == 0x18, "stack.B_layout");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, B_ptr) == 0x20, "stack.B_ptr");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, B_bytes) == 0x28, "stack.B_bytes");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, B_is_packed) == 0x30, "stack.B_is_packed");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, C_dtype) == 0x34, "stack.C_dtype");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, C_ptr) == 0x38, "stack.C_ptr");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, C_bytes) == 0x40, "stack.C_bytes");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, ldc) == 0x48, "stack.ldc");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, bias_dtype) == 0x50, "stack.bias_dtype");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, bias_ptr) == 0x58, "stack.bias_ptr");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, bias_bytes) == 0x60, "stack.bias_bytes");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, compute_flags) == 0x68, "stack.compute_flags");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, single_threaded) == 0x6c, "stack.single_threaded");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, workspace_size_out) == 0x70, "stack.workspace_size_out");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, workspace_ptr) == 0x78, "stack.workspace_ptr");
static_assert(offsetof(SwitchBnnsInternalGemmStackArgs, workspace_bytes) == 0x80, "stack.workspace_bytes");

namespace {

constexpr uint32_t kMaxConvertedBiasElems = 1u << 24;

bool mulOverflowsU64(uint64_t a, uint64_t b, uint64_t &out)
{
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a)
        return true;
    out = a * b;
    return false;
}

bool gemmWorkMeetsGpu(uint64_t M, uint64_t N, uint64_t K)
{
    uint64_t mn = 0;
    if (mulOverflowsU64(M, N, mn))
        return true;
    uint64_t mnk = 0;
    if (mulOverflowsU64(mn, K, mnk))
        return true;
    return mnk >= SWITCH_AMX_GEMM_GPU_THRESHOLD;
}

bool computeSpanBytes(uint32_t rows, uint32_t cols, uint32_t ld, size_t elemBytes, size_t &spanBytesOut)
{
    if (rows == 0 || cols == 0 || ld < cols || elemBytes == 0)
        return false;
    const uint64_t elemSpan = static_cast<uint64_t>(rows - 1u) * ld + cols;
    size_t bytes = 0;
    if (elemSpan > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
        __builtin_mul_overflow(static_cast<size_t>(elemSpan), elemBytes, &bytes))
        return false;
    spanBytesOut = bytes;
    return true;
}

bool byteRangesOverlap(const void *a, size_t aBytes, const void *b, size_t bBytes)
{
    if (!a || !b || aBytes == 0 || bBytes == 0)
        return false;
    const uintptr_t aLo = reinterpret_cast<uintptr_t>(a);
    const uintptr_t bLo = reinterpret_cast<uintptr_t>(b);
    if (aLo > UINTPTR_MAX - aBytes || bLo > UINTPTR_MAX - bBytes)
        return true;
    return aLo < bLo + bBytes && bLo < aLo + aBytes;
}

bool normalizeLeadingDim(uint32_t rows, uint32_t cols, uint64_t &ld)
{
    // Matches libBNNS 0x248b71d74: single-outer-dim matrices do not stride past row 0 and may carry ld < cols.
    if (rows == 1u && ld < cols)
        ld = cols;
    return ld >= cols && ld <= UINT32_MAX;
}

int finishHandled(int *ret_out)
{
    if (ret_out)
        *ret_out = 0;
    return 1;
}

template <typename Dst, typename Src, typename Convert>
bool prepareBias(const SwitchBnnsInternalGemmStackArgs *sa, uint32_t count, uint32_t nativeDtype,
                 std::vector<Dst> &scratch, const Dst *&out, Convert convert)
{
    out = nullptr;
    if (!sa->bias_ptr)
        return true;
    if (sa->bias_dtype == nativeDtype) {
        out = static_cast<const Dst *>(sa->bias_ptr);
        return true;
    }
    if (count > kMaxConvertedBiasElems)
        return false;
    const auto *src = static_cast<const Src *>(sa->bias_ptr);
    scratch.resize(count);
    for (uint32_t j = 0; j < count; ++j)
        scratch[j] = convert(src[j]);
    out = scratch.data();
    return true;
}

template <bool OutF16>
void applyAlphaZero(void *cPtr, uint32_t rM, uint32_t rN, uint32_t rLdc, float beta,
                    const SwitchBnnsInternalGemmStackArgs *sa)
{
    const bool hasBias = (sa->bias_ptr != nullptr);
    const auto *bF16 =
        hasBias && sa->bias_dtype == SWITCH_BNNS_DTYPE_FLOAT16 ? static_cast<const uint16_t *>(sa->bias_ptr) : nullptr;
    const auto *bF32 =
        hasBias && sa->bias_dtype == SWITCH_BNNS_DTYPE_FLOAT32 ? static_cast<const float *>(sa->bias_ptr) : nullptr;
    using OutT = std::conditional_t<OutF16, uint16_t, float>;
    auto *cOut = static_cast<OutT *>(cPtr);
    for (uint32_t r = 0; r < rM; ++r) {
        OutT *row = cOut + static_cast<size_t>(r) * rLdc;
        for (uint32_t c = 0; c < rN; ++c) {
            float v = 0.0f;
            if (beta != 0.0f) {
                if constexpr (OutF16)
                    v = beta * switch_amx_f16_to_f32(row[c]);
                else
                    v = beta * row[c];
            }
            if constexpr (OutF16) {
                if (bF16)
                    v += switch_amx_f16_to_f32(bF16[c]);
                else if (bF32)
                    v += switch_amx_f16_to_f32(switch_amx_f32_to_f16(bF32[c]));
                row[c] = switch_amx_f32_to_f16(v);
            } else {
                if (bF32)
                    v += bF32[c];
                else if (bF16)
                    v += switch_amx_f16_to_f32(bF16[c]);
                row[c] = v;
            }
        }
    }
}

int dispatchInternalBnnsGemm(bool colMajor, uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K, float alpha,
                             float beta, const SwitchBnnsInternalMatrixLayout *A_layout,
                             const SwitchBnnsInternalGemmStackArgs *sa, int *ret_out)
{
    if (!A_layout || !sa || sa->workspace_size_out != nullptr)
        return 0;
    if (sa->A_is_packed != 0 || sa->B_is_packed != 0)
        return 0;
    const SwitchBnnsInternalMatrixLayout *B_layout = sa->B_layout;
    if (!B_layout || A_layout->is_linear != 1 || B_layout->is_linear != 1)
        return 0;
    if (!sa->A_ptr || !sa->B_ptr || !sa->C_ptr)
        return 0;
    if ((transA & ~1u) != 0u || (transB & ~1u) != 0u)
        return 0;
    if (M == 0 || N == 0 || K == 0 || M > UINT32_MAX || N > UINT32_MAX || K > UINT32_MAX)
        return 0;

    const uint32_t dtA = A_layout->data_type;
    const uint32_t dtB = B_layout->data_type;
    const uint32_t dtC = sa->C_dtype;
    const bool isAllF32 =
        (dtA == SWITCH_BNNS_DTYPE_FLOAT32 && dtB == SWITCH_BNNS_DTYPE_FLOAT32 && dtC == SWITCH_BNNS_DTYPE_FLOAT32);
    const bool isAllF16 =
        (dtA == SWITCH_BNNS_DTYPE_FLOAT16 && dtB == SWITCH_BNNS_DTYPE_FLOAT16 && dtC == SWITCH_BNNS_DTYPE_FLOAT16);
    const bool isF16ToF32 =
        (dtA == SWITCH_BNNS_DTYPE_FLOAT16 && dtB == SWITCH_BNNS_DTYPE_FLOAT16 && dtC == SWITCH_BNNS_DTYPE_FLOAT32);
    if (!isAllF32 && !isAllF16 && !isF16ToF32)
        return 0;

    const bool hasBias = (sa->bias_ptr != nullptr);
    if (hasBias && sa->bias_dtype != SWITCH_BNNS_DTYPE_FLOAT32 && sa->bias_dtype != SWITCH_BNNS_DTYPE_FLOAT16)
        return 0;

    const size_t inElemBytes = isAllF32 ? sizeof(float) : sizeof(uint16_t);
    const size_t outElemBytes = isAllF16 ? sizeof(uint16_t) : sizeof(float);
    if ((A_layout->stride_bytes % inElemBytes) != 0 || (B_layout->stride_bytes % inElemBytes) != 0)
        return 0;

    uint64_t rLda64 = A_layout->stride_bytes / inElemBytes;
    uint64_t rLdb64 = B_layout->stride_bytes / inElemBytes;
    uint64_t rLdc64 = sa->ldc;
    uint32_t rM = static_cast<uint32_t>(M);
    uint32_t rN = static_cast<uint32_t>(N);
    const uint32_t rK = static_cast<uint32_t>(K);
    const void *rA = sa->A_ptr;
    const void *rB = sa->B_ptr;
    bool tA = (transA != 0u);
    bool tB = (transB != 0u);

    // Column-major C(M x N) = alpha * op(A) * op(B) + beta * C + bias[0..M-1] is identical to
    // row-major C^T(N x M) = alpha * op(B^T) * op(A^T) + beta * C^T + bias[0..M-1].
    if (colMajor) {
        std::swap(rM, rN);
        std::swap(rA, rB);
        std::swap(rLda64, rLdb64);
        std::swap(tA, tB);
    }

    const uint32_t aRows = tA ? rK : rM;
    const uint32_t aCols = tA ? rM : rK;
    const uint32_t bRows = tB ? rN : rK;
    const uint32_t bCols = tB ? rK : rN;
    if (!normalizeLeadingDim(aRows, aCols, rLda64) || !normalizeLeadingDim(bRows, bCols, rLdb64) ||
        !normalizeLeadingDim(rM, rN, rLdc64))
        return 0;

    const uint32_t rLda = static_cast<uint32_t>(rLda64);
    const uint32_t rLdb = static_cast<uint32_t>(rLdb64);
    const uint32_t rLdc = static_cast<uint32_t>(rLdc64);

    size_t aSpanBytes = 0, bSpanBytes = 0, cSpanBytes = 0, biasSpanBytes = 0;
    if (!computeSpanBytes(aRows, aCols, rLda, inElemBytes, aSpanBytes) ||
        !computeSpanBytes(bRows, bCols, rLdb, inElemBytes, bSpanBytes) ||
        !computeSpanBytes(rM, rN, rLdc, outElemBytes, cSpanBytes))
        return 0;
    if (hasBias) {
        const size_t biasElemBytes = (sa->bias_dtype == SWITCH_BNNS_DTYPE_FLOAT16) ? sizeof(uint16_t) : sizeof(float);
        if (!computeSpanBytes(1u, rN, rN, biasElemBytes, biasSpanBytes))
            return 0;
    }

    if (byteRangesOverlap(sa->C_ptr, cSpanBytes, rA, aSpanBytes) ||
        byteRangesOverlap(sa->C_ptr, cSpanBytes, rB, bSpanBytes) ||
        (hasBias && byteRangesOverlap(sa->C_ptr, cSpanBytes, sa->bias_ptr, biasSpanBytes)))
        return 0;

    uint32_t flags = (tA ? SWITCH_AMX_GEMM_TRANS_A : 0u) | (tB ? SWITCH_AMX_GEMM_TRANS_B : 0u);
    if (hasBias)
        flags |= SWITCH_AMX_GEMM_HAS_BIAS;
    const bool useGpu = gemmWorkMeetsGpu(rM, rN, rK);

    if (isAllF32) {
        if (alpha == 0.0f || !useGpu)
            return 0;
        std::vector<float> convertedBias;
        const float *biasF32 = nullptr;
        if (!prepareBias<float, uint16_t>(sa, rN, SWITCH_BNNS_DTYPE_FLOAT32, convertedBias, biasF32,
                                          switch_amx_f16_to_f32))
            return 0;
        if (switch_amx_metal_sgemm(rM, rN, rK, alpha, static_cast<const float *>(rA), rLda,
                                   static_cast<const float *>(rB), rLdb, beta, static_cast<float *>(sa->C_ptr), rLdc,
                                   biasF32, flags))
            return finishHandled(ret_out);
        switch_amx_metal_record_cpu_fallback();
        return 0;
    }

    // Handle alpha == 0 for FP16 paths without reading A or B (IEEE BLAS NaN safety) and without calling libBNNS FP16.
    if (alpha == 0.0f) {
        if (isAllF16)
            applyAlphaZero<true>(sa->C_ptr, rM, rN, rLdc, beta, sa);
        else
            applyAlphaZero<false>(sa->C_ptr, rM, rN, rLdc, beta, sa);
        return finishHandled(ret_out);
    }

    if (isAllF16) {
        std::vector<uint16_t> convertedBias;
        const uint16_t *biasF16 = nullptr;
        if (!prepareBias<uint16_t, float>(sa, rN, SWITCH_BNNS_DTYPE_FLOAT16, convertedBias, biasF16,
                                          switch_amx_f32_to_f16))
            return 0;
        if (useGpu && switch_amx_metal_hgemm(rM, rN, rK, alpha, static_cast<const uint16_t *>(rA), rLda,
                                             static_cast<const uint16_t *>(rB), rLdb, beta,
                                             static_cast<uint16_t *>(sa->C_ptr), rLdc, biasF16, flags))
            return finishHandled(ret_out);
        // Always handle FP16 in pure ARMv8.0 NEON FP32 when GPU is bypassed/unavailable to avoid libBNNS FP16 traps.
        switch_amx_metal_record_cpu_fallback();
        switch_amx_neon_hgemm(rM, rN, rK, alpha, static_cast<const uint16_t *>(rA), rLda,
                              static_cast<const uint16_t *>(rB), rLdb, beta, static_cast<uint16_t *>(sa->C_ptr), rLdc,
                              biasF16, flags);
        return finishHandled(ret_out);
    }

    std::vector<float> convertedBias;
    const float *biasF32 = nullptr;
    if (!prepareBias<float, uint16_t>(sa, rN, SWITCH_BNNS_DTYPE_FLOAT32, convertedBias, biasF32, switch_amx_f16_to_f32))
        return 0;
    if (useGpu && switch_amx_metal_hgemm_f32out(rM, rN, rK, alpha, static_cast<const uint16_t *>(rA), rLda,
                                                static_cast<const uint16_t *>(rB), rLdb, beta,
                                                static_cast<float *>(sa->C_ptr), rLdc, biasF32, flags))
        return finishHandled(ret_out);
    switch_amx_metal_record_cpu_fallback();
    switch_amx_neon_hgemm_f32out(rM, rN, rK, alpha, static_cast<const uint16_t *>(rA), rLda,
                                 static_cast<const uint16_t *>(rB), rLdb, beta, static_cast<float *>(sa->C_ptr), rLdc,
                                 biasF32, flags);
    return finishHandled(ret_out);
}

}  // namespace

extern "C" {

SWITCH_AMX_EXPORT int switch_amx_bnns_internal_gemm_rm(uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K,
                                                       const SwitchBnnsInternalMatrixLayout *A_layout,
                                                       const SwitchBnnsInternalGemmStackArgs *stack_args, int *ret_out)
{
    return dispatchInternalBnnsGemm(false, transA, transB, M, N, K, 1.0f, 0.0f, A_layout, stack_args, ret_out);
}

SWITCH_AMX_EXPORT int switch_amx_bnns_internal_gemm_cm(uint32_t transA, uint32_t transB, size_t M, size_t N, size_t K,
                                                       float alpha, float beta,
                                                       const SwitchBnnsInternalMatrixLayout *A_layout,
                                                       const SwitchBnnsInternalGemmStackArgs *stack_args, int *ret_out)
{
    return dispatchInternalBnnsGemm(true, transA, transB, M, N, K, alpha, beta, A_layout, stack_args, ret_out);
}

}  // extern "C"
