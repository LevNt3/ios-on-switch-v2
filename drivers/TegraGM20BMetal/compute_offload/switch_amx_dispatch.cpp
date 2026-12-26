// SPDX-License-Identifier: MIT
#include "switch_amx_abi.h"

#include "switch_amx_metal.h"
#include "switch_amx_neon.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#define SWITCH_AMX_EXPORT __attribute__((visibility("default")))

namespace {

bool mulOverflowsU64(uint64_t a, uint64_t b, uint64_t &out)
{
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a)
        return true;
    out = a * b;
    return false;
}

bool gemmBatchedWorkMeetsGpu(uint64_t batch, uint64_t M, uint64_t N, uint64_t K)
{
    uint64_t mn = 0;
    if (mulOverflowsU64(M, N, mn))
        return true;
    uint64_t mnk = 0;
    if (mulOverflowsU64(mn, K, mnk))
        return true;
    uint64_t total = 0;
    if (mulOverflowsU64(batch, mnk, total))
        return true;
    return total >= SWITCH_AMX_GEMM_GPU_THRESHOLD;
}

bool gemmWorkMeetsGpu(uint64_t M, uint64_t N, uint64_t K)
{
    return gemmBatchedWorkMeetsGpu(1u, M, N, K);
}

bool encodeActivationFlag(uint32_t act, uint32_t &flagOut)
{
    switch (act) {
    case SWITCH_BNNS_ACT_IDENTITY:
        flagOut = 0u;
        return true;
    case SWITCH_BNNS_ACT_RELU:
        flagOut = SWITCH_AMX_GEMM_RELU;
        return true;
    case SWITCH_BNNS_ACT_SIGMOID:
        flagOut = SWITCH_AMX_GEMM_ACT_SIGMOID;
        return true;
    case SWITCH_BNNS_ACT_TANH:
        flagOut = SWITCH_AMX_GEMM_ACT_TANH;
        return true;
    case SWITCH_BNNS_ACT_SILU:
        flagOut = SWITCH_AMX_GEMM_ACT_SILU;
        return true;
    case SWITCH_BNNS_ACT_RELU6:
        flagOut = SWITCH_AMX_GEMM_ACT_RELU6;
        return true;
    case SWITCH_BNNS_ACT_HARD_SWISH:
        flagOut = SWITCH_AMX_GEMM_ACT_HARD_SWISH;
        return true;
    case SWITCH_BNNS_ACT_GELU_APPROX_SIGMOID:
        flagOut = SWITCH_AMX_GEMM_ACT_GELU_APPROX_SIGMOID;
        return true;
    default:
        return false;
    }
}

void zeroMatrixRows(void *dst, uint32_t rows, uint32_t cols, uint32_t ld, size_t elemBytes)
{
    auto *bytes = static_cast<uint8_t *>(dst);
    const size_t rowBytes = static_cast<size_t>(cols) * elemBytes;
    const size_t strideBytes = static_cast<size_t>(ld) * elemBytes;
    if (strideBytes == rowBytes) {
        std::memset(bytes, 0, static_cast<size_t>(rows) * rowBytes);
        return;
    }
    for (uint32_t r = 0; r < rows; ++r)
        std::memset(bytes + static_cast<size_t>(r) * strideBytes, 0, rowBytes);
}

