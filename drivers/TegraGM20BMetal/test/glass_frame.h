// SPDX-License-Identifier: MIT
// A render server's frame shaped like Control Center's under Liquid Glass, on the facade over the kernel model
// (facade_harness.h): about 117 encoders, each glass element copying the scene behind it, a downsample and blur chain
// that changes target every pass, and a composite back into the scene, with what such frames add in turn (Features).
// The device is the render server's (metal_prepare before its open), one a process.
#pragma once
#include "facade_compute.h"
#include "scale_frames.h"
#include "../TegraGM20BMetal.h"
#include "../xr.h"

#import <IOSurface/IOSurface.h>

#include <vector>

namespace glass_frame {

constexpr uint32_t kWidth = 640, kHeight = 360;
constexpr int kElements = 16, kLevels = 4;
constexpr MTLPixelFormat kExtendedRange = MTLPixelFormat(554);  // BGR10_XR

struct Features {
    bool heap = false;       // each element's intermediates made from a heap for it and made aliasable after it
    bool backdrop = false;   // the scene is the framebuffer's IOSurface: each element reads it, then writes it
    bool mips = false;       // one element's copy of the scene is mipmapped, its levels generated before it is read
    bool xr = false;         // a pass samples an extended-range texture nothing in the frame writes
    bool xrWritten = false;  // a pass samples an extended-range texture a blit of the frame wrote
    bool signal = false;     // a shared event signalled between two elements
    bool wait = false;       // a wait between two elements for a shared event value reached before the frame
    bool waitFirst = false;  // such a wait before the frame's first encoder
    bool waitEach = false;   // and one before every element
    bool border = false;     // a pass samples through a sampler of an opaque border
    // Core Animation's compute paths over imageblocks (24B119 compute_blur_surface, create_variable_blur_mip_surface):
    bool compute = false;       // one compute encoder of three dispatches between two elements
    bool computeChain = false;  // every element's downsamples and blurs are one compute encoder's dispatches
};

struct Opened {
    id<MTLDevice> device;
    id<MTLRenderPipelineState> state;
    id<MTLSamplerState> sampler, bordered;
    id<MTLComputePipelineState> kernel;
};

// The threads a threadgroup and the imageblock Core Animation's blur chain dispatches with
constexpr uint32_t kBlock = 32;

// A compute state of the blur kernel, each call's its own: a state learns the kernel of each shape it is dispatched in
inline id<MTLComputePipelineState> blurState(id<MTLDevice> device)
{
    const std::string kernels = harness::kernelLibrary();
    dispatch_data_t data =
        dispatch_data_create(kernels.data(), kernels.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    MTLComputePipelineDescriptor *blur = [MTLComputePipelineDescriptor new];
    blur.computeFunction = [[device newLibraryWithData:data
                                                 error:&error] newFunctionWithName:@(harness::kernelName(0).c_str())];
    return [device newComputePipelineStateWithDescriptor:blur
                                                 options:MTLPipelineOptionNone
                                              reflection:nil
                                                   error:&error];
}

// The process's render server device over a pack whose state samples fragment texture 0, that holds BGR10_XR's
// conversion state, so a texture of that format gets its stand-in, and that holds the blur kernel
inline const Opened &opened()
{
    static const Opened made = [] {
        const gm20b::PackEntry sampled = {0, gm20b::EntryTexture, 2, 0, gm20b::SamplerSlot, 0, 0};
        const uint32_t maxThreads = uint32_t([MTLComputePipelineDescriptor new].maxTotalThreadsPerThreadgroup);
        const uint32_t threads[3] = {kBlock, kBlock, 1}, block[2] = {kBlock, kBlock};
        const std::string pack = harness::writePack(
            harness::packKey(MTLPixelFormatBGRA8Unorm), {harness::blurRecord(maxThreads, threads, block)},
            {harness::kernelFacts(0, maxThreads)}, true, "",
            {{gm20b::xrConversionOf(uint32_t(kExtendedRange)), MTLPixelFormatRGBA16Float}}, {sampled});
        const std::string metallib = harness::writeMetallib();
        metal_prepare(pack.c_str(), 0);
        id<MTLDevice> device = harness::open(pack);
        if (!device)
            return Opened{};
        // the store a kernel's set is looked up through, in the pack first (TegraGM20BMetalCompute.mm)
        metal_complete_states(harness::dir().c_str());
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
        id<MTLRenderPipelineState> state =
            [device newRenderPipelineStateWithDescriptor:harness::descriptor(library, MTLPixelFormatBGRA8Unorm)
                                                   error:&error];
        MTLSamplerDescriptor *border = [MTLSamplerDescriptor new];
        border.sAddressMode = border.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        border.borderColor = MTLSamplerBorderColorOpaqueWhite;
        return Opened{device, state, [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]],
                      [device newSamplerStateWithDescriptor:border], blurState(device)};
    }();
    return made;
}

inline MTLTextureDescriptor *descriptor(MTLPixelFormat format, uint32_t width, uint32_t height, bool mipmapped = false,
                                        bool computed = false)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:mipmapped];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (computed ? harness::kBlockWritesUsage : 0);
    return d;
}

