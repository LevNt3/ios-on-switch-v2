// SPDX-License-Identifier: MIT
#include "device_harness.h"
#include "facade_harness.h"
#include "predication_model.h"

@protocol SwitchPurgeableSPI
- (BOOL)isPurgeable;
@end

namespace {

static BOOL queryPurgeable(id obj)
{
    return [(id<SwitchPurgeableSPI>)obj isPurgeable];
}

void runBlitJobs(size_t firstJob)
{
    predication_model::Gpu gpu(0);
    gpu.map = [](uint64_t va) {
        return kernel_model::model.host(va);
    };
    for (size_t j = firstJob; j < kernel_model::model.jobs.size(); ++j)
        for (const auto &push : kernel_model::model.jobs[j].pushes) {
            const auto *words =
                reinterpret_cast<const uint32_t *>(kernel_model::model.host(push.va, uint64_t(push.dwords) * 4));
            ASSERT_NE(words, nullptr);
            gpu.run(words, push.dwords, true);
        }
}

TEST(FacadeParkedHeap, SharedHeapParksOnGiveBackAndRestoresResidentAndReclaimedAtIdenticalContents)
{
    kernel_model::model.infoFlags |= TegraGM20BInfoBoPark;
    @autoreleasepool {
        id<MTLDevice> device = facade::device();
        ASSERT_NE(device, nil);

        const size_t importsBefore = kernel_model::model.imports.size();
        id<MTLHeap> h = facade::heap(MTLStorageModeShared, 1u << 20);
        ASSERT_NE(h, nil);
        const uint32_t index = ((SwitchMetalHeap *)h)->_arena - 1;
        const uint64_t initialHandle = gm20b::DeviceHarness::arena(*gRM->raw, index).handle;
        ASSERT_NE(initialHandle, 0u);
        EXPECT_EQ(kernel_model::model.imports.size(), importsBefore);

        id<MTLBuffer> buf = [h newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        ASSERT_NE(buf, nil);
        void *const stablePtr = buf.contents;
        ASSERT_NE(stablePtr, nullptr);
        memset(stablePtr, 0x5A, 65536);

        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        EXPECT_TRUE(queryPurgeable(h));
        gRawRelease.release();
        EXPECT_TRUE(gRM->raw->arenaPurged(index));
        EXPECT_GE(kernel_model::model.parkCalls, 1u);
        EXPECT_EQ(kernel_model::model.badUnmaps, 0u);
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateKeepCurrent], MTLPurgeableStateVolatile);
        EXPECT_TRUE(queryPurgeable(h));

        // Resident unpark preserves the backing handle, [buf contents], page contents, and reports Volatile.
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateVolatile);
        EXPECT_FALSE(queryPurgeable(h));
        EXPECT_FALSE(gRM->raw->arenaPurged(index));
        EXPECT_GE(kernel_model::model.unparkResident, 1u);
        EXPECT_EQ(buf.contents, stablePtr);
        EXPECT_EQ(gm20b::DeviceHarness::arena(*gRM->raw, index).handle, initialHandle);
        const auto *bytes = static_cast<const uint8_t *>(buf.contents);
        EXPECT_TRUE(std::all_of(bytes, bytes + 65536, [](uint8_t v) {
            return v == 0x5A;
        }));

