// SPDX-License-Identifier: MIT
#include "facade_drawn.h"
#include "../TegraGM20BMetalInternal.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>

namespace {

using namespace drawn;

MTLTextureDescriptor *makeDesc(uint32_t width, uint32_t height, MTLPixelFormat fmt, uint32_t levels = 1,
                               MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:levels > 1];
    d.mipmapLevelCount = levels;
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    return d;
}

id<MTLHeap> makePrivateHeap(id<MTLDevice> device, NSUInteger size = 16u << 20)
{
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = size;
    hd.storageMode = MTLStorageModePrivate;
    hd.type = MTLHeapTypeAutomatic;
    return [device newHeapWithDescriptor:hd];
}

void oneShotHeapParksZeroShells()
{
    const Opened o = openPacked(true);
    ASSERT_NE(o.device, nil) << o.why;
    id<MTLHeap> heap = makePrivateHeap(o.device);
    ASSERT_NE(heap, nil);
    const uint32_t headersBefore = gRM->raw->headersLeft();
    @autoreleasepool {
        id<MTLTexture> t0 = [heap newTextureWithDescriptor:makeDesc(64, 64, MTLPixelFormatBGRA8Unorm)];
        id<MTLTexture> t1 = [heap newTextureWithDescriptor:makeDesc(96, 64, MTLPixelFormatBGRA8Unorm)];
        ASSERT_TRUE(t0 != nil && t1 != nil);
        [t0 makeAliasable];
        [t1 makeAliasable];
    }
    EXPECT_EQ(gRM->raw->headersLeft(), headersBefore) << "unique shapes must keep 0 parked TIC slots";
}

void reusedShellResetsEveryTexturePropertyAcrossShapesAndFormats()
{
    const Opened o = openPacked(true);
    ASSERT_NE(o.device, nil) << o.why;
    id<MTLHeap> heap = makePrivateHeap(o.device);
    ASSERT_NE(heap, nil);
    MTLTextureDescriptor *shapeA = makeDesc(128, 64, MTLPixelFormatBGRA8Unorm);

    uint32_t parkedTic = 0;
    uint64_t oldIdentity = 0;
    @autoreleasepool {
        id<MTLTexture> a0 = [heap newTextureWithDescriptor:shapeA];
        id<MTLTexture> a1 = [heap newTextureWithDescriptor:shapeA];
        ASSERT_TRUE(a0 != nil && a1 != nil);
        a0.label = @"stale-label-0";
        a1.label = @"stale-label-1";
        [a0 makeAliasable];
        [a1 makeAliasable];
        // a0 is destroyed last at autoreleasepool exit, so its shell sits on top of the LIFO pool.
        parkedTic = ((SwitchMetalTexture *)a0)->_raw.tic;
        oldIdentity = ((SwitchMetalTexture *)a0)->_identity;
        ASSERT_NE(parkedTic, 0u);
    }

    MTLTextureDescriptor *shapeB = makeDesc(256, 128, MTLPixelFormatRGBA16Float);
    @autoreleasepool {
        id<MTLTexture> b = [heap newTextureWithDescriptor:shapeB];
        ASSERT_NE(b, nil);
        SwitchMetalTexture *rawB = (SwitchMetalTexture *)b;
        EXPECT_EQ(rawB->_raw.tic, parkedTic) << "expected recycled TIC slot from heap pool";
        EXPECT_NE(rawB->_identity, oldIdentity);
        EXPECT_EQ(b.label, nil);
        EXPECT_FALSE([b isAliasable]);
        EXPECT_EQ(b.pixelFormat, MTLPixelFormatRGBA16Float);
        EXPECT_EQ(b.width, 256u);
        EXPECT_EQ(b.height, 128u);
        EXPECT_EQ(b.swizzle.red, MTLTextureSwizzleRed);
        EXPECT_EQ(b.swizzle.green, MTLTextureSwizzleGreen);
        EXPECT_EQ(b.swizzle.blue, MTLTextureSwizzleBlue);
        EXPECT_EQ(b.swizzle.alpha, MTLTextureSwizzleAlpha);
    }
}

void gpuResourceIdAndDerivedViewsBypassPool()
{
    const Opened o = openPacked(true);
    ASSERT_NE(o.device, nil) << o.why;
    id<MTLHeap> heap = makePrivateHeap(o.device);
    ASSERT_NE(heap, nil);
    MTLTextureDescriptor *d = makeDesc(64, 64, MTLPixelFormatBGRA8Unorm);
    SwitchMetalHeap *rawHeap = (SwitchMetalHeap *)heap;

    @autoreleasepool {
        id<MTLTexture> w0 = [heap newTextureWithDescriptor:d];
        id<MTLTexture> w1 = [heap newTextureWithDescriptor:d];
        ASSERT_TRUE(w0 != nil && w1 != nil);
    }
    gm20bReleaseHeapPools(false);
    @autoreleasepool {
        id<MTLTexture> w0 = [heap newTextureWithDescriptor:d];
        id<MTLTexture> w1 = [heap newTextureWithDescriptor:d];
        ASSERT_TRUE(w0 != nil && w1 != nil);
    }
    ASSERT_TRUE(rawHeap->_shellPool != nullptr);
    std::vector<gm20b::RecycledHeapShell> clear;
    rawHeap->_shellPool->drain(clear, false, 0);
    for (auto &s : clear) {
        if (s.stampSlot)
            gm20bReleaseStampSlot(s.stampSlot);
        gRM->raw->destroyRecycledShell(s);
    }
    ASSERT_EQ(rawHeap->_shellPool->parkedPlain(), 0u);

    @autoreleasepool {
        id<MTLTexture> idTex = [heap newTextureWithDescriptor:d];
        ASSERT_NE(idTex, nil);
        (void)[idTex gpuResourceID];
    }
    EXPECT_EQ(rawHeap->_shellPool->parkedPlain(), 0u) << "a gpuResourceID-named texture must not enter the pool";
}