// What a frame draws into and reads besides its elements' intermediates: kept across frames, as Core Animation keeps them
struct Scene {
    std::vector<id<MTLTexture>> framebuffers;  // BGRA8 IOSurfaces, one a frame in turn
    id<MTLTexture> offscreen;                  // the scene where it is not the framebuffer
    std::vector<id<MTLTexture>> levels;        // an element's intermediates where no heap makes them
    std::vector<id<MTLTexture>> computed;      // the same, where kernels write them
    id<MTLComputePipelineState> kernel;        // the state the compute rows dispatch
    id<MTLTexture> mipped, xr, xrSource, xrCopy;
    id<MTLHeap> heap;
    id<MTLSharedEvent> signalled, waited;
    uint64_t signals = 0, waits = 0;
};

inline uint32_t levelSide(uint32_t side, int level)
{
    return std::max<uint32_t>(side >> std::min(level, kLevels - 1), 16);
}

inline Scene scene()
{
    id<MTLDevice> device = opened().device;
    Scene s;
    for (int i = 0; i < 3; i++) {
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth : @(kWidth),
            (id)kIOSurfaceHeight : @(kHeight),
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfaceBytesPerRow : @(kWidth * 4),
            (id)kIOSurfaceAllocSize : @(kWidth * 4 * kHeight),
            (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
        });
        MTLTextureDescriptor *d = descriptor(MTLPixelFormatBGRA8Unorm, kWidth, kHeight);
        d.storageMode = MTLStorageModeShared;
        s.framebuffers.push_back([device newTextureWithDescriptor:d iosurface:surface plane:0]);
        CFRelease(surface);
    }
    s.offscreen = [device newTextureWithDescriptor:descriptor(MTLPixelFormatBGRA8Unorm, kWidth, kHeight)];
    for (int level = 0; level <= kLevels; level++) {
        s.levels.push_back(
            [device newTextureWithDescriptor:descriptor(MTLPixelFormatBGRA8Unorm, levelSide(kWidth, level),
                                                        levelSide(kHeight, level))]);
        s.computed.push_back(
            [device newTextureWithDescriptor:descriptor(MTLPixelFormatBGRA8Unorm, levelSide(kWidth, level),
                                                        levelSide(kHeight, level), false, true)]);
    }
    s.mipped = [device newTextureWithDescriptor:descriptor(MTLPixelFormatBGRA8Unorm, kWidth, kHeight, true)];
    s.xr = [device newTextureWithDescriptor:descriptor(kExtendedRange, kWidth / 2, kHeight / 2)];
    s.xrSource = [device newTextureWithDescriptor:descriptor(kExtendedRange, kWidth / 2, kHeight / 2)];
    s.xrCopy = [device newTextureWithDescriptor:descriptor(kExtendedRange, kWidth / 2, kHeight / 2)];
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 64u << 20;
    hd.storageMode = MTLStorageModePrivate;
    hd.type = MTLHeapTypeAutomatic;
    s.heap = [device newHeapWithDescriptor:hd];
    s.kernel = opened().kernel;
    s.signalled = [device newSharedEvent];
    s.waited = [device newSharedEvent];
    return s;
}

// One pass into `target` (cleared, or loaded) of `draws` quads sampling `source` (nil: none) through `sampler` (nil:
// the plain one), each by setBytes under a scissor of its own, as Core Animation records them
inline void pass(id<MTLCommandBuffer> cb, id<MTLTexture> target, bool clear, id<MTLTexture> source, int draws,
                 uint32_t frame, id<MTLSamplerState> sampler = nil)
{
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = target;
    d.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    [e setRenderPipelineState:opened().state];
    if (source) {
        [e setFragmentTexture:source atIndex:0];
        [e setFragmentSamplerState:sampler ?: opened().sampler atIndex:0];
    }
    for (int i = 0; i < draws; i++) {
        const float x = float((i * 37 + frame) % 97) / 97.0f - 0.5f, y = float(i * 13 % 89) / 89.0f;
        const float vertices[16] = {x, y, 0, 1, x + 0.25f, y, 0, 1, x, y + 0.25f, 0, 1, x + 0.25f, y + 0.25f, 0, 1};
        const float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, float(frame % 7) * 0.01f, 0, 0, 1};
        const float colour[4] = {float(i % 5) / 5, 0.25f, 0.5f, 1};
        [e setVertexBytes:vertices length:sizeof vertices atIndex:0];
        [e setVertexBytes:transform length:sizeof transform atIndex:2];
        [e setFragmentBytes:colour length:sizeof colour atIndex:0];
        [e setScissorRect:MTLScissorRect{NSUInteger(i * 17 % 8), NSUInteger(i * 11 % 8), 8, 8}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
}

// One dispatch of the blur kernel over `to`, a threadgroup for each 32 by 32 block of it, as Core Animation's compute
// blur records one: the two textures, then the grid
inline void dispatch(id<MTLComputeCommandEncoder> e, id<MTLTexture> from, id<MTLTexture> to)
{
    [e setTexture:from atIndex:0];
    [e setTexture:to atIndex:1];
    [e dispatchThreadgroups:MTLSizeMake((to.width + kBlock - 1) / kBlock, (to.height + kBlock - 1) / kBlock, 1)
        threadsPerThreadgroup:MTLSizeMake(kBlock, kBlock, 1)];
}

// One compute encoder of the dispatches `chain` records, its state and imageblock size set first
template <typename Chain> void computed(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> state, Chain chain)
{
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:state];
    [e setImageblockWidth:kBlock height:kBlock];
    chain(e);
    [e endEncoding];
}

