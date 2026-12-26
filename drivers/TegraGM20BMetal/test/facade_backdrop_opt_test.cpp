// SPDX-License-Identifier: MIT
#include "facade_compute.h"
#include "scale_frames.h"
#include "../../../kits/SwitchGM20B/SwitchGM20B.h"
#include "../glass_scale.h"
#include "../backdrop_memo.h"
#include "../mme.h"
#include "../TegraGM20BMetalInternal.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kBlock = 32;
constexpr uint8_t kSeed = 0x50;

enum FnIndex : uint32_t {
    kFnVert = 0,
    kFnPlainFrag = 1,
    kFnNarrowBlurFrag = 2,
    kFnBlurCopyCompute = 3,
    kFnNarrowBlurCompute = 4,
    kFnVarBlurBaseMip = 5,
    kFnVarBlurDownsample = 6,
    kFnCount = 7,
};

const std::vector<std::string> kFnNames = {
    "v",
    "f_plain",
    "narrow_blur_15_frag_lph",
    "blur_copy_compute",
    "narrow_blur_15_compute",
    "variable_blur_copy_base_mip_compute",
    "variable_blur_downsample_compute",
};

const std::vector<uint8_t> kFnTypes = {0, 1, 1, 2, 2, 2, 2};

gm20b::AirHash airFor(uint32_t fnIdx)
{
    gm20b::AirHash air;
    air.fill(uint8_t(kSeed + fnIdx));
    return air;
}

gm20b::PackKernel makeBackdropKernel(uint32_t fnIdx, uint32_t maxThreads, const std::string &samplers = "")
{
    const uint32_t threads[3] = {kBlock, kBlock, 1};
    const uint32_t block[2] = {kBlock, kBlock};
    const gm20b::BoundTexture bound[2] = {{0, MTLPixelFormatBGRA8Unorm, MTLTextureType2D, 1, 1, {2, 3, 4, 5}},
                                          {1, MTLPixelFormatBGRA8Unorm, MTLTextureType2D, 1, 1, {2, 3, 4, 5}}};
    gm20b::PackKernel k = {};
    k.keyHash = gm20b::computeKeyHash(gm20b::computeKey(airFor(fnIdx), "", maxThreads, false, threads, "",
                                                        gm20b::computeTextures(bound, 2), samplers, false,
                                                        gm20b::computeImageblock(block)));
    k.regionWord = -1;
    k.qmd[harness::kThreadsWord] = threads[0] << 16;
    k.qmd[harness::kThreadsWord + 1] = threads[1] | (threads[2] << 16);
    const bool withSampler = !samplers.empty();
    k.entries = withSampler ? 4 : 3;
    k.setBytes = withSampler ? 64 : 48;
    k.entry[0] = {0, uint8_t(gm20b::KernelTexture), 0, 0};
    k.entry[1] = {16, uint8_t(gm20b::KernelTexture), 1, 0};
    k.entry[2] = {32, uint8_t(gm20b::KernelBuffer), 0, 0};
    k.readOnlyEntries = (1u << 0) | (1u << 2);
    if (withSampler)
        k.entry[3] = {48, uint8_t(gm20b::KernelSampler), 0, gm20b::kSamplerPairsKnown};
    return k;
}

gm20b::PackComputeFacts makeKernelFacts(uint32_t fnIdx, uint32_t maxThreads)
{
    const std::string key = gm20b::computeStateKey(airFor(fnIdx), "", maxThreads, false);
    return {gm20b::Pack::fnv(key.data(), key.size()), 1024, 32, 0, 0};
}

std::string renderKeyFor(const char *fragName, MTLPixelFormat format)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.colorAttachments[0].pixelFormat = format;
    const gm20b::StageKey vertex{"v", ""};
    const gm20b::StageKey fragment{fragName, ""};
    return gm20b::pipelineKey(d, &vertex, &fragment, "", "QuartzCore");
}