bool decodeMatrix2D(const SwitchBnnsNDArray &desc, uint32_t &rows, uint32_t &cols, uint32_t &ld, bool &colMajor)
{
    if (!desc.data || desc.flags != 0 || desc.table_data != nullptr)
        return false;
    if ((desc.data_scale != 0.0f && desc.data_scale != 1.0f) || desc.data_bias != 0.0f)
        return false;

    size_t r = 0, c = 0, sInner = 0, sOuter = 0;
    switch (desc.layout) {
    case SWITCH_BNNS_LAYOUT_ROW_MAJOR:
        // RowMajorMatrix: size[0] = cols, size[1] = rows; elem(row, col) = col * stride[0] + row * stride[1].
        c = desc.size[0];
        r = desc.size[1];
        sInner = desc.stride[0] ? desc.stride[0] : 1;
        sOuter = desc.stride[1] ? desc.stride[1] : c;
        colMajor = false;
        break;
    case SWITCH_BNNS_LAYOUT_2D_FIRST_MAJOR:
        // 2DFirstMajor: size[0] = dim0 (rows), size[1] = dim1 (cols); elem(i, j) = j * stride[0] + i * stride[1].
        r = desc.size[0];
        c = desc.size[1];
        sInner = desc.stride[0] ? desc.stride[0] : 1;
        sOuter = desc.stride[1] ? desc.stride[1] : c;
        colMajor = false;
        break;
    case SWITCH_BNNS_LAYOUT_COL_MAJOR:
    case SWITCH_BNNS_LAYOUT_2D_LAST_MAJOR:
        // ColumnMajorMatrix / 2DLastMajor: size[0] = rows, size[1] = cols; elem(r, c) = r * stride[0] + c * stride[1].
        r = desc.size[0];
        c = desc.size[1];
        sInner = desc.stride[0] ? desc.stride[0] : 1;
        sOuter = desc.stride[1] ? desc.stride[1] : r;
        colMajor = true;
        break;
    default:
        return false;
    }

    if (r == 0 || c == 0 || sInner != 1)
        return false;
    const size_t minLd = colMajor ? r : c;
    if (sOuter < minLd)
        return false;
    if (r > UINT32_MAX || c > UINT32_MAX || sOuter > UINT32_MAX)
        return false;
    rows = static_cast<uint32_t>(r);
    cols = static_cast<uint32_t>(c);
    ld = static_cast<uint32_t>(sOuter);
    return true;
}

bool decodeMatrixBatched(const SwitchBnnsNDArray &desc, uint32_t &batch, uint32_t &batchStride, uint32_t &rows,
                         uint32_t &cols, uint32_t &ld, bool &colMajor)
{
    if (desc.layout == SWITCH_BNNS_LAYOUT_3D_FIRST_MAJOR) {
        if (!desc.data || desc.flags != 0 || desc.table_data != nullptr)
            return false;
        if ((desc.data_scale != 0.0f && desc.data_scale != 1.0f) || desc.data_bias != 0.0f)
            return false;
        const size_t b = desc.size[0];
        const size_t r = desc.size[1];
        const size_t c = desc.size[2];
        const size_t s0 = desc.stride[0] ? desc.stride[0] : 1;
        const size_t s1 = desc.stride[1] ? desc.stride[1] : c;
        uint64_t minBatchStride = 0;
        if (b == 0 || r == 0 || c == 0 || s0 != 1 || s1 < c || mulOverflowsU64(r, s1, minBatchStride))
            return false;
        const size_t s2 = desc.stride[2] ? desc.stride[2] : static_cast<size_t>(minBatchStride);
        if (b > 1 && s2 < minBatchStride)
            return false;
        if (b > UINT32_MAX || r > UINT32_MAX || c > UINT32_MAX || s1 > UINT32_MAX || s2 > UINT32_MAX)
            return false;
        batch = static_cast<uint32_t>(b);
        batchStride = (b > 1) ? static_cast<uint32_t>(s2) : 0u;
        rows = static_cast<uint32_t>(r);
        cols = static_cast<uint32_t>(c);
        ld = static_cast<uint32_t>(s1);
        colMajor = false;
        return true;
    }
    if (desc.layout == SWITCH_BNNS_LAYOUT_3D_LAST_MAJOR) {
        if (!desc.data || desc.flags != 0 || desc.table_data != nullptr || desc.size[0] != 1)
            return false;
        if ((desc.data_scale != 0.0f && desc.data_scale != 1.0f) || desc.data_bias != 0.0f)
            return false;
        const size_t r = desc.size[1];
        const size_t c = desc.size[2];
        const size_t s1 = desc.stride[1] ? desc.stride[1] : 1;
        const size_t s2 = desc.stride[2] ? desc.stride[2] : r;
        if (r == 0 || c == 0 || s1 != 1 || s2 < r || r > UINT32_MAX || c > UINT32_MAX || s2 > UINT32_MAX)
            return false;
        batch = 1u;
        batchStride = 0u;
        rows = static_cast<uint32_t>(r);
        cols = static_cast<uint32_t>(c);
        ld = static_cast<uint32_t>(s2);
        colMajor = true;
        return true;
    }
    batch = 1u;
    batchStride = 0u;
    return decodeMatrix2D(desc, rows, cols, ld, colMajor);
}

