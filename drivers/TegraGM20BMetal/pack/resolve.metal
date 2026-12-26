// SPDX-License-Identifier: MIT
// raw GM20B path: a multisampled color attachment's resolve (MTLStoreActionMultisampleResolve), drawn one pixel a fragment over
// the pass's render area into the resolve texture, by Metal's measured rules (metal2vulkan bind/color_resolve.rs; RG11B10Float
// and four halves measured on an M1, harness/resolveoracle.mm):
//  - an 8-bit unorm channel: its codes summed with half the count, over the count;
//  - an 8-bit sRGB channel: its code, read through the format's UNORM twin, as a 12-bit linear value (resolve_srgb.h), those
//    averaged so and encoded by Metal's thresholds (srgbCodeOfLinear), written as the code through the target's UNORM twin;
//  - a half channel: the mean rounded to a half with a tie toward +infinity (halfMean);
//  - an RG11B10Float channel: that half mean rounded to the channel's float, ties to even.
//  - a wider or narrower unorm channel (8 to 16 bits, 10-bit colour and 2-bit alpha): its codes summed with half the count, over
//    the count, as 8-bit unorm (measured on an M4 Max, macOS 27.2.1);
//  - an 8-bit signed normalized channel: its codes summed with half the count, over the count rounded down: the mean rounded
//    half up, a negative one's too (an M4 Max at 2x and 4x, harness/resolvecodesoracle.mm; HW Test gpu.gm20b.resolve_codes);
//  - a 32-bit float channel: the samples summed in order and scaled by one over the count, every operand and result flushed
//    to a zero of its sign where it is subnormal (the M4 Max's, NaNs and infinities included);
//  - a 5- or 6-bit channel (B5G6R5Unorm, BGR5A1Unorm): two samples the floor of their mean, raised a code for the odd sums
//    kUp5 and kUp6 list (the M4 Max's for every pair; no simpler rule found fits it); four samples their sum plus one, over
//    four, which leaves 1.7% of 5-bit and 0.15% of 6-bit texels a code under the M4 Max's; a 1-bit alpha as unorm.
// A depth attachment's resolve writes its fragment's depth, MTLMultisampleDepthResolveFilter's sample 0, the samples' minimum or
// their maximum, as read: each the stored code of the target's format, written back unchanged. One function a target format
// and filter: the pack keys an own state by its function's name. The sample count comes in buffer 0, as the
// attachment's (the shader does not query the texture). Built without fast math (make_pack.py), so the sums keep their order and
// the bit tests their NaNs.
#include <metal_stdlib>
#include "resolve_srgb.h"
using namespace metal;

struct Out {
    float4 position [[position]];
};

vertex Out resolve_vert(uint vid [[vertex_id]])
{
    Out o;
    o.position = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0);
    return o;
}

typedef texture2d_ms<float, access::read> Samples;

// The same with the sample count built in, in floats: an 8-bit unorm sample reads as the float nearest code / 255, so
// rint(x * 255) is its code, the codes and half the count sum exactly, and dividing by a power of two and flooring is the
// integer quotient. With the count from a buffer the loop runs to eight guarded fetches and each conversion to an integer
// carries its range and NaN guards, the 642 instructions of resolve_*8_frag.
template <uint N> static float4 unorm8Of(Samples s, uint2 at)
{
    float4 sum = float4(N / 2);
    for (uint k = 0; k < N; k++)
        sum += rint(s.read(at, k) * 255.0);
    return floor(sum * (1.0 / N)) * as_type<float>(0x3b808081u);  // 1 / 255
}

static float4 unorm8(Samples s, uint n, uint2 at)
{
    if (n == 2)
        return unorm8Of<2>(s, at);
    if (n == 4)
        return unorm8Of<4>(s, at);
    uint4 sum = uint4(n >> 1);
    for (uint k = 0; k < n; k++)
        sum += uint4(s.read(at, k) * 255.0 + 0.5);
    return float4(sum / n) * as_type<float>(0x3b808081u);  // 1 / 255
}

