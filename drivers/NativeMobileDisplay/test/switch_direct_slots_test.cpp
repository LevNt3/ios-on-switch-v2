// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <new>
#include <string>
#include <thread>
#include <vector>
#include "../SwitchAsyncPresent.h"
#include "../SwitchDirectSlotOwner.h"
#include "../SwitchDisplayCde.h"
#include "../../TegraVIC/SwitchNativeScanout.h"
#include "../../TegraDisplayFlip/TegraScanoutCopy.h"
#include "../../TegraDisplayFlip/TegraScanoutRing.h"
#include "../../TegraGM20B/TegraGM20BLayout.h"
#include "display_dc_test_model.h"
using IOByteCount = uint64_t;
using addr64_t = uint64_t;
constexpr int kIOMemoryMapperNone = 0, kIODirectionOut = 1, kIOReturnSuccess = 0;
#define IONewZero(type, count) new (std::nothrow) type[count]()
#define OSSafeReleaseNULL(object) \
    do {                          \
        if (object)               \
            object->release();    \
        object = nullptr;         \
    } while (0)

namespace {
std::vector<std::string> gOrder;
}

class OSObject : public display_test::RefCounted {};

class IOMemoryDescriptor : public OSObject {
public:
    unsigned prepares = 0, prepareCalls = 0, segmentCalls = 0;
    bool fail = false;

    int prepare(int)
    {
        if (fail)
            return -1;
        ++prepares;
        ++prepareCalls;
        return 0;
    }

    void complete(int)
    {
        gOrder.emplace_back("complete");
        --prepares;
    }

    uint64_t getPhysicalSegment(uint64_t at, IOByteCount *length, int)
    {
        EXPECT_GT(prepares, 0u) << "IOGMD: getPhysicalSegment requires a prepared descriptor";
        ++segmentCalls;
        *length = 4096;
        return 0x80000000 + at;
    }
};

namespace {
void *nextHoldPtr;
unsigned surfaceHoldCalls, surfaceUnholdCalls;
bool surfaceIsCompressed, compressDuringHold;
int heldInfoTiled = -1;
uint32_t heldInfoYLog2 = 4;
int heldInfoCompressed = 0;
int surfaceQueryTiled = -1;
int surfaceQueryCompressed = 0;
uint32_t surfaceQueryYLog2 = 4;
bool cdeInfoEnabled = false;
switch_gpu_cde_info nextCdeInfo = {};
}

extern "C" int tegra_gm20b_surface_cde_info(uint64_t, uint32_t, uint32_t, uint32_t, struct switch_gpu_cde_info *out)
{
    if (!cdeInfoEnabled || !out)
        return -1;
    *out = nextCdeInfo;
    return 0;
}

void *tegra_gm20b_surface_hold(uint64_t, int *tiled)
{
    ++surfaceHoldCalls;
    if (compressDuringHold)
        surfaceIsCompressed = true;
    if (nextHoldPtr)
        *tiled = 1;
    return nextHoldPtr;
}

void tegra_gm20b_surface_unhold(void *hold)
{
    if (hold)
        ++surfaceUnholdCalls;
}

int tegra_gm20b_surface_layout(uint64_t, tgm_layout *)
{
    return 0;
}

extern "C" int tegra_gm20b_surface_compressed(uint64_t)
{
    return surfaceIsCompressed ? 1 : 0;
}

extern "C" int tegra_gm20b_surface_query(uint64_t, tgm_layout *layout, int *compressed)
{
    if (surfaceQueryTiled < 0)
        return -1;
    if (layout) {
        *layout = {};
        layout->y_log2 = surfaceQueryYLog2;
    }
    if (compressed)
        *compressed = surfaceQueryCompressed;
    return surfaceQueryTiled;
}

extern "C" int tegra_gm20b_surface_held_info(const void *, tgm_layout *layout, int *compressed)
{
    if (heldInfoTiled < 0)
        return -1;
    if (layout) {
        *layout = {};
        layout->y_log2 = heldInfoYLog2;
    }
    if (compressed)
        *compressed = heldInfoCompressed;
    return heldInfoTiled;
}

namespace {
SwitchNativeScanout next;
uint64_t freshContent;  // nonzero: each snapshot finds the surface written again since the last
unsigned leases, lookups, heldSnapshots;
int error, heldError;
switch_gpu_backing *heldSeen;

struct Domain {
    unsigned maps = 0, unmaps = 0;
    uint64_t first = 0;
    bool fail = false;

