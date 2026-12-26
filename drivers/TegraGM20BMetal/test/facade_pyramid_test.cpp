// SPDX-License-Identifier: MIT
// Core Animation's variable blur pyramid on the facade over the kernel model, call for call as 24B119's
// CA::OGL::MetalContext::create_variable_blur_mip_surface records it (facade_compute.h encodePyramid): one private
// mipmapped texture made to be rendered, sampled and written through imageblock slices, read at slot 0 and stored a
// level at a time through slot 1 in one encoder. The records name each level's view (pack.h kernelLevelView), which
// device_level_views_test.cpp holds to the headers the dispatch binds. The device is a client process's (no
// metal_prepare before its open): every process's Core Animation takes this path, not the render server's alone, whose
// device frame_budget_compute_test.cpp builds the same pyramid on.
#include "facade_compute.h"
#include "reflection_blob_writer.h"
#include "../gm20b_cache.h"
#include "MetalABI.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

using namespace harness;

constexpr uint32_t kLevels = 4, kCopy = 1, kDown = 2;

id<MTLDevice> gDevice;
id<MTLComputePipelineState> gCopy, gDown;

// The header words the engine's records of Core Animation's two kernels name (compiler_ca_compute_test.cpp): a
// descriptor's RGB10A8_2P_XR10 read by its codes (a word and an alpha byte side by side), and an RGBA16Float level
// stored through its unsigned integer twin
constexpr uint32_t kCodesWord0 = 0x60d49204, kHalfTwinWord0 = 0x58d49203;
constexpr MTLPixelFormat kHalfFloat = MTLPixelFormatRGBA16Float;
// RGB10A8_2P_XR10 and its sRGB twin: what an extended-range context's surfaces are where they keep their alpha
constexpr uint32_t kExtendedRangeSources[] = {550, 551};
// A pair the pack holds no kernel for, whose two kernels the device's compiler is held to have refused
constexpr MTLPixelFormat kUnforeseen = MTLPixelFormatRGBA8Unorm;
constexpr char kRefusal[] = "the translator's reason";

id<MTLTexture> texture(uint32_t levels, MTLTextureUsage usage, MTLPixelFormat format = MTLPixelFormatBGRA8Unorm)
{
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:96 height:64 mipmapped:levels > 1];
    d.mipmapLevelCount = levels;
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return [gDevice newTextureWithDescriptor:d];
}

// The two kernels' reflection: texture 0 read, texture 1 written, which is how the facade tells the slot a kernel
// stores (keyed by the texture's codes) from the one it samples (kernel_texture.h kernelReadsCodes)
std::string readsOneStoresTheOther()
{
    NmbReflectionNode root = {}, read = {}, stored = {};
    root.count = 2;
    for (NmbReflectionNode *n : {&read, &stored}) {
        n->kind = gm20b::ReflectionBinding;
        n->flags = 1;
        n->values[0] = MTLBindingTypeTexture;
        n->values[6] = MTLDataTypeHalf;
    }
    read.name = "source";
    stored.name = "pyramid";
    stored.values[1] = MTLBindingAccessWriteOnly;
    stored.values[2] = 1;
    for (NmbReflectionNode *n : {&root, &read, &stored})
        std::fill(std::begin(n->children), std::end(n->children), gm20b::kReflectionAbsent);
    return reflection_blob::of({root, read, stored}, {1, 2}, 1);
}