// An 8-bit snorm sample reads as the float nearest code / 127, so rint(x * 127) is its code; the codes and half the count
// sum exactly, and the count is a power of two
template <uint C> static float4 snorm8(Samples s, uint n, uint2 at)
{
    const float inv127 = as_type<float>(0x3c010204u);  // 1 / 127
    if (n == 2) {
        const float4 sum = float4(1.0f) + rint(s.read(at, 0) * 127.0f) + rint(s.read(at, 1) * 127.0f);
        const float4 out = floor(sum * 0.5f) * inv127;
        return C == 1 ? float4(out.x, 0.0f, 0.0f, 1.0f) : C == 2 ? float4(out.xy, 0.0f, 1.0f) : out;
    }
    if (n == 4) {
        const float4 sum = float4(2.0f) + rint(s.read(at, 0) * 127.0f) + rint(s.read(at, 1) * 127.0f) +
                           rint(s.read(at, 2) * 127.0f) + rint(s.read(at, 3) * 127.0f);
        const float4 out = floor(sum * 0.25f) * inv127;
        return C == 1 ? float4(out.x, 0.0f, 0.0f, 1.0f) : C == 2 ? float4(out.xy, 0.0f, 1.0f) : out;
    }
    float4 sum = float4(n >> 1);
    for (uint k = 0; k < n; k++)
        sum += rint(s.read(at, k) * 127.0f);
    const float4 out = floor(sum / float(n)) * inv127;
    return C == 1 ? float4(out.x, 0.0f, 0.0f, 1.0f) : C == 2 ? float4(out.xy, 0.0f, 1.0f) : out;
}

// The tables are read by name, so m2v keeps them as the program's own constants
static float4 srgb8Encoded(uint4 mean)
{
    return float4(srgbCodeOfLinear(mean.x), srgbCodeOfLinear(mean.y), srgbCodeOfLinear(mean.z), mean.w) *
           as_type<float>(0x3b808081u);  // 1 / 255
}

// The same with the sample count built in, as unorm8Of: no guarded fetches past the count
template <uint N> static float4 srgb8Of(Samples s, uint2 at)
{
    uint4 sum = uint4(N / 2);
    for (uint k = 0; k < N; k++) {
        const uint4 code = uint4(rint(s.read(at, k) * 255.0));
        sum.x += kSrgbLinear[code.x];
        sum.y += kSrgbLinear[code.y];
        sum.z += kSrgbLinear[code.z];
        sum.w += code.w;
    }
    const uint4 mean = N == 2 ? (sum >> 1u) : N == 4 ? (sum >> 2u) : (sum / N);
    return srgb8Encoded(mean);
}

static float4 srgb8(Samples s, uint n, uint2 at)
{
    if (n == 2)
        return srgb8Of<2>(s, at);
    if (n == 4)
        return srgb8Of<4>(s, at);
    uint4 sum = uint4(n >> 1);
    for (uint k = 0; k < n; k++) {
        const uint4 code = uint4(s.read(at, k) * 255.0 + 0.5);
        sum.x += kSrgbLinear[code.x];
        sum.y += kSrgbLinear[code.y];
        sum.z += kSrgbLinear[code.z];
        sum.w += code.w;
    }
    return srgb8Encoded(sum / n);
}

// A half resolve: each sample's value (a NaN counts 0, an infinity 65536 of its sign) summed, times one over the count, rounded
// to the half grid with a tie toward +infinity as floor(x / u + 1/2) u, u the grid's step at x (each step exact); 65536 or more
// an infinity, a zero +0. Two samples sum exactly (Metal's rule). Four sum as Metal's adder comes nearest of the forms measured
// on an M1: each sample floored to a sixteenth of the half step at the largest one's exponent, which leaves about one random
// half texel in 26 a step off Metal's (resolveoracle), so that rule is not closed.
static float4 counted(float4 x)
{
    const uint4 bits = as_type<uint4>(x), m = bits & 0x7fffffffu;
    return as_type<float4>(
        select(select(bits, (bits & 0x80000000u) | 0x47800000u, m == 0x7f800000u), uint4(0), m > 0x7f800000u));
}

static float halfGrid(float x)
{
    const uint field = max((as_type<uint>(x) & 0x7fffffffu) >> 23, 127u - 14u) - 10u;
    const float units = floor(x * as_type<float>((254u - field) << 23) + 0.5);
    const uint rounded = as_type<uint>(units * as_type<float>(field << 23));
    const uint rm = rounded & 0x7fffffffu;
    return as_type<float>(rm == 0 ? 0u : rm >= 0x47800000u ? (rounded & 0x80000000u) | 0x7f800000u : rounded);
}

