// SPDX-License-Identifier: MIT
#include "switch_amx_neon.h"

#include "switch_amx_abi.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {

inline float safeSigmoid(float x)
{
    if (x >= 0.0f)
        return 1.0f / (1.0f + std::exp(-x));
    const float e = std::exp(x);
    return e / (1.0f + e);
}

inline float safeTanh(float x)
{
    const float a = std::fabs(x);
    if (a >= 10.0f)
        return x < 0.0f ? -1.0f : 1.0f;
    if (a < 1e-3f)
        return x * (1.0f - (1.0f / 3.0f) * x * x);
    const float e = std::exp(-2.0f * a);
    const float t = (1.0f - e) / (1.0f + e);
    return x < 0.0f ? -t : t;
}

inline float applyEpilogue(float acc, float alpha, float beta, float oldC, float biasVal, uint32_t flags)
{
    float v = alpha * acc;
    if (beta != 0.0f)
        v = std::fma(beta, oldC, v);
    if ((flags & SWITCH_AMX_GEMM_HAS_BIAS) != 0u)
        v += biasVal;
    const uint32_t act = flags & SWITCH_AMX_GEMM_ACT_MASK;
    if (act == 0u) {
        if ((flags & SWITCH_AMX_GEMM_RELU) != 0u && v < 0.0f)
            v = 0.0f;
        return v;
    }
    switch (act) {
    case SWITCH_AMX_GEMM_ACT_SIGMOID:
        return safeSigmoid(v);
    case SWITCH_AMX_GEMM_ACT_TANH:
        return safeTanh(v);
    case SWITCH_AMX_GEMM_ACT_SILU:
        return v * safeSigmoid(v);
    case SWITCH_AMX_GEMM_ACT_RELU6:
        return std::clamp(v, 0.0f, 6.0f);
    case SWITCH_AMX_GEMM_ACT_HARD_SWISH:
        return v * (std::clamp(v + 3.0f, 0.0f, 6.0f) * (1.0f / 6.0f));
    case SWITCH_AMX_GEMM_ACT_GELU_APPROX_SIGMOID:
        return v * safeSigmoid(1.702f * v);
    default:
        return v;
    }
}

#if defined(__aarch64__)
// FCVTL is mandatory ARMv8.0 (not ARMv8.2 FP16 arithmetic).
inline float32x4_t loadF16x4(const uint16_t *p)
{
    return vcvt_f32_f16(vreinterpret_f16_u16(vld1_u16(p)));
}
#endif

inline void convertF16RowToF32(const uint16_t *src, float *dst, uint32_t count)
{
    uint32_t i = 0;
#if defined(__aarch64__)
    for (; i + 4u <= count; i += 4u)
        vst1q_f32(dst + i, loadF16x4(src + i));
#endif
    for (; i < count; ++i)
        dst[i] = switch_amx_f16_to_f32(src[i]);
}

inline void sgemmBlock4x4Accum(uint32_t K, const float *a0, const float *a1, const float *a2, const float *a3,
                               const float *bBase, uint32_t ldb, float *c0Out, float *c1Out, float *c2Out, float *c3Out)
{
#if defined(__aarch64__)
    float32x4_t c0 = vld1q_f32(c0Out);
    float32x4_t c1 = vld1q_f32(c1Out);
    float32x4_t c2 = vld1q_f32(c2Out);
    float32x4_t c3 = vld1q_f32(c3Out);
    for (uint32_t k = 0; k < K; ++k) {
        const float32x4_t bv = vld1q_f32(bBase + static_cast<size_t>(k) * ldb);
        c0 = vfmaq_n_f32(c0, bv, a0[k]);
        c1 = vfmaq_n_f32(c1, bv, a1[k]);
        c2 = vfmaq_n_f32(c2, bv, a2[k]);
        c3 = vfmaq_n_f32(c3, bv, a3[k]);
    }
    vst1q_f32(c0Out, c0);
    vst1q_f32(c1Out, c1);
    vst1q_f32(c2Out, c2);
    vst1q_f32(c3Out, c3);
#else
    for (uint32_t k = 0; k < K; ++k) {
        const float *br = bBase + static_cast<size_t>(k) * ldb;
        for (int c = 0; c < 4; ++c) {
            c0Out[c] = std::fma(a0[k], br[c], c0Out[c]);
            c1Out[c] = std::fma(a1[k], br[c], c1Out[c]);
            c2Out[c] = std::fma(a2[k], br[c], c2Out[c]);
            c3Out[c] = std::fma(a3[k], br[c], c3Out[c]);
        }
    }
#endif
}

