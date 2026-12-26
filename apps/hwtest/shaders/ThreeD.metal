#include <metal_stdlib>
using namespace metal;

struct ThreeDVertexIn {
    float3 position [[attribute(0)]];
    float3 normal [[attribute(1)]];
    float3 tangent [[attribute(2)]];
    float2 uv [[attribute(3)]];
    float4 color [[attribute(4)]];
};

struct ThreeDModelUniforms {
    float4x4 model;
    float4x4 viewProj;
    float4x4 lightViewProj;
    float4 tint;
    uint mode;
    float roughness;
    float metallic;
    float pad;
};

struct ThreeDSceneUniforms {
    float4x4 viewProj;
    float4x4 lightViewProj;
    float4 cameraPos;
    float4 lightDir;
    float4 lightColor;
    float4 pointPos[4];
    float4 pointColor[4];
    float4 skyParams;
};

struct ThreeDInstanceData {
    float4x4 model;
    float4 color;
};

struct ThreeDIndirectArgs {
    uint indexCount;
    uint instanceCount;
    uint indexStart;
    int baseVertex;
    uint baseInstance;
};

struct ThreeDComputeParams {
    uint gridSide;
    uint indexCount;
    float phase;
    float spacing;
};

struct ThreeDPipelineOut {
    float4 position [[position]];
    float3 worldNormal;
    float2 uv;
    float4 color;
};

vertex ThreeDPipelineOut td_mesh_vertex(ThreeDVertexIn in [[stage_in]],
                                        constant ThreeDModelUniforms &u [[buffer(1)]])
{
    const float4 world = u.model * float4(in.position, 1.0f);
    ThreeDPipelineOut out;
    out.position = u.viewProj * world;
    out.worldNormal = normalize((u.model * float4(in.normal, 0.0f)).xyz);
    out.uv = in.uv;
    out.color = in.color * u.tint;
    return out;
}

fragment float4 td_pipeline_fragment(ThreeDPipelineOut in [[stage_in]],
                                     constant ThreeDModelUniforms &u [[buffer(1)]])
{
    if (u.mode == 1u) {
        const float2 cell = floor(in.uv * 8.0f);
        const float parity = fmod(cell.x + cell.y, 2.0f);
        const float3 c = parity < 0.5f ? float3(0.95f, 0.95f, 0.95f) : float3(0.10f, 0.15f, 0.25f);
        return float4(c, 1.0f);
    }
    return in.color;
}

vertex float4 td_shadow_vertex(ThreeDVertexIn in [[stage_in]],
                               constant ThreeDModelUniforms &u [[buffer(1)]])
{
    const float4 world = u.model * float4(in.position, 1.0f);
    return u.lightViewProj * world;
}

vertex float4 td_shadow_instanced_vertex(ThreeDVertexIn in [[stage_in]],
                                         constant ThreeDSceneUniforms &scene [[buffer(1)]],
                                         const device ThreeDInstanceData *instances [[buffer(2)]],
                                         uint iid [[instance_id]])
{
    const float4 world = instances[iid].model * float4(in.position, 1.0f);
    return scene.lightViewProj * world;
}

struct ThreeDSkyOut {
    float4 position [[position]];
    float3 dir;
};

vertex ThreeDSkyOut td_skybox_vertex(ThreeDVertexIn in [[stage_in]],
                                     constant ThreeDModelUniforms &u [[buffer(1)]])
{
    const float4 clip = u.viewProj * float4(in.position, 1.0f);
    ThreeDSkyOut out;
    out.position = float4(clip.x, clip.y, clip.w, clip.w);
    out.dir = in.position;
    return out;
}

fragment float4 td_skybox_fragment(ThreeDSkyOut in [[stage_in]],
                                   texturecube<float> sky [[texture(0)]],
                                   sampler s [[sampler(0)]])
{
    return sky.sample(s, normalize(in.dir));
}

struct ThreeDLitOut {
    float4 position [[position]];
    float3 worldPos;
    float3 worldNormal;
    float3 worldTangent;
    float2 uv;
    float4 color;
    float4 lightClip;
};