void storablePyramidReusesChainAndVolatileCriticalReleaseDrainsAll()
{
    const Opened o = openPacked(true);
    ASSERT_NE(o.device, nil) << o.why;
    const uint32_t headersBase = gRM->raw->headersLeft();
    MTLTextureDescriptor *pyr = makeDesc(96, 64, MTLPixelFormatBGRA8Unorm, 4,
                                         MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsage(0x10000));

    @autoreleasepool {
        id<MTLHeap> heap = makePrivateHeap(o.device);
        ASSERT_NE(heap, nil);
        uint32_t tic0 = 0;
        gm20b::Texture::Chain *chain0 = nullptr;
        @autoreleasepool {
            id<MTLTexture> p0 = [heap newTextureWithDescriptor:pyr];
            id<MTLTexture> p1 = [heap newTextureWithDescriptor:pyr];
            ASSERT_TRUE(p0 != nil && p1 != nil);
            [p0 makeAliasable];
            [p1 makeAliasable];
            tic0 = ((SwitchMetalTexture *)p0)->_raw.tic;
            chain0 = ((SwitchMetalTexture *)p0)->_raw.chain;
            ASSERT_NE(chain0, nullptr);
        }
        EXPECT_LT(gRM->raw->headersLeft(), headersBase) << "parked pyramid shell holds its 5 TIC slots";

        @autoreleasepool {
            id<MTLTexture> p2 = [heap newTextureWithDescriptor:pyr];
            ASSERT_NE(p2, nil);
            SwitchMetalTexture *raw2 = (SwitchMetalTexture *)p2;
            EXPECT_EQ(raw2->_raw.tic, tic0);
            EXPECT_EQ(raw2->_raw.chain, chain0);
            for (uint32_t l = 0; l < 4; ++l)
                EXPECT_NE(raw2->_raw.chain->levelStoreTic[l], 0u) << l;
            [p2 makeAliasable];
        }

        [heap setPurgeableState:MTLPurgeableStateVolatile];
        EXPECT_EQ(gRM->raw->headersLeft(), headersBase) << "Volatile must drain all parked TICs";

        [heap setPurgeableState:MTLPurgeableStateNonVolatile];
        @autoreleasepool {
            id<MTLTexture> p0 = [heap newTextureWithDescriptor:pyr];
            id<MTLTexture> p1 = [heap newTextureWithDescriptor:pyr];
            ASSERT_TRUE(p0 != nil && p1 != nil);
        }
        EXPECT_LT(gRM->raw->headersLeft(), headersBase);
        gm20bReleaseHeapPools(false);
        EXPECT_EQ(gRM->raw->headersLeft(), headersBase) << "Critical release must drain all parked TICs";

        @autoreleasepool {
            id<MTLTexture> p0 = [heap newTextureWithDescriptor:pyr];
            id<MTLTexture> p1 = [heap newTextureWithDescriptor:pyr];
            ASSERT_TRUE(p0 != nil && p1 != nil);
        }
        EXPECT_LT(gRM->raw->headersLeft(), headersBase);
    }
    EXPECT_EQ(gRM->raw->headersLeft(), headersBase) << "heap dealloc must drain all parked TICs";
}

}  // namespace

TEST(GM20BFacadeHeapPool, OneShotHeapParksZeroShells)
{
    switch_ios::test::ExpectPassesInFreshProcess(oneShotHeapParksZeroShells);
}

TEST(GM20BFacadeHeapPool, ReusedShellResetsEveryTexturePropertyAcrossShapesAndFormats)
{
    switch_ios::test::ExpectPassesInFreshProcess(reusedShellResetsEveryTexturePropertyAcrossShapesAndFormats);
}

TEST(GM20BFacadeHeapPool, GpuResourceIdAndDerivedViewsBypassPool)
{
    switch_ios::test::ExpectPassesInFreshProcess(gpuResourceIdAndDerivedViewsBypassPool);
}

TEST(GM20BFacadeHeapPool, StorablePyramidReusesChainAndVolatileCriticalReleaseDrainsAll)
{
    switch_ios::test::ExpectPassesInFreshProcess(storablePyramidReusesChainAndVolatileCriticalReleaseDrainsAll);
}
