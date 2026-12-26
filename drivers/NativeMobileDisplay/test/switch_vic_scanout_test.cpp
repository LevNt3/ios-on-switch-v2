// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include "../../TegraDisplayFlip/TegraScanoutCopy.h"
#include "../../TegraVIC/SwitchVICScanoutConvert.h"
#include "bazel/testing/source_text.h"
#include "display_dc_test_model.h"

#define SWITCH_FRAME_TIMELINE          0
#define IONew(type, count)             static_cast<type *>(std::calloc(count, sizeof(type)))
#define IONewZero(type, count)         static_cast<type *>(std::calloc(count, sizeof(type)))
#define IODelete(pointer, type, count) std::free(pointer)
#define OSSafeReleaseNULL(p) \
    do {                     \
        if (p)               \
            (p)->release();  \
        (p) = nullptr;       \
    } while (0)

struct switch_gpu_backing {
    uint64_t first;
    uint32_t pages;
    unsigned refs;
};

struct switch_gpu_cpu_lease {};

struct OriginalLegacySwapRequest {
    int id;
};

class OSObject : public display_test::RefCounted {};

using IOByteCount = uint64_t;
constexpr unsigned kIOMemoryMapperNone = 0x800;
constexpr int kIODirectionOut = 1, kIOReturnSuccess = 0;

class IOMemoryDescriptor {
public:
    uint64_t pa = 0;
    unsigned prepares = 0;
    bool fail = false;

    int prepare(int)
    {
        if (fail)
            return -1;
        ++prepares;
        return kIOReturnSuccess;
    }

    void complete(int)
    {
        --prepares;
    }

    uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *length, unsigned)
    {
        EXPECT_GT(prepares, 0u) << "IOGMD: getPhysicalSegment requires a prepared descriptor";
        *length = 4096 - (offset & 4095);
        return pa + offset;
    }
};

constexpr int kIOReturnAborted = -14;
constexpr uint32_t kNativeBlockWidth = 720, kNativeBlockHeight = 1280, kScanBlockLog2 = 4;
constexpr uint64_t kNativeBlockStride = 2880, kNativeBlockBytes = 0x384000;

namespace {
TegraVICTraits traits = kTegraVICTraits;
IOMemoryDescriptor descriptor = {0x90000000};
uint64_t sourcePages[2048];
bool vicUp = true;
unsigned refusals, fences, placed, swapStages, snapshots;
int placeError, fenceError, completedStatus = 1;
int sourceStatus = 1, sourceWhy, windowBStatus = 1, windowBWhy;  // a producer's status, and why it failed
switch_gpu_cpu_lease sourceLease, targetLease;
switch_gpu_backing sourceBacking = {0x90000000, 2048, 1}, windowB = {0xa0000000, 256, 1};
TegraVICImage placedImage, placedLayout;
TegraVICOp placedOperation;
SwitchVICPlaceReads placedAlso;
switch_gpu_backing *placedTarget;
switch_gpu_backing_token fenced;
volatile uint64_t native_legacy_early_retires;

uint64_t mach_absolute_time()
{
    return 7;
}

void native_legacy_swap_stage(unsigned)
{
    ++swapStages;
}

void IOLog(const char *, ...)
{}

[[noreturn]] void panic(const char *, ...)
{
    throw std::runtime_error("panic");
}

void switch_refusal(const char *, const char *, const char *, ...)
{
    ++refusals;
}

bool tegra_vic_ready()
{
    return vicUp;
}

const TegraVICTraits *tegra_vic_traits()
{
    return &traits;
}

IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *)
{
    return &descriptor;
}

}  // namespace

// TegraScanoutCopy.h's: the completion VIC's fence delivers.
extern "C" void native_legacy_gpu_complete(void *, int status)
{
    completedStatus = status;
}

extern "C" int tegra_gm20b_surface_compressed(uint64_t)
{
    return 0;
}

extern "C" switch_gpu_backing *switch_gpu_backing_register(const uint64_t *pages, uint32_t count, uint32_t, void *,
                                                           void (*)(void *))
{
    for (uint32_t i = 0; i < count; ++i)
        EXPECT_EQ(pages[i], pages[0] + (uint64_t(i) << 12));
    return new switch_gpu_backing{pages[0], count, 1};
}

