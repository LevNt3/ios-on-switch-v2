// SPDX-License-Identifier: MIT
// Zero-copy stack POD render pass descriptor parser. Reads Metal's own descriptor ivars directly on the stack with no
// [descriptor copy] and no pass cache, falling back to property getters on custom subclasses or unknown layouts.
#pragma once
#import "TegraGM20BMetalInternal.h"
#include <cstdint>

struct SwitchMetalPassDesc {
    struct Attachment {
        __unsafe_unretained id<MTLTexture> texture = nil;
        NSUInteger level = 0, slice = 0, depthPlane = 0;
        MTLLoadAction loadAction = MTLLoadActionDontCare;
        MTLStoreAction storeAction = MTLStoreActionDontCare;
        MTLClearColor clearColor = {0, 0, 0, 1};
        double clearDepth = 1.0;
        uint32_t clearStencil = 0;
        __unsafe_unretained id<MTLTexture> resolveTexture = nil;
        NSUInteger resolveLevel = 0, resolveSlice = 0, resolveDepthPlane = 0;
        MTLMultisampleDepthResolveFilter depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
        MTLMultisampleStencilResolveFilter stencilResolveFilter = MTLMultisampleStencilResolveFilterSample0;
    };

    Attachment color[8];
    Attachment depth;
    Attachment stencil;
    __unsafe_unretained id<MTLBuffer> visibilityResultBuffer = nil;
    __unsafe_unretained id<MTLRasterizationRateMap> rasterizationRateMap = nil;
    NSUInteger renderTargetWidth = 0, renderTargetHeight = 0, renderTargetArrayLength = 0;
    NSUInteger defaultRasterSampleCount = 0;
    NSUInteger numCustomSamplePositions = 0;
    bool visibilityAccumulate = false;
    bool hasCounters = false;
    bool fromPod = false;
};

// Direct POD read of a common Metal render pass descriptor with zero ObjC messages and zero allocations; false falls
// back to gm20bPassReadDesc.
bool gm20bPassReadFast(__unsafe_unretained SwitchMetalCommandBuffer *cb, __unsafe_unretained MTLRenderPassDescriptor *d,
                       __unsafe_unretained SwitchMetalRenderEncoder *e, SwitchMetalPass &facts,
                       bool *directOkOut = nullptr);

// Full stack POD read of any MTLRenderPassDescriptor (resolves, levels, slices, 3D depth planes, array length,
// rasterization rate maps, custom sample positions, counters, defaultRasterSampleCount, depth/stencil) without copying
// or mutating `d`.
void gm20bPassReadDesc(__unsafe_unretained MTLRenderPassDescriptor *d, SwitchMetalPassDesc &out);
