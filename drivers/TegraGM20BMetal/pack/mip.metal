// SPDX-License-Identifier: MIT
// raw GM20B path: generateMipmapsForTexture: steps the 2D engine is not proven within one code of Metal's at
// (runtime/mip.h, fx/fx_mip_route.h), one pass a level drawn into that level from the one above, one pixel a
// fragment. Each texel is Metal's step: one bilinear tap at its centre mapped onto the level above, ((2x + 1) s - d) / 2d
// source texels for an axis of s texels halved to d, the weight rounded to the nearest 1/256, blended from the four texels
// read whole: the texture unit's filter takes fractions off the quarters at weights of its own (the 2D engine's put odd
// steps up to 284 half ulps off Metal's on the chip, boot 21 gpu.gm20b.mip_twod rgba16f_odd_max_diff). An sRGB level is read
// as its codes (a header without the sRGB conversion, Device::levelTic) and decoded here, then blended in linear light: the
// texture unit's decode put proven steps two codes off Metal's (boot 21 srgb=bgra8srgb:3d=57/2). The target encodes what
// the fragment writes.
// Buffer 0 holds the step: the size of the level above, then of this level. A 3D texture's level is drawn a plane a pass,
// each plane Metal's step across planes too (the same tap rule on the third axis, between two bilinear blends; this Mac's
// generateMipmapsForTexture: of a 3D texture is a trilinear tap at the texel's centre), its step the depths and the plane.
// One function a target format: the pack keys an own state by its function's name.
#include <metal_stdlib>
using namespace metal;

struct Out {
    float4 position [[position]];
};

vertex Out mip_vert(uint vid [[vertex_id]])
{
    Out o;
    o.position = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0);
    return o;
}

struct Step {
    uint2 above, size;
};

struct Taps {
    uint2 first, second;
    float2 weight;
};

struct AxisTap {
    uint first, second;
    float weight;
};

static AxisTap axisTap(uint x, uint s, uint d)
{
    if (s == 2 * d)
        return {2 * x, 2 * x + 1, 0.5f};
    if (s == d)
        return {x, min(x + 1, s - 1), 0.0f};
    const uint d2 = 2 * d;
    uint whole, part;
    if (s == d2 + 1) {
        const uint k = 2 * x + 1;
        if (k < d) {
            whole = 2 * x;
            part = d + k;
        } else {
            whole = k;
            part = k - d;
        }
    } else {
        const uint at = (2 * x + 1) * s - d;
        whole = at / d2;
        part = at - whole * d2;
    }
    const uint num = part * 256 + d;
    uint q = uint(floor(float(num) / float(d2)));
    if (q * d2 > num)
        q--;
    else if ((q + 1) * d2 <= num)
        q++;
    return {min(whole, s - 1), min(whole + 1, s - 1), float(q) * (1.0f / 256.0f)};
}

static Taps taps(float2 position, constant Step &step)
{
    const uint2 x = uint2(position);
    const AxisTap ax = axisTap(x.x, step.above.x, step.size.x);
    const AxisTap ay = axisTap(x.y, step.above.y, step.size.y);
    return {{ax.first, ay.first}, {ax.second, ay.second}, {ax.weight, ay.weight}};
}

static float4 blend(float4 a, float4 b, float4 c, float4 e, float2 w)
{
    const float4 top = fma(b, float4(w.x), a * (1.0 - w.x)), bottom = fma(e, float4(w.x), c * (1.0 - w.x));
    return fma(bottom, float4(w.y), top * (1.0 - w.y));
}