struct TestEnv {
    id<MTLDevice> device;
    id<MTLRenderPipelineState> plainRender;
    id<MTLRenderPipelineState> blurRender;
    id<MTLComputePipelineState> blurCopyCompute;
    id<MTLComputePipelineState> narrowBlurCompute;
    id<MTLComputePipelineState> varBlurBaseMip;
    id<MTLComputePipelineState> varBlurDownsample;
    id<MTLSamplerState> samplerLinear;
    id<MTLSamplerState> samplerNearest;
};

std::string writeCustomPack(uint32_t maxThreads)
{
    const std::string blurKey = renderKeyFor("narrow_blur_15_frag_lph", MTLPixelFormatBGRA8Unorm);
    const std::string plainKey = renderKeyFor("f_plain", MTLPixelFormatBGRA8Unorm);
    const std::vector<gm20b::PackEntry> blurEntries = {
        {0, gm20b::EntryTexture, 2, 0, gm20b::SamplerSlot, 0, 0},
        {16, gm20b::EntryUbo, 1, 0, 0, 0, 0},
        {32, gm20b::EntryUbo, 2, 0, 0, 0, 0},
    };
    const std::string smpLinear = "0:1:1:0:0:0:0:0:7f7fffff:1:0:0:1:0";
    const std::string smpNearest = "0:0:0:0:0:0:0:0:7f7fffff:1:0:0:1:0";
    const std::vector<gm20b::PackKernel> kernels = {
        makeBackdropKernel(kFnBlurCopyCompute, maxThreads),
        makeBackdropKernel(kFnNarrowBlurCompute, maxThreads, smpLinear),
        makeBackdropKernel(kFnNarrowBlurCompute, maxThreads, smpNearest),
        makeBackdropKernel(kFnVarBlurBaseMip, maxThreads),
        makeBackdropKernel(kFnVarBlurDownsample, maxThreads),
    };
    const std::vector<gm20b::PackComputeFacts> facts = {
        makeKernelFacts(kFnBlurCopyCompute, maxThreads),
        makeKernelFacts(kFnNarrowBlurCompute, maxThreads),
        makeKernelFacts(kFnVarBlurBaseMip, maxThreads),
        makeKernelFacts(kFnVarBlurDownsample, maxThreads),
    };
    return harness::writePack(blurKey, kernels, facts, true, "", {{plainKey, MTLPixelFormatBGRA8Unorm}}, blurEntries);
}

const TestEnv &env()
{
    static const TestEnv made = [] {
        const uint32_t maxThreads = uint32_t([MTLComputePipelineDescriptor new].maxTotalThreadsPerThreadgroup);
        const std::string pack = writeCustomPack(maxThreads);
        const std::string framework = harness::dir() + "/QuartzCore.framework";
        mkdir(framework.c_str(), 0755);
        const std::string metallib = framework + "/default.metallib";
        const std::string libBytes = made_metallib::universal(kFnNames, kSeed, 0xEE, kFnTypes);
        std::ofstream(metallib, std::ios::binary).write(libBytes.data(), std::streamsize(libBytes.size()));

        metal_prepare(pack.c_str(), 0);
        id<MTLDevice> device = harness::open(pack);
        if (!device)
            return TestEnv{};
        metal_complete_states(harness::dir().c_str());

        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithURL:[NSURL fileURLWithPath:@(metallib.c_str())] error:&error];
        auto makeRender = [&](NSString *fragName) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:@"v"];
            d.fragmentFunction = [lib newFunctionWithName:fragName];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            NSError *err = nil;
            return [device newRenderPipelineStateWithDescriptor:d error:&err];
        };
        auto makeCompute = [&](NSString *name) {
            MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
            d.computeFunction = [lib newFunctionWithName:name];
            NSError *err = nil;
            return [device newComputePipelineStateWithDescriptor:d
                                                         options:MTLPipelineOptionNone
                                                      reflection:nil
                                                           error:&err];
        };
        MTLSamplerDescriptor *sdLin = [MTLSamplerDescriptor new];
        sdLin.minFilter = MTLSamplerMinMagFilterLinear;
        sdLin.magFilter = MTLSamplerMinMagFilterLinear;
        MTLSamplerDescriptor *sdNear = [MTLSamplerDescriptor new];
        sdNear.minFilter = MTLSamplerMinMagFilterNearest;
        sdNear.magFilter = MTLSamplerMinMagFilterNearest;

        return TestEnv{
            device,
            makeRender(@"f_plain"),
            makeRender(@"narrow_blur_15_frag_lph"),
            makeCompute(@"blur_copy_compute"),
            makeCompute(@"narrow_blur_15_compute"),
            makeCompute(@"variable_blur_copy_base_mip_compute"),
            makeCompute(@"variable_blur_downsample_compute"),
            [device newSamplerStateWithDescriptor:sdLin],
            [device newSamplerStateWithDescriptor:sdNear],
        };
    }();
    return made;
}