inline void midway(id<MTLCommandBuffer> cb, Scene &s, const Features &features, id<MTLTexture> dest, uint32_t frame,
                   void (^paced)(void))
{
    const auto ended = [&] {
        if (paced)
            paced();
    };
    if (features.compute) {
        computed(cb, s.kernel, [&](id<MTLComputeCommandEncoder> e) {
            for (int level = 1; level < kLevels; level++)
                dispatch(e, s.computed[size_t(level - 1)], s.computed[size_t(level)]);
        });
        ended();
    }
    if (features.signal)
        [cb encodeSignalEvent:s.signalled value:++s.signals];
    if (features.wait) {
        s.waited.signaledValue = ++s.waits;
        [cb encodeWaitForEvent:s.waited value:s.waits];
    }
    if (features.xr) {
        pass(cb, dest, false, s.xr, 1, frame);
        ended();
    }
    if (features.border) {
        pass(cb, dest, false, s.levels[0], 1, frame, opened().bordered);
        ended();
    }
    if (features.xrWritten) {
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:s.xrSource toTexture:s.xrCopy];
        [blit endEncoding];
        ended();
        pass(cb, dest, false, s.xrCopy, 1, frame);
        ended();
    }
}

// Frame `frame` of `features` recorded on `cb`; `paced` runs after each encoder ends. Its encoders: two of the scene,
// seven an element (three with computeChain: the copy, the compute encoder, the composite), one for each of mips, xr,
// border and compute, two for xrWritten, then two over the scene and the framebuffer's.
// What a feature adds beside the elements comes halfway through them, so what it stops shows in the count.
inline void record(id<MTLCommandBuffer> cb, Scene &s, const Features &features, uint32_t frame, void (^paced)(void))
{
    id<MTLTexture> framebuffer = s.framebuffers[frame % s.framebuffers.size()];
    id<MTLTexture> dest = features.backdrop ? framebuffer : s.offscreen;
    const auto ended = [&] {
        if (paced)
            paced();
    };
    const auto reachedWait = [&] {
        s.waited.signaledValue = ++s.waits;
        [cb encodeWaitForEvent:s.waited value:s.waits];
    };
    if (features.waitFirst)
        reachedWait();
    pass(cb, dest, true, nil, 4, frame);
    ended();
    pass(cb, dest, false, nil, 4, frame);
    ended();
    for (int element = 0; element < kElements; element++) {
        if (element == kElements / 2)
            midway(cb, s, features, dest, frame, paced);
        if (features.waitEach)
            reachedWait();
        std::vector<id<MTLTexture>> levels = features.computeChain ? s.computed : s.levels;
        if (features.heap)
            for (int level = 0; level <= kLevels; level++)
                levels[size_t(level)] =
                    [s.heap newTextureWithDescriptor:descriptor(MTLPixelFormatBGRA8Unorm, levelSide(kWidth, level),
                                                                levelSide(kHeight, level))];
        const bool mipped = features.mips && element == 3;
        id<MTLTexture> copy = mipped ? s.mipped : levels[0];
        pass(cb, copy, true, dest, 1, frame);
        ended();
        if (mipped) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit generateMipmapsForTexture:copy];
            [blit endEncoding];
            ended();
        }
        if (features.computeChain) {
            computed(cb, s.kernel, [&](id<MTLComputeCommandEncoder> e) {
                for (int level = 1; level < kLevels; level++)
                    dispatch(e, level == 1 ? copy : levels[size_t(level - 1)], levels[size_t(level)]);
                dispatch(e, levels[kLevels - 1], levels[kLevels]);
                dispatch(e, levels[kLevels], levels[kLevels - 1]);
            });
            ended();
        } else {
            for (int level = 1; level < kLevels; level++) {
                pass(cb, levels[size_t(level)], true, level == 1 ? copy : levels[size_t(level - 1)], 1, frame);
                ended();
            }
            pass(cb, levels[kLevels], true, levels[kLevels - 1], 1, frame);
            ended();
            pass(cb, levels[kLevels - 1], true, levels[kLevels], 1, frame);
            ended();
        }
        pass(cb, dest, false, levels[kLevels - 1], 1, frame);
        ended();
        if (features.heap)
            for (id<MTLTexture> t : levels)
                [t makeAliasable];
    }
    pass(cb, dest, false, nil, 4, frame);
    ended();
    pass(cb, dest, false, nil, 4, frame);
    ended();
    pass(cb, framebuffer, !features.backdrop, features.backdrop ? nil : dest, 1, frame);
    ended();
}

}  // namespace glass_frame