    bool map(uint64_t, const uint64_t *pages, uint32_t, bool)
    {
        ++maps;
        first = *pages;
        return !fail;
    }

    void unmap(uint64_t, uint32_t)
    {
        gOrder.emplace_back("unmap");
        ++unmaps;
    }
};

struct Display {
    static constexpr int kSlot0 = 3, kNoBuffer = -1;
    static constexpr unsigned kSlots = 5;
    static constexpr uint64_t kProbeSlot = 0x10000000, kSlotSpan = 4u << 20;
    static constexpr uint64_t kSlotCdeBytes = 64ULL << 10, kSlotCdeOffset = kSlotSpan - kSlotCdeBytes;
    static constexpr uint32_t kSlotCdeMaxPages = static_cast<uint32_t>(kSlotCdeBytes / 4096ULL);
    static constexpr uint32_t kNativeBlockWidth = 720u, kNativeBlockHeight = 1280u;
    static constexpr uint32_t kBlockSurfaceKind = 2u | (4u << 4);
    static constexpr uint32_t kScanCdeMode = TEGRA_SCANOUT_COPY_CDE_H;

    struct DirectSlot {
        IOMemoryDescriptor *memory;
        OSObject *surface;
        void *layout;
        uint64_t stride, used;
        uint32_t pages;
        bool tiled;
        SwitchNativeScanout *read = nullptr;
        uint64_t allocationId = 0, allocationGeneration = 0, sourceOffset = 0;
        addr64_t firstPa = 0;
        bool compressed = false;
        bool cdePromised = false;
        uint32_t cdePages = 0;
        uint64_t cdeIova = 0;
        uint64_t cdeCompbitsPa = 0;
        native_planes::CdeState cde = {};
    } slots[kSlots] = {};

    TegraScanoutRing ring;
    Domain probeDomain;
    uint64_t slotUses = 0;
    int gpuDirect = -1, gpuPresentedEntry = -1;
    unsigned cleanDomainCalls = 0, cleanDomainFreshCalls = 0, cleanDomainGranulesCalls = 0;

    void cleanDomain()
    {
        gOrder.emplace_back("cleanDomain");
        ++cleanDomainCalls;
    }

    void cleanDomainFresh()
    {
        gOrder.emplace_back("cleanDomainFresh");
        ++cleanDomainFreshCalls;
    }

    void cleanDomainGranules()
    {
        gOrder.emplace_back("cleanDomainGranules");
        ++cleanDomainGranulesCalls;
    }

    bool directSlotPinned(unsigned k) const
    {
        const int entry = kSlot0 + static_cast<int>(k);
        return ring.busy(entry) || gpuDirect == entry || gpuPresentedEntry == entry;
    }

    void lockDomain()
    {}

    void unlockDomain()
    {}

    void scheduleIdleDirectReadRelease()
    {
        releaseIdleDirectReadsWorker();
    }

    // SwitchDirectVisibleDisplay.h's: the slot's backing held scanned from its mapping to its drop.
    static constexpr uint32_t kScanBlockLog2 = 4;
    switch_gpu_backing *scanoutHeld[kSlots] = {};
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    switch_gpu_scanout_look directLook = {};
#endif

    void holdScanoutBacking(unsigned k)
    {
        scanoutHeld[k] = reinterpret_cast<switch_gpu_backing *>(0x1000 + k);
    }

    void releaseScanoutBacking(unsigned k)
    {
        scanoutHeld[k] = nullptr;
    }

    Display()
    {
        ring.reset(3);
    }

    ~Display()
    {
        for (unsigned k = 0; k < kSlots; ++k) {
            dropSlot(k);
            delete[] slots[k].read;
        }
    }

#include "../SwitchDirectSlots.h"
};
}

int switch_native_scanout_pitch_held(OSObject *, switch_gpu_backing *held, SwitchNativeScanout *out)
{
    ++heldSnapshots;
    heldSeen = held;
    *out = heldError ? SwitchNativeScanout{} : next;
    if (freshContent && out->lease)
        out->allocation.content_generation = ++freshContent;
    if (out->lease)
        ++leases;
    return heldError;
}