constant float kSrgbToLinear[256] = {
    0.0f, 0.000303526991f, 0.000607053982f, 0.000910580973f, 0.00121410796f, 0.00151763496f, 0.00182116195f, 0.00212468882f,
    0.00242821593f, 0.0027317428f, 0.00303526991f, 0.00334653584f, 0.00367650739f, 0.00402471703f, 0.00439144205f, 0.00477695325f,
    0.00518151652f, 0.00560539169f, 0.00604883302f, 0.00651209056f, 0.00699541019f, 0.00749903219f, 0.00802319311f, 0.00856812578f,
    0.00913405884f, 0.00972121768f, 0.010329823f, 0.0109600937f, 0.0116122449f, 0.012286488f, 0.0129830325f, 0.0137020834f,
    0.0144438436f, 0.0152085144f, 0.0159962941f, 0.0168073755f, 0.0176419541f, 0.01850022f, 0.0193823613f, 0.0202885624f,
    0.0212190095f, 0.0221738853f, 0.0231533665f, 0.0241576321f, 0.0251868591f, 0.0262412224f, 0.0273208916f, 0.02842604f,
    0.0295568351f, 0.0307134446f, 0.0318960324f, 0.0331047662f, 0.0343398079f, 0.0356013142f, 0.0368894488f, 0.0382043719f,
    0.0395462364f, 0.0409151986f, 0.0423114114f, 0.043735031f, 0.045186203f, 0.0466650873f, 0.0481718257f, 0.0497065671f,
    0.0512694567f, 0.0528606474f, 0.054480277f, 0.0561284907f, 0.0578054301f, 0.0595112368f, 0.0612460524f, 0.0630100146f,
    0.064803265f, 0.0666259378f, 0.0684781671f, 0.0703600943f, 0.0722718537f, 0.0742135718f, 0.0761853829f, 0.078187421f,
    0.0802198201f, 0.0822827071f, 0.0843762085f, 0.0865004584f, 0.0886555836f, 0.0908417106f, 0.0930589661f, 0.0953074694f,
    0.097587347f, 0.0998987257f, 0.102241732f, 0.104616486f, 0.107023105f, 0.10946171f, 0.111932427f, 0.114435375f,
    0.116970666f, 0.119538426f, 0.122138776f, 0.124771819f, 0.127437681f, 0.130136475f, 0.13286832f, 0.135633335f,
    0.138431609f, 0.141263291f, 0.144128472f, 0.147027269f, 0.149959788f, 0.152926147f, 0.155926466f, 0.158960834f,
    0.162029371f, 0.165132195f, 0.168269396f, 0.171441108f, 0.174647406f, 0.177888423f, 0.18116425f, 0.18447499f,
    0.187820777f, 0.191201687f, 0.194617838f, 0.198069319f, 0.20155625f, 0.205078736f, 0.208636865f, 0.212230757f,
    0.215860501f, 0.219526201f, 0.223227963f, 0.226965874f, 0.230740055f, 0.23455058f, 0.238397568f, 0.242281124f,
    0.246201321f, 0.25015828f, 0.254152089f, 0.258182853f, 0.262250662f, 0.266355604f, 0.270497799f, 0.274677306f,
    0.278894275f, 0.283148736f, 0.287440836f, 0.291770637f, 0.296138257f, 0.300543785f, 0.304987311f, 0.309468925f,
    0.313988715f, 0.318546772f, 0.323143214f, 0.327778101f, 0.332451522f, 0.337163627f, 0.341914415f, 0.346704066f,
    0.351532608f, 0.356400132f, 0.361306787f, 0.366252601f, 0.371237695f, 0.376262128f, 0.38132602f, 0.386429429f,
    0.391572475f, 0.396755219f, 0.401977777f, 0.407240212f, 0.412542611f, 0.417885065f, 0.423267663f, 0.428690493f,
    0.434153646f, 0.439657182f, 0.445201188f, 0.450785786f, 0.456411034f, 0.462076992f, 0.467783809f, 0.473531485f,
    0.479320168f, 0.48514995f, 0.491020858f, 0.496932983f, 0.502886474f, 0.50888133f, 0.514917672f, 0.520995557f,
    0.527115107f, 0.533276379f, 0.539479494f, 0.545724452f, 0.55201143f, 0.558340371f, 0.564711511f, 0.571124852f,
    0.577580452f, 0.584078431f, 0.590618849f, 0.597201765f, 0.603827357f, 0.610495567f, 0.617206573f, 0.623960376f,
    0.630757153f, 0.637596846f, 0.644479692f, 0.651405632f, 0.658374846f, 0.665387273f, 0.672443151f, 0.679542482f,
    0.686685324f, 0.693871737f, 0.701101899f, 0.708375752f, 0.715693474f, 0.723055124f, 0.730460763f, 0.73791039f,
    0.745404184f, 0.752942204f, 0.760524511f, 0.768151164f, 0.775822222f, 0.783537805f, 0.791297913f, 0.799102724f,
    0.806952238f, 0.814846575f, 0.822785735f, 0.830769897f, 0.838799f, 0.846873224f, 0.854992628f, 0.863157213f,
    0.871367097f, 0.8796224f, 0.887923121f, 0.896269381f, 0.904661179f, 0.913098633f, 0.921581864f, 0.930110872f,
    0.938685715f, 0.947306514f, 0.955973327f, 0.964686275f, 0.973445296f, 0.982250571f, 0.991102099f, 1.0f,
};