inline void sgemmBlock1x4Accum(uint32_t K, const float *a0, const float *bBase, uint32_t ldb, float *c0Out)
{
#if defined(__aarch64__)
    float32x4_t c0 = vld1q_f32(c0Out);
    for (uint32_t k = 0; k < K; ++k)
        c0 = vfmaq_n_f32(c0, vld1q_f32(bBase + static_cast<size_t>(k) * ldb), a0[k]);
    vst1q_f32(c0Out, c0);
#else
    for (uint32_t k = 0; k < K; ++k) {
        const float *br = bBase + static_cast<size_t>(k) * ldb;
        for (int c = 0; c < 4; ++c)
            c0Out[c] = std::fma(a0[k], br[c], c0Out[c]);
    }
#endif
}

inline void sgemmBlock4x4(uint32_t K, const float *a0, const float *a1, const float *a2, const float *a3,
                          const float *bBase, uint32_t ldb, float out[4][4])
{
    std::memset(out, 0, sizeof(float) * 16u);
    sgemmBlock4x4Accum(K, a0, a1, a2, a3, bBase, ldb, out[0], out[1], out[2], out[3]);
}

inline float readScalarElem(const float *p)
{
    return *p;
}

inline float readScalarElem(const uint16_t *p)
{
    return switch_amx_f16_to_f32(*p);
}

inline void writeScalarElem(float *p, float v)
{
    *p = v;
}

inline void writeScalarElem(uint16_t *p, float v)
{
    *p = switch_amx_f32_to_f16(v);
}

