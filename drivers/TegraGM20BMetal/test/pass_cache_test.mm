// SPDX-License-Identifier: MIT
// Zero-copy stack POD render pass descriptor parser (TegraGM20BMetalPassCache.mm): reads Metal's own descriptor ivars
// directly on the stack with no [descriptor copy], no caching, and no texture retention past command buffer return.
#import <Metal/Metal.h>
#include "../TegraGM20BMetalPassCache.h"
#include <gtest/gtest.h>
#include <cstdint>
#include <vector>

namespace {

SwitchMetalTexture *fakeColorTexture(uint32_t format = MTLPixelFormatBGRA8Unorm, uint32_t samples = 1)
{
    SwitchMetalTexture *t = [SwitchMetalTexture new];
    t->_gm20bOk = true;
    t->_raw.format = format;
    t->_raw.samples = samples;
    t->_raw.renderable = true;
    t->_raw.blockLinear = true;
    t->_raw.width = 64;
    t->_raw.height = 64;
    t->_raw.layers = 1;
    return t;
}

SwitchMetalTexture *fakeDepthTexture(uint32_t format = MTLPixelFormatDepth32Float, uint32_t samples = 1)
{
    SwitchMetalTexture *t = [SwitchMetalTexture new];
    t->_gm20bOk = true;
    t->_raw.format = format;
    t->_raw.samples = samples;
    t->_raw.zeta = true;
    t->_raw.blockLinear = true;
    t->_raw.width = 64;
    t->_raw.height = 64;
    t->_raw.layers = 1;
    return t;
}

SwitchMetalCommandBuffer *takenCommandBuffer()
{
    SwitchMetalCommandBuffer *cb = [SwitchMetalCommandBuffer new];
    gm20bTakeRecording(cb);
    return cb;
}

class GM20BPassRead : public testing::Test {
protected:
    SwitchMetalCommandBuffer *cb = nil;

    static void SetUpTestSuite()
    {
        gm20bPoolCommandBuffers();
    }

    void SetUp() override
    {
        cb = takenCommandBuffer();
    }

    void TearDown() override
    {
        if (cb)
            gm20bRecordingDone(cb);
    }
};

TEST_F(GM20BPassRead, FastPodReadsCommonColorAndDepthPass)
{
    SwitchMetalTexture *color = fakeColorTexture(MTLPixelFormatBGRA8Unorm, 1);
    SwitchMetalTexture *depth = fakeDepthTexture(MTLPixelFormatDepth32Float, 1);
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = (id<MTLTexture>)color;
    d.colorAttachments[0].loadAction = MTLLoadActionClear;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    d.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
    d.depthAttachment.texture = (id<MTLTexture>)depth;
    d.depthAttachment.loadAction = MTLLoadActionClear;
    d.depthAttachment.storeAction = MTLStoreActionDontCare;
    d.depthAttachment.clearDepth = 0.5;
    d.renderTargetWidth = 64;
    d.renderTargetHeight = 48;

    SwitchMetalRenderEncoder *e = [SwitchMetalRenderEncoder new];
    SwitchMetalPass facts{};
    ASSERT_TRUE(gm20bPassReadFast(cb, d, e, facts));
    EXPECT_EQ(facts.colorMask, 1u);
    EXPECT_EQ(facts.color[0].texture, (id<MTLTexture>)color);
    EXPECT_EQ(facts.color[0].load, MTLLoadActionClear);
    EXPECT_EQ(facts.color[0].store, MTLStoreActionStore);
    EXPECT_DOUBLE_EQ(facts.color[0].clear.red, 0.25);
    EXPECT_DOUBLE_EQ(facts.color[0].clear.green, 0.5);
    EXPECT_EQ(facts.depth, (id<MTLTexture>)depth);
    EXPECT_EQ(facts.depthLoad, MTLLoadActionClear);
    EXPECT_DOUBLE_EQ(facts.clearDepth, 0.5);
    EXPECT_EQ(facts.width, 64u);
    EXPECT_EQ(facts.height, 48u);
    EXPECT_EQ(e->_count, 1u);
    EXPECT_EQ(e->_formats[0], uint32_t(MTLPixelFormatBGRA8Unorm));
    EXPECT_EQ(e->_zeta, uint32_t(MTLPixelFormatDepth32Float));
    EXPECT_EQ(e->_samples, 1u);
}

TEST_F(GM20BPassRead, FullPodReadsResolvesFiltersLevelsSlicesAndArrayLength)
{
    SwitchMetalTexture *color = fakeColorTexture(MTLPixelFormatBGRA8Unorm, 4);
    SwitchMetalTexture *colorResolve = fakeColorTexture(MTLPixelFormatBGRA8Unorm, 1);
    SwitchMetalTexture *depth = fakeDepthTexture(MTLPixelFormatDepth32Float_Stencil8, 4);
    SwitchMetalTexture *depthResolve = fakeDepthTexture(MTLPixelFormatDepth32Float, 1);
    SwitchMetalTexture *stencilResolve = fakeDepthTexture(MTLPixelFormatStencil8, 1);
    SwitchMetalBuffer *vis = [SwitchMetalBuffer new];

    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[1].texture = (id<MTLTexture>)color;
    d.colorAttachments[1].level = 2;
    d.colorAttachments[1].slice = 3;
    d.colorAttachments[1].depthPlane = 4;
    d.colorAttachments[1].loadAction = MTLLoadActionLoad;
    d.colorAttachments[1].storeAction = MTLStoreActionStoreAndMultisampleResolve;
    d.colorAttachments[1].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.4);
    d.colorAttachments[1].resolveTexture = (id<MTLTexture>)colorResolve;
    d.colorAttachments[1].resolveLevel = 1;
    d.colorAttachments[1].resolveSlice = 2;
    d.colorAttachments[1].resolveDepthPlane = 5;