static uint4 magnitude(float4 x)
{
    return as_type<uint4>(x) & 0x7fffffffu;
}

template <uint C> static float4 halfMean(Samples s, uint n, uint2 at)
{
    const float4 a = counted(s.read(at, 0)), b = counted(s.read(at, 1));
    float4 x;
    if (n == 4) {
        const float4 c = counted(s.read(at, 2)), d = counted(s.read(at, 3));
        const uint4 top = max(max(magnitude(a), magnitude(b)), max(magnitude(c), magnitude(d)));
        const uint4 field = max(top >> 23, uint4(127u - 14u)) - 14u;
        const float4 g = as_type<float4>(field << 23), inv = as_type<float4>((254u - field) << 23);
        const float4 sum = floor(a * inv) * g + floor(b * inv) * g + floor(c * inv) * g + floor(d * inv) * g;
        x = sum * 0.25f;
    } else {
        x = (a + b) * (n == 2 ? 0.5f : (1.0f / float(n)));
    }
    if (C == 1)
        return float4(halfGrid(x.x), 0.0f, 0.0f, 1.0f);
    if (C == 2)
        return float4(halfGrid(x.x), halfGrid(x.y), 0.0f, 1.0f);
    if (C == 3)
        return float4(halfGrid(x.x), halfGrid(x.y), halfGrid(x.z), 1.0f);
    return float4(halfGrid(x.x), halfGrid(x.y), halfGrid(x.z), halfGrid(x.w));
}

// An unsigned float of `m` fraction bits and a five-bit exponent (RG11B10Float's channels) nearest a half, ties to even, as
// the exact float the target stores: Metal's resolve rounds the half mean so
static float smallFloat(float x, uint m)
{
    if (!(x > 0.0))
        return 0.0;
    const uint field = max(as_type<uint>(x) >> 23, 127u - 14u) - m;
    const float rounded = rint(x * as_type<float>((254u - field) << 23)) * as_type<float>(field << 23);
    return rounded >= 65536.0 ? INFINITY : rounded;
}

static float4 smallFloats(Samples s, uint n, uint2 at)
{
    const float4 h = halfMean<3>(s, n, at);
    return float4(smallFloat(h.x, 6), smallFloat(h.y, 6), smallFloat(h.z, 5), 1.0);
}

// A unorm channel of `max` (2^bits - 1) codes: its codes summed with half the count, over the count
template <uint C> static float4 unormOf(Samples s, uint n, uint2 at, float4 max)
{
    uint4 mean;
    if (n == 2) {
        const uint4 sum = uint4(1u) + uint4(rint(s.read(at, 0) * max)) + uint4(rint(s.read(at, 1) * max));
        mean = sum >> 1u;
    } else if (n == 4) {
        const uint4 sum = uint4(2u) + uint4(rint(s.read(at, 0) * max)) + uint4(rint(s.read(at, 1) * max)) +
                          uint4(rint(s.read(at, 2) * max)) + uint4(rint(s.read(at, 3) * max));
        mean = sum >> 2u;
    } else {
        uint4 sum = uint4(n >> 1);
        for (uint k = 0; k < n; k++)
            sum += uint4(rint(s.read(at, k) * max));
        mean = sum / n;
    }
    const float4 out = float4(mean) / max;
    return C == 1 ? float4(out.x, 0.0f, 0.0f, 1.0f) : C == 2 ? float4(out.xy, 0.0f, 1.0f) : out;
}

static float4 flushed(float4 x)
{
    const uint4 bits = as_type<uint4>(x);
    return as_type<float4>(select(bits, bits & 0x80000000u, (bits & 0x7f800000u) == 0u));
}

template <uint C> static float4 float32Mean(Samples s, uint n, uint2 at)
{
    float4 sum = flushed(s.read(at, 0));
    float scale;
    if (n == 2) {
        sum = flushed(sum + flushed(s.read(at, 1)));
        scale = 0.5f;
    } else if (n == 4) {
        sum = flushed(sum + flushed(s.read(at, 1)));
        sum = flushed(sum + flushed(s.read(at, 2)));
        sum = flushed(sum + flushed(s.read(at, 3)));
        scale = 0.25f;
    } else {
        for (uint k = 1; k < n; k++)
            sum = flushed(sum + flushed(s.read(at, k)));
        scale = 1.0f / float(n);
    }
    const float4 out = flushed(sum * scale);
    return C == 1 ? float4(out.x, 0.0f, 0.0f, 1.0f) : C == 2 ? float4(out.xy, 0.0f, 1.0f) : out;
}