vertex ThreeDLitOut td_lit_vertex(ThreeDVertexIn in [[stage_in]],
                                  constant ThreeDModelUniforms &u [[buffer(1)]])
{
    const float4 world = u.model * float4(in.position, 1.0f);
    ThreeDLitOut out;
    out.position = u.viewProj * world;
    out.worldPos = world.xyz;
    out.worldNormal = normalize((u.model * float4(in.normal, 0.0f)).xyz);
    out.worldTangent = normalize((u.model * float4(in.tangent, 0.0f)).xyz);
    out.uv = in.uv;
    out.color = in.color * u.tint;
    out.lightClip = u.lightViewProj * world;
    return out;
}

vertex ThreeDLitOut td_lit_instanced_vertex(ThreeDVertexIn in [[stage_in]],
                                            constant ThreeDSceneUniforms &scene [[buffer(1)]],
                                            const device ThreeDInstanceData *instances [[buffer(2)]],
                                            uint iid [[instance_id]])
{
    const ThreeDInstanceData inst = instances[iid];
    const float4 world = inst.model * float4(in.position, 1.0f);
    ThreeDLitOut out;
    out.position = scene.viewProj * world;
    out.worldPos = world.xyz;
    out.worldNormal = normalize((inst.model * float4(in.normal, 0.0f)).xyz);
    out.worldTangent = normalize((inst.model * float4(in.tangent, 0.0f)).xyz);
    out.uv = in.uv;
    out.color = in.color * inst.color;
    out.lightClip = scene.lightViewProj * world;
    return out;
}

static float td_shadow_pcf(depth2d<float> shadowMap, sampler cmpSampler, float4 lightClip)
{
    const float3 proj = lightClip.xyz / max(lightClip.w, 1e-5f);
    const float2 uv = float2(proj.x * 0.5f + 0.5f, 0.5f - proj.y * 0.5f);
    if (uv.x <= 0.0f || uv.x >= 1.0f || uv.y <= 0.0f || uv.y >= 1.0f || proj.z <= 0.0f || proj.z >= 1.0f) {
        return 1.0f;
    }
    const float2 texel = 1.0f / float2(shadowMap.get_width(), shadowMap.get_height());
    const float refDepth = proj.z - 0.0025f;
    float sum = 0.0f;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            sum += shadowMap.sample_compare(cmpSampler, uv + float2(dx, dy) * texel, refDepth);
        }
    }
    return sum / 9.0f;
}

fragment float4 td_lit_fragment(ThreeDLitOut in [[stage_in]],
                                constant ThreeDSceneUniforms &scene [[buffer(0)]],
                                constant ThreeDModelUniforms &mat [[buffer(1)]],
                                texture2d<float> albedoTex [[texture(0)]],
                                texture2d<float> normalTex [[texture(1)]],
                                depth2d<float> shadowMap [[texture(2)]],
                                texturecube<float> sky [[texture(3)]],
                                sampler linearSampler [[sampler(0)]],
                                sampler shadowSampler [[sampler(1)]])
{
    const float3 albedo = albedoTex.sample(linearSampler, in.uv).rgb * in.color.rgb;
    const float3 nGeom = normalize(in.worldNormal);
    const float3 tBase = normalize(in.worldTangent - nGeom * dot(in.worldTangent, nGeom));
    const float3 bBase = cross(nGeom, tBase);
    const float3 nMap = normalTex.sample(linearSampler, in.uv).xyz * 2.0f - 1.0f;
    const float3 N = normalize(tBase * nMap.x + bBase * nMap.y + nGeom * nMap.z);
    const float3 V = normalize(scene.cameraPos.xyz - in.worldPos);
    const float3 L = normalize(scene.lightDir.xyz);
    const float3 H = normalize(L + V);

    const float shadow = td_shadow_pcf(shadowMap, shadowSampler, in.lightClip);
    const float ndl = max(dot(N, L), 0.0f);
    const float shininess = mix(96.0f, 12.0f, clamp(mat.roughness, 0.05f, 1.0f));
    const float spec = pow(max(dot(N, H), 0.0f), shininess) * mix(0.25f, 2.2f, 1.0f - mat.roughness);

    float3 lit = albedo * (0.14f + 0.06f * max(N.y, 0.0f));
    lit += (albedo * ndl + float3(spec)) * scene.lightColor.rgb * shadow;

    for (uint i = 0; i < 2; ++i) {
        const float3 delta = scene.pointPos[i].xyz - in.worldPos;
        const float dist2 = max(dot(delta, delta), 0.15f);
        const float3 pl = delta * rsqrt(dist2);
        const float pndl = max(dot(N, pl), 0.0f);
        lit += albedo * scene.pointColor[i].rgb * (pndl / dist2);
    }

    const float3 refl = sky.sample(linearSampler, reflect(-V, N)).rgb;
    lit += refl * (0.08f + 0.35f * mat.metallic);
    return float4(lit, in.color.a);
}

