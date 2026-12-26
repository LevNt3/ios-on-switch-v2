// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

struct SwitchGemmParams {
    uint M;
    uint N;
    uint K;
    uint lda;
    uint ldb;
    uint ldc;
    float alpha;
    float beta;
    uint flags;
    uint strideA;
    uint strideB;
    uint strideC;
};

struct SwitchBlurParams {
    uint src_w;
    uint src_h;
    uint src_stride;
    uint dst_w;
    uint dst_h;
    uint dst_stride;
    uint off_x;
    uint off_y;
    uint kw;
    uint kh;
    uint y_min;
    uint inter_h;
    uint mode;
    uint edge_mode;
    uint flags;
    uint bg_pixel;
};

constant uint kGemmTransA = 1u;
constant uint kGemmTransB = 2u;
constant uint kGemmHasBias = 4u;
constant uint kGemmRelu = 8u;
constant uint kGemmActMask = 0xF0u;
constant uint kGemmActSigmoid = 1u << 4;
constant uint kGemmActTanh = 2u << 4;
constant uint kGemmActSilu = 3u << 4;
constant uint kGemmActRelu6 = 4u << 4;
constant uint kGemmActHardSwish = 5u << 4;
constant uint kGemmActGeluApproxSigmoid = 6u << 4;

static inline float safe_sigmoid(float x)
{
    if (x >= 0.0f) {
        return 1.0f / (1.0f + exp(-x));
    }
    const float e = exp(x);
    return e / (1.0f + e);
}

static inline float safe_tanh(float x)
{
    const float a = fabs(x);
    if (a >= 10.0f)
        return x < 0.0f ? -1.0f : 1.0f;
    if (a < 1e-3f)
        return x * (1.0f - (1.0f / 3.0f) * x * x);
    const float e = exp(-2.0f * a);
    const float t = (1.0f - e) / (1.0f + e);
    return x < 0.0f ? -t : t;
}

static inline float apply_gemm_activation(float v, uint flags)
{
    const uint act = flags & kGemmActMask;
    if (act == 0u)
        return (flags & kGemmRelu) != 0u ? max(v, 0.0f) : v;
    if (act == kGemmActSigmoid)
        return safe_sigmoid(v);
    if (act == kGemmActTanh)
        return safe_tanh(v);
    if (act == kGemmActSilu)
        return v * safe_sigmoid(v);
    if (act == kGemmActRelu6)
        return clamp(v, 0.0f, 6.0f);
    if (act == kGemmActHardSwish)
        return v * (clamp(v + 3.0f, 0.0f, 6.0f) * (1.0f / 6.0f));
    if (act == kGemmActGeluApproxSigmoid)
        return v * safe_sigmoid(1.702f * v);
    return v;
}

constant uint kEdgeExtend = 0u;
constant uint kEdgeTruncate = 2u;
constant uint kBlurLeaveAlpha = 1u;

static inline float4 unpack_argb8888(uint px)
{
    return float4(float(px & 0xFFu), float((px >> 8u) & 0xFFu), float((px >> 16u) & 0xFFu),
                  float((px >> 24u) & 0xFFu));
}

static inline uint pack_argb8888(float4 v)
{
    uint4 c = uint4(clamp(floor(v + 0.5f), 0.0f, 255.0f));
    return (c.x & 0xFFu) | ((c.y & 0xFFu) << 8u) | ((c.z & 0xFFu) << 16u) | ((c.w & 0xFFu) << 24u);
}