int switch_native_scanout_pitch(OSObject *, SwitchNativeScanout *out)
{
    ++lookups;
    *out = error ? SwitchNativeScanout{} : next;
    if (freshContent && out->lease)
        out->allocation.content_generation = ++freshContent;
    if (out->lease)
        ++leases;
    return error;
}

void switch_native_scanout_release(SwitchNativeScanout *snapshot)
{
    if (snapshot->lease) {
        EXPECT_GT(leases, 0u);
        --leases;
    }
    *snapshot = {};
}

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
namespace {
switch_gpu_scanout_look nextLook;
}

void switch_gpu_cpu_lease_look(const switch_gpu_cpu_lease *, switch_gpu_scanout_look *look)
{
    *look = nextLook;
}
#endif

namespace {
class DirectSlots : public testing::Test {
protected:
    std::array<uint64_t, 8> pages{};
    OSObject surface;
    IOMemoryDescriptor memory;
    Display *display;

    void SetUp() override
    {
        for (unsigned p = 0; p < pages.size(); ++p)
            pages[p] = 0x80000000ULL + p * 4096;
        next = {};
        next.lease.lease = reinterpret_cast<switch_gpu_cpu_lease *>(1);
        next.allocation.pages = pages.data();
        next.allocation.page_count = unsigned(pages.size());
        next.allocation.allocation_id = 1;
        next.allocation.allocation_generation = 1;
        next.allocation.content_generation = 1;
        error = heldError = 0;
        freshContent = 0;
        leases = lookups = heldSnapshots = 0;
        heldSeen = nullptr;
        nextHoldPtr = nullptr;
        surfaceHoldCalls = surfaceUnholdCalls = 0;
        surfaceIsCompressed = compressDuringHold = false;
        heldInfoTiled = -1;
        heldInfoYLog2 = 4;
        heldInfoCompressed = 0;
        surfaceQueryTiled = -1;
        surfaceQueryCompressed = 0;
        surfaceQueryYLog2 = 4;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        nextLook = {};
#endif
        display = new Display;
    }

    void TearDown() override
    {
        delete display;
        EXPECT_EQ(leases, 0u);
        EXPECT_EQ(memory.prepares, 0u);
        EXPECT_EQ(memory.refs, 1u);
        EXPECT_EQ(surface.refs, 1u);
    }

    int offer()
    {
        return display->directSlotFor(&surface, &memory, 256, 16384, false);
    }
};

TEST_F(DirectSlots, ReadSurvivesPresentCompletionAndReleasesOnlyAfterLatchReplacement)
{
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(leases, 1u);
    display->gpuDirect = 3;
    display->releaseIdleDirectReads();
    EXPECT_EQ(leases, 1u);
    display->gpuDirect = -1;
    display->gpuPresentedEntry = 3;
    display->releaseIdleDirectReads();
    EXPECT_EQ(leases, 1u);
    display->ring.ready(3);
    display->gpuPresentedEntry = -1;
    display->releaseIdleDirectReads();
    EXPECT_EQ(leases, 1u);
    ASSERT_EQ(display->ring.latch(3, false), TegraScanoutRing::kTaken);
    display->releaseIdleDirectReads();
    EXPECT_EQ(leases, 1u);
    display->ring.ready(1);
    ASSERT_EQ(display->ring.latch(1, false), TegraScanoutRing::kTaken);
    display->releaseIdleDirectReads();
    EXPECT_EQ(leases, 0u);
    EXPECT_EQ(display->probeDomain.maps, 1u);
    EXPECT_EQ(display->probeDomain.unmaps, 0u);
    next.allocation.content_generation = 2;
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(leases, 1u);
    EXPECT_EQ(display->probeDomain.maps, 1u);
}

TEST_F(DirectSlots, ActiveDuplicateKeepsOneLeaseAndRejectsChangedContent)
{
    ASSERT_EQ(offer(), 3);
    display->ring.ready(3);
    EXPECT_EQ(offer(), 3);
    EXPECT_EQ(leases, 1u);
    next.allocation.content_generation = 2;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 1u);
}