extern "C" void switch_gpu_backing_retain(switch_gpu_backing *backing)
{
    ++backing->refs;
}

extern "C" void switch_gpu_backing_release(switch_gpu_backing *backing)
{
    if (!--backing->refs)
        delete backing;
}

int switch_native_scanout_pitch_wait(OSObject *, SwitchNativeScanout *scanout)
{
    ++snapshots;
    *scanout = {};
    scanout->lease.lease = &sourceLease;
    scanout->view.native = &sourceBacking;
    scanout->view.producer = {41, 1, SWITCH_GPU_ENGINE_GM20B, 3};
    scanout->allocation.page_count = sourceBacking.pages;
    scanout->allocation.pages = sourcePages;
    return 0;
}

void switch_native_scanout_release(SwitchNativeScanout *scanout)
{
    *scanout = {};
}

int switch_vic_scanout_place(const SwitchNativeScanout *source, const TegraVICImage *image,
                             switch_gpu_backing *destination, const TegraVICImage *layout, const TegraVICOp *operation,
                             const SwitchVICPlaceReads &also, SwitchNativeScanout *output)
{
    EXPECT_EQ(source->view.native, &sourceBacking);
    ++placed;
    placedImage = *image;
    placedLayout = *layout;
    placedOperation = *operation;
    placedAlso = also;
    placedTarget = destination;
    if (placeError)
        return placeError;
    output->lease.lease = &targetLease;
    output->view.producer = {(uint64_t(5) << 32) + 77, 1, SWITCH_GPU_ENGINE_VIC, 161};
    return 0;
}

// The producers a failed job ran behind: the source's (job 41) and window B's (job 12).
extern "C" int switch_gpu_backing_tokens_failure(const switch_gpu_backing_token *tokens, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (tokens[i].value == 41 && sourceStatus < 0)
            return sourceWhy;
        if (tokens[i].value == 12 && windowBStatus < 0)
            return windowBWhy;
    }
    return 0;
}

extern "C" int switch_host1x_token_fence(const switch_gpu_backing_token *tokens, uint32_t count,
                                         void (*completed)(void *, int), void *)
{
    EXPECT_EQ(count, 1u);
    EXPECT_EQ(completed, native_legacy_gpu_complete);
    ++fences;
    fenced = tokens[0];
    return fenceError;
}

namespace {
struct Display {
    static constexpr unsigned kScanBuffers = 3;
    static constexpr int kNoBuffer = -1;
    static constexpr unsigned kGpuCopyDeadlineMS = 10000;
    static constexpr size_t swapId = offsetof(OriginalLegacySwapRequest, id);

    struct Ring {
        int free = 1, claimed = kNoBuffer, released = 0;

        int target() const
        {
            return claimed == kNoBuffer ? free : kNoBuffer;
        }

        void claim(int i)
        {
            claimed = i;
        }

        void release()
        {
            claimed = kNoBuffer;
            ++released;
        }
    } ring;

    struct Timer {
        unsigned armed = 0, cancelled = 0;

        void setTimeoutMS(unsigned)
        {
            ++armed;
        }

        void cancelTimeout()
        {
            ++cancelled;
        }
    } timer;

    struct Source {
        unsigned fired = 0;

        void interruptOccurred(void *, void *, int)
        {
            ++fired;
        }
    } source;

    struct Overlay {
        bool on;
        int slot;
    };

    struct PlaneSet {
        Overlay window[2];
    };

    struct Slot {
        SwitchNativeScanout *native;
    };

    bool primary = true, hwRotate = true, doubleBuffer = true, gpuCopy = true, copyStopping = false,
         copySuspending = false;
    bool kickDeferred = false, transferred = false, latchRetire = true, gpuRetired = false, rekick = false;
    bool hwSuspended = false, gpuPresentDeferred = false, gpuDonePending = false, gpuScanout = false;
    bool planeNextSet = false;
    uint64_t gpuSequence = 0, gpuOfferedAt = 0, gpuLength = 0;
    const OriginalLegacySwapRequest *gpuRequest = nullptr, *gpuPresented = nullptr, *pending = nullptr;
    int gpuPresentedEntry = 0;
    PlaneSet planeNext = {};
    Slot planeSlots[8] = {};
    Timer *gpuDeadline = &timer;
    Source *copySource = &source;
    unsigned presented = 0, retiredUnshown = 0, retired = 0, kicks = 0, unshown = 0, taken = 0, finished = 0;
    int armedFor = -1;

