// SPDX-License-Identifier: MIT
// ycbcr_load.h against this Mac's Metal, two ways.
//  - The tile: a Load of a two-plane YCbCr code target (8- and 10-bit, 4:2:0 and 4:2:2, both ranges, random planes, a 10-bit
//    word's low six bits random too) read by framebuffer fetch into an RGBA32Float attachment beside it, against
//    ycbcrLoaded; and the planes Metal stores after a pass that loads them and draws a float green through write mask
//    green, against ycbcrStoreOverLoad.
//  - The route: passes that load a two-plane YCbCr target over a CoreVideo surface of random codes and draw floats into
//    scissor rectangles (or draw nothing, or draw beside a second attachment cleared and stored), every byte of both planes.
//    Then the driver's route on this Mac's GPU: the pack's load state (pack/ycbcr.metal) into an RGBA32Float stand-in,
//    the same draws into it, and its tile-masked store states (pack/ycbcr_store.metal) into the planes through a mask of
//    the tiles the rectangles touch: its bytes must be Metal's, and so must the header's model of both. Metal's passes into
//    a packed target fault on this Mac, so a packed target's route is held to the model alone (its twin's codes, three to a
//    word). `golden` prints the FNV-1a hashes ycbcr_load_test holds the model to.
// usage: ycbcrloadoracle <pack directory> [golden]
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstring>
#include <random>
#include <vector>

#include "ycbcr_oracle_common.h"

namespace {

using ycbcroracle::factsOf;
using ycbcroracle::kKnots;
using ycbcroracle::kValues;
using ycbcroracle::packLibrary;

struct Gpu : ycbcroracle::GpuBase {
    id<MTLLibrary> load;

    // A pass loading `target` that draws `values` (w texels a row) in `rect`, or nothing, beside a cleared second attachment
    bool drawn(id<MTLTexture> target, MTLLoadAction load, id<MTLRenderPipelineState> s, id<MTLBuffer> values,
               uint32_t w, const MTLScissorRect *rect, bool second)
    {
        id<MTLTexture> other =
            second ? texture(MTLPixelFormatRGBA8Unorm, uint32_t(target.width), uint32_t(target.height)) : nil;
        return run(^(id<MTLCommandBuffer> cb) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = load;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[1].texture = other;
            rp.colorAttachments[1].loadAction = MTLLoadActionClear;
            rp.colorAttachments[1].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            if (rect) {
                uint32_t width = w;
                [e setRenderPipelineState:s];
                [e setScissorRect:*rect];
                [e setFragmentBuffer:values offset:0 atIndex:0];
                [e setFragmentBytes:&width length:4 atIndex:1];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            }
            [e endEncoding];
        });
    }

    // A pass of `s` into `target` over the whole of it, `load` kept where it discards
    bool full(id<MTLTexture> target, id<MTLRenderPipelineState> s, NSArray<id<MTLTexture>> *textures, const void *shape,
              size_t bytes, const gm20b::TileMap *tiles, bool srgb)
    {
        return run(^(id<MTLCommandBuffer> cb) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:s];
            for (NSUInteger i = 0; i < textures.count; i++)
                [e setFragmentTexture:textures[i] atIndex:i];
            [e setFragmentBytes:shape length:bytes atIndex:0];
            if (srgb)
                [e setFragmentBuffer:encode offset:0 atIndex:gm20b::kSrgbEncodeSlot];
            if (tiles)
                [e setFragmentBytes:tiles length:sizeof *tiles atIndex:gm20b::kYcbcrTilesSlot];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e endEncoding];
        });
    }
};

struct Surface : ycbcroracle::SurfaceBase {
    ycbcrload::Planes saved;
};

Surface makeSurface(const ycbcrload::Case &c, uint32_t w, uint32_t h)
{
    Surface out;
    NSDictionary *attrs =
        @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{},
          (id)kCVPixelBufferMetalCompatibilityKey : @YES};
    if (!CVPixelBufferCreate(nullptr, w, h, c.fourcc, (__bridge CFDictionaryRef)attrs, &out.pb))
        out.s = CVPixelBufferGetIOSurface(out.pb);
    if (out.s && c.matrix)
        IOSurfaceSetValue(out.s, CFSTR("IOSurfaceYCbCrMatrix"), (__bridge CFStringRef) @(c.matrix));
    return out;
}