static float4 linearLight(float4 code)
{
    const uint3 i = min(uint3(rint(saturate(code.rgb) * 255.0f)), 255u);
    return float4(kSrgbToLinear[i.x], kSrgbToLinear[i.y], kSrgbToLinear[i.z], code.a);
}

static float4 levelStep(Out in, texture2d<float> image, constant Step &step)
{
    const Taps t = taps(in.position.xy, step);
    return blend(image.read(t.first), image.read(uint2(t.second.x, t.first.y)), image.read(uint2(t.first.x, t.second.y)),
                 image.read(t.second), t.weight);
}

static float4 srgbStep(Out in, texture2d<float> codes, constant Step &step)
{
    const Taps t = taps(in.position.xy, step);
    return blend(linearLight(codes.read(t.first)), linearLight(codes.read(uint2(t.second.x, t.first.y))),
                 linearLight(codes.read(uint2(t.first.x, t.second.y))), linearLight(codes.read(t.second)), t.weight);
}

#define MIP(name, form)                                                                                                       \
    fragment float4 mip_##name##_frag(Out in [[stage_in]], texture2d<float> image [[texture(0)]],                         \
                                      constant Step &step [[buffer(0)]])                                                     \
    {                                                                                                                         \
        return form(in, image, step);                                                                                         \
    }

MIP(a8, levelStep)
MIP(r8, levelStep)
MIP(r8snorm, levelStep)
MIP(r16, levelStep)
MIP(r16snorm, levelStep)
MIP(r16f, levelStep)
MIP(rg8, levelStep)
MIP(rg8snorm, levelStep)
MIP(b5g6r5, levelStep)
MIP(bgr5a1, levelStep)
MIP(r32f, levelStep)
MIP(rg16, levelStep)
MIP(rg16snorm, levelStep)
MIP(rg16f, levelStep)
MIP(rgba8, levelStep)
MIP(rgba8snorm, levelStep)
MIP(bgra8, levelStep)
MIP(rgba8_srgb, srgbStep)
MIP(bgra8_srgb, srgbStep)
MIP(rgb10a2, levelStep)
MIP(rg11b10f, levelStep)
MIP(bgr10a2, levelStep)
MIP(rg32f, levelStep)
MIP(rgba16, levelStep)
MIP(rgba16snorm, levelStep)
MIP(rgba16f, levelStep)
MIP(rgba32f, levelStep)

struct VolumeStep {
    uint2 above, size;
    uint aboveDepth, depth, plane;
};

static float4 decoded(float4 x, bool srgb)
{
    return srgb ? linearLight(x) : x;
}

static float4 planeBlend(texture3d<float> image, Taps t, uint z, bool srgb)
{
    return blend(decoded(image.read(uint3(t.first, z)), srgb), decoded(image.read(uint3(t.second.x, t.first.y, z)), srgb),
                 decoded(image.read(uint3(t.first.x, t.second.y, z)), srgb), decoded(image.read(uint3(t.second, z)), srgb),
                 t.weight);
}

static float4 volumeStep(Out in, texture3d<float> image, constant VolumeStep &step, bool srgb)
{
    constant Step &plane = reinterpret_cast<constant Step &>(step);
    const Taps t = taps(in.position.xy, plane);
    const AxisTap az = axisTap(step.plane, step.aboveDepth, step.depth);
    const float4 near = planeBlend(image, t, az.first, srgb), far = planeBlend(image, t, az.second, srgb);
    return fma(far, float4(az.weight), near * (1.0 - az.weight));
}

#define MIP3D(name, srgb)                                                                                                     \
    fragment float4 mip_3d_##name##_frag(Out in [[stage_in]], texture3d<float> image [[texture(0)]],                      \
                                         constant VolumeStep &step [[buffer(0)]])                                            \
    {                                                                                                                         \
        return volumeStep(in, image, step, srgb);                                                                             \
    }

MIP3D(a8, false)
MIP3D(r8, false)
MIP3D(r8snorm, false)
MIP3D(r16, false)
MIP3D(r16snorm, false)
MIP3D(r16f, false)
MIP3D(rg8, false)
MIP3D(rg8snorm, false)
MIP3D(b5g6r5, false)
MIP3D(bgr5a1, false)
MIP3D(r32f, false)
MIP3D(rg16, false)
MIP3D(rg16snorm, false)
MIP3D(rg16f, false)
MIP3D(rgba8, false)
MIP3D(rgba8snorm, false)
MIP3D(bgra8, false)
MIP3D(rgba8_srgb, true)
MIP3D(bgra8_srgb, true)
MIP3D(rgb10a2, false)
MIP3D(rg11b10f, false)
MIP3D(bgr10a2, false)
MIP3D(rg32f, false)
MIP3D(rgba16, false)
MIP3D(rgba16snorm, false)
MIP3D(rgba16f, false)
MIP3D(rgba32f, false)

