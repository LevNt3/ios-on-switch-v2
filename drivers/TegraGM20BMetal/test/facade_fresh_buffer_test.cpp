// SPDX-License-Identifier: MIT
// A new Private buffer reads zeros as Metal's does, through the facade over the kernel model: one made on a span a freed
// Private buffer left dirty, in a chunk no host-visible buffer reached (so no CPU zeroed it), is filled by the copy engine
// ahead of the first submission that names it (TegraGM20BMetalFresh.h establishFreshBuffer), counted in switchMetalFresh.
#include "facade_harness.h"
#include "bazel/testing/fresh_process.h"
#include "../TegraGM20BMetalObjects.h"

#include <gtest/gtest.h>

namespace {

constexpr NSUInteger kBytes = 64 * 1024;

uint64_t filled(id<MTLDevice> device, NSString *key)
{
    return [harness::ask(device, "switchMetalFresh")[key] unsignedLongLongValue];
}

void commitAndWait(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
}

void aPrivateBufferOnADirtySpanIsFilledBeforeItsFirstUse()
{
    const std::string pack = harness::writePack(harness::packKey(MTLPixelFormatBGRA8Unorm));
    id<MTLDevice> device = harness::open(pack);
    ASSERT_NE(device, nil);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    uint64_t va = 0;
    @autoreleasepool {
        id<MTLBuffer> first = [device newBufferWithLength:kBytes options:MTLResourceStorageModePrivate];
        ASSERT_NE(first, nil);
        va = ((SwitchMetalBuffer *)first)->_raw.va;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b fillBuffer:first range:NSMakeRange(0, kBytes) value:0xab];
        [b endEncoding];
        commitAndWait(cb);
    }
    id<MTLBuffer> second = nil;
    for (int tries = 0; tries < 8 && !second; tries++) {
        id<MTLBuffer> made = [device newBufferWithLength:kBytes options:MTLResourceStorageModePrivate];
        ASSERT_NE(made, nil);
        if (((SwitchMetalBuffer *)made)->_raw.va == va)
            second = made;
    }
    ASSERT_NE(second, nil) << "no new Private buffer took the freed one's span";
    EXPECT_TRUE(((SwitchMetalBuffer *)second)->_raw.freshFill);

    const uint64_t before = filled(device, @"filled"), bytesBefore = filled(device, @"filled_bytes");
    id<MTLBuffer> out = [device newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromBuffer:second sourceOffset:0 toBuffer:out destinationOffset:0 size:kBytes];
    [b endEncoding];
    commitAndWait(cb);
    EXPECT_EQ(filled(device, @"filled") - before, 1u)
        << "the buffer's first use read the span as its last owner left it";
    EXPECT_EQ(filled(device, @"filled_bytes") - bytesBefore, uint64_t(kBytes));

    const uint64_t again = filled(device, @"filled");
    id<MTLCommandBuffer> next = [queue commandBuffer];
    id<MTLBlitCommandEncoder> n = [next blitCommandEncoder];
    [n copyFromBuffer:second sourceOffset:0 toBuffer:out destinationOffset:0 size:kBytes];
    [n endEncoding];
    commitAndWait(next);
    EXPECT_EQ(filled(device, @"filled"), again) << "filled again at a later use";
}

TEST(GM20BFacadeFreshBuffer, APrivateBufferOnADirtySpanIsFilledBeforeItsFirstUse)
{
    switch_ios::test::ExpectPassesInFreshProcess(aPrivateBufferOnADirtySpanIsFilledBeforeItsFirstUse);
}