struct Tally {
    uint64_t cases = 0, gm20bOff = 0, modelOff = 0, packedOff = 0, failed = 0, unsteady = 0, undefined = 0;
};

// One arm: Metal's pass, the raw route on this GPU and the model, each byte of the planes
void arm(Gpu &g, const ycbcrload::Case &c, const Surface &s, const gm20b::YcbcrPlan &plan, const ycbcrload::Layout &l,
         const ycbcrload::Arm &a, const std::vector<float> &values, Tally &t, const char *name)
{
    const uint32_t w = l.width, h = l.height;
    const ycbcrload::Planes before = s.saved;
    const ycbcrload::Planes model = ycbcrload::modelPass(c, plan, l, before, values, a, kKnots);
    id<MTLBuffer> valueBuffer = [g.dev newBufferWithBytes:values.data()
                                                   length:values.size() * 4
                                                  options:MTLResourceStorageModeShared];
    const MTLScissorRect rect = {a.x, a.y, a.w, a.h};
    ycbcrload::Planes metal;
    const bool packed = plan.store.packed != 0;
    const ycbcrload::Planes undefined = ycbcrload::tileOrderUndefined(l, plan.store, a);
    for (const std::vector<uint8_t> &plane : undefined)
        t.undefined += uint64_t(std::count(plane.begin(), plane.end(), 1));
    if (!packed) {
        id<MTLTexture> target = g.texture(MTLPixelFormat(c.format), w, h, s.s);
        id<MTLRenderPipelineState> floats = g.state(g.values, @"strip", @"floats", MTLPixelFormat(c.format),
                                                    a.second ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatInvalid);
        // Metal's pass twice over the same planes: an arm whose two runs store different defined bytes is no reference
        ycbcrload::Planes again;
        for (ycbcrload::Planes *into : {&metal, &again}) {
            s.write(l, before);
            if (!g.drawn(target, MTLLoadActionLoad, floats, valueBuffer, w, a.draws ? &rect : nullptr, a.second)) {
                t.failed++;
                return;
            }
            *into = s.read(l);
        }
        if (const uint64_t moved = ycbcrload::bytesOff(metal, again, &undefined)) {
            t.unsteady++;
            printf("  %s %s: Metal stored %llu defined bytes differently on a second run: no reference\n", name,
                   a.label, (unsigned long long)moved);
            return;
        }
    }
    s.write(l, before);
    id<MTLTexture> luma = g.texture(MTLPixelFormat(plan.lumaFormat), plan.lumaWidth, h, s.s, 0);
    id<MTLTexture> chroma = g.texture(MTLPixelFormat(plan.chromaFormat), plan.chromaWidth, plan.chromaHeight, s.s, 1);
    id<MTLTexture> standIn = g.texture(MTLPixelFormatRGBA32Float, w, h);
    NSString *load = [@(gm20b::ycbcrLoadState(plan.output)) substringFromIndex:10];
    bool ok = g.full(standIn, g.state(g.load, @"ycbcr_vert", load, MTLPixelFormatRGBA32Float), @[ luma, chroma ],
                     plan.shape, sizeof plan.shape, nullptr, false);
    ok = ok && g.drawn(standIn, MTLLoadActionLoad, g.state(g.values, @"strip", @"floats", MTLPixelFormatRGBA32Float),
                       valueBuffer, w, a.draws ? &rect : nullptr, false);
    const std::vector<uint8_t> mask = ycbcrload::tileMask(l, a);
    const gm20b::TileMap tiles = gm20b::tileMap({}, gm20b::reachTiles(w), gm20b::reachTiles(h));
    if (ok && a.draws) {
        id<MTLTexture> reach = g.texture(MTLPixelFormatR8Uint, tiles.tilesX, tiles.tilesY);
        [reach replaceRegion:MTLRegionMake2D(0, 0, tiles.tilesX, tiles.tilesY)
                 mipmapLevel:0
                   withBytes:mask.data()
                 bytesPerRow:tiles.tilesX];
        for (const bool c2 : {false, true}) {
            id<MTLTexture> plane = c2 ? chroma : luma;
            NSMutableArray<id<MTLTexture>> *bound = [NSMutableArray arrayWithObjects:standIn, reach, nil];
            if (packed) {
                id<MTLTexture> kept = g.texture(MTLPixelFormatR32Uint, uint32_t(plane.width), uint32_t(plane.height));
                ok = ok && g.run(^(id<MTLCommandBuffer> cb) {
                    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                    [b copyFromTexture:plane toTexture:kept];
                    [b endEncoding];
                });
                [bound addObject:kept];
            }
            NSString *store = [@(gm20b::ycbcrMaskedStoreState(c2, plan.store)) substringFromIndex:16];
            ok = ok && g.full(plane, g.state(g.store, @"ycbcr_store_vert", store, plane.pixelFormat), bound,
                              &plan.store, sizeof plan.store, &tiles, plan.store.srgb != 0);
        }
    }
    if (!ok) {
        t.failed++;
        return;
    }
    const ycbcrload::Planes raw = s.read(l);
    t.cases++;
    const uint64_t gm20bOff = packed ? ycbcrload::bytesOff(raw, model) : ycbcrload::bytesOff(raw, metal, &undefined);
    const uint64_t modelOff = packed ? 0 : ycbcrload::bytesOff(model, metal, &undefined);
    (packed ? t.packedOff : t.gm20bOff) += gm20bOff;
    t.modelOff += modelOff;
    if (gm20bOff || modelOff)
        printf("  %s %s: raw route %llu bytes off %s, model %llu off Metal (%llu bytes moved by Metal)\n", name,
               a.label, (unsigned long long)gm20bOff, packed ? "the model" : "Metal", (unsigned long long)modelOff,
               (unsigned long long)(packed ? 0 : ycbcrload::bytesOff(metal, before)));
}