vertex float4 td_outline_vertex(ThreeDVertexIn in [[stage_in]],
                                constant ThreeDModelUniforms &u [[buffer(1)]])
{
    const float3 extruded = in.position + in.normal * 0.09f;
    const float4 world = u.model * float4(extruded, 1.0f);
    return u.viewProj * world;
}

fragment float4 td_outline_fragment(constant ThreeDModelUniforms &u [[buffer(1)]])
{
    return u.tint;
}

struct ThreeDFullscreenOut {
    float4 position [[position]];
    float2 uv;
};

vertex ThreeDFullscreenOut td_fullscreen_vertex(uint vid [[vertex_id]])
{
    const float2 pos[3] = {float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f)};
    const float2 uv[3] = {float2(0.0f, 1.0f), float2(2.0f, 1.0f), float2(0.0f, -1.0f)};
    return {float4(pos[vid], 0.0f, 1.0f), uv[vid]};
}

fragment float4 td_tonemap_fragment(ThreeDFullscreenOut in [[stage_in]],
                                    texture2d<float> hdr [[texture(0)]])
{
    constexpr sampler linear(filter::linear, address::clamp_to_edge);
    const float3 x = max(hdr.sample(linear, in.uv).rgb, float3(0.0f));
    const float3 aces = clamp((x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f), 0.0f, 1.0f);
    const float3 srgb = pow(aces, float3(1.0f / 2.2f));
    return float4(srgb, 1.0f);
}

kernel void td_instance_compute(device ThreeDInstanceData *instances [[buffer(0)]],
                                device ThreeDIndirectArgs *indirect [[buffer(1)]],
                                constant ThreeDComputeParams &p [[buffer(2)]],
                                uint gid [[thread_position_in_grid]])
{
    const uint total = p.gridSide * p.gridSide;
    if (gid >= total) {
        return;
    }
    const uint gx = gid % p.gridSide;
    const uint gz = gid / p.gridSide;
    const float halfSpan = 0.5f * float(p.gridSide - 1) * p.spacing;
    const float x = float(gx) * p.spacing - halfSpan;
    const float z = float(gz) * p.spacing - halfSpan;
    const float y = 0.35f * sin(float(gx) * 0.55f + p.phase) * cos(float(gz) * 0.55f - p.phase);
    const float scale = 0.34f;

    ThreeDInstanceData inst;
    inst.model = float4x4(
        float4(scale, 0.0f, 0.0f, 0.0f),
        float4(0.0f, scale, 0.0f, 0.0f),
        float4(0.0f, 0.0f, scale, 0.0f),
        float4(x, y, z, 1.0f)
    );
    inst.color = float4(
        0.15f + 0.80f * float(gx) / max(float(p.gridSide - 1), 1.0f),
        0.20f + 0.70f * float(gz) / max(float(p.gridSide - 1), 1.0f),
        0.85f - 0.65f * float(gx + gz) / max(float(2 * (p.gridSide - 1)), 1.0f),
        1.0f
    );
    instances[gid] = inst;

    if (gid == 0) {
        indirect[0] = {p.indexCount, total, 0u, 0, 0u};
    }
}

struct ThreeDMsaaOut {
    float4 position [[position]];
    float3 worldNormal;
    float4 color;
};