struct SpdStep {
    uint2 srcSize;
    uint levels;
    uint pad;
};

enum : int {
    kSpdFloat = 0,
    kSpdUnorm8 = 1,
    kSpdSrgb8 = 2,
    kSpdHalf16 = 3,
    kSpdSnorm8 = 4,
    kSpdUnorm16 = 5,
    kSpdSnorm16 = 6,
};

static uint linearToSrgbCode(float c)
{
    c = saturate(c);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * pow(c, 1.0f / 2.4f) - 0.055f;
    return min(uint(rint(saturate(s) * 255.0f)), 255u);
}

static void spdStoreAndQuantize(float4 avg, int mode, thread float4 &outWrite, thread float4 &outCarry)
{
    if (mode == kSpdSrgb8) {
        const uint r = linearToSrgbCode(avg.r), g = linearToSrgbCode(avg.g), b = linearToSrgbCode(avg.b);
        const float a = rint(saturate(avg.a) * 255.0f) * (1.0f / 255.0f);
        outWrite = float4(float(r) * (1.0f / 255.0f), float(g) * (1.0f / 255.0f), float(b) * (1.0f / 255.0f), a);
        outCarry = float4(kSrgbToLinear[r], kSrgbToLinear[g], kSrgbToLinear[b], a);
    } else if (mode == kSpdUnorm8) {
        outWrite = rint(saturate(avg) * 255.0f) * (1.0f / 255.0f);
        outCarry = outWrite;
    } else if (mode == kSpdHalf16) {
        outWrite = float4(half4(avg));
        outCarry = outWrite;
    } else if (mode == kSpdSnorm8) {
        outWrite = clamp(rint(clamp(avg, -1.0f, 1.0f) * 127.0f) * (1.0f / 127.0f), -1.0f, 1.0f);
        outCarry = outWrite;
    } else if (mode == kSpdUnorm16) {
        outWrite = rint(saturate(avg) * 65535.0f) * (1.0f / 65535.0f);
        outCarry = outWrite;
    } else if (mode == kSpdSnorm16) {
        outWrite = clamp(rint(clamp(avg, -1.0f, 1.0f) * 32767.0f) * (1.0f / 32767.0f), -1.0f, 1.0f);
        outCarry = outWrite;
    } else {
        outWrite = avg;
        outCarry = avg;
    }
}