NSString *const kFetch = @"#include <metal_stdlib>\nusing namespace metal;\n"
                         @"struct V { float4 p [[position]]; };\n"
                         @"vertex V strip(uint i [[vertex_id]]) { V v; v.p = float4(float(i & 1) * 2 - 1, "
                         @"float(i >> 1) * 2 - 1, 0, 1); return v; }\n"
                         @"struct O { float4 seen [[color(1)]]; };\n"
                         @"fragment O fetch(V in [[stage_in]], half4 c [[color(0)]]) { O o; o.seen = float4(c); "
                         @"return o; }\n"
                         @"fragment float4 green(V in [[stage_in]]) { return float4(0, in.p.x * 0.0123f, 0, 1); }\n";

struct Fetched {
    uint32_t texels = 0, texelsOff = 0, codes = 0, codesOff = 0;
};

// The codes of a code target's planes in `s` (w x h texels, cw x ch chroma pairs): a byte, or a 16-bit word's high ten bits
void codesOf(IOSurfaceRef s, uint32_t bytes, uint32_t w, uint32_t h, uint32_t cw, uint32_t ch,
             std::vector<uint16_t> &luma, std::vector<uint16_t> &chroma)
{
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr);
    for (size_t plane = 0; plane < 2; plane++) {
        const uint8_t *b = static_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(s, plane));
        const size_t stride = IOSurfaceGetBytesPerRowOfPlane(s, plane);
        const uint32_t codes = plane ? cw * 2 : w, rows = plane ? ch : h;
        std::vector<uint16_t> &out = plane ? chroma : luma;
        out.clear();
        for (uint32_t y = 0; y < rows; y++)
            for (uint32_t x = 0; x < codes; x++)
                out.push_back(bytes == 2 ? uint16_t((b[y * stride + 2 * x] | b[y * stride + 2 * x + 1] << 8) >> 6)
                                         : b[y * stride + x]);
    }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
}

