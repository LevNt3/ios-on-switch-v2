// SPDX-License-Identifier: MIT
// raw GM20B path: the formats GM20B's texture unit decodes none of (runtime/decoded.h: PVRTC, ASTC 4x2 and 8x4,
// ASTC HDR), decoded once as their blocks are uploaded. One pass a level's (or plane's) region, one texel a fragment,
// into the texture's stored image viewed as integers, so each texel is the exact value an M4 Max samples
// (harness/decodeoracle.mm; astc_decode.h, pvrtc_decode.h, which the host tests compile too). Buffer 0 is the step
// (runtime/decoded.h DecodeStep), buffer 1 the blocks.
#include <metal_stdlib>
using namespace metal;

#include "astc_decode.h"
#include "pvrtc_decode.h"

struct Out {
    float4 position [[position]];
};

struct DecodeStep {
    uint x, y;              // the region's first texel in the level
    uint blockW, blockH;    // the footprint
    uint blocksX, blocksY;  // the level's blocks (PVRTC's upscale wraps across them)
    uint rowBytes;          // the source's bytes a row of blocks
    uint form;              // astc_texel.h's form; PVRTC: 1 for a level without alpha
    uint first;             // the first block's byte in buffer 1
};

struct Rows {
    device const uint *words;
    uint first, rowBytes;
};

static gm20b::decode::Words2 blockAt(Rows r, int x, int y)
{
    const uint at = (r.first + uint(y) * r.rowBytes + (uint(x) << 3)) >> 2;
    return {r.words[at], r.words[at + 1]};
}

vertex Out decode_vert(uint vid [[vertex_id]])
{
    Out o;
    o.position = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0);
    return o;
}

static void blockCoord(uint p, uint origin, uint dim, thread uint &block, thread uint &local)
{
    const uint rel = p - origin;
    if ((dim & (dim - 1u)) == 0u) {
        const uint shift = ctz(dim);
        block = rel >> shift;
        local = p & (dim - 1u);
        return;
    }
    block = rel / dim;
    local = p % dim;
}

static gm20b::decode::Texel astcTexelAt(Out in, constant DecodeStep &s, device const uint *words)
{
    const uint2 p = uint2(in.position.xy);
    uint bx, by, lx, ly;
    blockCoord(p.x, s.x, s.blockW, bx, lx);
    blockCoord(p.y, s.y, s.blockH, by, ly);
    const uint at = (s.first + by * s.rowBytes + (bx << 4)) >> 2;
    const gm20b::decode::Words4 b = {words[at], words[at + 1], words[at + 2], words[at + 3]};
    return gm20b::decode::astcTexel(b, int(s.blockW), int(s.blockH), int(lx), int(ly), int(s.form));
}

template <int Mode>
static inline uint4 packAstcTexel(gm20b::decode::Texel t)
{
    if (Mode == 0)
        return uint4(t.r | t.g << 8 | t.b << 16 | t.a << 24, 0, 0, 0);
    if (Mode == 1)
        return uint4(gm20b::decode::unorm12To16(t.r), gm20b::decode::unorm12To16(t.g),
                     gm20b::decode::unorm12To16(t.b), gm20b::decode::unorm12To16(t.a));
    return uint4(t.r, t.g, t.b, t.a);
}

// sRGB 4x2 and 8x4: the 8-bit codes, into RGBA8Unorm_sRGB's words viewed as R32Uint
fragment uint decode_astc_unorm8_frag(Out in [[stage_in]], constant DecodeStep &s [[buffer(0)]],
                                      device const uint *words [[buffer(1)]])
{
    return packAstcTexel<0>(astcTexelAt(in, s, words)).x;
}

// Linear 4x2 and 8x4: Apple's 12-bit k / 4095 as its nearest 16-bit code, into RGBA16Unorm's words viewed as RGBA16Uint
fragment uint4 decode_astc_unorm16_frag(Out in [[stage_in]], constant DecodeStep &s [[buffer(0)]],
                                        device const uint *words [[buffer(1)]])
{
    return packAstcTexel<1>(astcTexelAt(in, s, words));
}

// HDR: the half bits, into RGBA16Float's words viewed as RGBA16Uint
fragment uint4 decode_astc_half_frag(Out in [[stage_in]], constant DecodeStep &s [[buffer(0)]],
                                     device const uint *words [[buffer(1)]])
{
    return packAstcTexel<2>(astcTexelAt(in, s, words));
}

// PVRTC: the whole level's blocks in rows (a blit's MTLBlitOptionRowLinearPVRTC order), into RGBA8Unorm's or its sRGB
// form's words viewed as R32Uint; the RGB formats read alpha one
fragment uint decode_pvrtc_frag(Out in [[stage_in]], constant DecodeStep &s [[buffer(0)]],
                                device const uint *words [[buffer(1)]])
{
    const Rows rows = {words, s.first, s.rowBytes};
    const uint2 p = uint2(in.position.xy);
    const gm20b::decode::Texel t =
        gm20b::decode::pvrtcTexel(rows, int(p.x), int(p.y), int(s.blocksX), int(s.blocksY), s.blockW == 8);
    return t.r | t.g << 8 | t.b << 16 | (s.form == 1 ? 0xffu : t.a) << 24;
}