    d.depthAttachment.texture = (id<MTLTexture>)depth;
    d.depthAttachment.level = 1;
    d.depthAttachment.slice = 2;
    d.depthAttachment.loadAction = MTLLoadActionClear;
    d.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
    d.depthAttachment.clearDepth = 0.75;
    d.depthAttachment.resolveTexture = (id<MTLTexture>)depthResolve;
    d.depthAttachment.resolveLevel = 3;
    d.depthAttachment.resolveSlice = 4;
    d.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterMax;

    d.stencilAttachment.texture = (id<MTLTexture>)depth;
    d.stencilAttachment.level = 1;
    d.stencilAttachment.slice = 2;
    d.stencilAttachment.loadAction = MTLLoadActionLoad;
    d.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
    d.stencilAttachment.clearStencil = 0x5au;
    d.stencilAttachment.resolveTexture = (id<MTLTexture>)stencilResolve;
    d.stencilAttachment.resolveLevel = 2;
    d.stencilAttachment.resolveSlice = 1;
    d.stencilAttachment.stencilResolveFilter = MTLMultisampleStencilResolveFilterDepthResolvedSample;

    d.visibilityResultBuffer = (id<MTLBuffer>)vis;
    d.renderTargetWidth = 128;
    d.renderTargetHeight = 96;
    d.renderTargetArrayLength = 6;
    d.defaultRasterSampleCount = 4;

    SwitchMetalPassDesc pd;
    gm20bPassReadDesc(d, pd);
    EXPECT_TRUE(pd.fromPod);
    EXPECT_EQ(pd.color[1].texture, (id<MTLTexture>)color);
    EXPECT_EQ(pd.color[1].level, 2u);
    EXPECT_EQ(pd.color[1].slice, 3u);
    EXPECT_EQ(pd.color[1].depthPlane, 4u);
    EXPECT_EQ(pd.color[1].loadAction, MTLLoadActionLoad);
    EXPECT_EQ(pd.color[1].storeAction, MTLStoreActionStoreAndMultisampleResolve);
    EXPECT_DOUBLE_EQ(pd.color[1].clearColor.red, 0.1);
    EXPECT_EQ(pd.color[1].resolveTexture, (id<MTLTexture>)colorResolve);
    EXPECT_EQ(pd.color[1].resolveLevel, 1u);
    EXPECT_EQ(pd.color[1].resolveSlice, 2u);
    EXPECT_EQ(pd.color[1].resolveDepthPlane, 5u);