        // Explicit Reclaimed NonVolatile reports Empty and restores at the identical CPU pointer.
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        gRawRelease.release();
        ASSERT_TRUE(gRM->raw->arenaPurged(index));
        ASSERT_TRUE(kernel_model::model.reclaimParked(initialHandle));
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateEmpty);
        EXPECT_FALSE(queryPurgeable(h));
        EXPECT_FALSE(gRM->raw->arenaPurged(index));
        EXPECT_EQ(buf.contents, stablePtr);
        const uint64_t secondHandle = gm20b::DeviceHarness::arena(*gRM->raw, index).handle;
        ASSERT_NE(secondHandle, initialHandle);
        EXPECT_EQ(kernel_model::model.bos.count(initialHandle), 0u);

        // Reclaimed restore on command-buffer commit maps a fresh BO via MapFixed and completes a GPU blit.
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        gRawRelease.release();
        ASSERT_TRUE(gRM->raw->arenaPurged(index));
        ASSERT_TRUE(kernel_model::model.reclaimParked(secondHandle));

        id<MTLBuffer> src = [device newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        ASSERT_NE(src, nil);
        std::vector<uint8_t> expected(65536);
        for (size_t i = 0; i < expected.size(); ++i)
            expected[i] = uint8_t((i * 29) ^ (i >> 8));
        memcpy(src.contents, expected.data(), expected.size());

        id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:src sourceOffset:0 toBuffer:buf destinationOffset:0 size:expected.size()];
        [blit endEncoding];
        const size_t firstJob = kernel_model::model.jobs.size();
        [cb commit];
        [cb waitUntilCompleted];
        ASSERT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
        runBlitJobs(firstJob);

        EXPECT_FALSE(gRM->raw->arenaPurged(index));
        EXPECT_EQ(buf.contents, stablePtr);
        EXPECT_GE(kernel_model::model.unparkReclaimed, 2u);
        EXPECT_GE(kernel_model::model.fixedMaps, 2u);
        EXPECT_NE(gm20b::DeviceHarness::arena(*gRM->raw, index).handle, secondHandle);
        EXPECT_EQ(kernel_model::model.bos.count(secondHandle), 0u);
        EXPECT_EQ(memcmp(buf.contents, expected.data(), expected.size()), 0);
        EXPECT_EQ(kernel_model::model.imports.size(), importsBefore);
        EXPECT_EQ(kernel_model::model.badUnmaps, 0u);

        if (NSDictionary *mem = harness::ask(device, "switchMetalMemory"))
            EXPECT_EQ([mem[@"host_zeroed"] unsignedLongLongValue], 0u);
    }
}

TEST(FacadeParkedHeap, IdleClientBufferChunkParksOnGiveBackAndUnparksResident)
{
    kernel_model::model.infoFlags |= TegraGM20BInfoBoPark;
    @autoreleasepool {
        id<MTLDevice> device = facade::device();
        ASSERT_NE(device, nil);
        const unsigned parksBefore = kernel_model::model.parkCalls;
        const unsigned unparksBefore = kernel_model::model.unparkResident;
        @autoreleasepool {
            id<MTLBuffer> tmp = [device newBufferWithLength:65536 options:MTLResourceStorageModePrivate];
            ASSERT_NE(tmp, nil);
        }
        gRawRelease.release();
        EXPECT_GT(kernel_model::model.parkCalls, parksBefore);
        @autoreleasepool {
            id<MTLBuffer> again = [device newBufferWithLength:65536 options:MTLResourceStorageModePrivate];
            ASSERT_NE(again, nil);
        }
        EXPECT_GT(kernel_model::model.unparkResident, unparksBefore);
        EXPECT_EQ(kernel_model::model.badUnmaps, 0u);
    }
}

TEST(FacadeParkedHeap, FailedNonVolatileRestoreRollsBackPurgeableState)
{
    kernel_model::model.infoFlags |= TegraGM20BInfoBoPark;
    @autoreleasepool {
        id<MTLDevice> device = facade::device();
        ASSERT_NE(device, nil);

        id<MTLHeap> h = facade::heap(MTLStorageModeShared, 1u << 20);
        ASSERT_NE(h, nil);
        const uint32_t index = ((SwitchMetalHeap *)h)->_arena - 1;
        id<MTLBuffer> buf = [h newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        ASSERT_NE(buf, nil);
        memset(buf.contents, 0x22, 65536);

        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        gRawRelease.release();
        ASSERT_TRUE(gRM->raw->arenaPurged(index));

        kernel_model::model.forceUnparkBusy = true;
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateEmpty);
        EXPECT_TRUE(gRM->raw->arenaPurged(index));
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateKeepCurrent], MTLPurgeableStateVolatile);
        kernel_model::model.forceUnparkBusy = false;

        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateVolatile);
        EXPECT_FALSE(gRM->raw->arenaPurged(index));
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateKeepCurrent], MTLPurgeableStateNonVolatile);
        EXPECT_EQ(kernel_model::model.badUnmaps, 0u);
    }
}