template <typename TOut, typename TBias>
void hgemmImpl(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda, const uint16_t *B,
               uint32_t ldb, float beta, TOut *C, uint32_t ldc, const TBias *bias, uint32_t flags)
{
    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;
    const bool hasBias = (flags & SWITCH_AMX_GEMM_HAS_BIAS) != 0u && bias != nullptr;

    if (!transA && transB) {
        for (uint32_t i = 0; i < M; ++i) {
            const uint16_t *ar = A + static_cast<size_t>(i) * lda;
            TOut *cr = C + static_cast<size_t>(i) * ldc;
            uint32_t j = 0;
            for (; j + 4u <= N; j += 4u) {
                const uint16_t *b0 = B + static_cast<size_t>(j + 0u) * ldb;
                const uint16_t *b1 = B + static_cast<size_t>(j + 1u) * ldb;
                const uint16_t *b2 = B + static_cast<size_t>(j + 2u) * ldb;
                const uint16_t *b3 = B + static_cast<size_t>(j + 3u) * ldb;
                uint32_t k = 0;
#if defined(__aarch64__)
                float32x4_t acc0 = vdupq_n_f32(0.0f);
                float32x4_t acc1 = vdupq_n_f32(0.0f);
                float32x4_t acc2 = vdupq_n_f32(0.0f);
                float32x4_t acc3 = vdupq_n_f32(0.0f);
                for (; k + 4u <= K; k += 4u) {
                    const float32x4_t av = loadF16x4(ar + k);
                    acc0 = vfmaq_f32(acc0, av, loadF16x4(b0 + k));
                    acc1 = vfmaq_f32(acc1, av, loadF16x4(b1 + k));
                    acc2 = vfmaq_f32(acc2, av, loadF16x4(b2 + k));
                    acc3 = vfmaq_f32(acc3, av, loadF16x4(b3 + k));
                }
                float s0 = vaddvq_f32(acc0);
                float s1 = vaddvq_f32(acc1);
                float s2 = vaddvq_f32(acc2);
                float s3 = vaddvq_f32(acc3);
#else
                float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
#endif
                for (; k < K; ++k) {
                    const float av = switch_amx_f16_to_f32(ar[k]);
                    s0 = std::fma(av, switch_amx_f16_to_f32(b0[k]), s0);
                    s1 = std::fma(av, switch_amx_f16_to_f32(b1[k]), s1);
                    s2 = std::fma(av, switch_amx_f16_to_f32(b2[k]), s2);
                    s3 = std::fma(av, switch_amx_f16_to_f32(b3[k]), s3);
                }
                const float sums[4] = {s0, s1, s2, s3};
                for (uint32_t c = 0; c < 4u; ++c) {
                    const float oldC = (beta != 0.0f) ? readScalarElem(cr + j + c) : 0.0f;
                    const float bVal = hasBias ? readScalarElem(bias + j + c) : 0.0f;
                    writeScalarElem(cr + j + c, applyEpilogue(sums[c], alpha, beta, oldC, bVal, flags));
                }
            }
            for (; j < N; ++j) {
                const uint16_t *br = B + static_cast<size_t>(j) * ldb;
                uint32_t k = 0;
#if defined(__aarch64__)
                float32x4_t accv = vdupq_n_f32(0.0f);
                for (; k + 4u <= K; k += 4u)
                    accv = vfmaq_f32(accv, loadF16x4(ar + k), loadF16x4(br + k));
                float acc = vaddvq_f32(accv);
#else
                float acc = 0.0f;
#endif
                for (; k < K; ++k)
                    acc = std::fma(switch_amx_f16_to_f32(ar[k]), switch_amx_f16_to_f32(br[k]), acc);
                const float oldC = (beta != 0.0f) ? readScalarElem(cr + j) : 0.0f;
                const float bVal = hasBias ? readScalarElem(bias + j) : 0.0f;
                writeScalarElem(cr + j, applyEpilogue(acc, alpha, beta, oldC, bVal, flags));
            }
        }
        return;
    }

    constexpr uint32_t kTileM = 4u;
    constexpr uint32_t kTileN = 32u;
    constexpr uint32_t kTileK = 64u;
    alignas(16) float aTile[kTileM][kTileK];
    alignas(16) float bTile[kTileK][kTileN];
    alignas(16) float cTile[kTileM][kTileN];

    for (uint32_t i0 = 0; i0 < M; i0 += kTileM) {
        const uint32_t mBlk = std::min(kTileM, M - i0);
        for (uint32_t j0 = 0; j0 < N; j0 += kTileN) {
            const uint32_t nBlk = std::min(kTileN, N - j0);
            for (uint32_t r = 0; r < mBlk; ++r)
                std::memset(cTile[r], 0, static_cast<size_t>(nBlk) * sizeof(float));

            for (uint32_t k0 = 0; k0 < K; k0 += kTileK) {
                const uint32_t kBlk = std::min(kTileK, K - k0);
                for (uint32_t r = 0; r < mBlk; ++r) {
                    if (!transA) {
                        convertF16RowToF32(A + static_cast<size_t>(i0 + r) * lda + k0, aTile[r], kBlk);
                    } else {
                        for (uint32_t k = 0; k < kBlk; ++k)
                            aTile[r][k] = switch_amx_f16_to_f32(A[static_cast<size_t>(k0 + k) * lda + (i0 + r)]);
                    }
                }
                for (uint32_t k = 0; k < kBlk; ++k) {
                    if (!transB) {
                        convertF16RowToF32(B + static_cast<size_t>(k0 + k) * ldb + j0, bTile[k], nBlk);
                    } else {
                        for (uint32_t c = 0; c < nBlk; ++c)
                            bTile[k][c] = switch_amx_f16_to_f32(B[static_cast<size_t>(j0 + c) * ldb + (k0 + k)]);
                    }
                }

                uint32_t c = 0;
                if (mBlk == 4u) {
                    for (; c + 4u <= nBlk; c += 4u) {
                        sgemmBlock4x4Accum(kBlk, aTile[0], aTile[1], aTile[2], aTile[3], &bTile[0][c], kTileN,
                                           &cTile[0][c], &cTile[1][c], &cTile[2][c], &cTile[3][c]);
                    }
                } else {
                    for (; c + 4u <= nBlk; c += 4u) {
                        for (uint32_t r = 0; r < mBlk; ++r)
                            sgemmBlock1x4Accum(kBlk, aTile[r], &bTile[0][c], kTileN, &cTile[r][c]);
                    }
                }
                for (; c < nBlk; ++c) {
                    for (uint32_t r = 0; r < mBlk; ++r) {
                        float acc = cTile[r][c];
                        for (uint32_t k = 0; k < kBlk; ++k)
                            acc = std::fma(aTile[r][k], bTile[k][c], acc);
                        cTile[r][c] = acc;
                    }
                }
            }

            for (uint32_t r = 0; r < mBlk; ++r) {
                TOut *cr = C + static_cast<size_t>(i0 + r) * ldc + j0;
                for (uint32_t c = 0; c < nBlk; ++c) {
                    const float oldC = (beta != 0.0f) ? readScalarElem(cr + c) : 0.0f;
                    const float bVal = hasBias ? readScalarElem(bias + j0 + c) : 0.0f;
                    writeScalarElem(cr + c, applyEpilogue(cTile[r][c], alpha, beta, oldC, bVal, flags));
                }
            }
        }
    }
}