    EXPECT_EQ(pd.depth.texture, (id<MTLTexture>)depth);
    EXPECT_EQ(pd.depth.level, 1u);
    EXPECT_EQ(pd.depth.slice, 2u);
    EXPECT_DOUBLE_EQ(pd.depth.clearDepth, 0.75);
    EXPECT_EQ(pd.depth.resolveTexture, (id<MTLTexture>)depthResolve);
    EXPECT_EQ(pd.depth.resolveLevel, 3u);
    EXPECT_EQ(pd.depth.resolveSlice, 4u);
    EXPECT_EQ(pd.depth.depthResolveFilter, MTLMultisampleDepthResolveFilterMax);

    EXPECT_EQ(pd.stencil.texture, (id<MTLTexture>)depth);
    EXPECT_EQ(pd.stencil.clearStencil, 0x5au);
    EXPECT_EQ(pd.stencil.resolveTexture, (id<MTLTexture>)stencilResolve);
    EXPECT_EQ(pd.stencil.resolveLevel, 2u);
    EXPECT_EQ(pd.stencil.resolveSlice, 1u);
    EXPECT_EQ(pd.stencil.stencilResolveFilter, MTLMultisampleStencilResolveFilterDepthResolvedSample);

    EXPECT_EQ(pd.visibilityResultBuffer, (id<MTLBuffer>)vis);
    EXPECT_EQ(pd.renderTargetWidth, 128u);
    EXPECT_EQ(pd.renderTargetHeight, 96u);
    EXPECT_EQ(pd.renderTargetArrayLength, 6u);
    EXPECT_EQ(pd.defaultRasterSampleCount, 4u);
}

TEST_F(GM20BPassRead, ZeroTextureRetentionOnceRecordingReturns)
{
    __weak SwitchMetalTexture *gone;
    @autoreleasepool {
        SwitchMetalTexture *target = fakeColorTexture();
        gone = target;
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        d.colorAttachments[0].texture = (id<MTLTexture>)target;
        d.colorAttachments[0].loadAction = MTLLoadActionClear;
        d.colorAttachments[0].storeAction = MTLStoreActionStore;
        SwitchMetalCommandBuffer *b = takenCommandBuffer();
        SwitchMetalRenderEncoder *e = [SwitchMetalRenderEncoder new];
        SwitchMetalPass facts{};
        ASSERT_TRUE(gm20bPassReadFast(b, d, e, facts));
        gm20bRecordingDone(b);
    }
    EXPECT_EQ(gone, nil) << "the returned recording still retained the pass texture";
}

TEST_F(GM20BPassRead, BurstOfTwentyFourLeavesNoTextureAlive)
{
    constexpr int kBurst = 24;
    __weak SwitchMetalTexture *gone[kBurst];
    @autoreleasepool {
        std::vector<SwitchMetalCommandBuffer *> burst;
        for (int i = 0; i < kBurst; i++) {
            SwitchMetalTexture *target = fakeColorTexture();
            gone[i] = target;
            MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
            d.colorAttachments[0].texture = (id<MTLTexture>)target;
            d.colorAttachments[0].loadAction = MTLLoadActionClear;
            d.colorAttachments[0].storeAction = MTLStoreActionStore;
            SwitchMetalCommandBuffer *b = takenCommandBuffer();
            SwitchMetalRenderEncoder *e = [SwitchMetalRenderEncoder new];
            SwitchMetalPass facts{};
            ASSERT_TRUE(gm20bPassReadFast(b, d, e, facts));
            burst.push_back(b);
        }
        for (SwitchMetalCommandBuffer *b : burst)
            gm20bRecordingDone(b);
    }
    for (int i = 0; i < kBurst; i++)
        EXPECT_EQ(gone[i], nil) << "texture " << i << " outlived its command buffer";
}

}  // namespace