// Bit a x 32 + b: two 5-bit codes a and b of an odd sum resolve to the code above the floor of their mean; bit a x 64 + b
// of kUp6 the same for 6-bit codes
constant uint kUp5[32] = {0xaa00a088u, 0x00000000u, 0x00000000u, 0x55005041u, 0x00000000u, 0x00000000u, 0xaa00a088u,
                          0x55005041u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0xaa00a088u, 0x55005041u,
                          0xaa00a088u, 0x55005041u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
                          0x00000000u, 0x00000000u, 0x00000000u, 0xaa00a088u, 0x55005041u, 0xaa00a088u, 0x55005041u,
                          0xaa00a088u, 0x55005041u, 0xaa00a088u, 0x55005041u};

constant uint kUp6[128] = {
    0x00000000u, 0xaaaaaaaau, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000001u, 0x00000000u};

template <uint Bits>
static uint packedChannel(uint c0, uint c1, uint c2, uint c3, uint n)
{
    if (Bits == 1)
        return n == 2 ? (c0 + c1 + 1u) >> 1 : (c0 + c1 + c2 + c3 + 2u) >> 2;
    if (n != 2)
        return (c0 + c1 + c2 + c3 + 1u) >> 2;
    const uint i = (c0 << Bits) + c1;
    const uint bit = Bits == 6 ? (kUp6[i >> 5] >> (i & 31)) : (kUp5[i >> 5] >> (i & 31));
    return ((c0 + c1) >> 1) + (bit & 1u);
}

// B5G6R5Unorm's and BGR5A1Unorm's channels of R/G/B/A bits each
template <uint R, uint G, uint B, uint A>
static float4 packedOf(Samples s, uint n, uint2 at)
{
    const float4 max = float4((uint4(1) << uint4(R, G, B, A)) - 1u);
    uint4 c[4];
    for (uint k = 0; k < n && k < 4; k++)
        c[k] = uint4(rint(s.read(at, k) * max));
    const uint4 out = uint4(packedChannel<R>(c[0].x, c[1].x, c[2].x, c[3].x, n),
                            packedChannel<G>(c[0].y, c[1].y, c[2].y, c[3].y, n),
                            packedChannel<B>(c[0].z, c[1].z, c[2].z, c[3].z, n),
                            packedChannel<A>(c[0].w, c[1].w, c[2].w, c[3].w, n));
    return float4(out) / max;
}

#define UNORM_RESOLVE(name, channels, r, g, b, a)                                        \
    fragment float4 resolve_##name##_frag(Out in [[stage_in]], Samples s [[texture(0)]], \
                                          constant uint &n [[buffer(0)]])                \
    {                                                                                    \
        return unormOf<channels>(s, n, uint2(in.position.xy), float4(r, g, b, a));       \
    }

UNORM_RESOLVE(a8, 4, 255.0, 255.0, 255.0, 255.0)
UNORM_RESOLVE(r8, 1, 255.0, 255.0, 255.0, 255.0)
UNORM_RESOLVE(rg8, 2, 255.0, 255.0, 255.0, 255.0)
UNORM_RESOLVE(r16, 1, 65535.0, 65535.0, 65535.0, 65535.0)
UNORM_RESOLVE(rg16, 2, 65535.0, 65535.0, 65535.0, 65535.0)
UNORM_RESOLVE(rgba16, 4, 65535.0, 65535.0, 65535.0, 65535.0)
UNORM_RESOLVE(rgb10a2, 4, 1023.0, 1023.0, 1023.0, 3.0)
UNORM_RESOLVE(bgr10a2, 4, 1023.0, 1023.0, 1023.0, 3.0)

#define SNORM8_RESOLVE(name, channels)                                                   \
    fragment float4 resolve_##name##_frag(Out in [[stage_in]], Samples s [[texture(0)]], \
                                          constant uint &n [[buffer(0)]])                \
    {                                                                                    \
        return snorm8<channels>(s, n, uint2(in.position.xy));                            \
    }