TEST(FacadeParkedHeap, PrivateHeapParksAndUnparksResidentOrReclaimedWithAccuratePurgeableState)
{
    kernel_model::model.infoFlags |= TegraGM20BInfoBoPark;
    @autoreleasepool {
        id<MTLDevice> device = facade::device();
        ASSERT_NE(device, nil);

        id<MTLHeap> h = facade::heap(MTLStorageModePrivate, 1u << 20);
        ASSERT_NE(h, nil);
        const uint32_t index = ((SwitchMetalHeap *)h)->_arena - 1;
        const uint64_t initialHandle = gm20b::DeviceHarness::arena(*gRM->raw, index).handle;
        ASSERT_NE(initialHandle, 0u);
        EXPECT_FALSE(kernel_model::model.bos.at(initialHandle).coherent);
        EXPECT_FALSE(kernel_model::model.bos.at(initialHandle).system);
        EXPECT_TRUE(kernel_model::model.bos.at(initialHandle).mapped);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:128
                                                                                     height:128
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [h newTextureWithDescriptor:td];
        ASSERT_NE(tex, nil);

        const unsigned parksBefore = kernel_model::model.parkCalls;
        const unsigned residentBefore = kernel_model::model.unparkResident;
        const unsigned reclaimedBefore = kernel_model::model.unparkReclaimed;

        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        EXPECT_TRUE(queryPurgeable(h));
        EXPECT_TRUE(queryPurgeable(tex));
        gRawRelease.release();
        EXPECT_TRUE(gRM->raw->arenaPurged(index));
        EXPECT_GT(kernel_model::model.parkCalls, parksBefore);
        EXPECT_EQ(kernel_model::model.bos.at(initialHandle).parkState, kernel_model::ParkState::Parked);
        EXPECT_TRUE(kernel_model::model.bos.at(initialHandle).parkedGuard);
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateKeepCurrent], MTLPurgeableStateVolatile);

        // Resident unpark reports Volatile, keeps same handle, and re-adds to the resource set.
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateVolatile);
        EXPECT_FALSE(queryPurgeable(h));
        EXPECT_FALSE(gRM->raw->arenaPurged(index));
        EXPECT_GT(kernel_model::model.unparkResident, residentBefore);
        EXPECT_EQ(gm20b::DeviceHarness::arena(*gRM->raw, index).handle, initialHandle);
        EXPECT_NE(kernel_model::model.bos.at(initialHandle).set, 0u);

        // Reclaimed private heap reports Empty and allocates a fresh non-coherent BO at identical GPU VA.
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        gRawRelease.release();
        ASSERT_TRUE(gRM->raw->arenaPurged(index));
        ASSERT_TRUE(kernel_model::model.reclaimParked(initialHandle));
        EXPECT_EQ([h setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateEmpty);
        EXPECT_GT(kernel_model::model.unparkReclaimed, reclaimedBefore);
        const uint64_t secondHandle = gm20b::DeviceHarness::arena(*gRM->raw, index).handle;
        ASSERT_NE(secondHandle, 0u);
        EXPECT_NE(secondHandle, initialHandle);
        EXPECT_EQ(kernel_model::model.bos.count(initialHandle), 0u);
        EXPECT_NE(kernel_model::model.bos.at(secondHandle).set, 0u);
        EXPECT_EQ(kernel_model::model.badUnmaps, 0u);
    }
}