static void mipSpdRun(texture2d<float, access::read> src, texture2d<float, access::write> d1,
                      texture2d<float, access::write> d2, texture2d<float, access::write> d3,
                      texture2d<float, access::write> d4, texture2d<float, access::write> d5, constant SpdStep &step,
                      uint2 tid, uint2 tgid, int mode, threadgroup float4 *ldsA, threadgroup float4 *ldsB)
{
    const bool srgb = mode == kSpdSrgb8;

    const uint2 s1 = step.srcSize >> 1;
    const uint2 g1 = tgid * 16 + tid;
    if (g1.x < s1.x && g1.y < s1.y) {
        const uint2 p = g1 * 2;
        const float4 a = decoded(src.read(p), srgb);
        const float4 b = decoded(src.read(p + uint2(1, 0)), srgb);
        const float4 c = decoded(src.read(p + uint2(0, 1)), srgb);
        const float4 e = decoded(src.read(p + uint2(1, 1)), srgb);
        float4 w, carry;
        spdStoreAndQuantize(0.25f * ((a + b) + (c + e)), mode, w, carry);
        d1.write(w, g1);
        ldsA[tid.y * 16 + tid.x] = carry;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (step.levels >= 2) {
        const uint2 s2 = s1 >> 1;
        if (tid.x < 8 && tid.y < 8) {
            const uint2 g2 = tgid * 8 + tid;
            if (g2.x < s2.x && g2.y < s2.y) {
                const uint2 q = tid * 2;
                const float4 avg = 0.25f * ((ldsA[q.y * 16 + q.x] + ldsA[q.y * 16 + q.x + 1]) +
                                            (ldsA[(q.y + 1) * 16 + q.x] + ldsA[(q.y + 1) * 16 + q.x + 1]));
                float4 w, carry;
                spdStoreAndQuantize(avg, mode, w, carry);
                d2.write(w, g2);
                ldsB[tid.y * 8 + tid.x] = carry;
            }
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (step.levels >= 3) {
        const uint2 s3 = s1 >> 2;
        if (tid.x < 4 && tid.y < 4) {
            const uint2 g3 = tgid * 4 + tid;
            if (g3.x < s3.x && g3.y < s3.y) {
                const uint2 q = tid * 2;
                const float4 avg = 0.25f * ((ldsB[q.y * 8 + q.x] + ldsB[q.y * 8 + q.x + 1]) +
                                            (ldsB[(q.y + 1) * 8 + q.x] + ldsB[(q.y + 1) * 8 + q.x + 1]));
                float4 w, carry;
                spdStoreAndQuantize(avg, mode, w, carry);
                d3.write(w, g3);
                ldsA[tid.y * 16 + tid.x] = carry;
            }
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (step.levels >= 4) {
        const uint2 s4 = s1 >> 3;
        if (tid.x < 2 && tid.y < 2) {
            const uint2 g4 = tgid * 2 + tid;
            if (g4.x < s4.x && g4.y < s4.y) {
                const uint2 q = tid * 2;
                const float4 avg = 0.25f * ((ldsA[q.y * 16 + q.x] + ldsA[q.y * 16 + q.x + 1]) +
                                            (ldsA[(q.y + 1) * 16 + q.x] + ldsA[(q.y + 1) * 16 + q.x + 1]));
                float4 w, carry;
                spdStoreAndQuantize(avg, mode, w, carry);
                d4.write(w, g4);
                ldsB[tid.y * 8 + tid.x] = carry;
            }
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (step.levels >= 5) {
        const uint2 s5 = s1 >> 4;
        if (tid.x == 0 && tid.y == 0 && tgid.x < s5.x && tgid.y < s5.y) {
            const float4 avg = 0.25f * ((ldsB[0] + ldsB[1]) + (ldsB[8] + ldsB[9]));
            float4 w, carry;
            spdStoreAndQuantize(avg, mode, w, carry);
            d5.write(w, tgid);
        }
    }
}

#define MIP_SPD(name, mode)                                                                                            \
    kernel void mip_spd_##name##_comp(texture2d<float, access::read> src [[texture(0)]],                               \
                                      texture2d<float, access::write> d1 [[texture(1)]],                               \
                                      texture2d<float, access::write> d2 [[texture(2)]],                               \
                                      texture2d<float, access::write> d3 [[texture(3)]],                               \
                                      texture2d<float, access::write> d4 [[texture(4)]],                               \
                                      texture2d<float, access::write> d5 [[texture(5)]],                               \
                                      constant SpdStep &step [[buffer(0)]],                                            \
                                      uint2 tid [[thread_position_in_threadgroup]],                                    \
                                      uint2 tgid [[threadgroup_position_in_grid]])                                     \
    {                                                                                                                  \
        threadgroup float4 ldsA[256];                                                                                  \
        threadgroup float4 ldsB[64];                                                                                   \
        mipSpdRun(src, d1, d2, d3, d4, d5, step, tid, tgid, mode, ldsA, ldsB);                                         \
    }

MIP_SPD(r8, kSpdUnorm8)
MIP_SPD(r8snorm, kSpdSnorm8)
MIP_SPD(r16, kSpdUnorm16)
MIP_SPD(r16snorm, kSpdSnorm16)
MIP_SPD(r16f, kSpdHalf16)
MIP_SPD(rg8, kSpdUnorm8)
MIP_SPD(rg8snorm, kSpdSnorm8)
MIP_SPD(r32f, kSpdFloat)
MIP_SPD(rg16, kSpdUnorm16)
MIP_SPD(rg16snorm, kSpdSnorm16)
MIP_SPD(rg16f, kSpdHalf16)
MIP_SPD(rgba8, kSpdUnorm8)
MIP_SPD(rgba8snorm, kSpdSnorm8)
MIP_SPD(rgba8_srgb, kSpdSrgb8)
MIP_SPD(bgra8, kSpdUnorm8)
MIP_SPD(bgra8_srgb, kSpdSrgb8)
MIP_SPD(rg32f, kSpdFloat)
MIP_SPD(rgba16, kSpdUnorm16)
MIP_SPD(rgba16snorm, kSpdSnorm16)
MIP_SPD(rgba16f, kSpdHalf16)
MIP_SPD(rgba32f, kSpdFloat)