id<MTLTexture> makeTexture(uint32_t w, uint32_t h, bool shared = false, bool computed = true)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:w
                                                                                height:h
                                                                             mipmapped:NO];
    d.storageMode = shared ? MTLStorageModeShared : MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (computed ? harness::kBlockWritesUsage : 0);
    return [env().device newTextureWithDescriptor:d];
}

gm20b::ComputeBlurUniforms makeExactHalfResBlurCopyUniforms(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH)
{
    gm20b::ComputeBlurUniforms u = {};
    u.tgBounds[0] = 0;
    u.tgBounds[1] = 0;
    u.tgBounds[2] = int32_t(dstW);
    u.tgBounds[3] = int32_t(dstH);
    u.groupSize[0] = kBlock;
    u.groupSize[1] = kBlock;
    u.edrScale = 0x3c00u;
    u.dstVertexToTexScale[0] = float(srcW) / float(dstW);
    u.dstVertexToTexScale[1] = float(srcH) / float(dstH);
    u.texMat[0] = 1.0f;
    u.texMat[1] = 1.0f;
    u.srcSize[0] = 1.0f / float(srcW);
    u.srcSize[1] = 1.0f / float(srcH);
    return u;
}

size_t jobCount()
{
    std::lock_guard<std::mutex> l(kernel_model::callLock);
    return kernel_model::model.jobs.size();
}

uint32_t countTwodDownsamples(size_t firstJob)
{
    uint32_t n = 0;
    kernel_model::forEachJobMethod(firstJob, [&](uint32_t sub, uint32_t method, uint32_t) {
        if (sub == gm20b::SUBC_2D && method == NV902D_SET_PIXELS_FROM_MEMORY_SAMPLE_MODE)
            ++n;
    });
    return n;
}

uint32_t countCopyLaunches(size_t firstJob)
{
    uint32_t n = 0;
    kernel_model::forEachJobMethod(firstJob, [&](uint32_t sub, uint32_t method, uint32_t) {
        if (sub == gm20b::SUBC_COPY && method == NVB0B5_LAUNCH_DMA)
            ++n;
    });
    return n;
}

uint32_t countDrawLaunches(size_t firstJob)
{
    uint32_t n = 0;
    const uint32_t firstMacro = NVB197_CALL_MME_MACRO(0), lastMacro = NVB197_CALL_MME_MACRO(127);
    kernel_model::forEachJobMethod(firstJob, [&](uint32_t sub, uint32_t method, uint32_t) {
        if (sub != gm20b::SUBC_3D)
            return;
        const bool drawMacro = method >= firstMacro && method <= lastMacro && (method - firstMacro) % 8 == 0 &&
                               gm20b::mme::countedAsDraw((method - firstMacro) / 8);
        if (drawMacro || method == NVB197_BEGIN)
            ++n;
    });
    return n;
}

