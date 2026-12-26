// SPDX-License-Identifier: MIT
#pragma once
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <vector>
#include "../test/ycbcr_load_cases.h"
#include "../ycbcr_load.h"
#include "pack_source.h"

namespace ycbcroracle {

inline const uint16_t kKnots[513] = {
#include "../pack/srgb_knots.h"
};

inline NSString *const kValues = @"#include <metal_stdlib>\nusing namespace metal;\n"
                                 @"struct V { float4 p [[position]]; };\n"
                                 @"vertex V strip(uint i [[vertex_id]]) { V v; v.p = float4(float(i & 1) * 2 - 1, "
                                 @"float(i >> 1) * 2 - 1, 0, 1); return v; }\n"
                                 @"fragment float4 floats(V in [[stage_in]], device const float4 *k [[buffer(0)]], "
                                 @"constant uint &w [[buffer(1)]]) { return k[uint(in.p.y) * w + uint(in.p.x)]; }\n";

inline id<MTLLibrary> packLibrary(id<MTLDevice> dev, NSString *dir, NSString *file)
{
    NSString *metal = packSource(dir, file);
    if (!metal)
        return nil;
    MTLCompileOptions *exact = [MTLCompileOptions new];
    exact.mathMode = MTLMathModeSafe;
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:metal options:exact error:&e];
    if (!lib)
        fprintf(stderr, "%s: %s\n", file.UTF8String, e.localizedDescription.UTF8String);
    return lib;
}

struct GpuBase {
    id<MTLDevice> dev;
    id<MTLCommandQueue> q;
    id<MTLLibrary> values, store;
    id<MTLBuffer> encode;

    id<MTLRenderPipelineState> state(id<MTLLibrary> from, NSString *vertex, NSString *fragment, MTLPixelFormat f,
                                     MTLPixelFormat second = MTLPixelFormatInvalid)
    {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [from newFunctionWithName:vertex];
        d.fragmentFunction = [from newFunctionWithName:fragment];
        d.colorAttachments[0].pixelFormat = f;
        d.colorAttachments[1].pixelFormat = second;
        NSError *e = nil;
        id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        if (!s)
            fprintf(stderr, "state %s: %s\n", fragment.UTF8String, e.localizedDescription.UTF8String);
        return s;
    }

    id<MTLTexture> texture(MTLPixelFormat f, uint32_t w, uint32_t h, IOSurfaceRef s = nullptr, uint32_t plane = 0)
    {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f
                                                                                     width:w
                                                                                    height:h
                                                                                 mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        return s ? [dev newTextureWithDescriptor:d iosurface:s plane:plane] : [dev newTextureWithDescriptor:d];
    }

    bool run(void (^encode)(id<MTLCommandBuffer>))
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        encode(cb);
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted)
            fprintf(stderr, "  command buffer: %s\n", cb.error.localizedDescription.UTF8String);
        return cb.status == MTLCommandBufferStatusCompleted;
    }
};

struct SurfaceBase {
    CVPixelBufferRef pb = nullptr;
    IOSurfaceRef s = nullptr;

    ycbcrload::Planes read(const ycbcrload::Layout &l) const
    {
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr);
        ycbcrload::Planes p = ycbcrload::readPlanes(l, [&](uint32_t plane) {
            return static_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(s, plane));
        });
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
        return p;
    }

    void write(const ycbcrload::Layout &l, const ycbcrload::Planes &p) const
    {
        IOSurfaceLock(s, 0, nullptr);
        ycbcrload::writePlanes(l, p, [&](uint32_t plane) {
            return static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(s, plane));
        });
        IOSurfaceUnlock(s, 0, nullptr);
    }
};

inline gm20b::YcbcrFacts factsOf(const ycbcrload::Case &c, IOSurfaceRef s)
{
    gm20b::YcbcrFacts f;
    f.pixelFormat = c.format;
    f.fourcc = IOSurfaceGetPixelFormat(s);
    f.planes = uint32_t(IOSurfaceGetPlaneCount(s));
    f.width = f.surfaceWidth = uint32_t(IOSurfaceGetWidth(s));
    f.height = f.surfaceHeight = uint32_t(IOSurfaceGetHeight(s));
    const uintptr_t base = uintptr_t(IOSurfaceGetBaseAddress(s));
    for (size_t k = 0; k < 2; k++) {
        f.offset[k] = uintptr_t(IOSurfaceGetBaseAddressOfPlane(s, k)) - base;
        f.pitch[k] = uint32_t(IOSurfaceGetBytesPerRowOfPlane(s, k));
    }
    f.allocBytes = IOSurfaceGetAllocSize(s);
    f.simple = true;
    f.target = true;
    f.matrix = c.matrix;
    return f;
}

}  // namespace ycbcroracle