// One code target's tile after a Load, and its planes after a Load and a luma-only draw, against the rule
void fetchedTarget(Gpu &g, id<MTLLibrary> lib, uint32_t format, OSType fourcc, bool down, uint32_t bytes,
                   std::mt19937 &rng, Fetched &t)
{
    constexpr uint32_t W = 64, H = 32;
    CVPixelBufferRef pb = nullptr;
    NSDictionary *attrs =
        @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{},
          (id)kCVPixelBufferMetalCompatibilityKey : @YES};
    if (CVPixelBufferCreate(nullptr, W, H, fourcc, (__bridge CFDictionaryRef)attrs, &pb)) {
        printf("no surface %u\n", format);
        t.texelsOff++;
        return;
    }
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    const gm20b::YcbcrCodeTarget target = {bytes == 2 ? 1023u : 255u, down};
    const uint32_t cw = W / 2, ch = down ? H / 2 : H;
    IOSurfaceLock(s, 0, nullptr);
    for (size_t plane = 0; plane < 2; plane++) {
        uint8_t *b = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(s, plane));
        const size_t stride = IOSurfaceGetBytesPerRowOfPlane(s, plane);
        for (uint32_t y = 0; y < (plane ? ch : H); y++)
            for (uint32_t x = 0; x < (plane ? cw * 2 : W) * bytes; x++)
                b[y * stride + x] = uint8_t(rng());
    }
    IOSurfaceUnlock(s, 0, nullptr);
    std::vector<uint16_t> luma, chroma;
    codesOf(s, bytes, W, H, cw, ch, luma, chroma);
    id<MTLTexture> code = g.texture(MTLPixelFormat(format), W, H, s);
    id<MTLTexture> seen = g.texture(MTLPixelFormatRGBA32Float, W, H);
    id<MTLRenderPipelineState> fetch =
        g.state(lib, @"strip", @"fetch", MTLPixelFormat(format), MTLPixelFormatRGBA32Float);
    const bool fetched = code && fetch && g.run(^(id<MTLCommandBuffer> cb) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = code;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        rp.colorAttachments[1].texture = seen;
        rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:fetch];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
    });
    std::vector<float> got(W * H * 4), want(W * H * 4);
    if (fetched) {
        [seen getBytes:got.data() bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        gm20b::ycbcrLoaded(target, luma.data(), chroma.data(), W, H, want.data());
        for (uint32_t i = 0; i < W * H; i++)
            t.texelsOff += memcmp(&got[4 * i], &want[4 * i], 16) != 0;
    } else {
        t.texelsOff += W * H;
    }
    t.texels += W * H;
    MTLRenderPipelineDescriptor *masked = [MTLRenderPipelineDescriptor new];
    masked.vertexFunction = [lib newFunctionWithName:@"strip"];
    masked.fragmentFunction = [lib newFunctionWithName:@"green"];
    masked.colorAttachments[0].pixelFormat = MTLPixelFormat(format);
    masked.colorAttachments[0].writeMask = MTLColorWriteMaskGreen;
    id<MTLRenderPipelineState> green = [g.dev newRenderPipelineStateWithDescriptor:masked error:nil];
    const bool drawn = code && green && g.run(^(id<MTLCommandBuffer> cb) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = code;
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:green];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
    });
    std::vector<float> greens(W * H);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            greens[y * W + x] = (float(x) + 0.5f) * 0.0123f;
    std::vector<uint16_t> lumaWant(W * H), chromaWant(cw * ch * 2), lumaGot, chromaGot;
    gm20b::ycbcrStoreOverLoad(target, luma.data(), chroma.data(), greens.data(), W, H, lumaWant.data(),
                              chromaWant.data());
    codesOf(s, bytes, W, H, cw, ch, lumaGot, chromaGot);
    for (size_t i = 0; i < lumaWant.size(); i++)
        t.codesOff += !drawn || lumaGot[i] != lumaWant[i];
    for (size_t i = 0; i < chromaWant.size(); i++)
        t.codesOff += !drawn || chromaGot[i] != chromaWant[i];
    t.codes += uint32_t(lumaWant.size() + chromaWant.size());
    CVPixelBufferRelease(pb);
}