struct DecodeComputeStep {
    DecodeStep step;
    uint width, height;
};

struct PvrtcTile {
    threadgroup const gm20b::decode::Words2 *blocks;
};

static gm20b::decode::Words2 blockAt(PvrtcTile t, int x, int y)
{
    return t.blocks[y * 10 + x];
}

template <int Mode>
static inline void decodeAstcComp(texture2d<uint, access::write> out, constant DecodeComputeStep &cs,
                                  device const uint *words, uint2 gid)
{
    const DecodeStep s = cs.step;
    const uint ox = s.x + gid.x * s.blockW, oy = s.y + gid.y * s.blockH;
    const uint xEnd = s.x + cs.width, yEnd = s.y + cs.height;
    if (ox >= xEnd || oy >= yEnd)
        return;
    const uint at = (s.first + gid.y * s.rowBytes + (gid.x << 4)) >> 2;
    const gm20b::decode::Words4 b = {words[at], words[at + 1], words[at + 2], words[at + 3]};
    const gm20b::decode::AstcBlock blk = gm20b::decode::astcPrepareBlock(b, int(s.blockW), int(s.blockH), int(s.form));
    const uint w = min(s.blockW, xEnd - ox), h = min(s.blockH, yEnd - oy);
    for (uint ly = 0; ly < h; ++ly)
        for (uint lx = 0; lx < w; ++lx)
            out.write(packAstcTexel<Mode>(gm20b::decode::astcBlockTexel(blk, int(lx), int(ly), int(s.form))),
                      uint2(ox + lx, oy + ly));
}

// One thread decodes one ASTC block once and writes all of its texels within the clamped region.
kernel void decode_astc_unorm8_comp(texture2d<uint, access::write> out [[texture(0)]],
                                    constant DecodeComputeStep &cs [[buffer(0)]],
                                    device const uint *words [[buffer(1)]], uint2 gid [[thread_position_in_grid]])
{
    decodeAstcComp<0>(out, cs, words, gid);
}

kernel void decode_astc_unorm16_comp(texture2d<uint, access::write> out [[texture(0)]],
                                     constant DecodeComputeStep &cs [[buffer(0)]],
                                     device const uint *words [[buffer(1)]], uint2 gid [[thread_position_in_grid]])
{
    decodeAstcComp<1>(out, cs, words, gid);
}

kernel void decode_astc_half_comp(texture2d<uint, access::write> out [[texture(0)]],
                                  constant DecodeComputeStep &cs [[buffer(0)]],
                                  device const uint *words [[buffer(1)]], uint2 gid [[thread_position_in_grid]])
{
    decodeAstcComp<2>(out, cs, words, gid);
}

// 8x8 threadgroup caches the 10x10 neighborhood of PVRTC blocks in threadgroup memory, then each thread decodes one block.
kernel void decode_pvrtc_comp(texture2d<uint, access::write> out [[texture(0)]],
                              constant DecodeComputeStep &cs [[buffer(0)]], device const uint *words [[buffer(1)]],
                              uint2 tid [[thread_position_in_threadgroup]],
                              uint2 tgid [[threadgroup_position_in_grid]])
{
    threadgroup gm20b::decode::Words2 shared[100];
    const DecodeStep s = cs.step;
    const Rows rows = {words, s.first, s.rowBytes};
    const int baseX = int(tgid.x * 8) - 1, baseY = int(tgid.y * 8) - 1;
    const int blocksX = int(s.blocksX), blocksY = int(s.blocksY);
    const uint linear = tid.y * 8 + tid.x;
    for (uint idx = linear; idx < 100; idx += 64) {
        const int tx = int(idx % 10), ty = int(idx / 10);
        shared[idx] = gm20b::decode::pvrtcBlock(rows, baseX + tx, baseY + ty, blocksX, blocksY);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint bx = tgid.x * 8 + tid.x, by = tgid.y * 8 + tid.y;
    const uint ox = bx * s.blockW, oy = by * s.blockH;
    if (ox >= cs.width || oy >= cs.height)
        return;
    const PvrtcTile tile = {shared};
    const bool twoBpp = s.blockW == 8;
    const uint w = min(s.blockW, cs.width - ox), h = min(s.blockH, cs.height - oy);
    for (uint ly = 0; ly < h; ++ly)
        for (uint lx = 0; lx < w; ++lx) {
            const gm20b::decode::Texel t =
                gm20b::decode::pvrtcTexelFromTile(tile, baseX, baseY, int(ox + lx), int(oy + ly), twoBpp);
            out.write(uint4(t.r | t.g << 8 | t.b << 16 | (s.form == 1 ? 0xffu : t.a) << 24, 0, 0, 0),
                      uint2(ox + lx, oy + ly));
        }
}
