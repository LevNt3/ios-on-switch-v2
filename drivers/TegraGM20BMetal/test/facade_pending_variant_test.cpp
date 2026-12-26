// SPDX-License-Identifier: MIT
// A command buffer that binds a state variant still being made (a cubic sampler's, its compile held back) and whose ended
// encoders the submit worker would encode ahead of its commit (TegraGM20BMetalPipeline.mm): the binding vetoes the encode ahead
// (VetoVariant), as an encode ahead would drop every draw of a state it has no record of yet. At the commit, once the
// variant is made, every draw is drawn, the cubic pass's with the variant's programs.
#include "facade_variant_compiler.h"
#include "bazel/testing/fresh_process.h"

#import <IOSurface/IOSurface.h>
#include <objc/message.h>
#include <algorithm>
#include <thread>
#include <unistd.h>

namespace {

using namespace harness;

const std::vector<gm20b::PackEntry> kSampled = {{0, gm20b::EntryTexture, 1, 0, gm20b::SamplerSlot, 0, 0},
                                                {16, gm20b::EntryTexture, 2, 0, gm20b::SamplerSlot, 0, 0}};

// Draws a pass: the cubic pass alone is past the worker's hand-off (TegraGM20BMetalPipeline.mm kHandOff)
constexpr unsigned kDraws = 32, kPasses = 4;

// The compile of a cubic variant, held until it is opened. Shared with the compiler's thread, which may outlive a failed
// test's frame.
struct HeldCompile {
    std::mutex lock;
    std::condition_variable opened;
    bool held = true;

    void open()
    {
        {
            std::lock_guard<std::mutex> l(lock);
            held = false;
        }
        opened.notify_all();
    }
};

id<MTLSamplerState> cubicSampler(id<MTLDevice> device)
{
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.minFilter = d.magFilter = static_cast<MTLSamplerMinMagFilter>(gm20b::kFilterCubic);
    return [device newSamplerStateWithDescriptor:d];
}

MTLRenderPassDescriptor *colourPass(id<MTLTexture> target, MTLLoadAction load)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = load;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    return pass;
}

NSDictionary *pipelined(id<MTLCommandBuffer> cb)
{
    return ((NSDictionary * (*)(id, SEL)) objc_msgSend)((id)cb, sel_registerName("switchMetalPipelined"));
}

struct PendingVariantEnv {
    RenderCompiler compiler;
    std::shared_ptr<HeldCompile> held;
    id<MTLDevice> device = nil;
    id<MTLRenderPipelineState> state = nil;
    id<MTLTexture> sampled = nil;
    id<MTLSamplerState> cubic = nil;
    bool ok = false;

    void init(const char *tag)
    {
        const std::string directory = dir() + "/" + tag + "-" + std::to_string(getpid());
        mkdir(directory.c_str(), 0700);
        ASSERT_TRUE(compiler.serve(directory));
        held = std::make_shared<HeldCompile>();
        kernel_model::model.compiler = [held = held, compile = kernel_model::model.compiler](const std::string &bytes) {
            gm20b::CompileRequest request;
            if (gm20b::decodeRequest(bytes, request) && !request.variant.cubic.empty()) {
                std::unique_lock<std::mutex> l(held->lock);
                held->opened.wait(l, [&] {
                    return !held->held;
                });
            }
            return compile(bytes);
        };
        NSString *why = nil;
        device = metal_device_open(writePack(packKey(MTLPixelFormatBGRA8Unorm), {}, {}, true, "", {}, kSampled).c_str(),
                                   0, 0, &why);
        ASSERT_TRUE(device != nil) << (why ? why.UTF8String : "");
        const std::string cache = directory + "/cache";
        mkdir(cache.c_str(), 0700);
        metal_complete_states(cache.c_str(), nullptr);
        id<MTLLibrary> library =
            [device newLibraryWithURL:[NSURL fileURLWithPath:@(writeMetallib().c_str())] error:nil];
        ASSERT_TRUE(library != nil);
        state = [device newRenderPipelineStateWithDescriptor:descriptor(library, MTLPixelFormatBGRA8Unorm) error:nil];
        sampled = image(device, MTLTextureUsageShaderRead);
        cubic = cubicSampler(device);
        ASSERT_TRUE(state != nil && sampled != nil && cubic != nil);
        ok = true;
    }
};

