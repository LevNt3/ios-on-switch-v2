// SPDX-License-Identifier: MIT
#pragma once
#import <Metal/Metal.h>
#include <cstdint>
#include "pipeline_fields.h"
#include "texture_shape.h"

struct SwitchMetalTexDesc {
    gm20b::shapes::TextureShape shape{};
    MTLResourceOptions resourceOptions = 0;
    MTLTextureCompressionType compressionType = MTLTextureCompressionTypeLossless;
    MTLTextureSwizzleChannels swizzle{};
    MTLCPUCacheMode cpuCacheMode = MTLCPUCacheModeDefaultCache;
    MTLHazardTrackingMode hazardTrackingMode = MTLHazardTrackingModeDefault;
    bool allowGPUOptimizedContents = false;

    bool operator==(const SwitchMetalTexDesc &o) const
    {
        return shape.width == o.shape.width && shape.height == o.shape.height && shape.depth == o.shape.depth &&
               shape.levels == o.shape.levels && shape.samples == o.shape.samples && shape.array == o.shape.array &&
               shape.usage == o.shape.usage && shape.rotation == o.shape.rotation && shape.format == o.shape.format &&
               shape.type == o.shape.type && shape.storage == o.shape.storage &&
               resourceOptions == o.resourceOptions && compressionType == o.compressionType &&
               swizzle.red == o.swizzle.red && swizzle.green == o.swizzle.green && swizzle.blue == o.swizzle.blue &&
               swizzle.alpha == o.swizzle.alpha && cpuCacheMode == o.cpuCacheMode &&
               hazardTrackingMode == o.hazardTrackingMode &&
               allowGPUOptimizedContents == o.allowGPUOptimizedContents;
    }
};

struct SwitchMetalRenderPipelinePod {
    bool valid = false;
    __unsafe_unretained NSString *label = nil;
    __unsafe_unretained id<MTLFunction> vertexFunction = nil;
    __unsafe_unretained id<MTLFunction> fragmentFunction = nil;
    __unsafe_unretained MTLLinkedFunctions *vertexLinkedFunctions = nil;
    __unsafe_unretained MTLLinkedFunctions *fragmentLinkedFunctions = nil;
    uint64_t maxTessellationFactor = 16;
    bool alphaToOne = false;
    gm20b::PipelineFields fields;
};

void gm20bReadTexDesc(__unsafe_unretained MTLTextureDescriptor *d, SwitchMetalTexDesc &out);
MTLTextureDescriptor *gm20bInternTexDescriptor(const SwitchMetalTexDesc &desc,
                                               __unsafe_unretained MTLTextureDescriptor *source = nil,
                                               bool sourceMatchesDesc = false);
bool gm20bReadRenderPipelinePod(__unsafe_unretained MTLRenderPipelineDescriptor *d, uint64_t patchType,
                                SwitchMetalRenderPipelinePod &out);
bool gm20bReadRenderPipelineColorFormats(__unsafe_unretained MTLRenderPipelineDescriptor *d, uint32_t formats[8]);
bool gm20bReadLinkedFunctionsPod(__unsafe_unretained MTLRenderPipelineDescriptor *d,
                                 __unsafe_unretained NSArray *lists[4]);
