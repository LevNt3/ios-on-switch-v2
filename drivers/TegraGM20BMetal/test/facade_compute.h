// SPDX-License-Identifier: MIT
// Compute on the facade over the kernel model (facade_harness.h): a library of `kKernels` kernel functions, each
// in the pack for one threadgroup shape of its own (kernel i: i + 1 threads wide), so the facade names each function's AIR
// and keys its states as on the device.
#pragma once
#include "facade_harness.h"
#include "made_metallib.h"
#include "../compute_key.h"
#include "../metallib.h"
#include <string>
#include <vector>

// A function of no device's library: what another device's function is to the facade
@interface HarnessFunction : NSObject {
@public
    NSString *_name;
}
@end
@implementation HarnessFunction

- (NSString *)name
{
    return _name;
}

- (MTLFunctionType)functionType
{
    return MTLFunctionTypeKernel;
}

@end

namespace harness {

constexpr uint32_t kKernels = 8;
// The usage bit Core Animation gives a surface its blur kernels write through imageblock slices, with no ShaderWrite
// (24B119 CA::OGL::MetalContext::create_surface_with_properties 0x1843eaac8, for a BlurStateCompute's surfaces and,
// where the device is not Apple7's family, its variable blur's pyramid; heap_classes.h kBlockWritesOnly)
constexpr MTLTextureUsage kBlockWritesUsage = MTLTextureUsage(0x10000);
constexpr uint8_t kKernelSeed = 0x40;

inline std::string kernelName(uint32_t i)
{
    return "k" + std::to_string(i);
}

inline std::string kernelLibrary()
{
    std::vector<std::string> names;
    for (uint32_t i = 0; i < kKernels; i++)
        names.push_back(kernelName(i));
    return made_metallib::universal(names, kKernelSeed, 0xEE, std::vector<uint8_t>(kKernels, 2));
}

// QMDV01_07's CTA_THREAD_DIMENSION0-2 (clb1c0qmd.h, bits 592-639): words 18 (high half) and 19
constexpr uint32_t kThreadsWord = 18;

// Kernel i's pack record for a state made with `maxThreads` and no constants, dispatched i + 1 threads wide: its QMD names
// the shape, the field a launch is told apart by
inline gm20b::PackKernel kernelRecord(uint32_t i, uint32_t maxThreads)
{
    gm20b::AirHash air;
    air.fill(uint8_t(kKernelSeed + i));
    const uint32_t threads[3] = {i + 1, 1, 1};
    const std::string key = gm20b::computeKey(air, "", maxThreads, false, threads, "", "", "");
    gm20b::PackKernel k = {};
    k.keyHash = gm20b::computeKeyHash(key);
    k.regionWord = -1;
    k.qmd[kThreadsWord] = (i + 1) << 16;
    k.qmd[kThreadsWord + 1] = 1 | 1 << 16;
    return k;
}

// Kernel `i`'s state key's hash: what the pack holds its facts and its reflection by
inline uint64_t kernelStateHash(uint32_t i, uint32_t maxThreads)
{
    gm20b::AirHash air;
    air.fill(uint8_t(kKernelSeed + i));
    const std::string key = gm20b::computeStateKey(air, "", maxThreads, false);
    return gm20b::Pack::fnv(key.data(), key.size());
}

// Kernel `i`'s compute state's answers as the pack holds them (PackComputeFacts), so its creation asks no compiler
inline gm20b::PackComputeFacts kernelFacts(uint32_t i, uint32_t maxThreads)
{
    return {kernelStateHash(i, maxThreads), 1024, 32, 0, 0};
}

// Kernel 0's record as Core Animation's compute blur dispatches a kernel: `threads` a threadgroup, made for a `block`
// imageblock, reading BGRA8 texture 0 and writing BGRA8 texture 1
inline gm20b::PackKernel blurRecord(uint32_t maxThreads, const uint32_t threads[3], const uint32_t block[2])
{
    gm20b::AirHash air;
    air.fill(kKernelSeed);
    const gm20b::BoundTexture bound[2] = {{0, MTLPixelFormatBGRA8Unorm, MTLTextureType2D, 1, 1, {2, 3, 4, 5}},
                                          {1, MTLPixelFormatBGRA8Unorm, MTLTextureType2D, 1, 1, {2, 3, 4, 5}}};
    gm20b::PackKernel k = {};
    k.keyHash = gm20b::computeKeyHash(gm20b::computeKey(air, "", maxThreads, false, threads, "",
                                                        gm20b::computeTextures(bound, 2), "", false,
                                                        gm20b::computeImageblock(block)));
    k.regionWord = -1;
    k.qmd[kThreadsWord] = threads[0] << 16;
    k.qmd[kThreadsWord + 1] = threads[1] | threads[2] << 16;
    k.entries = 2;
    k.setBytes = 32;
    for (uint8_t i = 0; i < 2; ++i)
        k.entry[i] = {uint16_t(16 * i), uint8_t(gm20b::KernelTexture), i, 0};
    k.readOnlyEntries = 1u << 0;
    return k;
}

// What a pyramid kernel's record is keyed and bound over: the source's and the pyramid's formats as the facade keys them,
// and the header word 0 the record's view of each names (PackKernelEntry::window; 0: the texture's own header)
struct PyramidFormats {
    uint64_t source = MTLPixelFormatBGRA8Unorm, pyramid = MTLPixelFormatBGRA8Unorm;
    uint32_t sourceWindow = 0, viewWindow = 0;
};

// Kernel `i`'s key and record as Core Animation's variable blur dispatches a kernel over its pyramid of `levels` levels
// (24B119 create_variable_blur_mip_surface): `threads` a threadgroup, made for a `block` imageblock, reading texture 0
// (of `sourceLevels` levels: the base copy's source of one, the downsample's pyramid) and storing texture 1's levels,
// each through a view of its own (pack.h kernelLevelView)
inline std::string pyramidKey(uint32_t i, uint32_t maxThreads, const uint32_t threads[3], const uint32_t block[2],
                              uint32_t sourceLevels, uint32_t levels, const PyramidFormats &f = {})
{
    gm20b::AirHash air;
    air.fill(uint8_t(kKernelSeed + i));
    const gm20b::BoundTexture bound[2] = {{0, f.source, MTLTextureType2D, sourceLevels, 1, {2, 3, 4, 5}},
                                          {1, f.pyramid, MTLTextureType2D, levels, 1, {2, 3, 4, 5}}};
    return gm20b::computeKey(air, "", maxThreads, false, threads, "", gm20b::computeTextures(bound, 2), "", false,
                             gm20b::computeImageblock(block));
}

inline gm20b::PackKernel pyramidRecord(uint32_t i, uint32_t maxThreads, const uint32_t threads[3],
                                       const uint32_t block[2], uint32_t sourceLevels, uint32_t levels,
                                       const PyramidFormats &f = {})
{
    gm20b::PackKernel k = {};
    k.keyHash = gm20b::computeKeyHash(pyramidKey(i, maxThreads, threads, block, sourceLevels, levels, f));
    k.regionWord = -1;
    k.qmd[kThreadsWord] = threads[0] << 16;
    k.qmd[kThreadsWord + 1] = threads[1] | threads[2] << 16;
    k.entries = uint8_t(1 + levels);
    k.setBytes = uint16_t(16 + 4 * levels);
    k.entry[0] = {0, uint8_t(gm20b::KernelTexture), 0, f.sourceWindow};
    for (uint32_t level = 0; level < levels; ++level)
        k.entry[1 + level] = {uint16_t(16 + 4 * level), gm20b::kernelLevelView(level), 1, f.viewWindow};
    k.readOnlyEntries = 1u << 0;
    return k;
}

// Core Animation's pyramid as 24B119 records it where the device is not Apple7's family, in one compute encoder
// (create_variable_blur_mip_surface 0x1845db65c to 0x1845db760, then 0x1845daf18 to 0x1845db100): the base copy of
// `source` into `pyramid`'s levels 0 and 1 (20 by 20 threads a group over 32 by 32 texels, a 32 by 32 imageblock), then
// the pyramid at slots 0 and 1 and a dispatch a level from 2 on (16 by 16 threads over 16 by 32 texels, a 16 by 32
// imageblock), each with 16 bytes of `uniforms` naming the level it reads, the one it stores, its size and that
// size's reciprocal
constexpr uint32_t kPyramidCopyThreads[3] = {20, 20, 1}, kPyramidCopyBlock[2] = {32, 32};
constexpr uint32_t kPyramidStepThreads[3] = {16, 16, 1}, kPyramidStepBlock[2] = {16, 32};

enum PyramidCall {
    PyramidState,
    PyramidTexture,
    PyramidImageblock,
    PyramidBuffer,
    PyramidDispatch,       // after a state or a texture changed: the encoder looks its kernel up
    PyramidDispatchAgain,  // the kernel of the dispatch before
    kPyramidCalls
};

// `step(which, call)` makes each call
template <typename Step>
void encodePyramid(id<MTLComputeCommandEncoder> e, id<MTLComputePipelineState> copy, id<MTLComputePipelineState> down,
                   id<MTLTexture> source, id<MTLTexture> pyramid, id<MTLBuffer> uniforms, Step &&step)
{
    struct Level {
        uint16_t from, to, width, height;
        float perWidth, perHeight;
    };

    step(PyramidState, [&] {
        [e setComputePipelineState:copy];
    });
    step(PyramidTexture, [&] {
        [e setTexture:source atIndex:0];
    });
    step(PyramidTexture, [&] {
        [e setTexture:pyramid atIndex:1];
    });
    step(PyramidImageblock, [&] {
        [e setImageblockWidth:kPyramidCopyBlock[0] height:kPyramidCopyBlock[1]];
    });
    step(PyramidBuffer, [&] {
        [e setBuffer:uniforms offset:0 atIndex:0];
    });
    step(PyramidDispatch, [&] {
        [e dispatchThreadgroups:MTLSizeMake((pyramid.width + 31) / 32, (pyramid.height + 31) / 32, 1)
            threadsPerThreadgroup:MTLSizeMake(kPyramidCopyThreads[0], kPyramidCopyThreads[1], 1)];
    });
    step(PyramidState, [&] {
        [e setComputePipelineState:down];
    });
    step(PyramidTexture, [&] {
        [e setTexture:pyramid atIndex:0];
    });
    step(PyramidTexture, [&] {
        [e setTexture:pyramid atIndex:1];
    });
    step(PyramidImageblock, [&] {
        [e setImageblockWidth:kPyramidStepBlock[0] height:kPyramidStepBlock[1]];
    });
    const auto halved = [](NSUInteger side) {
        return side > 3 ? side / 2 : NSUInteger(1);
    };
    NSUInteger width = halved(pyramid.width), height = halved(pyramid.height);
    for (NSUInteger level = 2; level < pyramid.mipmapLevelCount; ++level) {
        width = halved(width);
        height = halved(height);
        Level *named = static_cast<Level *>(uniforms.contents) + level;
        *named = {uint16_t(level - 1), uint16_t(level), uint16_t(width), uint16_t(height), 1.0f / width, 1.0f / height};
        step(PyramidBuffer, [&] {
            [e setBuffer:uniforms offset:level * sizeof(Level) atIndex:0];
        });
        step(level == 2 ? PyramidDispatch : PyramidDispatchAgain, [&] {
            [e dispatchThreadgroups:MTLSizeMake((width + 15) / 16, (height + 31) / 32, 1)
                threadsPerThreadgroup:MTLSizeMake(kPyramidStepThreads[0], kPyramidStepThreads[1], 1)];
        });
    }
}

inline uint32_t kernelOfQmd(const uint32_t *qmd)
{
    return (qmd[kThreadsWord] >> 16) - 1;
}

// The compute launches (NVB1C0_SEND_PCAS_A on the compute subchannel) of every job submitted from `first` on
inline uint32_t computeLaunches(size_t first)
{
    constexpr uint32_t kCompute = 1, kSendPcasA = 0x02b4;
    uint32_t n = 0;
    kernel_model::forEachJobMethod(first, [&](uint32_t sub, uint32_t m, uint32_t) {
        n += sub == kCompute && m == kSendPcasA;
    });
    return n;
}

inline uint32_t defaultMaxThreads()
{
    return uint32_t([MTLComputePipelineDescriptor new].maxTotalThreadsPerThreadgroup);
}

inline id<MTLLibrary> openKernelLibrary(id<MTLDevice> device, bool completeStates = true)
{
    if (completeStates)
        metal_complete_states(dir().c_str());
    const std::string bytes = kernelLibrary();
    dispatch_data_t data = dispatch_data_create(bytes.data(), bytes.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    EXPECT_TRUE(library != nil) << (error.description.UTF8String ?: "");
    return library;
}

inline id<MTLComputePipelineState> makeKernelState(id<MTLDevice> device, id<MTLLibrary> library, uint32_t index)
{
    NSError *error = nil;
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [library newFunctionWithName:@(kernelName(index).c_str())];
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:d
                                                                              options:MTLPipelineOptionNone
                                                                           reflection:nil
                                                                                error:&error];
    EXPECT_TRUE(state != nil) << index << ": " << (error.description.UTF8String ?: "");
    return state;
}

inline void openKernelStates(id<MTLDevice> device, id<MTLComputePipelineState> __strong *states, uint32_t count,
                             bool warm = false)
{
    id<MTLLibrary> library = openKernelLibrary(device);
    ASSERT_TRUE(library != nil);
    for (uint32_t i = 0; i < count; i++) {
        states[i] = makeKernelState(device, library, i);
        ASSERT_TRUE(states[i] != nil);
    }
    if (!warm)
        return;
    id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    for (uint32_t i = 0; i < count; i++) {
        [e setComputePipelineState:states[i]];
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(i + 1, 1, 1)];
    }
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
}

}  // namespace harness