inline void unpackRgba(uint32_t px, float out[4])
{
    out[0] = static_cast<float>(px & 0xFFu);
    out[1] = static_cast<float>((px >> 8u) & 0xFFu);
    out[2] = static_cast<float>((px >> 16u) & 0xFFu);
    out[3] = static_cast<float>((px >> 24u) & 0xFFu);
}

inline uint32_t packRgba(const float v[4])
{
    uint32_t out = 0;
    for (int c = 0; c < 4; ++c) {
        float clamped = std::floor(v[c] + 0.5f);
        if (clamped < 0.0f)
            clamped = 0.0f;
        else if (clamped > 255.0f)
            clamped = 255.0f;
        out |= (static_cast<uint32_t>(clamped) & 0xFFu) << (c * 8);
    }
    return out;
}

}  // namespace

float switch_amx_f16_to_f32(uint16_t h)
{
#if defined(__aarch64__)
    // FCVTL is mandatory ARMv8.0 (not ARMv8.2 FP16 arithmetic).
    const float16x4_t hv = vreinterpret_f16_u16(vdup_n_u16(h));
    return vgetq_lane_f32(vcvt_f32_f16(hv), 0);
#else
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03FFu;
            bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
        }
    } else if (exp == 0x1Fu) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
#endif
}

uint16_t switch_amx_f32_to_f16(float f)
{
#if defined(__aarch64__)
    const float32x4_t fv = vdupq_n_f32(f);
    return vget_lane_u16(vreinterpret_u16_f16(vcvt_f16_f32(fv)), 0);
#else
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (((bits >> 23) & 0xFFu) == 0xFFu) {
        if (mant != 0)
            return static_cast<uint16_t>(sign | 0x7E00u | (mant >> 13));
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u);
    if (exp <= 0) {
        if (exp < -10)
            return static_cast<uint16_t>(sign);
        mant = (mant | 0x00800000u) >> (1 - exp);
        return static_cast<uint16_t>(sign | ((mant + 0x00001000u) >> 13));
    }
    const uint32_t rounded = mant + 0x00001000u;
    if (rounded & 0x00800000u)
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp + 1) << 10));
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (rounded >> 13));
#endif
}