TEST_F(DirectSlots, AllocationGrowthRemapsOnlyIdleSlotsAndPreservesActiveGeneration)
{
    ASSERT_EQ(offer(), 3);
    display->ring.ready(3);
    next.allocation.allocation_generation = 2;
    EXPECT_EQ(offer(), 4);
    EXPECT_EQ(display->probeDomain.maps, 2u);
    EXPECT_EQ(leases, 2u);
    EXPECT_EQ(display->slots[0].allocationGeneration, 1u);
}

TEST_F(DirectSlots, MappingAndPrepareFailureUnwindSnapshots)
{
    memory.fail = true;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 0u);
    memory.fail = false;
    display->probeDomain.fail = true;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 0u);
    EXPECT_EQ(memory.prepares, 0u);
    EXPECT_EQ(display->probeDomain.unmaps, 1u);
}

TEST_F(DirectSlots, AliasedOffsetMapsActualPagesAndRejectsOutOfRange)
{
    next.pitchOffset = 4096;
    EXPECT_EQ(offer(), 3);
    EXPECT_EQ(display->probeDomain.first, pages[1]);
    next.pitchOffset = 4096 * 6;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 1u);
}
}

// A surface a slot holds is snapshotted through the backing the slot holds scanned, swap after swap: no IOSurface cache
// lookup (SwitchVICSurfaceBacking's lock) past the first. A snapshot through it that fails looks the surface up again.
TEST_F(DirectSlots, ARepeatSwapOfASlotsSurfaceTakesNoCacheLookup)
{
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(lookups, 1u);
    display->releaseIdleDirectReads();
    for (int swap = 0; swap < 4; ++swap) {
        ASSERT_EQ(offer(), 3);
        display->releaseIdleDirectReads();
    }
    EXPECT_EQ(lookups, 1u) << "the slot's surface looked up in the cache again";
    EXPECT_EQ(heldSnapshots, 4u);
    EXPECT_EQ(heldSeen, display->scanoutHeld[0]);
    heldError = -12;
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(lookups, 2u);
    display->releaseIdleDirectReads();
}

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
// Debug kernels' direct flip lines report the swap's own snapshot, also when the slot keeps an earlier frame's lease of
// the same contents.
TEST_F(DirectSlots, AFlipReportsItsOwnSnapshotWhenTheSlotKeepsItsLease)
{
    nextLook.promised = 1;
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(display->directLook.promised, 1);
    display->ring.ready(3);
    nextLook = {};
    nextLook.writer = {5, 1, SWITCH_GPU_ENGINE_GM20B, 2};
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(leases, 1u) << "the slot gave up the lease it holds";
    EXPECT_EQ(display->directLook.promised, 0);
    EXPECT_EQ(display->directLook.writer.value, 5u);
}
#endif

TEST_F(DirectSlots, PostHoldCompressionRaceUnwindsNewSlotCleanly)
{
    nextHoldPtr = reinterpret_cast<void *>(0xdead);
    compressDuringHold = true;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 0u);
    EXPECT_EQ(memory.prepares, 0u);
    EXPECT_EQ(memory.refs, 1u);
    EXPECT_EQ(surface.refs, 1u);
    EXPECT_EQ(display->probeDomain.maps, 1u);
    EXPECT_EQ(display->probeDomain.unmaps, 1u);
    EXPECT_EQ(surfaceHoldCalls, 1u);
    EXPECT_EQ(surfaceUnholdCalls, 1u);
    EXPECT_EQ(display->scanoutHeld[0], nullptr);
}

TEST_F(DirectSlots, PostHoldCompressionRaceRejectsIdleAndBusyCachedSlotsWithoutLeaking)
{
    ASSERT_EQ(offer(), 3);
    display->releaseIdleDirectReads();
    EXPECT_EQ(leases, 0u);

    nextHoldPtr = reinterpret_cast<void *>(0xbeef);
    compressDuringHold = true;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 0u);
    EXPECT_EQ(memory.prepares, 0u);
    EXPECT_EQ(display->probeDomain.unmaps, 1u);
    EXPECT_EQ(surfaceUnholdCalls, 1u);

    surfaceIsCompressed = compressDuringHold = false;
    nextHoldPtr = nullptr;
    ASSERT_EQ(offer(), 3);
    display->ring.ready(3);
    display->releaseIdleDirectReads();
    surfaceIsCompressed = true;
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 1u);
    EXPECT_EQ(display->probeDomain.unmaps, 1u);
}