SNORM8_RESOLVE(r8snorm, 1)
SNORM8_RESOLVE(rg8snorm, 2)
SNORM8_RESOLVE(rgba8snorm, 4)

fragment float4 resolve_r16f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return halfMean<1>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rg16f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return halfMean<2>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_r32f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return float32Mean<1>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rg32f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return float32Mean<2>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rgba32f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return float32Mean<4>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_b5g6r5_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return packedOf<5, 6, 5, 1>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_bgr5a1_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return packedOf<5, 5, 5, 1>(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return unorm8(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_srgb_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return srgb8(s, n, uint2(in.position.xy));
}

fragment float4 resolve_bgra8_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return unorm8(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_2x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return unorm8Of<2>(s, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_4x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return unorm8Of<4>(s, uint2(in.position.xy));
}

fragment float4 resolve_bgra8_2x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return unorm8Of<2>(s, uint2(in.position.xy));
}

fragment float4 resolve_bgra8_4x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return unorm8Of<4>(s, uint2(in.position.xy));
}

fragment float4 resolve_bgra8_srgb_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return srgb8(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_srgb_2x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return srgb8Of<2>(s, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_srgb_4x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return srgb8Of<4>(s, uint2(in.position.xy));
}

fragment float4 resolve_bgra8_srgb_2x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return srgb8Of<2>(s, uint2(in.position.xy));
}

fragment float4 resolve_bgra8_srgb_4x_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    return srgb8Of<4>(s, uint2(in.position.xy));
}

fragment float4 resolve_rgba8_srgb_4x_rop_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    const uint2 at = uint2(in.position.xy);
    return (s.read(at, 0) + s.read(at, 1) + s.read(at, 2) + s.read(at, 3)) * 0.25f;
}

fragment float4 resolve_bgra8_srgb_4x_rop_frag(Out in [[stage_in]], Samples s [[texture(0)]])
{
    const uint2 at = uint2(in.position.xy);
    return (s.read(at, 0) + s.read(at, 1) + s.read(at, 2) + s.read(at, 3)) * 0.25f;
}

fragment float4 resolve_rg11b10f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return smallFloats(s, n, uint2(in.position.xy));
}

fragment float4 resolve_rgba16f_frag(Out in [[stage_in]], Samples s [[texture(0)]], constant uint &n [[buffer(0)]])
{
    return halfMean<4>(s, n, uint2(in.position.xy));
}

typedef depth2d_ms<float, access::read> DepthSamples;

struct Depth {
    float depth [[depth(any)]];
};

static Depth depthOf(DepthSamples s, uint n, uint2 at, uint filter)
{
    float d = s.read(at, 0);
    if (!filter)
        return {d};
    if (n == 2) {
        const float d1 = s.read(at, 1);
        return {filter == 1 ? min(d, d1) : max(d, d1)};
    }
    if (n == 4) {
        const float d1 = s.read(at, 1), d2 = s.read(at, 2), d3 = s.read(at, 3);
        const float a = filter == 1 ? min(d, d1) : max(d, d1);
        const float b = filter == 1 ? min(d2, d3) : max(d2, d3);
        return {filter == 1 ? min(a, b) : max(a, b)};
    }
    for (uint k = 1; k < n; k++)
        d = filter == 1 ? min(d, s.read(at, k)) : max(d, s.read(at, k));
    return {d};
}

#define DEPTH_RESOLVE(format, filter, index)                                                              \
    fragment Depth resolve_##format##_##filter##_frag(Out in [[stage_in]], DepthSamples s [[texture(0)]], \
                                                      constant uint &n [[buffer(0)]])                     \
    {                                                                                                     \
        return depthOf(s, n, uint2(in.position.xy), index);                                               \
    }

DEPTH_RESOLVE(depth16, sample0, 0)
DEPTH_RESOLVE(depth16, min, 1)
DEPTH_RESOLVE(depth16, max, 2)
DEPTH_RESOLVE(depth32f, sample0, 0)
DEPTH_RESOLVE(depth32f, min, 1)
DEPTH_RESOLVE(depth32f, max, 2)
DEPTH_RESOLVE(depth32fs8, sample0, 0)
DEPTH_RESOLVE(depth32fs8, min, 1)
DEPTH_RESOLVE(depth32fs8, max, 2)