void switch_amx_neon_sgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const float *A, uint32_t lda,
                           const float *B, uint32_t ldb, float beta, float *C, uint32_t ldc, const float *bias,
                           uint32_t flags)
{
    const bool transA = (flags & SWITCH_AMX_GEMM_TRANS_A) != 0u;
    const bool transB = (flags & SWITCH_AMX_GEMM_TRANS_B) != 0u;

    if (!transA && !transB) {
        uint32_t i = 0;
        for (; i + 4 <= M; i += 4) {
            const float *a0 = A + static_cast<size_t>(i + 0) * lda;
            const float *a1 = A + static_cast<size_t>(i + 1) * lda;
            const float *a2 = A + static_cast<size_t>(i + 2) * lda;
            const float *a3 = A + static_cast<size_t>(i + 3) * lda;
            uint32_t j = 0;
            for (; j + 4 <= N; j += 4) {
                float blk[4][4];
                sgemmBlock4x4(K, a0, a1, a2, a3, B + j, ldb, blk);
                for (uint32_t r = 0; r < 4; ++r) {
                    float *cr = C + static_cast<size_t>(i + r) * ldc + j;
                    for (uint32_t c = 0; c < 4; ++c) {
                        const float bVal = bias ? bias[j + c] : 0.0f;
                        const float oldC = (beta != 0.0f) ? cr[c] : 0.0f;
                        cr[c] = applyEpilogue(blk[r][c], alpha, beta, oldC, bVal, flags);
                    }
                }
            }
            for (; j < N; ++j) {
                for (uint32_t r = 0; r < 4; ++r) {
                    const float *ar = A + static_cast<size_t>(i + r) * lda;
                    float acc = 0.0f;
                    for (uint32_t k = 0; k < K; ++k)
                        acc = std::fma(ar[k], B[static_cast<size_t>(k) * ldb + j], acc);
                    float &dst = C[static_cast<size_t>(i + r) * ldc + j];
                    dst = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? dst : 0.0f, bias ? bias[j] : 0.0f, flags);
                }
            }
        }
        for (; i < M; ++i) {
            const float *ar = A + static_cast<size_t>(i) * lda;
            float *cr = C + static_cast<size_t>(i) * ldc;
            uint32_t j = 0;
            for (; j + 4u <= N; j += 4u) {
                float blk[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                sgemmBlock1x4Accum(K, ar, B + j, ldb, blk);
                for (uint32_t c = 0; c < 4u; ++c) {
                    const float bVal = bias ? bias[j + c] : 0.0f;
                    const float oldC = (beta != 0.0f) ? cr[j + c] : 0.0f;
                    cr[j + c] = applyEpilogue(blk[c], alpha, beta, oldC, bVal, flags);
                }
            }
            for (; j < N; ++j) {
                float acc = 0.0f;
                for (uint32_t k = 0; k < K; ++k)
                    acc = std::fma(ar[k], B[static_cast<size_t>(k) * ldb + j], acc);
                cr[j] = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? cr[j] : 0.0f, bias ? bias[j] : 0.0f, flags);
            }
        }
        return;
    }

    if (!transA && transB) {
        // Common BNNS fully-connected layout: B is stored transposed (N x K), so inner dot products are contiguous.
        for (uint32_t i = 0; i < M; ++i) {
            const float *ar = A + static_cast<size_t>(i) * lda;
            float *cr = C + static_cast<size_t>(i) * ldc;
            uint32_t j = 0;
            for (; j + 4u <= N; j += 4u) {
                const float *b0 = B + static_cast<size_t>(j + 0u) * ldb;
                const float *b1 = B + static_cast<size_t>(j + 1u) * ldb;
                const float *b2 = B + static_cast<size_t>(j + 2u) * ldb;
                const float *b3 = B + static_cast<size_t>(j + 3u) * ldb;
                uint32_t k = 0;
#if defined(__aarch64__)
                float32x4_t acc0 = vdupq_n_f32(0.0f);
                float32x4_t acc1 = vdupq_n_f32(0.0f);
                float32x4_t acc2 = vdupq_n_f32(0.0f);
                float32x4_t acc3 = vdupq_n_f32(0.0f);
                for (; k + 4u <= K; k += 4u) {
                    const float32x4_t av = vld1q_f32(ar + k);
                    acc0 = vfmaq_f32(acc0, av, vld1q_f32(b0 + k));
                    acc1 = vfmaq_f32(acc1, av, vld1q_f32(b1 + k));
                    acc2 = vfmaq_f32(acc2, av, vld1q_f32(b2 + k));
                    acc3 = vfmaq_f32(acc3, av, vld1q_f32(b3 + k));
                }
                float s0 = vaddvq_f32(acc0);
                float s1 = vaddvq_f32(acc1);
                float s2 = vaddvq_f32(acc2);
                float s3 = vaddvq_f32(acc3);
#else
                float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
#endif
                for (; k < K; ++k) {
                    const float av = ar[k];
                    s0 = std::fma(av, b0[k], s0);
                    s1 = std::fma(av, b1[k], s1);
                    s2 = std::fma(av, b2[k], s2);
                    s3 = std::fma(av, b3[k], s3);
                }
                const float sums[4] = {s0, s1, s2, s3};
                for (uint32_t c = 0; c < 4u; ++c) {
                    const float oldC = (beta != 0.0f) ? cr[j + c] : 0.0f;
                    const float bVal = bias ? bias[j + c] : 0.0f;
                    cr[j + c] = applyEpilogue(sums[c], alpha, beta, oldC, bVal, flags);
                }
            }
            for (; j < N; ++j) {
                const float *br = B + static_cast<size_t>(j) * ldb;
                uint32_t k = 0;
#if defined(__aarch64__)
                float32x4_t accv = vdupq_n_f32(0.0f);
                for (; k + 4u <= K; k += 4u)
                    accv = vfmaq_f32(accv, vld1q_f32(ar + k), vld1q_f32(br + k));
                float acc = vaddvq_f32(accv);
#else
                float acc = 0.0f;
#endif
                for (; k < K; ++k)
                    acc = std::fma(ar[k], br[k], acc);
                cr[j] = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? cr[j] : 0.0f, bias ? bias[j] : 0.0f, flags);
            }
        }
        return;
    }

    for (uint32_t i = 0; i < M; ++i) {
        for (uint32_t j = 0; j < N; ++j) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < K; ++k) {
                const float av = transA ? A[static_cast<size_t>(k) * lda + i] : A[static_cast<size_t>(i) * lda + k];
                const float bv = transB ? B[static_cast<size_t>(j) * ldb + k] : B[static_cast<size_t>(k) * ldb + j];
                acc = std::fma(av, bv, acc);
            }
            float &dst = C[static_cast<size_t>(i) * ldc + j];
            dst = applyEpilogue(acc, alpha, beta, (beta != 0.0f) ? dst : 0.0f, bias ? bias[j] : 0.0f, flags);
        }
    }
}