// A pass binding a variant still being made: it and the passes after it are encoded at the commit, those before it
// ahead of it
void aPendingVariantIsNotEncodedAhead(unsigned cubicPass)
{
    PendingVariantEnv env;
    env.init("pending-variant");
    if (!env.ok)
        return;
    id<MTLTexture> target = image(env.device, MTLTextureUsageRenderTarget);
    ASSERT_TRUE(target != nil);
    __unsafe_unretained SwitchMetalPipeline *pipeline = (SwitchMetalPipeline *)env.state;
    const uint32_t base = program(pipeline->_raw->methods, 2);
    const size_t firstJob = kernel_model::model.jobs.size();
    id<MTLCommandBuffer> commands = [[env.device newCommandQueue] commandBuffer];
    for (unsigned pass = 0; pass < kPasses; pass++) {
        id<MTLRenderCommandEncoder> encoder = [commands
            renderCommandEncoderWithDescriptor:colourPass(target, pass ? MTLLoadActionLoad : MTLLoadActionClear)];
        [encoder setRenderPipelineState:env.state];
        texture(encoder, 2, env.sampled);
        if (pass == cubicPass)
            sampler(encoder, 2, env.cubic);
        for (unsigned d = 0; d < kDraws; d++)
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // the worker has had the ended encoders to encode ahead while the variant is still being made
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_EQ(pipeline->_variants.size(), 1u);
    gm20b::Variant<gm20b::Pipeline> &variant = *pipeline->_variants.begin()->second;
    EXPECT_EQ(variant.state(), gm20b::Variant<gm20b::Pipeline>::State::Pending);
    env.held->open();
    [commands commit];
    [commands waitUntilCompleted];
    EXPECT_EQ(commands.status, MTLCommandBufferStatusCompleted) << commands.error.description.UTF8String;
    NSDictionary *p = pipelined(commands);
    ASSERT_TRUE(p != nil);
    const unsigned reasons = [p[cubicPass ? @"stopped" : @"veto"] unsignedIntValue];
    EXPECT_NE(reasons & VetoVariant, 0u) << [[p description] UTF8String];
    // the passes before it, as far as the worker came before the commit: a compile it waits on may hold it
    EXPECT_GE([p[@"pipelined"] unsignedIntValue], std::min(cubicPass, 1u)) << [[p description] UTF8String];
    EXPECT_LE([p[@"pipelined"] unsignedIntValue], cubicPass) << [[p description] UTF8String];
    ASSERT_TRUE(ready(variant));
    const uint32_t made = program(variant.value()->methods, 2);
    ASSERT_NE(made, base);
    const std::vector<uint32_t> drawn = drawnPrograms(firstJob, 2);
    const auto madeDraws = std::count(drawn.begin(), drawn.end(), made),
               baseDraws = std::count(drawn.begin(), drawn.end(), base);
    EXPECT_GE(madeDraws, long(kDraws)) << "the cubic pass's draws, each with the variant's programs";
    EXPECT_GE(baseDraws, long((kPasses - 1) * kDraws));
    EXPECT_EQ(size_t(madeDraws + baseDraws), drawn.size());
}

// A client thread calling waitUntilScheduled on a command buffer parked on HeadWait::compile must enter
// kernel CompileWait (0x534b) to donate its priority to the compiler worker while submitLoop stays free
// to submit unrelated queues' command buffers.
void waitingOnParkedVariantEntersCompileWaitWithoutBlockingAnotherQueue()
{
    PendingVariantEnv env;
    AsyncCompileTracker tracker;
    env.init("compile-wait");
    if (!env.ok)
        return;
    id<MTLTexture> targetA = image(env.device, MTLTextureUsageRenderTarget);
    id<MTLTexture> targetB = image(env.device, MTLTextureUsageRenderTarget);
    ASSERT_TRUE(targetA != nil && targetB != nil);

    id<MTLCommandQueue> queueA = [env.device newCommandQueue];
    id<MTLCommandQueue> queueB = [env.device newCommandQueue];

    id<MTLCommandBuffer> cbA = [queueA commandBuffer];
    id<MTLRenderCommandEncoder> encA = [cbA renderCommandEncoderWithDescriptor:colourPass(targetA, MTLLoadActionClear)];
    [encA setRenderPipelineState:env.state];
    texture(encA, 2, env.sampled);
    sampler(encA, 2, env.cubic);
    [encA drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encA endEncoding];
    [cbA commit];

    std::thread waiterA([&] {
        [cbA waitUntilScheduled];
    });

    // While queueA is parked waiting on the held cubic compile, an unrelated queue must complete immediately.
    id<MTLCommandBuffer> cbB = [queueB commandBuffer];
    id<MTLRenderCommandEncoder> encB = [cbB renderCommandEncoderWithDescriptor:colourPass(targetB, MTLLoadActionClear)];
    [encB setRenderPipelineState:env.state];
    texture(encB, 2, env.sampled);
    [encB drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encB endEncoding];
    [cbB commit];
    [cbB waitUntilCompleted];
    EXPECT_EQ(cbB.status, MTLCommandBufferStatusCompleted);

    // waiterA must enter kernel CompileWait for cbA's pending cubic variant while the compile is held.
    const bool enteredCompileWait = tracker.waitForCompileWait(1, std::chrono::milliseconds(1500));
    env.held->open();
    waiterA.join();
    [cbA waitUntilCompleted];
    EXPECT_TRUE(enteredCompileWait)
        << "waitUntilScheduled on a command buffer parked on HeadWait::compile never entered CompileWait";
    EXPECT_EQ(cbA.status, MTLCommandBufferStatusCompleted) << cbA.error.description.UTF8String;
}

void pendingVariantWritingIOSurfacePromisesAtCommitBeforeCompileFinishes()
{
    PendingVariantEnv env;
    AsyncCompileTracker tracker;
    env.init("pending-surface-promise");
    if (!env.ok)
        return;
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @64,
        (id)kIOSurfaceHeight : @64,
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @256,
        (id)kIOSurfaceAllocSize : @(64 * 256),
        (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
    });
    ASSERT_NE(surface, nullptr);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [env.device newTextureWithDescriptor:td iosurface:surface plane:0];
    CFRelease(surface);
    ASSERT_TRUE(target != nil);

    kernel_model::Model &m = kernel_model::model;
    id<MTLCommandQueue> queue = [env.device newCommandQueue];
    // Warm the channel so canCommitDirect() is true and only the pending cubic variant forces cb off tryCommitDirect.
    {
        id<MTLCommandBuffer> warm = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc =
            [warm renderCommandEncoderWithDescriptor:colourPass(target, MTLLoadActionClear)];
        [enc setRenderPipelineState:env.state];
        texture(enc, 2, env.sampled);
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [warm commit];
        [warm waitUntilCompleted];
        ASSERT_EQ(warm.status, MTLCommandBufferStatusCompleted);
    }

    size_t jobsBefore = 0, promisesBefore = 0;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        jobsBefore = m.jobs.size();
        promisesBefore = m.promiseCalls.size();
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:colourPass(target, MTLLoadActionClear)];
    [enc setRenderPipelineState:env.state];
    texture(enc, 2, env.sampled);
    sampler(enc, 2, env.cubic);
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];

    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        EXPECT_EQ(m.jobs.size(), jobsBefore);
        ASSERT_EQ(m.promiseCalls.size(), promisesBefore + 1u);
        EXPECT_EQ(m.promiseCalls.back().op, uint32_t(TegraGM20BPromiseMake));
        ASSERT_EQ(m.promiseCalls.back().handles.size(), 1u);
        EXPECT_EQ(m.imports.count(m.promiseCalls.back().handles[0]), 1u);
    }

    env.held->open();
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
    {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        ASSERT_GT(m.jobs.size(), jobsBefore);
        EXPECT_NE(m.jobs.back().flags & TegraGM20BJobFulfills, 0u);
    }
}

}  // namespace

TEST(GM20BFacadePendingVariant, ABindingOfAVariantStillBeingMadeIsNotEncodedAhead)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        aPendingVariantIsNotEncodedAhead(0);
    });
}

TEST(GM20BFacadePendingVariant, PassesBeforeABindingOfAVariantStillBeingMadeAreEncodedAhead)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        aPendingVariantIsNotEncodedAhead(2);
    });
}

TEST(GM20BFacadePendingVariant, WaitingOnParkedVariantEntersCompileWaitWithoutBlockingAnotherQueue)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        waitingOnParkedVariantEntersCompileWaitWithoutBlockingAnotherQueue();
    });
}

TEST(GM20BFacadePendingVariant, PendingVariantWritingIOSurfacePromisesAtCommitBeforeCompileFinishes)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        pendingVariantWritingIOSurfacePromisesAtCommitBeforeCompileFinishes();
    });
}
