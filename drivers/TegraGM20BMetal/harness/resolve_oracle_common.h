// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <vector>

namespace resolveoracle {

inline constexpr NSUInteger W = 64, H = 64;

inline NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct V { float4 p [[position]]; };\n"
    @"vertex V cover(uint v [[vertex_id]]) { V o; o.p = float4((v & 1) ? 1.0 : -1.0, (v & 2) ? 1.0 : -1.0, 0, 1); "
    @"return o; }\n"
    @"fragment float4 per_sample(V in [[stage_in]], uint s [[sample_id]], constant float4 *v [[buffer(0)]], "
    @"constant uint &n [[buffer(1)]]) {\n"
    @"  uint2 p = uint2(in.p.xy); return v[(p.y * 64 + p.x) * n + s]; }\n"
    @"fragment float4 per_pixel(V in [[stage_in]], constant float4 *v [[buffer(0)]]) {\n"
    @"  uint2 p = uint2(in.p.xy); return v[p.y * 64 + p.x]; }\n";

inline id<MTLDevice> gDevice;
inline id<MTLLibrary> gLibrary;
inline id<MTLCommandQueue> gQueue;

inline id<MTLRenderPipelineState> state(MTLPixelFormat f, NSUInteger samples, const char *fragment)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [gLibrary newFunctionWithName:@"cover"];
    d.fragmentFunction = [gLibrary newFunctionWithName:@(fragment)];
    d.colorAttachments[0].pixelFormat = f;
    d.rasterSampleCount = samples;
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [gDevice newRenderPipelineStateWithDescriptor:d error:&e];
    if (!s)
        printf("no state of %lu: %s\n", (unsigned long)f, e.localizedDescription.UTF8String);
    return s;
}

inline id<MTLTexture> texture(MTLPixelFormat f, NSUInteger samples, MTLTextureUsage extraUsage = 0)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
    if (samples > 1) {
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = samples;
    }
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | extraUsage;
    return [gDevice newTextureWithDescriptor:d];
}

inline std::vector<uint8_t> bytesOf(id<MTLTexture> t, NSUInteger bpp)
{
    id<MTLBuffer> b = [gDevice newBufferWithLength:W * H * bpp options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:t
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(W, H, 1)
                        toBuffer:b
               destinationOffset:0
          destinationBytesPerRow:W * bpp
        destinationBytesPerImage:W * H * bpp];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint8_t *p = static_cast<const uint8_t *>(b.contents);
    return {p, p + W * H * bpp};
}

}  // namespace resolveoracle