void addFillerPass(id<MTLCommandBuffer> cb, id<MTLTexture> scratch)
{
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = scratch;
    d.colorAttachments[0].loadAction = MTLLoadActionClear;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    [e setRenderPipelineState:env().plainRender];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

int pipelinedCount(id<MTLCommandBuffer> cb)
{
    NSDictionary *p = ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
    return [p[@"pipelined"] intValue];
}

void encodeComputePass(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> state, id<MTLTexture> src,
                       id<MTLTexture> dst, const void *bytes, size_t len, id<MTLBuffer> buf = nil,
                       id<MTLSamplerState> samp = nil)
{
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:state];
    [e setImageblockWidth:kBlock height:kBlock];
    [e setTexture:src atIndex:0];
    [e setTexture:dst atIndex:1];
    if (buf)
        [e setBuffer:buf offset:0 atIndex:0];
    else
        [e setBytes:bytes length:len atIndex:0];
    if (samp)
        [e setSamplerState:samp atIndex:0];
    [e dispatchThreadgroups:MTLSizeMake((dst.width + kBlock - 1) / kBlock, (dst.height + kBlock - 1) / kBlock, 1)
        threadsPerThreadgroup:MTLSizeMake(kBlock, kBlock, 1)];
    [e endEncoding];
}

void encodeBlurRenderPass(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst, const float colour[4],
                          MTLLoadAction load = MTLLoadActionDontCare, id<MTLBuffer> vtxBuf = nil,
                          id<MTLSamplerState> samp = nil, MTLScissorRect scissor = {0, 0, 360, 640})
{
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = dst;
    d.colorAttachments[0].loadAction = load;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    [e setRenderPipelineState:env().blurRender];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:samp ?: env().samplerLinear atIndex:0];
    const float verts[16] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1};
    if (vtxBuf)
        [e setVertexBuffer:vtxBuf offset:0 atIndex:0];
    else
        [e setVertexBytes:verts length:sizeof(verts) atIndex:0];
    [e setFragmentBytes:colour length:sizeof(float) * 4 atIndex:0];
    [e setScissorRect:scissor];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
}

constexpr int kAheadFillers = 10;