TEST_F(DirectSlots, SnapshotErrorsAreReportedToCaller)
{
    for (const int expected : {-16, int(SWITCH_GPU_BACKING_WRITER_GONE), int(SWITCH_GPU_BACKING_WRITER_FAILED)}) {
        error = expected;
        int snapError = 0;
        EXPECT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, false, &snapError), -1);
        EXPECT_EQ(snapError, expected);
    }
}

TEST_F(DirectSlots, LayoutAndCompressionLookupsPrepareAndCompleteUnwiredDescriptors)
{
    surfaceIsCompressed = true;
    EXPECT_EQ(display->surfaceBlockLog2(&memory), -1);
    EXPECT_TRUE(display->surfaceCompressed(&memory));
    EXPECT_EQ(memory.prepares, 0u);

    memory.fail = true;
    EXPECT_EQ(display->surfaceBlockLog2(&memory), -1);
    EXPECT_FALSE(display->surfaceCompressed(&memory));
    EXPECT_EQ(memory.prepares, 0u);
}

TEST_F(DirectSlots, DirectScanoutCacheHitDoesZeroPrepareAndZeroSegmentLookups)
{
    int holdToken = 1;
    nextHoldPtr = &holdToken;
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(memory.prepares, 1u);
    const unsigned preparesAfterMiss = memory.prepareCalls;
    const unsigned segmentsAfterMiss = memory.segmentCalls;

    for (int frame = 0; frame < 5; ++frame) {
        const addr64_t pa = display->directFirstPa(&memory);
        EXPECT_NE(pa, 0u);
        EXPECT_EQ(display->surfaceBlockLog2Pa(pa), -1);
        EXPECT_FALSE(display->surfaceCompressedPa(pa));
        EXPECT_EQ(offer(), 3);
    }
    EXPECT_EQ(memory.prepareCalls, preparesAfterMiss);
    EXPECT_EQ(memory.segmentCalls, segmentsAfterMiss);
}

TEST_F(DirectSlots, FreshMapPublishesFreshAndEvictionRemapMergesIntoOnePublish)
{
    for (unsigned i = 0; i < Display::kSlots; ++i) {
        next.allocation.allocation_id = 10 + i;
        ASSERT_GE(offer(), Display::kSlot0);
    }
    EXPECT_EQ(display->cleanDomainFreshCalls, Display::kSlots);
    EXPECT_EQ(display->cleanDomainCalls, 0u);
    EXPECT_EQ(display->cleanDomainGranulesCalls, 0u);

    next.allocation.allocation_id = 99;
    ASSERT_GE(offer(), Display::kSlot0);
    EXPECT_EQ(display->cleanDomainCalls, 1u);
    EXPECT_EQ(display->cleanDomainFreshCalls, Display::kSlots);
    EXPECT_EQ(display->cleanDomainGranulesCalls, 0u);
}

TEST_F(DirectSlots, EvictionAndDropFlushSmmuBeforeUnpinningPages)
{
    for (unsigned i = 0; i < Display::kSlots; ++i) {
        next.allocation.allocation_id = 200 + i;
        ASSERT_GE(offer(), Display::kSlot0);
    }

    // Eviction: unmap -> cleanDomain (merged with new mapping) -> complete evicted descriptor.
    gOrder.clear();
    next.allocation.allocation_id = 999;
    ASSERT_GE(offer(), Display::kSlot0);
    auto findIndex = [](const std::string &event) -> size_t {
        for (size_t i = 0; i < gOrder.size(); ++i)
            if (gOrder[i] == event)
                return i;
        return gOrder.size();
    };
    const size_t evictUnmap = findIndex("unmap");
    const size_t evictFlush = findIndex("cleanDomain");
    const size_t evictComplete = findIndex("complete");
    ASSERT_LT(evictUnmap, gOrder.size());
    ASSERT_LT(evictFlush, gOrder.size());
    ASSERT_LT(evictComplete, gOrder.size());
    EXPECT_LT(evictUnmap, evictFlush);
    EXPECT_LT(evictFlush, evictComplete);

    // Explicit dropSlot: unmap -> cleanDomainGranules -> complete descriptor.
    gOrder.clear();
    display->dropSlot(0);
    const size_t dropUnmap = findIndex("unmap");
    const size_t dropFlush = findIndex("cleanDomainGranules");
    const size_t dropComplete = findIndex("complete");
    ASSERT_LT(dropUnmap, gOrder.size());
    ASSERT_LT(dropFlush, gOrder.size());
    ASSERT_LT(dropComplete, gOrder.size());
    EXPECT_LT(dropUnmap, dropFlush);
    EXPECT_LT(dropFlush, dropComplete);
}