class FacadePyramid : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        const uint32_t maxThreads = uint32_t([MTLComputePipelineDescriptor new].maxTotalThreadsPerThreadgroup);
        std::vector<gm20b::PackKernel> kernels = {
            pyramidRecord(kCopy, maxThreads, kPyramidCopyThreads, kPyramidCopyBlock, 1, kLevels),
            pyramidRecord(kDown, maxThreads, kPyramidStepThreads, kPyramidStepBlock, kLevels, kLevels)};
        // an extended-range context: the pyramid is RGBA16Float (Core Animation never makes it extended-range), the
        // copy's source the surface being blurred
        kernels.push_back(pyramidRecord(kDown, maxThreads, kPyramidStepThreads, kPyramidStepBlock, kLevels, kLevels,
                                        {kHalfFloat, kHalfFloat, 0, kHalfTwinWord0}));
        for (const uint32_t source : kExtendedRangeSources)
            kernels.push_back(pyramidRecord(kCopy, maxThreads, kPyramidCopyThreads, kPyramidCopyBlock, 1, kLevels,
                                            {source, kHalfFloat, kCodesWord0, kHalfTwinWord0}));
        std::vector<gm20b::PackComputeFacts> facts = {kernelFacts(kCopy, maxThreads), kernelFacts(kDown, maxThreads)};
        const std::string reflections =
            reflection_blob::section({{kernelStateHash(kCopy, maxThreads), true, readsOneStoresTheOther()},
                                      {kernelStateHash(kDown, maxThreads), true, readsOneStoresTheOther()}});
        gDevice = open(writePack(packKey(MTLPixelFormatBGRA8Unorm), kernels, facts, true, reflections));
        ASSERT_TRUE(gDevice != nil);
        gm20b::RecordCache cache;
        ASSERT_TRUE(cache.attach(dir(), 0, 1 << 20));
        const PyramidFormats unforeseen = {kUnforeseen, kUnforeseen};
        for (const std::string &key :
             {pyramidKey(kCopy, maxThreads, kPyramidCopyThreads, kPyramidCopyBlock, 1, kLevels, unforeseen),
              pyramidKey(kDown, maxThreads, kPyramidStepThreads, kPyramidStepBlock, kLevels, kLevels, unforeseen)}) {
            gm20b::CacheKey refused;
            refused.key = "kernel | " + key;
            ASSERT_TRUE(cache.storeKernel(refused, nullptr, kRefusal));
        }
        id<MTLLibrary> library = openKernelLibrary(gDevice);
        ASSERT_TRUE(library != nil);
        gCopy = makeKernelState(gDevice, library, kCopy);
        gDown = makeKernelState(gDevice, library, kDown);
        ASSERT_TRUE(gCopy != nil && gDown != nil);
    }
};

struct Built {
    MTLCommandBufferStatus status;
    std::string path, error;
    uint32_t launched;
    size_t jobs;
};