TEST(FacadeBackdropOpt, AheadOfCommitMemoHitsStoresAndRejectsUnsafeInputs)
{
    ASSERT_NE(env().device, nil);
    ASSERT_NE(env().narrowBlurCompute, nil);
    gm20b::setBackdropMemoEnabledForTest(true);

    id<MTLCommandQueue> queue = [env().device newCommandQueue];
    id<MTLTexture> src = makeTexture(360, 640, true);
    id<MTLTexture> dstA = makeTexture(360, 640, false);
    id<MTLTexture> dstB = makeTexture(360, 640, false);
    id<MTLTexture> warmupDst = makeTexture(360, 640, false);
    id<MTLTexture> filler = makeTexture(64, 64, false);
    const uint32_t warmupParams[4] = {99, 98, 97, 96};
    const uint32_t paramsA[4] = {1, 2, 3, 4};

    // Warm the pack kernel specializations so steady-state dispatches stay synchronous under ahead_ == true.
    {
        id<MTLCommandBuffer> warm = [queue commandBuffer];
        encodeComputePass(warm, env().narrowBlurCompute, src, warmupDst, warmupParams, sizeof(warmupParams), nil,
                          env().samplerLinear);
        encodeComputePass(warm, env().narrowBlurCompute, src, warmupDst, warmupParams, sizeof(warmupParams), nil,
                          env().samplerNearest);
        [warm commit];
        [warm waitUntilCompleted];
        ASSERT_EQ(warm.status, MTLCommandBufferStatusCompleted);
    }

    const size_t jobs1 = jobCount();
    id<MTLCommandBuffer> cb1 = [queue commandBuffer];
    [cb1 enqueue];
    encodeComputePass(cb1, env().narrowBlurCompute, src, dstA, paramsA, sizeof(paramsA), nil, env().samplerLinear);
    for (int i = 0; i < kAheadFillers; ++i)
        addFillerPass(cb1, filler);
    ASSERT_EQ(scale_frames::waitAhead(cb1), 0u);
    [cb1 commit];
    [cb1 waitUntilCompleted];
    ASSERT_EQ(cb1.status, MTLCommandBufferStatusCompleted);
    EXPECT_GT(pipelinedCount(cb1), 0);
    EXPECT_EQ(harness::computeLaunches(jobs1), 1u);

    const size_t jobs2 = jobCount();
    id<MTLCommandBuffer> cb2 = [queue commandBuffer];
    [cb2 enqueue];
    encodeComputePass(cb2, env().narrowBlurCompute, src, dstA, paramsA, sizeof(paramsA), nil, env().samplerLinear);
    for (int i = 0; i < kAheadFillers; ++i)
        addFillerPass(cb2, filler);
    ASSERT_EQ(scale_frames::waitAhead(cb2), 0u);
    [cb2 commit];
    [cb2 waitUntilCompleted];
    ASSERT_EQ(cb2.status, MTLCommandBufferStatusCompleted);
    EXPECT_GT(pipelinedCount(cb2), 0);
    EXPECT_EQ(harness::computeLaunches(jobs2), 0u);

    const size_t jobs3 = jobCount();
    id<MTLCommandBuffer> cb3 = [queue commandBuffer];
    [cb3 enqueue];
    encodeComputePass(cb3, env().narrowBlurCompute, src, dstB, paramsA, sizeof(paramsA), nil, env().samplerLinear);
    for (int i = 0; i < kAheadFillers; ++i)
        addFillerPass(cb3, filler);
    ASSERT_EQ(scale_frames::waitAhead(cb3), 0u);
    [cb3 commit];
    [cb3 waitUntilCompleted];
    ASSERT_EQ(cb3.status, MTLCommandBufferStatusCompleted);
    EXPECT_GT(pipelinedCount(cb3), 0);
    EXPECT_EQ(harness::computeLaunches(jobs3), 0u);
    EXPECT_GE(countCopyLaunches(jobs3), 1u);

    const size_t jobs4 = jobCount();
    id<MTLCommandBuffer> cb4 = [queue commandBuffer];
    [cb4 enqueue];
    encodeComputePass(cb4, env().narrowBlurCompute, src, dstA, paramsA, sizeof(paramsA), nil, env().samplerNearest);
    for (int i = 0; i < kAheadFillers; ++i)
        addFillerPass(cb4, filler);
    ASSERT_EQ(scale_frames::waitAhead(cb4), 0u);
    [cb4 commit];
    [cb4 waitUntilCompleted];
    ASSERT_EQ(cb4.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(harness::computeLaunches(jobs4), 1u);

    id<MTLBuffer> sharedBuf = [env().device newBufferWithBytes:paramsA
                                                        length:sizeof(paramsA)
                                                       options:MTLResourceStorageModeShared];
    for (int iter = 0; iter < 2; ++iter) {
        const size_t jobsBuf = jobCount();
        id<MTLCommandBuffer> cbBuf = [queue commandBuffer];
        [cbBuf enqueue];
        encodeComputePass(cbBuf, env().narrowBlurCompute, src, dstA, nullptr, 0, sharedBuf, env().samplerNearest);
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(cbBuf, filler);
        ASSERT_EQ(scale_frames::waitAhead(cbBuf), 0u);
        [cbBuf commit];
        [cbBuf waitUntilCompleted];
        ASSERT_EQ(cbBuf.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(harness::computeLaunches(jobsBuf), 1u) << "iter " << iter;
    }

    {
        id<MTLCommandBuffer> seed = [queue commandBuffer];
        [seed enqueue];
        encodeComputePass(seed, env().narrowBlurCompute, src, dstA, paramsA, sizeof(paramsA), nil, env().samplerLinear);
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(seed, filler);
        ASSERT_EQ(scale_frames::waitAhead(seed), 0u);
        [seed commit];
        [seed waitUntilCompleted];
    }
    const size_t jobsMut = jobCount();
    id<MTLCommandBuffer> cbMut = [queue commandBuffer];
    [cbMut enqueue];
    encodeComputePass(cbMut, env().narrowBlurCompute, src, dstA, paramsA, sizeof(paramsA), nil, env().samplerLinear);
    for (int i = 0; i < kAheadFillers; ++i)
        addFillerPass(cbMut, filler);
    ASSERT_EQ(scale_frames::waitAhead(cbMut), 0u);
    std::vector<uint32_t> row(360, 0xff112233u);
    [src replaceRegion:MTLRegionMake2D(0, 0, 360, 1) mipmapLevel:0 withBytes:row.data() bytesPerRow:360 * 4];
    [cbMut commit];
    [cbMut waitUntilCompleted];
    ASSERT_EQ(cbMut.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(harness::computeLaunches(jobsMut), 1u);

    gm20b::resetBackdropMemoEnabledForTest();
}

TEST(FacadeBackdropOpt, SealPrefixPublishesBackdropMemoForFollowingPass)
{
    ASSERT_NE(env().device, nil);
    gm20b::setBackdropMemoEnabledForTest(true);

    id<MTLCommandQueue> queue = [env().device newCommandQueue];
    id<MTLTexture> src = makeTexture(360, 640, false);
    id<MTLTexture> dst = makeTexture(360, 640, false);
    id<MTLTexture> filler = makeTexture(64, 64, false);
    const uint32_t params[4] = {9, 8, 7, 6};

    const size_t jobs0 = jobCount();
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [cb enqueue];
    encodeComputePass(cb, env().narrowBlurCompute, src, dst, params, sizeof(params), nil, env().samplerLinear);
    for (int i = 0; i < kAheadFillers; ++i)
        addFillerPass(cb, filler);
    ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    for (int i = 0; i < 18; ++i)
        addFillerPass(cb, filler);
    ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
    const size_t jobsAfterPrefix = jobCount();
    ASSERT_GT(jobsAfterPrefix, jobs0) << "prefix flush did not fire before commit";
    EXPECT_EQ(harness::computeLaunches(jobs0), 1u);

    encodeComputePass(cb, env().narrowBlurCompute, src, dst, params, sizeof(params), nil, env().samplerLinear);
    addFillerPass(cb, filler);
    [cb commit];
    [cb waitUntilCompleted];
    ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
    EXPECT_EQ(harness::computeLaunches(jobsAfterPrefix), 0u);

    gm20b::resetBackdropMemoEnabledForTest();
}

TEST(FacadeBackdropOpt, BlurCopyUsesTwodWhileMultiTapBlurDownsamplesStayCompute)
{
    ASSERT_NE(env().device, nil);
    gm20b::setBackdropMemoEnabledForTest(false);
    gm20b::setGlassHalfResEnabledForTest(true);

    id<MTLCommandQueue> queue = [env().device newCommandQueue];
    id<MTLTexture> src = makeTexture(720, 1280, false);
    id<MTLTexture> dst = makeTexture(360, 640, false);
    id<MTLTexture> filler = makeTexture(64, 64, false);

    const gm20b::ComputeBlurUniforms goodU = makeExactHalfResBlurCopyUniforms(720, 1280, 360, 640);
    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeComputePass(cb, env().blurCopyCompute, src, dst, &goodU, sizeof(goodU));
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(harness::computeLaunches(jobs), 0u);
        EXPECT_EQ(countTwodDownsamples(jobs), 1u);
    }
    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        encodeComputePass(cb, env().blurCopyCompute, src, dst, &goodU, sizeof(goodU));
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(cb, filler);
        ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_GT(pipelinedCount(cb), 0);
        EXPECT_EQ(harness::computeLaunches(jobs), 0u);
        EXPECT_EQ(countTwodDownsamples(jobs), 1u);
    }

    gm20b::ComputeBlurUniforms badEdr = goodU;
    badEdr.edrScale = 0x4000u;
    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeComputePass(cb, env().blurCopyCompute, src, dst, &badEdr, sizeof(badEdr));
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(harness::computeLaunches(jobs), 1u);
        EXPECT_EQ(countTwodDownsamples(jobs), 0u);
    }

    gm20b::ComputeBlurUniforms subBounds = goodU;
    subBounds.tgBounds[2] = 300;
    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeComputePass(cb, env().blurCopyCompute, src, dst, &subBounds, sizeof(subBounds));
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(harness::computeLaunches(jobs), 1u);
        EXPECT_EQ(countTwodDownsamples(jobs), 0u);
    }

    for (id<MTLComputePipelineState> st : {env().varBlurBaseMip, env().varBlurDownsample}) {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeComputePass(cb, st, src, dst, &goodU, sizeof(goodU));
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(harness::computeLaunches(jobs), 1u);
        EXPECT_EQ(countTwodDownsamples(jobs), 0u);
    }

    gm20b::resetGlassHalfResEnabledForTest();
    gm20b::resetBackdropMemoEnabledForTest();
}