TEST_F(DirectSlots, IdleSlotWithStaleReadReplacesSnapshotWithoutFallback)
{
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(leases, 1u);
    // Slot 0 is NOT pinned (ring does not hold it), yet releaseIdleDirectReads() has not run yet.
    // A newer content_generation on the same surface must replace the stale idle read in place instead of failing.
    next.allocation.content_generation = 2;
    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(leases, 1u);
    EXPECT_EQ(display->slots[0].read->allocation.content_generation, 2u);
    EXPECT_EQ(display->probeDomain.maps, 1u);
    EXPECT_EQ(display->probeDomain.unmaps, 0u);
}

TEST_F(DirectSlots, DisallowingMapHitsWarmSlotAndReportsMissWithoutMapping)
{
    int snapError = 0;
    bool mapNeeded = false;
    EXPECT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, false, &snapError, false, &mapNeeded), -1);
    EXPECT_EQ(snapError, 0);
    EXPECT_TRUE(mapNeeded);
    EXPECT_EQ(display->probeDomain.maps, 0u);
    EXPECT_EQ(memory.prepareCalls, 0u);
    EXPECT_EQ(leases, 0u);

    ASSERT_EQ(offer(), 3);
    EXPECT_EQ(display->probeDomain.maps, 1u);
    const unsigned preparesAfterMap = memory.prepareCalls;

    mapNeeded = false;
    next.allocation.content_generation = 2;
    EXPECT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, false, &snapError, false, &mapNeeded), 3);
    EXPECT_FALSE(mapNeeded);
    EXPECT_EQ(display->probeDomain.maps, 1u);
    EXPECT_EQ(memory.prepareCalls, preparesAfterMap);

    // Allocation growth requires a remap; allowMap=false reports mapNeeded without touching the SMMU domain.
    next.allocation.allocation_generation = 2;
    EXPECT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, false, &snapError, false, &mapNeeded), -1);
    EXPECT_TRUE(mapNeeded);
    EXPECT_EQ(display->probeDomain.maps, 1u);
    EXPECT_EQ(memory.prepareCalls, preparesAfterMap);
}

// The display's present worker and its gate on two threads around the real slot code, with the display's rule
// (SwitchDirectSlotOwner.h; its call sites are held by AsyncPresentDisplaySource.TheDirectSlotsHaveOneOwnerAtATime):
// the worker's prepare runs directSlotFor only between the gate's post and drain; the gate releases idle reads and runs
// its own offer only when it owns the slots, and a release it wanted meanwhile runs at the drain. Every snapshot finds
// a new frame, so each one replaces the slot's read and releases the last. No step of one side may overlap the other's,
// and the leases come out even.
TEST_F(DirectSlots, ThePresentWorkerAndTheGateNeverRunTheSlotCodeAtOnce)
{
    freshContent = 1;
    std::atomic<int> inside{0};
    const auto exclusive = [&](auto step) {
        EXPECT_EQ(inside.fetch_add(1), 0) << "the gate and the worker ran the slot code at once";
        step();
        inside.fetch_sub(1);
    };
    switch_display::DirectSlotOwner owner;
    switch_display::SpscQueue<int, 8> toWorker, fromWorker;
    std::atomic<bool> stop{false};
    std::thread worker([&] {
        int item = 0;
        while (!stop.load(std::memory_order_acquire) || !toWorker.empty()) {
            if (!toWorker.pop(item)) {
                std::this_thread::yield();
                continue;
            }
            int entry = 0;
            exclusive([&] {
                entry = offer();
            });
            while (!fromWorker.push(entry))
                std::this_thread::yield();
        }
    });
    unsigned posted = 0, drained = 0;
    const auto drain = [&] {
        int entry = 0;
        while (fromWorker.pop(entry)) {
            ++drained;
            EXPECT_EQ(entry, 3);
            if (owner.drained())
                exclusive([&] {
                    display->releaseIdleDirectReadsWorker();
                });
        }
    };
    for (int step = 0; step < 4000; ++step) {
        drain();
        switch (step % 4) {
        case 0:
            if (posted - drained < 2) {
                owner.posted();
                if (toWorker.push(step))
                    ++posted;
                else
                    owner.unposted();
            }
            break;
        case 1:
            if (owner.releaseNow())
                exclusive([&] {
                    display->releaseIdleDirectReadsWorker();
                });
            break;
        default:
            if (owner.gateOwns())
                exclusive([&] {
                    EXPECT_EQ(offer(), 3);
                });
            break;
        }
    }
    stop.store(true, std::memory_order_release);
    worker.join();
    drain();
    EXPECT_EQ(drained, posted);
    EXPECT_TRUE(owner.gateOwns());
    EXPECT_EQ(leases, display->slots[0].read && display->slots[0].read->lease ? 1u : 0u)
        << "a lease leaked or was released twice";
}