bool decodeBlurArgs(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, size_t offX, size_t offY,
                    uint32_t kh, uint32_t kw, const uint8_t *bg, uint32_t flags, uint32_t &edgeMode, uint32_t &bgPixel)
{
    if (!src || !dest || !src->data || !dest->data)
        return false;
    if ((flags & SWITCH_VIMAGE_GET_TEMP_SIZE) != 0u)
        return false;
    if (!src->width || !src->height || !dest->width || !dest->height)
        return false;
    if (src->width > UINT32_MAX || src->height > UINT32_MAX || dest->width > UINT32_MAX || dest->height > UINT32_MAX)
        return false;
    if (offX > UINT32_MAX || offY > UINT32_MAX)
        return false;
    if (dest->width > src->width || dest->height > src->height)
        return false;
    if (offX > src->width - dest->width || offY > src->height - dest->height)
        return false;
    if (kw < 3u || kh < 3u || (kw & 1u) == 0u || (kh & 1u) == 0u)
        return false;
    if ((src->rowBytes & 3u) != 0u || (dest->rowBytes & 3u) != 0u)
        return false;
    if (src->rowBytes < src->width * 4u || dest->rowBytes < dest->width * 4u)
        return false;
    if (src->rowBytes / 4u > UINT32_MAX || dest->rowBytes / 4u > UINT32_MAX)
        return false;

    // Require exactly one supported edge mode bit among {CopyInPlace, BackgroundColorFill, EdgeExtend, TruncateKernel}.
    const uint32_t edgeBits = flags & (SWITCH_VIMAGE_COPY_IN_PLACE | SWITCH_VIMAGE_BG_FILL | SWITCH_VIMAGE_EDGE_EXTEND |
                                       SWITCH_VIMAGE_TRUNCATE_KERNEL);
    if (edgeBits == SWITCH_VIMAGE_EDGE_EXTEND) {
        edgeMode = SWITCH_AMX_EDGE_EXTEND;
    } else if (edgeBits == SWITCH_VIMAGE_BG_FILL) {
        edgeMode = SWITCH_AMX_EDGE_BG_FILL;
    } else if (edgeBits == SWITCH_VIMAGE_TRUNCATE_KERNEL) {
        edgeMode = SWITCH_AMX_EDGE_TRUNCATE;
    } else {
        return false;
    }

    const uint32_t supportedMask = SWITCH_VIMAGE_LEAVE_ALPHA | SWITCH_VIMAGE_BG_FILL | SWITCH_VIMAGE_EDGE_EXTEND |
                                   SWITCH_VIMAGE_DO_NOT_TILE | SWITCH_VIMAGE_TRUNCATE_KERNEL;
    if ((flags & ~supportedMask) != 0u)
        return false;

    bgPixel = 0u;
    if (bg)
        std::memcpy(&bgPixel, bg, sizeof(bgPixel));
    return true;
}