void switch_amx_neon_hgemm(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                           const uint16_t *B, uint32_t ldb, float beta, uint16_t *C, uint32_t ldc, const uint16_t *bias,
                           uint32_t flags)
{
    hgemmImpl(M, N, K, alpha, A, lda, B, ldb, beta, C, ldc, bias, flags);
}

void switch_amx_neon_hgemm_f32out(uint32_t M, uint32_t N, uint32_t K, float alpha, const uint16_t *A, uint32_t lda,
                                  const uint16_t *B, uint32_t ldb, float beta, float *C, uint32_t ldc,
                                  const float *bias, uint32_t flags)
{
    hgemmImpl(M, N, K, alpha, A, lda, B, ldb, beta, C, ldc, bias, flags);
}

bool switch_amx_cpu_blur_argb8888(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                                  uint32_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride, uint32_t off_x,
                                  uint32_t off_y, uint32_t kw, uint32_t kh, uint32_t mode, uint32_t edge_mode,
                                  uint32_t flags, uint32_t bg_pixel)
{
    if (!src || !dst || !src_w || !src_h || !dst_w || !dst_h || (kw & 1u) == 0u || (kh & 1u) == 0u)
        return false;

    const int rx = static_cast<int>(kw >> 1u);
    const int ry = static_cast<int>(kh >> 1u);
    const int y_min = std::max(0, static_cast<int>(off_y) - ry);
    const int y_max = std::min(static_cast<int>(src_h) - 1, static_cast<int>(off_y) + static_cast<int>(dst_h) - 1 + ry);
    if (y_max < y_min)
        return false;
    const uint32_t inter_h = static_cast<uint32_t>(y_max - y_min + 1);
    const size_t inter_elems = static_cast<size_t>(inter_h) * dst_w;
    if (inter_elems > (128ull << 20) / (4u * sizeof(float)))
        return false;

    std::vector<float> inter(inter_elems * 4u);
    float bg[4];
    unpackRgba(bg_pixel, bg);

    for (uint32_t iy = 0; iy < inter_h; ++iy) {
        const uint32_t sy = static_cast<uint32_t>(y_min) + iy;
        const uint32_t *srow = src + static_cast<size_t>(sy) * src_stride;
        float *irow = inter.data() + static_cast<size_t>(iy) * dst_w * 4u;
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const int cx = static_cast<int>(dx + off_x);
            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int kx = -rx; kx <= rx; ++kx) {
                const int sx = cx + kx;
                float px[4];
                if (sx >= 0 && sx < static_cast<int>(src_w)) {
                    unpackRgba(srow[sx], px);
                } else if (edge_mode == SWITCH_AMX_EDGE_EXTEND) {
                    const int clamped = std::clamp(sx, 0, static_cast<int>(src_w) - 1);
                    unpackRgba(srow[clamped], px);
                } else if (edge_mode == SWITCH_AMX_EDGE_BG_FILL) {
                    std::memcpy(px, bg, sizeof(px));
                } else {
                    continue;
                }
                const float w = (mode == 0u) ? 1.0f : static_cast<float>((rx + 1) - std::abs(kx));
                for (int c = 0; c < 4; ++c)
                    sum[c] += px[c] * w;
                wsum += w;
            }
            const float inv = (wsum > 0.0f) ? (1.0f / wsum) : 0.0f;
            for (int c = 0; c < 4; ++c)
                irow[dx * 4u + c] = sum[c] * inv;
        }
    }

    const bool leaveAlpha = (flags & SWITCH_VIMAGE_LEAVE_ALPHA) != 0u;
    for (uint32_t dy = 0; dy < dst_h; ++dy) {
        const int cy = static_cast<int>(dy + off_y);
        uint32_t *drow = dst + static_cast<size_t>(dy) * dst_stride;
        const uint32_t *srow = src + static_cast<size_t>(dy + off_y) * src_stride;
        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int ky = -ry; ky <= ry; ++ky) {
                const int sy = cy + ky;
                const float *vp = nullptr;
                if (sy >= 0 && sy < static_cast<int>(src_h)) {
                    vp = inter.data() + (static_cast<size_t>(sy - y_min) * dst_w + dx) * 4u;
                } else if (edge_mode == SWITCH_AMX_EDGE_EXTEND) {
                    const int clamped = std::clamp(sy, 0, static_cast<int>(src_h) - 1);
                    vp = inter.data() + (static_cast<size_t>(clamped - y_min) * dst_w + dx) * 4u;
                } else if (edge_mode == SWITCH_AMX_EDGE_BG_FILL) {
                    vp = bg;
                } else {
                    continue;
                }
                const float w = (mode == 0u) ? 1.0f : static_cast<float>((ry + 1) - std::abs(ky));
                for (int c = 0; c < 4; ++c)
                    sum[c] += vp[c] * w;
                wsum += w;
            }
            const float inv = (wsum > 0.0f) ? (1.0f / wsum) : 0.0f;
            float res[4] = {sum[0] * inv, sum[1] * inv, sum[2] * inv, sum[3] * inv};
            uint32_t out_px = packRgba(res);
            if (leaveAlpha) {
                const uint32_t orig = srow[dx + off_x];
                out_px = (out_px & 0xFFFFFF00u) | (orig & 0x000000FFu);
            }
            drow[dx] = out_px;
        }
    }
    return true;
}