    struct {
        uint32_t gen = 1;

        uint32_t generation() const
        {
            return gen;
        }
    } completionFlip;

    switch_gpu_backing_token waiterFor = {};
    unsigned waiters = 0, waiterCancels = 0;
    uint32_t waiterGen = 0, cancelledGen = 0;
    bool armedBeforeFence = false;

    uint32_t surfaceAddress(int i) const
    {
        return 0xf5a00000u + uint32_t(i) * 0x400000u;
    }

    void noteTaken(const OriginalLegacySwapRequest *, uint64_t)
    {
        ++taken;
    }

    bool retireSwap(const OriginalLegacySwapRequest *, bool, uint64_t = 0)
    {
        ++retired;
        return true;
    }

    void presentGpuCopy()
    {
        ++presented;
    }

    void retireSwapUnshown(const OriginalLegacySwapRequest *, int)
    {
        ++unshown;
    }

    void releaseIdleDirectReads()
    {}

    void retireUnshown(uint64_t)
    {
        ++retiredUnshown;
    }

    uint64_t seqOf(const OriginalLegacySwapRequest *) const
    {
        return 3;
    }

    const OriginalLegacySwapRequest *pendingSwapRequest() const
    {
        return pending;
    }

    static const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *)
    {
        return nullptr;
    }

    static constexpr unsigned kPlaneDependencies = 4;

    // The window B producers the flip orders after (SwitchNativePlaneDisplay.h): one per overlay that has a writer.
    unsigned planeDependencies(const PlaneSet &p, switch_gpu_backing_token *tokens) const
    {
        unsigned count = 0;
        for (const auto &overlay : p.window)
            if (overlay.on && planeSlots[overlay.slot].native)
                tokens[count++] = planeSlots[overlay.slot].native->view.producer;
        return count;
    }

    void finishTransfer(const OriginalLegacySwapRequest *, bool)
    {
        ++finished;
    }

    void kickSwapQueue()
    {
        ++kicks;
    }

    bool armCompletionFlip(int entry)
    {
        armedFor = entry;
        return true;
    }

    void armCompletionFlipWaiter(const switch_gpu_backing_token &producer, uint32_t expectedGeneration)
    {
        armedBeforeFence = (fences == 0u);
        waiterFor = producer;
        waiterGen = expectedGeneration;
        ++waiters;
    }

    void cancelCompletionFlipWaiter(uint32_t expectedGeneration)
    {
        cancelledGen = expectedGeneration;
        ++waiterCancels;
    }

#include "../SwitchUnshownSource.h"
#include "../SwitchVICScanoutDisplay.h"

    ~Display()
    {
        stopVicCopy();
    }
};

class VicScanout : public testing::Test {
protected:
    Display display;
    OSObject surface;
    OriginalLegacySwapRequest request = {1};

    void SetUp() override
    {
        display.startVicCopy();
        descriptor = {0x90000000, 0, false};
        traits = kTegraVICTraits;
        vicUp = true;
        refusals = fences = placed = swapStages = snapshots = 0;
        placeError = fenceError = 0;
        completedStatus = 1;
        sourceStatus = windowBStatus = 1;
        sourceWhy = windowBWhy = 0;
        descriptor.pa = 0x90000000;
        for (uint32_t i = 0; i < 2048; ++i)
            sourcePages[i] = 0x90000000 + (uint64_t(i) << 12);
    }

    bool offer(uint64_t stride, int blockLog2 = -1)
    {
        return display.offerVicCopy(&request, &surface, stride, stride * 1280, 720, 1280, blockLog2, 9);
    }

    // The copy thread's turn, then the completion it armed coming back to the gate.
    void run()
    {
        ASSERT_TRUE(display.vicCopyWork());
        if (!fenceError && !placeError)
            completedStatus = 0;
        ASSERT_TRUE(display.finishVicCopy(completedStatus));
    }
};