void fullTextureReplaceRegionDiscardsFreshWithoutFillBlit()
{
    const std::string pack = harness::writePack(harness::packKey(MTLPixelFormatBGRA8Unorm));
    id<MTLDevice> device = harness::open(pack);
    ASSERT_NE(device, nil);
    id<MTLCommandQueue> queue = [device newCommandQueue];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:32
                                                                                 height:32
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;

    // Prime the 3D channel so context initialization is not counted in job deltas below.
    id<MTLBuffer> primeBuf = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> prime = [queue commandBuffer];
    id<MTLBlitCommandEncoder> pb = [prime blitCommandEncoder];
    [pb fillBuffer:primeBuf range:NSMakeRange(0, 64) value:0];
    [pb endEncoding];
    commitAndWait(prime);

    id<MTLTexture> fullTex = [device newTextureWithDescriptor:td];
    ASSERT_NE(fullTex, nil);
    std::vector<uint8_t> pixels(32 * 32 * 4, 0x5a);
    const size_t jobsBeforeFull = [&] {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        return kernel_model::model.jobs.size();
    }();
    const uint64_t filledBefore = filled(device, @"filled");
    [fullTex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:pixels.data() bytesPerRow:32 * 4];
    const size_t jobsAfterFull = [&] {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        return kernel_model::model.jobs.size();
    }();
    const size_t fullJobs = jobsAfterFull - jobsBeforeFull;

    id<MTLTexture> partialTex = [device newTextureWithDescriptor:td];
    ASSERT_NE(partialTex, nil);
    const size_t jobsBeforePartial = [&] {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        return kernel_model::model.jobs.size();
    }();
    [partialTex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pixels.data() bytesPerRow:16 * 4];
    const size_t jobsAfterPartial = [&] {
        std::lock_guard<std::mutex> l(kernel_model::callLock);
        return kernel_model::model.jobs.size();
    }();
    const size_t partialJobs = jobsAfterPartial - jobsBeforePartial;
    // Partial overwrite submits one extra synchronous fresh-fill job ahead of transferTexture; full overwrite discards
    // fresh instead.
    EXPECT_EQ(partialJobs, fullJobs + 1u);

    id<MTLBuffer> out = [device newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:fullTex
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(32, 32, 1)
                        toBuffer:out
               destinationOffset:0
          destinationBytesPerRow:32 * 4
        destinationBytesPerImage:32 * 32 * 4];
    [b endEncoding];
    commitAndWait(cb);
    EXPECT_EQ(filled(device, @"filled"), filledBefore);
}

TEST(GM20BFacadeFreshBuffer, FullTextureReplaceRegionDiscardsFreshWithoutFillBlit)
{
    switch_ios::test::ExpectPassesInFreshProcess(fullTextureReplaceRegionDiscardsFreshWithoutFillBlit);
}

void freshTextureClearedThroughPixelFormatViewSkipsFillBlit()
{
    const std::string pack = harness::writePack(harness::packKey(MTLPixelFormatBGRA8Unorm));
    id<MTLDevice> device = harness::open(pack);
    ASSERT_NE(device, nil);
    id<MTLCommandQueue> queue = [device newCommandQueue];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:64
                                                                                 height:64
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;

    // Make one private texture, use it, and release it so the next texture of the same size reuses a dirty span.
    uint64_t va = 0;
    @autoreleasepool {
        id<MTLTexture> first = [device newTextureWithDescriptor:td];
        ASSERT_NE(first, nil);
        va = ((SwitchMetalTexture *)first)->_raw.va;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = first;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        commitAndWait(cb);
    }

    id<MTLTexture> reused = nil;
    for (int tries = 0; tries < 8 && !reused; tries++) {
        id<MTLTexture> made = [device newTextureWithDescriptor:td];
        ASSERT_NE(made, nil);
        if (((SwitchMetalTexture *)made)->_raw.va == va)
            reused = made;
    }
    ASSERT_NE(reused, nil);
    id<MTLTexture> srgbView = [reused newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    ASSERT_NE(srgbView, nil);

    const uint64_t filledBefore = filled(device, @"filled");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = srgbView;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    commitAndWait(cb);
    EXPECT_EQ(filled(device, @"filled"), filledBefore);
}

TEST(GM20BFacadeFreshBuffer, FreshTextureClearedThroughPixelFormatViewSkipsFillBlit)
{
    switch_ios::test::ExpectPassesInFreshProcess(freshTextureClearedThroughPixelFormatViewSkipsFillBlit);
}

}  // namespace