vertex ThreeDMsaaOut td_msaa_vertex(ThreeDVertexIn in [[stage_in]],
                                    constant ThreeDSceneUniforms &scene [[buffer(1)]],
                                    const device ThreeDInstanceData *instances [[buffer(2)]],
                                    uint iid [[instance_id]])
{
    const ThreeDInstanceData inst = instances[iid];
    const float4 world = inst.model * float4(in.position, 1.0f);
    ThreeDMsaaOut out;
    out.position = scene.viewProj * world;
    out.worldNormal = normalize((inst.model * float4(in.normal, 0.0f)).xyz);
    out.color = inst.color;
    return out;
}

fragment float4 td_msaa_fragment(ThreeDMsaaOut in [[stage_in]],
                                 constant ThreeDSceneUniforms &scene [[buffer(0)]])
{
    const float ndl = max(dot(normalize(in.worldNormal), normalize(scene.lightDir.xyz)), 0.0f);
    const float shade = 0.25f + 0.75f * ndl;
    return float4(in.color.rgb * shade, 1.0f);
}

struct ThreeDGBufferOut {
    float4 albedo [[color(0)]];
    float4 normalRough [[color(1)]];
    float4 worldPos [[color(2)]];
};

struct ThreeDGBufferVert {
    float4 position [[position]];
    float3 worldPos;
    float3 worldNormal;
    float4 color;
};

vertex ThreeDGBufferVert td_gbuffer_vertex(ThreeDVertexIn in [[stage_in]],
                                           constant ThreeDModelUniforms &u [[buffer(1)]])
{
    const float4 world = u.model * float4(in.position, 1.0f);
    ThreeDGBufferVert out;
    out.position = u.viewProj * world;
    out.worldPos = world.xyz;
    out.worldNormal = normalize((u.model * float4(in.normal, 0.0f)).xyz);
    out.color = in.color * u.tint;
    return out;
}

fragment ThreeDGBufferOut td_gbuffer_fragment(ThreeDGBufferVert in [[stage_in]],
                                              constant ThreeDModelUniforms &u [[buffer(1)]])
{
    ThreeDGBufferOut out;
    out.albedo = float4(in.color.rgb, u.metallic);
    out.normalRough = float4(normalize(in.worldNormal), u.roughness);
    out.worldPos = float4(in.worldPos, 1.0f);
    return out;
}

fragment float4 td_deferred_light_fragment(ThreeDFullscreenOut in [[stage_in]],
                                           constant ThreeDSceneUniforms &scene [[buffer(0)]],
                                           texture2d<float> gAlbedo [[texture(0)]],
                                           texture2d<float> gNormal [[texture(1)]],
                                           texture2d<float> gPos [[texture(2)]],
                                           depth2d<float> gDepth [[texture(3)]])
{
    constexpr sampler nearest(filter::nearest, address::clamp_to_edge);
    const float depth = gDepth.sample(nearest, in.uv);
    if (depth >= 0.9999f) {
        return float4(0.08f, 0.12f, 0.22f, 1.0f);
    }
    const float4 albedoM = gAlbedo.sample(nearest, in.uv);
    const float4 normalR = gNormal.sample(nearest, in.uv);
    const float3 pos = gPos.sample(nearest, in.uv).xyz;
    const float3 N = normalize(normalR.xyz);
    const float3 V = normalize(scene.cameraPos.xyz - pos);
    const float3 L = normalize(scene.lightDir.xyz);

    float3 color = albedoM.rgb * 0.12f;
    color += albedoM.rgb * scene.lightColor.rgb * max(dot(N, L), 0.0f) * 0.35f;
    for (uint i = 0; i < 4; ++i) {
        const float3 delta = scene.pointPos[i].xyz - pos;
        const float d2 = max(dot(delta, delta), 0.25f);
        const float3 pl = delta * rsqrt(d2);
        const float ndl = max(dot(N, pl), 0.0f);
        const float3 H = normalize(pl + V);
        const float spec = pow(max(dot(N, H), 0.0f), 24.0f) * (0.2f + 0.6f * albedoM.a);
        color += (albedoM.rgb * ndl + float3(spec)) * scene.pointColor[i].rgb / d2;
    }
    return float4(clamp(color, 0.0f, 1.0f), 1.0f);
}