TEST(FacadeBackdropOpt, RenderPassBackdropMemoHitsCopiesAndInvalidates)
{
    ASSERT_NE(env().device, nil);
    ASSERT_NE(env().blurRender, nil);
    gm20b::setBackdropMemoEnabledForTest(true);

    id<MTLCommandQueue> queue = [env().device newCommandQueue];
    id<MTLTexture> src = makeTexture(360, 640, true, false);
    id<MTLTexture> dstA = makeTexture(360, 640, false, false);
    id<MTLTexture> dstB = makeTexture(360, 640, false, false);
    id<MTLTexture> filler = makeTexture(64, 64, false, false);
    const float colA[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const float colB[4] = {0.5f, 0.5f, 0.75f, 1.0f};

    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        encodeBlurRenderPass(cb, src, dstA, colA);
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(cb, filler);
        ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_GT(pipelinedCount(cb), 0);
        EXPECT_EQ(countDrawLaunches(jobs), uint32_t(kAheadFillers + 1));
    }

    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        encodeBlurRenderPass(cb, src, dstA, colA);
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(cb, filler);
        ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_GT(pipelinedCount(cb), 0);
        EXPECT_EQ(countDrawLaunches(jobs), uint32_t(kAheadFillers));
    }

    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        encodeBlurRenderPass(cb, src, dstB, colA);
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(cb, filler);
        ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), uint32_t(kAheadFillers));
        EXPECT_GE(countCopyLaunches(jobs), 1u);
    }

    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeBlurRenderPass(cb, src, dstA, colB);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), 1u);
    }

    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeBlurRenderPass(cb, src, dstA, colB, MTLLoadActionDontCare, nil, env().samplerLinear, {10, 10, 200, 200});
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), 1u);
    }

    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeBlurRenderPass(cb, src, dstA, colB, MTLLoadActionDontCare, nil, env().samplerNearest,
                             {10, 10, 200, 200});
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), 1u);
    }

    for (int iter = 0; iter < 2; ++iter) {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeBlurRenderPass(cb, src, dstA, colB, MTLLoadActionLoad);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), 1u) << "iter " << iter;
    }

    const float verts[16] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1};
    id<MTLBuffer> vtxBuf = [env().device newBufferWithBytes:verts
                                                     length:sizeof(verts)
                                                    options:MTLResourceStorageModeShared];
    for (int iter = 0; iter < 2; ++iter) {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        encodeBlurRenderPass(cb, src, dstA, colA, MTLLoadActionDontCare, vtxBuf);
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), 1u) << "iter " << iter;
    }

    {
        id<MTLCommandBuffer> seed = [queue commandBuffer];
        encodeBlurRenderPass(seed, src, dstA, colA);
        [seed commit];
        [seed waitUntilCompleted];
    }
    {
        const size_t jobs = jobCount();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb enqueue];
        encodeBlurRenderPass(cb, src, dstA, colA);
        for (int i = 0; i < kAheadFillers; ++i)
            addFillerPass(cb, filler);
        ASSERT_EQ(scale_frames::waitAhead(cb), 0u);
        std::vector<uint32_t> row(360, 0xff445566u);
        [src replaceRegion:MTLRegionMake2D(0, 0, 360, 1) mipmapLevel:0 withBytes:row.data() bytesPerRow:360 * 4];
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted);
        EXPECT_EQ(countDrawLaunches(jobs), uint32_t(kAheadFillers + 1));
    }

    gm20b::resetBackdropMemoEnabledForTest();
}

}  // namespace