Built build(id<MTLTexture> source, id<MTLTexture> pyramid, id<MTLBuffer> uniforms)
{
    const size_t jobs = kernel_model::model.jobs.size();
    id<MTLCommandBuffer> cb = [[gDevice newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    encodePyramid(e, gCopy, gDown, source, pyramid, uniforms, [](PyramidCall, auto &&call) {
        call();
    });
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    NSString *path = [(id)cb valueForKey:@"switchMetalPath"];
    return {cb.status, path.UTF8String ?: "", cb.error.localizedDescription.UTF8String ?: "", computeLaunches(jobs),
            kernel_model::model.jobs.size() - jobs};
}

// A kernel's first dispatch in a shape asks for its record, which ends the worker's encoding ahead of the commit
// (facade_glass_frame_test.cpp AStatesFirstDispatchInAShapeIsAskedOnceAndLaterFramesAreWhole): every pyramid after the
// first is one job
TEST_F(FacadePyramid, ThePyramidIsBuiltByItsKernelsOnTheRawPath)
{
    ASSERT_TRUE(gCopy != nil && gDown != nil);
    id<MTLTexture> source = texture(1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLBuffer> uniforms = [gDevice newBufferWithLength:256 options:MTLResourceStorageModeShared];
    bool first = true;
    for (const MTLTextureUsage writes :
         {kBlockWritesUsage, kBlockWritesUsage, MTLTextureUsage(MTLTextureUsageShaderWrite)}) {
        SCOPED_TRACE(writes);
        id<MTLTexture> pyramid = texture(kLevels, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | writes);
        ASSERT_TRUE(pyramid != nil);
        const Built b = build(source, pyramid, uniforms);
        EXPECT_EQ(b.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(b.path, "gm20b");
        EXPECT_EQ(b.launched, kLevels - 1) << "the base copy and a dispatch for each level from 2 on";
        if (!first)
            EXPECT_EQ(b.jobs, 1u);
        first = false;
    }
}

// The pyramid of an extended-range context, as Core Animation makes it: RGBA16Float, rendered, sampled and written
// through imageblock slices, its base copy reading the extended-range surface being blurred by its codes
TEST_F(FacadePyramid, AnExtendedRangeContextsPyramidIsBuiltByItsKernelsOnTheRawPath)
{
    ASSERT_TRUE(gCopy != nil && gDown != nil);
    id<MTLBuffer> uniforms = [gDevice newBufferWithLength:256 options:MTLResourceStorageModeShared];
    for (const uint32_t format : kExtendedRangeSources) {
        SCOPED_TRACE(format);
        id<MTLTexture> source =
            texture(1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLPixelFormat(format));
        id<MTLTexture> pyramid =
            texture(kLevels, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | kBlockWritesUsage, kHalfFloat);
        ASSERT_TRUE(source != nil && pyramid != nil);
        const Built b = build(source, pyramid, uniforms);
        EXPECT_EQ(b.status, MTLCommandBufferStatusCompleted) << b.error;
        EXPECT_EQ(b.path, "gm20b");
        EXPECT_EQ(b.launched, kLevels - 1);
    }
}

// A pyramid over a pair of formats the pack holds no kernel for, whose kernels the compiler refused: each command
// buffer that builds it fails, frame after frame while it is drawn, and each kernel is named once, with the reason and
// its key, which holds each texture's format and level count. That line is how a device says which key the pack's lines
// did not foresee.
TEST_F(FacadePyramid, ARefusedKernelIsNamedOnceWithItsFormatsAndLevels)
{
    ASSERT_TRUE(gCopy != nil && gDown != nil);
    id<MTLBuffer> uniforms = [gDevice newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLTexture> source = texture(1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, kUnforeseen);
    id<MTLTexture> pyramid =
        texture(kLevels, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | kBlockWritesUsage, kUnforeseen);
    ASSERT_TRUE(source != nil && pyramid != nil);
    testing::internal::CaptureStderr();
    for (int frame = 0; frame < 3; frame++) {
        const Built b = build(source, pyramid, uniforms);
        EXPECT_EQ(b.status, MTLCommandBufferStatusError) << frame;
        EXPECT_EQ(b.path, "error:compute.nokernel") << frame;
    }
    const std::string said = testing::internal::GetCapturedStderr();
    fputs(said.c_str(), stderr);
    const std::string format = std::to_string(unsigned(kUnforeseen)), levels = std::to_string(kLevels);
    const std::string refused = "SwitchMetal: a kernel the pack lacks is refused at ";
    const std::string copy = refused + "20,20,1 threads: " + kRefusal + " | " + kernelName(kCopy) + " ";
    const std::string down = refused + "16,16,1 threads: " + kRefusal + " | " + kernelName(kDown) + " ";
    size_t copies = 0, downs = 0;
    for (size_t at = 0, end; (end = said.find('\n', at)) != std::string::npos; at = end + 1) {
        const std::string line = said.substr(at, end - at);
        if (!line.compare(0, copy.size(), copy)) {
            copies++;
            EXPECT_NE(line.find("tex=0:" + format + ":2:1:1:"), std::string::npos) << line;
            EXPECT_NE(line.find(",1:" + format + ":2:" + levels + ":1:"), std::string::npos) << line;
        } else if (!line.compare(0, down.size(), down)) {
            downs++;
            EXPECT_NE(line.find("tex=0:" + format + ":2:" + levels + ":1:"), std::string::npos) << line;
        }
    }
    EXPECT_EQ(copies, 1u) << said;
    EXPECT_LE(downs, 1u) << said;
}

}  // namespace