TEST_F(DirectSlots, ReusedSlotRefreshesLiveLayoutWhenSurfaceUntiles)
{
    nextHoldPtr = reinterpret_cast<void *>(0x4200);
    heldInfoTiled = 1;
    heldInfoYLog2 = 4;
    ASSERT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, true), 3);
    EXPECT_TRUE(display->slots[0].tiled);

    heldInfoTiled = 0;
    ASSERT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, false), 3);
    EXPECT_FALSE(display->slots[0].tiled);

    EXPECT_TRUE(Display::surfaceHeldUnscannable(nextHoldPtr, pages[0], true));
    EXPECT_FALSE(Display::surfaceHeldUnscannable(nextHoldPtr, pages[0], false));
}

TEST_F(DirectSlots, UnheldTiledSlotAndTiledQueryAreRejectedAsUnscannable)
{
    EXPECT_TRUE(Display::surfaceHeldUnscannable(nullptr, pages[0], true));
    EXPECT_EQ(display->directSlotFor(&surface, &memory, 256, 16384, true), -1);
    EXPECT_EQ(leases, 0u);

    surfaceQueryTiled = 1;
    EXPECT_TRUE(Display::surfaceHeldUnscannable(nullptr, pages[0], false));
    EXPECT_EQ(offer(), -1);
    EXPECT_EQ(leases, 0u);

    surfaceQueryTiled = 0;
    surfaceQueryCompressed = 1;
    EXPECT_TRUE(Display::surfaceHeldUnscannable(nullptr, pages[0], false));
    surfaceQueryCompressed = 0;
    EXPECT_FALSE(Display::surfaceHeldUnscannable(nullptr, pages[0], false));
}

TEST_F(DirectSlots, CompressedSlotMapsCompbitsAtSlotCdeOffsetAndUnmapsOnDetach)
{
    nextHoldPtr = reinterpret_cast<void *>(0x4200);
    heldInfoTiled = 1;
    heldInfoYLog2 = 4;
    heldInfoCompressed = 1;
    cdeInfoEnabled = true;
    nextCdeInfo = {};
    nextCdeInfo.compressed = 1;
    nextCdeInfo.contiguous = 1;
    nextCdeInfo.zbc_color = 0xff334455u;
    nextCdeInfo.compbits_pa = 0x90000000ULL;
    nextCdeInfo.compbits_pages = 5u;

    const int entry = display->directSlotFor(&surface, &memory, 3072, 16384, true);
    ASSERT_EQ(entry, 3);
    EXPECT_TRUE(display->slots[0].compressed);
    EXPECT_TRUE(display->slots[0].cde.enabled());
    EXPECT_EQ(display->slots[0].cdePages, 5u);
    EXPECT_EQ(display->slots[0].cdeIova, Display::kProbeSlot + Display::kSlotCdeOffset);
    EXPECT_EQ(display->slots[0].cde.comptagBaseLo, static_cast<uint32_t>(Display::kProbeSlot + Display::kSlotCdeOffset));
    EXPECT_EQ(display->slots[0].cde.zbcColor, 0xff334455u);
    EXPECT_EQ(display->probeDomain.maps, 2u);

    display->dropSlot(0);
    EXPECT_EQ(display->probeDomain.unmaps, 2u);
    EXPECT_EQ(display->slots[0].cdePages, 0u);
    cdeInfoEnabled = false;
    nextCdeInfo = {};
}