int dispatchBlur(uint32_t mode, const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest, size_t offX, size_t offY,
                 uint32_t kh, uint32_t kw, const uint8_t *bg, uint32_t flags, ptrdiff_t *err_out)
{
    uint32_t edgeMode = 0;
    uint32_t bgPixel = 0;
    if (!decodeBlurArgs(src, dest, offX, offY, kh, kw, bg, flags, edgeMode, bgPixel))
        return 0;

    uint64_t pixels = 0;
    uint64_t work = 0;
    const bool aboveGpu = mulOverflowsU64(dest->width, dest->height, pixels) ||
                          mulOverflowsU64(pixels, static_cast<uint64_t>(kw) + kh, work) ||
                          work >= SWITCH_AMX_BLUR_GPU_THRESHOLD;
    if (!aboveGpu)
        return 0;

    const auto *srcPx = static_cast<const uint32_t *>(src->data);
    auto *dstPx = static_cast<uint32_t *>(dest->data);
    const uint32_t srcW = static_cast<uint32_t>(src->width);
    const uint32_t srcH = static_cast<uint32_t>(src->height);
    const uint32_t srcStride = static_cast<uint32_t>(src->rowBytes / 4u);
    const uint32_t dstW = static_cast<uint32_t>(dest->width);
    const uint32_t dstH = static_cast<uint32_t>(dest->height);
    const uint32_t dstStride = static_cast<uint32_t>(dest->rowBytes / 4u);

    if (switch_amx_metal_blur_argb8888(srcPx, srcW, srcH, srcStride, dstPx, dstW, dstH, dstStride,
                                       static_cast<uint32_t>(offX), static_cast<uint32_t>(offY), kw, kh, mode, edgeMode,
                                       flags, bgPixel)) {
        if (err_out)
            *err_out = 0;
        return 1;
    }

    switch_amx_metal_record_cpu_fallback();
    return 0;
}

}  // namespace