TEST_F(VicScanout, APitchFrameIsPlacedInWindowABlocksAndFlipsFromVicsSyncpoint)
{
    ASSERT_TRUE(offer(3072));
    EXPECT_TRUE(display.gpuScanout);
    EXPECT_TRUE(display.transferred);
    EXPECT_EQ(display.ring.claimed, 1);
    EXPECT_EQ(display.armedFor, 1) << "VIC's completion writes window A's flip to the buffer it copies into";
    EXPECT_EQ(display.source.fired, 1u);
    EXPECT_EQ(display.timer.armed, 1u);
    ASSERT_TRUE(display.vicCopyWork());
    EXPECT_EQ(placedTarget->first, 0xf5a00000u + 0x400000u);
    EXPECT_EQ(placedTarget->pages, uint32_t(kNativeBlockBytes >> 12));
    EXPECT_EQ(placedImage.pitch[0], 3072u);
    EXPECT_EQ(placedImage.blockLinear, 0u);
    EXPECT_EQ(placedImage.span[0], 3072u * 1280);
    EXPECT_EQ(placedLayout.blockLinear, 1u);
    EXPECT_EQ(placedLayout.blockHeightLog2, 4u);
    EXPECT_EQ(placedLayout.pitch[0], 2880u);
    EXPECT_EQ(placedLayout.rows[0], 1280u);
    EXPECT_EQ(placedLayout.span[0], kNativeBlockBytes);
    EXPECT_EQ(placedOperation.dstW, 720u);
    EXPECT_EQ(placedOperation.nearest, 1u);
    EXPECT_EQ(fences, 1u);
    EXPECT_EQ(fenced.engine, uint32_t(SWITCH_GPU_ENGINE_VIC));
    EXPECT_EQ(display.waiters, 1u) << "host1x's syncpoint filter may write the flip once the fence is armed";
    EXPECT_EQ(display.waiterFor.value, fenced.value);
    EXPECT_EQ(display.presented, 0u);
    ASSERT_TRUE(display.finishVicCopy(0));
    EXPECT_EQ(display.presented, 1u);
    EXPECT_FALSE(display.gpuScanout);
    EXPECT_EQ(display.gpuPresented, &request);
    EXPECT_EQ(surface.refs, 1);
}

TEST_F(VicScanout, ABlockLinearFrameInWindowABlocksIsCopiedAsItsBytes)
{
    ASSERT_TRUE(offer(2880, 4));
    run();
    EXPECT_EQ(placedLayout.blockLinear, 0u);
    EXPECT_EQ(placedLayout.pitch[0], 4096u);
    EXPECT_EQ(placedLayout.rows[0], 900u);
    EXPECT_EQ(placedImage.pitch[0], 4096u);
    EXPECT_EQ(placedImage.span[0], kNativeBlockBytes);
    EXPECT_EQ(placedOperation.srcW, uint64_t(1024) << 16);
    EXPECT_EQ(display.presented, 1u);
}

TEST_F(VicScanout, RowsVicCannotReadOrOtherBlocksOrNoVicAreDeclined)
{
    EXPECT_FALSE(offer(2880));
    EXPECT_EQ(refusals, 1u);
    EXPECT_FALSE(offer(2880, 3));
    traits.blockLinearOut = 0;
    EXPECT_FALSE(offer(3072));
    traits = kTegraVICTraits;
    vicUp = false;
    EXPECT_FALSE(offer(3072));
    EXPECT_FALSE(display.gpuScanout);
    EXPECT_EQ(display.source.fired, 0u);
}

TEST_F(VicScanout, EverySurfaceHeldDefersToTheFrameEndThatFreesOne)
{
    display.ring.free = Display::kNoBuffer;
    EXPECT_TRUE(offer(3072));
    EXPECT_TRUE(display.kickDeferred);
    EXPECT_FALSE(display.gpuScanout);
}

TEST_F(VicScanout, TheWindowBSurfacesTheFlipShowsAreWaitedForByTheJob)
{
    SwitchNativeScanout shown = {};
    shown.lease.lease = &sourceLease;
    shown.view.native = &windowB;
    shown.view.producer = {12, 1, SWITCH_GPU_ENGINE_GM20B, 4};
    display.planeSlots[2].native = &shown;
    display.planeNext.window[0] = {true, 2};
    display.planeNextSet = true;
    ASSERT_TRUE(offer(3072));
    EXPECT_EQ(windowB.refs, 2u);
    run();
    ASSERT_EQ(placedAlso.count, 1u);
    EXPECT_EQ(placedAlso.backings[0], &windowB);
    EXPECT_EQ(windowB.refs, 1u);
}