// 16x16 threadgroup computing a 32x32 output tile with padded shared tiles to avoid Maxwell bank conflicts.
template <typename TInA, typename TInB, typename TOut, typename TBias>
static inline void gemm_tiled_impl(const device TInA *A, const device TInB *B, device TOut *C,
                                   constant SwitchGemmParams &p, const device TBias *bias,
                                   threadgroup float As[32][17], threadgroup float Bs[16][33], uint3 gid, uint3 lid)
{
    const uint batch = gid.z;
    A += batch * p.strideA;
    B += batch * p.strideB;
    C += batch * p.strideC;

    const uint tx = lid.x;
    const uint ty = lid.y;
    const uint r0 = gid.y * 32u + ty;
    const uint r1 = r0 + 16u;
    const uint c0 = gid.x * 32u + tx;
    const uint c1 = c0 + 16u;
    const bool transA = (p.flags & kGemmTransA) != 0u;
    const bool transB = (p.flags & kGemmTransB) != 0u;

    float acc00 = 0.0f;
    float acc01 = 0.0f;
    float acc10 = 0.0f;
    float acc11 = 0.0f;

    for (uint kb = 0u; kb < p.K; kb += 16u) {
        const uint ka = kb + tx;
        const uint kb_row = kb + ty;

        As[ty][tx] = (r0 < p.M && ka < p.K) ? float(A[transA ? (ka * p.lda + r0) : (r0 * p.lda + ka)]) : 0.0f;
        As[ty + 16u][tx] = (r1 < p.M && ka < p.K) ? float(A[transA ? (ka * p.lda + r1) : (r1 * p.lda + ka)]) : 0.0f;

        Bs[ty][tx] =
            (kb_row < p.K && c0 < p.N) ? float(B[transB ? (c0 * p.ldb + kb_row) : (kb_row * p.ldb + c0)]) : 0.0f;
        Bs[ty][tx + 16u] =
            (kb_row < p.K && c1 < p.N) ? float(B[transB ? (c1 * p.ldb + kb_row) : (kb_row * p.ldb + c1)]) : 0.0f;

        threadgroup_barrier(mem_flags::mem_threadgroup);

        for (uint k = 0u; k < 16u; ++k) {
            const float av0 = As[ty][k];
            const float av1 = As[ty + 16u][k];
            const float bv0 = Bs[k][tx];
            const float bv1 = Bs[k][tx + 16u];
            acc00 = fma(av0, bv0, acc00);
            acc01 = fma(av0, bv1, acc01);
            acc10 = fma(av1, bv0, acc10);
            acc11 = fma(av1, bv1, acc11);
        }

        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    const bool useBeta = (p.beta != 0.0f);
    const bool hasBias = (p.flags & kGemmHasBias) != 0u;

    const uint rows[2] = {r0, r1};
    const uint cols[2] = {c0, c1};
    const float accs[4] = {acc00, acc01, acc10, acc11};
    for (uint ri = 0u; ri < 2u; ++ri) {
        if (rows[ri] >= p.M)
            continue;
        for (uint ci = 0u; ci < 2u; ++ci) {
            if (cols[ci] >= p.N)
                continue;
            const uint idx = rows[ri] * p.ldc + cols[ci];
            float v = p.alpha * accs[ri * 2u + ci];
            if (useBeta)
                v = fma(p.beta, float(C[idx]), v);
            if (hasBias)
                v += float(bias[cols[ci]]);
            v = apply_gemm_activation(v, p.flags);
            C[idx] = TOut(v);
        }
    }
}

kernel void switch_sgemm_tiled(const device float *A [[buffer(0)]],
                               const device float *B [[buffer(1)]],
                               device float *C [[buffer(2)]],
                               constant SwitchGemmParams &p [[buffer(3)]],
                               const device float *bias [[buffer(4)]],
                               uint3 gid [[threadgroup_position_in_grid]],
                               uint3 lid [[thread_position_in_threadgroup]])
{
    threadgroup float As[32][17];
    threadgroup float Bs[16][33];
    gemm_tiled_impl(A, B, C, p, bias, As, Bs, gid, lid);
}

kernel void switch_hgemm_tiled(const device half *A [[buffer(0)]],
                               const device half *B [[buffer(1)]],
                               device half *C [[buffer(2)]],
                               constant SwitchGemmParams &p [[buffer(3)]],
                               const device half *bias [[buffer(4)]],
                               uint3 gid [[threadgroup_position_in_grid]],
                               uint3 lid [[thread_position_in_threadgroup]])
{
    threadgroup float As[32][17];
    threadgroup float Bs[16][33];
    gemm_tiled_impl(A, B, C, p, bias, As, Bs, gid, lid);
}

kernel void switch_hgemm_f32out_tiled(const device half *A [[buffer(0)]],
                                      const device half *B [[buffer(1)]],
                                      device float *C [[buffer(2)]],
                                      constant SwitchGemmParams &p [[buffer(3)]],
                                      const device float *bias [[buffer(4)]],
                                      uint3 gid [[threadgroup_position_in_grid]],
                                      uint3 lid [[thread_position_in_threadgroup]])
{
    threadgroup float As[32][17];
    threadgroup float Bs[16][33];
    gemm_tiled_impl(A, B, C, p, bias, As, Bs, gid, lid);
}

// Pass 1 (horizontal): 128x1 threadgroup with chunked shared-memory tile supporting arbitrary odd kernel widths.
kernel void switch_blur_h_argb8888(const device uint *src [[buffer(0)]],
                                   device float4 *inter [[buffer(1)]],
                                   constant SwitchBlurParams &p [[buffer(2)]],
                                   uint2 gid [[threadgroup_position_in_grid]],
                                   uint2 lid [[thread_position_in_threadgroup]])
{
    threadgroup uint tile[128];

    const uint tx = lid.x;
    const uint inter_y = gid.y;
    if (inter_y >= p.inter_h)
        return;

    const uint src_y = p.y_min + inter_y;
    const int rx = int(p.kw >> 1u);
    const int base_dx = int(gid.x * 128u);
    const int dx = base_dx + int(tx);
    const int cx = dx + int(p.off_x);
    const int src_w = int(p.src_w);
    const uint row_off = src_y * p.src_stride;

    const int group_lo = base_dx + int(p.off_x) - rx;
    const int group_hi = base_dx + 127 + int(p.off_x) + rx;

    float4 sum = float4(0.0f);
    float wsum = 0.0f;

    for (int chunk = group_lo; chunk <= group_hi; chunk += 128) {
        const int sx = chunk + int(tx);
        uint px = p.bg_pixel;
        if (sx >= 0 && sx < src_w) {
            px = src[row_off + uint(sx)];
        } else if (p.edge_mode == kEdgeExtend) {
            const int clamped = clamp(sx, 0, src_w - 1);
            px = src[row_off + uint(clamped)];
        }
        tile[tx] = px;

        threadgroup_barrier(mem_flags::mem_threadgroup);

        if (dx < int(p.dst_w)) {
            const int win_lo = max(cx - rx, chunk);
            const int win_hi = min(cx + rx, chunk + 127);
            for (int x = win_lo; x <= win_hi; ++x) {
                if (p.edge_mode == kEdgeTruncate && (x < 0 || x >= src_w))
                    continue;
                const float w = (p.mode == 0u) ? 1.0f : float((rx + 1) - abs(x - cx));
                sum += unpack_argb8888(tile[x - chunk]) * w;
                wsum += w;
            }
        }

        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (dx < int(p.dst_w)) {
        const float inv = (wsum > 0.0f) ? (1.0f / wsum) : 0.0f;
        inter[inter_y * p.dst_w + uint(dx)] = sum * inv;
    }
}

// Pass 2 (vertical): 16x16 threadgroup with coalesced row loads into 16x16 shared-memory strips.
kernel void switch_blur_v_argb8888(const device float4 *inter [[buffer(0)]],
                                   const device uint *src [[buffer(1)]],
                                   device uint *dst [[buffer(2)]],
                                   constant SwitchBlurParams &p [[buffer(3)]],
                                   uint2 gid [[threadgroup_position_in_grid]],
                                   uint2 lid [[thread_position_in_threadgroup]])
{
    threadgroup float4 tile[16][16];

    const uint tx = lid.x;
    const uint ty = lid.y;
    const uint dx = gid.x * 16u + tx;
    const int base_dy = int(gid.y * 16u);
    const int dy = base_dy + int(ty);
    const int ry = int(p.kh >> 1u);
    const int cy = dy + int(p.off_y);
    const int src_h = int(p.src_h);
    const int y_min = int(p.y_min);
    const float4 bg = unpack_argb8888(p.bg_pixel);

    const int group_lo = base_dy + int(p.off_y) - ry;
    const int group_hi = base_dy + 15 + int(p.off_y) + ry;

    float4 sum = float4(0.0f);
    float wsum = 0.0f;

    for (int chunk = group_lo; chunk <= group_hi; chunk += 16) {
        const int sy = chunk + int(ty);
        float4 val = bg;
        if (dx < p.dst_w) {
            if (sy >= 0 && sy < src_h) {
                val = inter[uint(sy - y_min) * p.dst_w + dx];
            } else if (p.edge_mode == kEdgeExtend) {
                const int clamped = clamp(sy, 0, src_h - 1);
                val = inter[uint(clamped - y_min) * p.dst_w + dx];
            }
        }
        tile[ty][tx] = val;

        threadgroup_barrier(mem_flags::mem_threadgroup);

        if (dx < p.dst_w && dy < int(p.dst_h)) {
            const int win_lo = max(cy - ry, chunk);
            const int win_hi = min(cy + ry, chunk + 15);
            for (int y = win_lo; y <= win_hi; ++y) {
                if (p.edge_mode == kEdgeTruncate && (y < 0 || y >= src_h))
                    continue;
                const float w = (p.mode == 0u) ? 1.0f : float((ry + 1) - abs(y - cy));
                sum += tile[y - chunk][tx] * w;
                wsum += w;
            }
        }

        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (dx < p.dst_w && dy < int(p.dst_h)) {
        const float inv = (wsum > 0.0f) ? (1.0f / wsum) : 0.0f;
        uint out_px = pack_argb8888(sum * inv);
        if ((p.flags & kBlurLeaveAlpha) != 0u) {
            const uint orig = src[(uint(dy) + p.off_y) * p.src_stride + (dx + p.off_x)];
            out_px = (out_px & 0xFFFFFF00u) | (orig & 0x000000FFu);
        }
        dst[uint(dy) * p.dst_stride + dx] = out_px;
    }
}