extern "C" {

SWITCH_AMX_EXPORT int switch_amx_cblas_sgemm(int order, int transA, int transB, int64_t M, int64_t N, int64_t K,
                                             float alpha, const float *A, int64_t lda, const float *B, int64_t ldb,
                                             float beta, float *C, int64_t ldc)
{
    if (order != SWITCH_CBLAS_ROW_MAJOR && order != SWITCH_CBLAS_COL_MAJOR)
        return 0;
    if ((transA != SWITCH_CBLAS_NO_TRANS && transA != SWITCH_CBLAS_TRANS && transA != SWITCH_CBLAS_CONJ_TRANS) ||
        (transB != SWITCH_CBLAS_NO_TRANS && transB != SWITCH_CBLAS_TRANS && transB != SWITCH_CBLAS_CONJ_TRANS))
        return 0;
    if (M <= 0 || N <= 0 || K <= 0 || !A || !B || !C || C == A || C == B || alpha == 0.0f)
        return 0;
    if (M > UINT32_MAX || N > UINT32_MAX || K > UINT32_MAX || lda <= 0 || ldb <= 0 || ldc <= 0 || lda > UINT32_MAX ||
        ldb > UINT32_MAX || ldc > UINT32_MAX)
        return 0;

    bool tA = (transA != SWITCH_CBLAS_NO_TRANS);
    bool tB = (transB != SWITCH_CBLAS_NO_TRANS);
    uint32_t rM = static_cast<uint32_t>(M);
    uint32_t rN = static_cast<uint32_t>(N);
    uint32_t rK = static_cast<uint32_t>(K);
    const float *rA = A;
    const float *rB = B;
    uint32_t rLda = static_cast<uint32_t>(lda);
    uint32_t rLdb = static_cast<uint32_t>(ldb);
    uint32_t rLdc = static_cast<uint32_t>(ldc);

    // Column-major C = op(A) * op(B) is identical to row-major C^T = op(B)^T * op(A)^T.
    if (order == SWITCH_CBLAS_COL_MAJOR) {
        std::swap(rM, rN);
        std::swap(rA, rB);
        std::swap(rLda, rLdb);
        std::swap(tA, tB);
    }

    const uint32_t minLda = tA ? rM : rK;
    const uint32_t minLdb = tB ? rK : rN;
    if (rLda < minLda || rLdb < minLdb || rLdc < rN)
        return 0;
    if (!gemmWorkMeetsGpu(rM, rN, rK))
        return 0;

    const uint32_t flags = (tA ? SWITCH_AMX_GEMM_TRANS_A : 0u) | (tB ? SWITCH_AMX_GEMM_TRANS_B : 0u);
    if (switch_amx_metal_sgemm(rM, rN, rK, alpha, rA, rLda, rB, rLdb, beta, C, rLdc, nullptr, flags))
        return 1;

    switch_amx_metal_record_cpu_fallback();
    return 0;
}

SWITCH_AMX_EXPORT int switch_amx_vdsp_mmul(const float *A, ptrdiff_t IA, const float *B, ptrdiff_t IB, float *C,
                                           ptrdiff_t IC, size_t M, size_t N, size_t P)
{
    if (!A || !B || !C || IA != 1 || IB != 1 || IC != 1 || C == A || C == B)
        return 0;
    if (M == 0 || N == 0 || P == 0 || M > UINT32_MAX || N > UINT32_MAX || P > UINT32_MAX)
        return 0;
    if (!gemmWorkMeetsGpu(M, N, P))
        return 0;

    const uint32_t uM = static_cast<uint32_t>(M);
    const uint32_t uN = static_cast<uint32_t>(N);
    const uint32_t uP = static_cast<uint32_t>(P);
    if (switch_amx_metal_sgemm(uM, uN, uP, 1.0f, A, uP, B, uN, 0.0f, C, uN, nullptr, 0u))
        return 1;

    switch_amx_metal_record_cpu_fallback();
    return 0;
}

SWITCH_AMX_EXPORT int switch_amx_bnns_matmul(bool transA, bool transB, float alpha, const SwitchBnnsNDArray *inputA,
                                             const SwitchBnnsNDArray *inputB, const SwitchBnnsNDArray *output,
                                             void *workspace, const void *filter_params, int *ret_out)
{
    (void)workspace;
    (void)filter_params;
    if (!inputA || !inputB || !output)
        return 0;

    const uint32_t dtA = inputA->data_type;
    const uint32_t dtB = inputB->data_type;
    const uint32_t dtC = output->data_type;
    const bool isAllF32 =
        (dtA == SWITCH_BNNS_DTYPE_FLOAT32 && dtB == SWITCH_BNNS_DTYPE_FLOAT32 && dtC == SWITCH_BNNS_DTYPE_FLOAT32);
    const bool isAllF16 =
        (dtA == SWITCH_BNNS_DTYPE_FLOAT16 && dtB == SWITCH_BNNS_DTYPE_FLOAT16 && dtC == SWITCH_BNNS_DTYPE_FLOAT16);
    const bool isF16ToF32 =
        (dtA == SWITCH_BNNS_DTYPE_FLOAT16 && dtB == SWITCH_BNNS_DTYPE_FLOAT16 && dtC == SWITCH_BNNS_DTYPE_FLOAT32);
    if (!isAllF32 && !isAllF16 && !isF16ToF32)
        return 0;

    uint32_t aBatch = 1, aBatchStride = 0, aR = 0, aC = 0, lda = 0;
    uint32_t bBatch = 1, bBatchStride = 0, bR = 0, bC = 0, ldb = 0;
    uint32_t cBatch = 1, cBatchStride = 0, cR = 0, cC = 0, ldc = 0;
    bool aCol = false, bCol = false, cCol = false;
    if (!decodeMatrixBatched(*inputA, aBatch, aBatchStride, aR, aC, lda, aCol) ||
        !decodeMatrixBatched(*inputB, bBatch, bBatchStride, bR, bC, ldb, bCol) ||
        !decodeMatrixBatched(*output, cBatch, cBatchStride, cR, cC, ldc, cCol))
        return 0;

    if ((aBatch != cBatch && aBatch != 1u) || (bBatch != cBatch && bBatch != 1u))
        return 0;
    const uint32_t effStrideA = (aBatch > 1u) ? aBatchStride : 0u;
    const uint32_t effStrideB = (bBatch > 1u) ? bBatchStride : 0u;
    const uint32_t effStrideC = (cBatch > 1u) ? cBatchStride : 0u;

    const uint32_t opARows = transA ? aC : aR;
    const uint32_t opACols = transA ? aR : aC;
    const uint32_t opBRows = transB ? bC : bR;
    const uint32_t opBCols = transB ? bR : bC;
    if (opACols != opBRows || opARows != cR || opBCols != cC)
        return 0;
    if (output->data == inputA->data || output->data == inputB->data)
        return 0;

    // Normalize logical op(A) * op(B) = C into row-major C_rm = op_rm(A_rm) * op_rm(B_rm).
    uint32_t rM = cR;
    uint32_t rN = cC;
    uint32_t rK = opACols;
    const void *rA = inputA->data;
    const void *rB = inputB->data;
    uint32_t rLda = lda;
    uint32_t rLdb = ldb;
    uint32_t rLdc = ldc;
    uint32_t rStrideA = effStrideA;
    uint32_t rStrideB = effStrideB;
    bool effTransA = transA ^ aCol;
    bool effTransB = transB ^ bCol;

    if (cCol) {
        std::swap(rM, rN);
        std::swap(rA, rB);
        std::swap(rLda, rLdb);
        std::swap(rStrideA, rStrideB);
        const bool oldTA = effTransA;
        effTransA = !effTransB;
        effTransB = !oldTA;
    }

    const uint32_t flags = (effTransA ? SWITCH_AMX_GEMM_TRANS_A : 0u) | (effTransB ? SWITCH_AMX_GEMM_TRANS_B : 0u);
    const bool useGpu = gemmBatchedWorkMeetsGpu(cBatch, rM, rN, rK);

    if (isAllF32) {
        if (alpha == 0.0f || !useGpu)
            return 0;
        if (switch_amx_metal_sgemm_batched(cBatch, rM, rN, rK, alpha, static_cast<const float *>(rA), rLda, rStrideA,
                                           static_cast<const float *>(rB), rLdb, rStrideB, 0.0f,
                                           static_cast<float *>(output->data), rLdc, effStrideC, nullptr, flags)) {
            if (ret_out)
                *ret_out = 0;
            return 1;
        }
        switch_amx_metal_record_cpu_fallback();
        return 0;
    }

    if (alpha == 0.0f) {
        const size_t elemBytes = isAllF16 ? sizeof(uint16_t) : sizeof(float);
        auto *outBytes = static_cast<uint8_t *>(output->data);
        for (uint32_t b = 0; b < cBatch; ++b)
            zeroMatrixRows(outBytes + static_cast<size_t>(b) * effStrideC * elemBytes, rM, rN, rLdc, elemBytes);
        if (ret_out)
            *ret_out = 0;
        return 1;
    }

    if (isAllF16) {
        if (useGpu &&
            switch_amx_metal_hgemm_batched(cBatch, rM, rN, rK, alpha, static_cast<const uint16_t *>(rA), rLda, rStrideA,
                                           static_cast<const uint16_t *>(rB), rLdb, rStrideB, 0.0f,
                                           static_cast<uint16_t *>(output->data), rLdc, effStrideC, nullptr, flags)) {
            if (ret_out)
                *ret_out = 0;
            return 1;
        }
        // Always handle FP16 in pure ARMv8.0 NEON FP32 when GPU is bypassed/unavailable to avoid libBNNS FP16 traps.
        switch_amx_metal_record_cpu_fallback();
        const auto *aPtr = static_cast<const uint16_t *>(rA);
        const auto *bPtr = static_cast<const uint16_t *>(rB);
        auto *cPtr = static_cast<uint16_t *>(output->data);
        for (uint32_t b = 0; b < cBatch; ++b) {
            switch_amx_neon_hgemm(rM, rN, rK, alpha, aPtr + static_cast<size_t>(b) * rStrideA, rLda,
                                  bPtr + static_cast<size_t>(b) * rStrideB, rLdb, 0.0f,
                                  cPtr + static_cast<size_t>(b) * effStrideC, rLdc, nullptr, flags);
        }
        if (ret_out)
            *ret_out = 0;
        return 1;
    }

    if (useGpu &&
        switch_amx_metal_hgemm_f32out_batched(cBatch, rM, rN, rK, alpha, static_cast<const uint16_t *>(rA), rLda,
                                              rStrideA, static_cast<const uint16_t *>(rB), rLdb, rStrideB, 0.0f,
                                              static_cast<float *>(output->data), rLdc, effStrideC, nullptr, flags)) {
        if (ret_out)
            *ret_out = 0;
        return 1;
    }
    switch_amx_metal_record_cpu_fallback();
    const auto *aPtr = static_cast<const uint16_t *>(rA);
    const auto *bPtr = static_cast<const uint16_t *>(rB);
    auto *cPtr = static_cast<float *>(output->data);
    for (uint32_t b = 0; b < cBatch; ++b) {
        switch_amx_neon_hgemm_f32out(rM, rN, rK, alpha, aPtr + static_cast<size_t>(b) * rStrideA, rLda,
                                     bPtr + static_cast<size_t>(b) * rStrideB, rLdb, 0.0f,
                                     cPtr + static_cast<size_t>(b) * effStrideC, rLdc, nullptr, flags);
    }
    if (ret_out)
        *ret_out = 0;
    return 1;
}

SWITCH_AMX_EXPORT int switch_amx_bnns_fc(const SwitchBnnsFCParams *layer_params, const void *filter_params,
                                         int *ret_out)
{
    (void)filter_params;
    if (!layer_params)
        return 0;
    const SwitchBnnsNDArray &inDesc = layer_params->i_desc;
    const SwitchBnnsNDArray &wDesc = layer_params->w_desc;
    const SwitchBnnsNDArray &outDesc = layer_params->o_desc;
    const SwitchBnnsNDArray &biasDesc = layer_params->bias;

    if (!inDesc.data || !wDesc.data || !outDesc.data)
        return 0;
    uint32_t actFlag = 0u;
    if (!encodeActivationFlag(layer_params->activation.function, actFlag))
        return 0;

    const bool isAllF32 =
        (inDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT32 && wDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT32 &&
         outDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT32);
    const bool isAllF16 =
        (inDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT16 && wDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT16 &&
         outDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT16);
    const bool isF16ToF32 =
        (inDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT16 && wDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT16 &&
         outDesc.data_type == SWITCH_BNNS_DTYPE_FLOAT32);
    if (!isAllF32 && !isAllF16 && !isF16ToF32)
        return 0;

    const bool hasBias = (biasDesc.data != nullptr);
    if (hasBias) {
        if (biasDesc.data_type != outDesc.data_type || biasDesc.layout != SWITCH_BNNS_LAYOUT_VECTOR ||
            biasDesc.flags != 0 || biasDesc.table_data != nullptr)
            return 0;
        if (biasDesc.stride[0] != 0 && biasDesc.stride[0] != 1)
            return 0;
    }

    uint32_t batch = 1, inSize = 0, inLd = 0;
    if (inDesc.layout == SWITCH_BNNS_LAYOUT_VECTOR) {
        if (inDesc.flags != 0 || inDesc.table_data != nullptr || (inDesc.stride[0] != 0 && inDesc.stride[0] != 1) ||
            inDesc.size[0] == 0 || inDesc.size[0] > UINT32_MAX)
            return 0;
        inSize = static_cast<uint32_t>(inDesc.size[0]);
        inLd = inSize;
    } else {
        bool inCol = false;
        if (!decodeMatrix2D(inDesc, batch, inSize, inLd, inCol) || inCol)
            return 0;
    }

    uint32_t outBatch = 1, outSize = 0, outLd = 0;
    if (outDesc.layout == SWITCH_BNNS_LAYOUT_VECTOR) {
        if (outDesc.flags != 0 || outDesc.table_data != nullptr || (outDesc.stride[0] != 0 && outDesc.stride[0] != 1) ||
            outDesc.size[0] == 0 || outDesc.size[0] > UINT32_MAX)
            return 0;
        outSize = static_cast<uint32_t>(outDesc.size[0]);
        outLd = outSize;
    } else {
        bool outCol = false;
        if (!decodeMatrix2D(outDesc, outBatch, outSize, outLd, outCol) || outCol)
            return 0;
    }
    if (batch != outBatch)
        return 0;

    uint32_t wRows = 0, wCols = 0, wLd = 0;
    bool wCol = false;
    if (!decodeMatrix2D(wDesc, wRows, wCols, wLd, wCol))
        return 0;
    if (wRows != outSize || wCols != inSize)
        return 0;
    if (hasBias && biasDesc.size[0] != outSize)
        return 0;
    if (outDesc.data == inDesc.data || outDesc.data == wDesc.data)
        return 0;

    // Row-major W(o, i) at i + o * wLd uses transB = true; column-major W(o, i) at o + i * wLd uses transB = false.
    uint32_t flags = (wCol ? 0u : SWITCH_AMX_GEMM_TRANS_B) | actFlag;
    if (hasBias)
        flags |= SWITCH_AMX_GEMM_HAS_BIAS;

    const bool useGpu = gemmWorkMeetsGpu(batch, outSize, inSize);
    if (isAllF32) {
        if (!useGpu)
            return 0;
        if (switch_amx_metal_sgemm(batch, outSize, inSize, 1.0f, static_cast<const float *>(inDesc.data), inLd,
                                   static_cast<const float *>(wDesc.data), wLd, 0.0f,
                                   static_cast<float *>(outDesc.data), outLd,
                                   hasBias ? static_cast<const float *>(biasDesc.data) : nullptr, flags)) {
            if (ret_out)
                *ret_out = 0;
            return 1;
        }
        switch_amx_metal_record_cpu_fallback();
        return 0;
    }

    if (isAllF16) {
        if (useGpu && switch_amx_metal_hgemm(batch, outSize, inSize, 1.0f, static_cast<const uint16_t *>(inDesc.data),
                                             inLd, static_cast<const uint16_t *>(wDesc.data), wLd, 0.0f,
                                             static_cast<uint16_t *>(outDesc.data), outLd,
                                             hasBias ? static_cast<const uint16_t *>(biasDesc.data) : nullptr, flags)) {
            if (ret_out)
                *ret_out = 0;
            return 1;
        }
        switch_amx_metal_record_cpu_fallback();
        switch_amx_neon_hgemm(batch, outSize, inSize, 1.0f, static_cast<const uint16_t *>(inDesc.data), inLd,
                              static_cast<const uint16_t *>(wDesc.data), wLd, 0.0f,
                              static_cast<uint16_t *>(outDesc.data), outLd,
                              hasBias ? static_cast<const uint16_t *>(biasDesc.data) : nullptr, flags);
        if (ret_out)
            *ret_out = 0;
        return 1;
    }

    if (useGpu && switch_amx_metal_hgemm_f32out(
                      batch, outSize, inSize, 1.0f, static_cast<const uint16_t *>(inDesc.data), inLd,
                      static_cast<const uint16_t *>(wDesc.data), wLd, 0.0f, static_cast<float *>(outDesc.data), outLd,
                      hasBias ? static_cast<const float *>(biasDesc.data) : nullptr, flags)) {
        if (ret_out)
            *ret_out = 0;
        return 1;
    }
    switch_amx_metal_record_cpu_fallback();
    switch_amx_neon_hgemm_f32out(batch, outSize, inSize, 1.0f, static_cast<const uint16_t *>(inDesc.data), inLd,
                                 static_cast<const uint16_t *>(wDesc.data), wLd, 0.0f,
                                 static_cast<float *>(outDesc.data), outLd,
                                 hasBias ? static_cast<const float *>(biasDesc.data) : nullptr, flags);
    if (ret_out)
        *ret_out = 0;
    return 1;
}

SWITCH_AMX_EXPORT int switch_amx_vimage_box_argb8888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                                     void *tempBuffer, size_t offX, size_t offY, uint32_t kh,
                                                     uint32_t kw, const uint8_t *bg, uint32_t flags, ptrdiff_t *err_out)
{
    (void)tempBuffer;
    return dispatchBlur(0u, src, dest, offX, offY, kh, kw, bg, flags, err_out);
}

SWITCH_AMX_EXPORT int switch_amx_vimage_tent_argb8888(const SwitchVImageBuffer *src, const SwitchVImageBuffer *dest,
                                                      void *tempBuffer, size_t offX, size_t offY, uint32_t kh,
                                                      uint32_t kw, const uint8_t *bg, uint32_t flags,
                                                      ptrdiff_t *err_out)
{
    (void)tempBuffer;
    return dispatchBlur(1u, src, dest, offX, offY, kh, kw, bg, flags, err_out);
}

}  // extern "C"