TEST_F(VicScanout, AFailedJobIsNeverFlippedToAndItsSwapRetires)
{
    placeError = -95;
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    EXPECT_EQ(completedStatus, -95);
    ASSERT_TRUE(display.finishVicCopy(completedStatus));
    EXPECT_EQ(display.presented, 0u);
    EXPECT_EQ(display.unshown, 1u);
    EXPECT_FALSE(display.gpuScanout);
    EXPECT_EQ(refusals, 1u);
    EXPECT_EQ(surface.refs, 1);
}

TEST_F(VicScanout, ASnapshotOfOtherPagesThanTheSwapsIsNotCopied)
{
    descriptor.pa = 0x98000000;
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    EXPECT_EQ(placed, 0u);
    EXPECT_EQ(completedStatus, -22);
    ASSERT_TRUE(display.finishVicCopy(completedStatus));
    EXPECT_EQ(display.presented, 0u);
    EXPECT_EQ(refusals, 2u);
}

// A VIC job that ran on a failed source ends with that source's plain failure: the source's producer says why. Its
// writer's client gone, the swap retires unshown with no refusal of VIC's.
TEST_F(VicScanout, AJobOnASourceWhoseWriterIsGoneRetiresItsSwapUnshown)
{
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    sourceStatus = -5;
    sourceWhy = TEGRA_SCANOUT_SOURCE_GONE;
    ASSERT_TRUE(display.finishVicCopy(-5));
    EXPECT_EQ(display.unshown, 1u);
    EXPECT_EQ(display.presented, 0u);
    EXPECT_EQ(refusals, 0u);
    EXPECT_EQ(surface.refs, 1);
}

// The source's accepted work failed on the GPU (a compositor's channel killed), or VIC failed on a sound source: the
// kernel's own failure.
TEST_F(VicScanout, AJobOnALostSourceOrVicsOwnFailurePanics)
{
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    sourceStatus = -5;
    sourceWhy = TEGRA_SCANOUT_SOURCE_LOST;
    EXPECT_THROW(display.finishVicCopy(-5), std::runtime_error);
    display.ring.release();
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    sourceStatus = 1;
    EXPECT_THROW(display.finishVicCopy(-5), std::runtime_error);
    EXPECT_EQ(display.unshown, 0u);
}

// A job that failed behind a window B surface the flip also shows: that surface's producer says why, not VIC.
TEST_F(VicScanout, AJobBehindAGoneWindowBWriterRetiresItsSwapUnshown)
{
    SwitchNativeScanout shown = {};
    shown.lease.lease = &sourceLease;
    shown.view.native = &windowB;
    shown.view.producer = {12, 1, SWITCH_GPU_ENGINE_GM20B, 4};
    display.planeSlots[2].native = &shown;
    display.planeNext.window[0] = {true, 2};
    display.planeNextSet = true;
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    windowBStatus = -5;
    windowBWhy = TEGRA_SCANOUT_SOURCE_GONE;
    ASSERT_TRUE(display.finishVicCopy(-5));
    EXPECT_EQ(display.unshown, 1u);
    EXPECT_EQ(refusals, 0u);
    EXPECT_EQ(windowB.refs, 1u);
}

// VIC's completion is a syncpoint interrupt: one deadline, and one that passes with the job still VIC's is a lost
// interrupt, never a wait extended.
TEST_F(VicScanout, AJobVicNeverEndsPanicsAtItsDeadline)
{
    ASSERT_TRUE(offer(3072));
    EXPECT_THROW(display.vicCopyLate(), std::runtime_error);
}

TEST_F(VicScanout, TheCpuCopiesOnlyWhileVicIsNotUp)
{
    vicUp = false;
    EXPECT_FALSE(display.cpuCopyRefused(&request, 9));
    vicUp = true;
    EXPECT_TRUE(display.cpuCopyRefused(&request, 9));
    EXPECT_EQ(display.retiredUnshown, 1u);
    EXPECT_TRUE(display.rekick);
    EXPECT_EQ(refusals, 1u);
}