Fetched fetchedLoads(Gpu &g)
{
    Fetched t;
    id<MTLLibrary> lib = [g.dev newLibraryWithSource:kFetch options:nil error:nil];

    struct Config {
        uint32_t format;
        OSType fourcc;
        bool down;
        uint32_t bytes;
    };

    const Config configs[] = {{540, '420v', true, 1},  {540, '420f', true, 1}, {541, '422v', false, 1},
                              {541, '422f', false, 1}, {543, 'x420', true, 2}, {543, 'xf20', true, 2},
                              {544, 'x422', false, 2}, {544, 'xf22', false, 2}};
    std::mt19937 rng(7);
    for (const Config &c : configs)
        for (int seed = 0; seed < 4; seed++)
            fetchedTarget(g, lib, c.format, c.fourcc, c.down, c.bytes, rng, t);
    return t;
}

}  // namespace

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: ycbcrloadoracle <pack directory> [golden]\n");
            return 2;
        }
        Gpu g;
        g.dev = MTLCreateSystemDefaultDevice();
        g.q = [g.dev newCommandQueue];
        NSError *e = nil;
        g.values = [g.dev newLibraryWithSource:kValues options:nil error:&e];
        g.load = packLibrary(g.dev, @(argv[1]), @"ycbcr.metal");
        g.store = packLibrary(g.dev, @(argv[1]), @"ycbcr_store.metal");
        if (!g.values || !g.load || !g.store)
            return 1;
        uint16_t encode[gm20b::kYcbcrSrgbSteps + 1];
        gm20b::ycbcrSrgbEncodeTable(kKnots, encode);
        g.encode = [g.dev newBufferWithBytes:encode length:sizeof encode options:MTLResourceStorageModeShared];
        const bool golden = argc > 2 && !strcmp(argv[2], "golden");
        Tally t;
        for (const ycbcrload::Case &c : golden ? ycbcrload::goldenCases() : ycbcrload::cases())
            for (const ycbcrload::Size &size : ycbcrload::sizes(golden)) {
                Surface s = makeSurface(c, size[0], size[1]);
                gm20b::YcbcrPlan plan;
                if (!s.s || gm20b::planYcbcr(factsOf(c, s.s), plan)) {
                    printf("%s: no surface or plan\n", ycbcrload::name(c, size).c_str());
                    continue;
                }
                const ycbcrload::Layout l = ycbcrload::layoutOf(plan, size[0], size[1]);
                s.saved = ycbcrload::randomPlanes(l, c.format * 131 + size[0]);
                const std::vector<float> values = ycbcrload::drawnValues(size[0] * size[1], c.format * 7 + size[1]);
                const std::string name = ycbcrload::name(c, size);
                if (golden) {
                    const ycbcrload::Arm a = ycbcrload::kGoldenArm;
                    arm(g, c, s, plan, l, a, values, t, name.c_str());
                    s.write(l, s.saved);
                    id<MTLTexture> target = g.texture(MTLPixelFormat(c.format), size[0], size[1], s.s);
                    id<MTLBuffer> v = [g.dev newBufferWithBytes:values.data()
                                                         length:values.size() * 4
                                                        options:MTLResourceStorageModeShared];
                    const MTLScissorRect rect = {a.x, a.y, a.w, a.h};
                    if (plan.store.packed || !g.drawn(target, MTLLoadActionLoad,
                                                      g.state(g.values, @"strip", @"floats", MTLPixelFormat(c.format)),
                                                      v, size[0], &rect, false))
                        continue;
                    printf("{%u, '%s', %s, 0x%016llxull},\n", c.format, ycbcrload::fourccText(c.fourcc).c_str(),
                           c.matrix ? ("\"" + std::string(c.matrix) + "\"").c_str() : "nullptr",
                           (unsigned long long)ycbcrload::hash(s.read(l)));
                    continue;
                }
                for (const ycbcrload::Arm &a : ycbcrload::arms(size[0], size[1]))
                    arm(g, c, s, plan, l, a, values, t, name.c_str());
                CVPixelBufferRelease(s.pb);
            }
        printf(
            "%llu passes: raw route %llu bytes off Metal, model %llu off Metal, packed route %llu off the model, %llu "
            "failed, %llu without a steady reference; %llu chroma bytes left out as Metal leaves them undefined (a "
            "block mixing another stored tile's)\n",
            (unsigned long long)t.cases, (unsigned long long)t.gm20bOff, (unsigned long long)t.modelOff,
            (unsigned long long)t.packedOff, (unsigned long long)t.failed, (unsigned long long)t.unsteady,
            (unsigned long long)t.undefined);
        if (golden)
            return t.gm20bOff || t.modelOff || t.packedOff || t.failed;
        const Fetched f = fetchedLoads(g);
        printf("%s: %u texels loaded from two-plane YCbCr code targets, %u off the rule; %u codes stored over a load "
               "through write mask green, %u off\n",
               g.dev.name.UTF8String, f.texels, f.texelsOff, f.codes, f.codesOff);
        return t.gm20bOff || t.modelOff || t.packedOff || t.failed || f.texelsOff || f.codesOff || !f.texels;
    }
}