TEST(FacadeParkedHeap, StandaloneBufferAndIOSurfacePurgeableStateContracts)
{
    kernel_model::model.infoFlags |= TegraGM20BInfoBoPark;
    @autoreleasepool {
        id<MTLDevice> device = facade::device();
        ASSERT_NE(device, nil);

        // Dedicated standalone private buffer: volatile park + resident unpark reports Volatile; reclaimed reports Empty.
        id<MTLBuffer> privBuf = [device newBufferWithLength:4u << 20 options:MTLResourceStorageModePrivate];
        ASSERT_NE(privBuf, nil);
        const unsigned parksBefore = kernel_model::model.parkCalls;
        const unsigned residentBefore = kernel_model::model.unparkResident;
        const unsigned reclaimedBefore = kernel_model::model.unparkReclaimed;
        EXPECT_FALSE(queryPurgeable(privBuf));
        EXPECT_EQ([privBuf setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        EXPECT_TRUE(queryPurgeable(privBuf));
        gRawRelease.release();
        EXPECT_GT(kernel_model::model.parkCalls, parksBefore);
        EXPECT_EQ([privBuf setPurgeableState:MTLPurgeableStateKeepCurrent], MTLPurgeableStateVolatile);

        EXPECT_EQ([privBuf setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateVolatile);
        EXPECT_FALSE(queryPurgeable(privBuf));
        EXPECT_GT(kernel_model::model.unparkResident, residentBefore);

        EXPECT_EQ([privBuf setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        gRawRelease.release();
        {
            std::lock_guard<std::mutex> hold(kernel_model::callLock);
            EXPECT_GT(kernel_model::model.reclaimAllParked(), 0u);
        }
        EXPECT_EQ([privBuf setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateEmpty);
        EXPECT_FALSE(queryPurgeable(privBuf));
        EXPECT_GT(kernel_model::model.unparkReclaimed, reclaimedBefore);

        // Standalone shared buffer: unparked/unreclaimed keeps contents and reports Volatile; explicit Empty reports Empty.
        id<MTLBuffer> buf = [device newBufferWithLength:4u << 20 options:MTLResourceStorageModeShared];
        ASSERT_NE(buf, nil);
        memset(buf.contents, 0x7E, 4096);
        EXPECT_EQ([buf setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        EXPECT_TRUE(queryPurgeable(buf));
        gRawRelease.release();
        EXPECT_EQ([buf setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateVolatile);
        EXPECT_FALSE(queryPurgeable(buf));
        const auto *p = static_cast<const uint8_t *>(buf.contents);
        EXPECT_TRUE(std::all_of(p, p + 4096, [](uint8_t v) {
            return v == 0x7E;
        }));
        EXPECT_EQ([buf setPurgeableState:MTLPurgeableStateEmpty], MTLPurgeableStateNonVolatile);
        EXPECT_EQ([buf setPurgeableState:MTLPurgeableStateNonVolatile], MTLPurgeableStateEmpty);

        // IOSurface-backed texture forwards purgeable state to IOSurfaceSetPurgeable.
        NSDictionary *props = @{
            (id)kIOSurfaceWidth : @64,
            (id)kIOSurfaceHeight : @64,
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfaceBytesPerRow : @256,
            (id)kIOSurfacePixelFormat : @(uint32_t('BGRA')),
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        ASSERT_NE(surface, nullptr);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:64
                                                                                     height:64
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> surfTex = [device newTextureWithDescriptor:td iosurface:surface plane:0];
        ASSERT_NE(surfTex, nil);
        EXPECT_FALSE(queryPurgeable(surfTex));
        EXPECT_EQ([surfTex setPurgeableState:MTLPurgeableStateVolatile], MTLPurgeableStateNonVolatile);
        EXPECT_TRUE(queryPurgeable(surfTex));
        uint32_t ioState = 0;
        EXPECT_EQ(IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableKeepCurrent, &ioState), KERN_SUCCESS);
        EXPECT_EQ(ioState, uint32_t(kIOSurfacePurgeableVolatile));
        const MTLPurgeableState restored = [surfTex setPurgeableState:MTLPurgeableStateNonVolatile];
        EXPECT_TRUE(restored == MTLPurgeableStateVolatile || restored == MTLPurgeableStateEmpty);
        EXPECT_FALSE(queryPurgeable(surfTex));
        CFRelease(surface);
    }
}

}  // namespace