TEST_F(VicScanout, AQueuedJobTheCopyThreadNeverTookGoesAtTheStop)
{
    ASSERT_TRUE(offer(3072));
    display.stopVicCopy();
    EXPECT_FALSE(display.gpuScanout);
    EXPECT_FALSE(display.transferred);
    EXPECT_EQ(display.ring.released, 1);
    EXPECT_EQ(surface.refs, 1);
    EXPECT_FALSE(display.vicCopyWork());
}

TEST_F(VicScanout, TheKickTriesVicAfterTheGpuCopyAndBeforeTheCpu)
{
    const std::string source = switch_ios::test::SourceText("../NativeLegacyDisplay.cpp");
    const std::string kick = switch_ios::test::Between(source, "    void kickOnce()", "\n    }\n");
    const std::string fallback = switch_ios::test::Between(source, "    bool kickCpuOrVicFallback(", "\n    }\n");
    const auto gpu = kick.find("offerGpuCopy(request, memory");
    const auto fall = kick.find("kickCpuOrVicFallback(");
    const auto vic = fallback.find("if (offerVicCopy(request, surface, sourceStride, allocation, width, height, "
                                   "blockLog2, kickAt))");
    const auto refused = fallback.find("if (cpuCopyRefused(request, kickAt))");
    const auto cpu = fallback.find("sourceMapping(memory, ownedSource)");
    ASSERT_NE(gpu, std::string::npos);
    ASSERT_NE(fall, std::string::npos);
    ASSERT_NE(vic, std::string::npos);
    ASSERT_NE(refused, std::string::npos);
    EXPECT_LT(gpu, fall);
    EXPECT_LT(vic, refused);
    EXPECT_LT(refused, cpu);
    EXPECT_THAT(source,
                testing::HasSubstr("    void copyWork()\n    {\n        if (vicCopyWork())\n            return;"));
    EXPECT_THAT(source,
                testing::HasSubstr("    void finishGpuSwap(int status)\n    {\n        if (finishVicCopy(status))"));
    EXPECT_THAT(source, testing::HasSubstr("    void gpuDeadlineCheck()\n    {\n        if (!gpuScanout || "
                                           "__atomic_load_n(&gpuDonePending, __ATOMIC_ACQUIRE))\n            return;\n"
                                           "        vicCopyLate();"));
    EXPECT_THAT(source, testing::HasSubstr("        startGpuCopy();\n        startVicCopy();"));
    EXPECT_THAT(source, testing::HasSubstr("                self->stopVicCopy();"));
}

TEST_F(VicScanout, DescriptorPrepareFailureRefusesTiledOfferAndSnapshotCheckCleanly)
{
    descriptor.fail = true;
    EXPECT_FALSE(display.offerVicCopy(&request, &surface, 2880, kNativeBlockBytes, 720, 1280, 4, 1));
    EXPECT_EQ(descriptor.prepares, 0u);

    descriptor.fail = false;
    ASSERT_TRUE(offer(3072));
    descriptor.fail = true;
    EXPECT_TRUE(display.vicCopyWork());
    EXPECT_EQ(completedStatus, -22);
    EXPECT_EQ(descriptor.prepares, 0u);
}

TEST_F(VicScanout, WaiterIsArmedBeforeFenceCancelledOnFenceErrorAndBlockedDuringSuspend)
{
    display.completionFlip.gen = 7;
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    EXPECT_TRUE(display.armedBeforeFence) << "waiter must be armed before switch_host1x_token_fence";
    EXPECT_EQ(display.waiterGen, 7u);
    EXPECT_EQ(display.waiterCancels, 0u);
    ASSERT_TRUE(display.finishVicCopy(0));

    fences = 0;
    fenceError = -95;
    display.ring.free = 2;
    display.ring.claimed = Display::kNoBuffer;
    display.completionFlip.gen = 8;
    ASSERT_TRUE(offer(3072));
    ASSERT_TRUE(display.vicCopyWork());
    EXPECT_TRUE(display.armedBeforeFence);
    EXPECT_EQ(display.waiterGen, 8u);
    EXPECT_EQ(display.waiterCancels, 1u);
    EXPECT_EQ(display.cancelledGen, 8u);
    ASSERT_TRUE(display.finishVicCopy(completedStatus));

    fenceError = 0;
    display.copySuspending = true;
    EXPECT_FALSE(offer(3072));
}
}  // namespace
