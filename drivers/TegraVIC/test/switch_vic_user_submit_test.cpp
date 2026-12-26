// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "IOKit/IOMemoryDescriptor.h"

namespace {

struct CacheEvent {
    std::string op;
    uint64_t pa;
};

struct SubmitMock {
    bool vicReady = true;
    int failWithAddressAt = -1;
    int failPrepareAt = -1;
    int failPageListAt = -1;
    int failRegisterAt = -1;
    int failMappingAt = -1;
    bool reportBusyDst = false;
    bool aliasSrcToDst = false;
    int submitErr = 0;
    int waitErr = 0;

    int withAddressCalls = 0;
    int prepareCalls = 0;
    int completeCalls = 0;
    int releaseCalls = 0;
    int pageListCalls = 0;
    int registerCalls = 0;
    int backingReleaseCalls = 0;
    int mappingAcquireCalls = 0;
    int mappingReleaseCalls = 0;
    int submitCalls = 0;
    int waitCalls = 0;
    int syncCalls = 0;

    uint32_t lastUseCount = 0;
    uint32_t lastReadUses = 0;
    uint32_t lastWriteUses = 0;
    uint32_t lastFence = 0;
    uint32_t waitedFence = 0;
    switch_gpu_backing *firstDstBacking = nullptr;

    struct DescCall {
        uint64_t addr;
        uint64_t len;
        IODirection dir;
    };

    std::vector<DescCall> descCalls;
    std::vector<CacheEvent> cacheEvents;
};

SubmitMock gMock;

void recordCacheOp(const char *op, uintptr_t va)
{
    gMock.cacheEvents.push_back({op, static_cast<uint64_t>(va)});
}

void recordCacheBarrier()
{
    ++gMock.syncCalls;
}

}  // namespace

#define SWITCH_DCACHE_PHYS_MODEL      1
#define SWITCH_DCACHE_OP(op, address) recordCacheOp(op, static_cast<uintptr_t>(address))
#define SWITCH_DCACHE_BARRIER()       recordCacheBarrier()

extern "C" {
bool switch_dma_pa_managed(uint64_t pa)
{
    return (pa & 0xff0000000ULL) != 0xf00000000ULL;
}

uint64_t phystokv_range(uint64_t pa, size_t *maxLength)
{
    (void)maxLength;
    return pa;
}
}

#include "drivers/TegraVIC/SwitchVICUserSubmit.cpp"

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t address, uint64_t length, IODirection direction,
                                                         task_t task)
{
    const int idx = gMock.withAddressCalls++;
    gMock.descCalls.push_back({address, length, direction});
    if (gMock.failWithAddressAt == idx)
        return nullptr;
    auto *md = new IOMemoryDescriptor();
    md->address = address;
    md->length = length;
    md->direction = direction;
    md->task = task;
    return md;
}

IOReturn IOMemoryDescriptor::prepare(IODirection forDirection)
{
    const int idx = gMock.prepareCalls++;
    if (gMock.failPrepareAt == idx)
        return kIOReturnBadArgument;
    EXPECT_EQ(forDirection, direction);
    prepared = true;
    return kIOReturnSuccess;
}

IOReturn IOMemoryDescriptor::complete(IODirection forDirection)
{
    ++gMock.completeCalls;
    EXPECT_TRUE(prepared);
    EXPECT_EQ(forDirection, direction);
    completed = true;
    return kIOReturnSuccess;
}

void IOMemoryDescriptor::release()
{
    ++gMock.releaseCalls;
    if (--refs == 0) {
        if (prepared)
            EXPECT_TRUE(completed);
        delete this;
    }
}

struct SwitchVICMapping {
    uint64_t address = 0;
    bool writable = false;
};

bool switch_dma_page_list(IOMemoryDescriptor *memory, uint64_t offset, uint64_t bytes, uint64_t *pages, uint32_t max,
                          uint32_t *count)
{
    const int idx = gMock.pageListCalls++;
    if (gMock.failPageListAt == idx || !memory || offset != 0)
        return false;
    const uint32_t n = static_cast<uint32_t>(bytes >> 12);
    if (n > max)
        return false;
    // Deterministic physical address derived from virtual address so cache-line ranges are testable.
    for (uint32_t i = 0; i < n; ++i)
        pages[i] = 0x80000000ULL + ((memory->address & 0x0fffffffULL) + static_cast<uint64_t>(i) * 4096ULL);
    *count = n;
    return true;
}

extern "C" {

bool tegra_vic_ready(void)
{
    return gMock.vicReady;
}

const TegraVICTraits *tegra_vic_traits(void)
{
    return &kTegraVICTraits;
}

uint64_t tegra_vic_config_address(void)
{
    return 0x01000000ULL;
}

uint64_t tegra_vic_filter_address(void)
{
    return 0x01002000ULL;
}

switch_gpu_backing *switch_gpu_backing_register(const uint64_t *pages, uint32_t, uint32_t, void *owner,
                                                void (*releaseOwner)(void *))
{
    const int idx = gMock.registerCalls++;
    if (gMock.failRegisterAt == idx)
        return nullptr;
    if (gMock.aliasSrcToDst && gMock.firstDstBacking != nullptr) {
        ++gMock.firstDstBacking->refs;
        if (owner && releaseOwner)
            releaseOwner(owner);
        return gMock.firstDstBacking;
    }
    auto *b = new switch_gpu_backing();
    b->owner = owner;
    b->releaseOwner = releaseOwner;
    b->firstPa = pages[0];
    if (!gMock.firstDstBacking)
        gMock.firstDstBacking = b;
    return b;
}

void switch_gpu_backing_release(switch_gpu_backing *backing)
{
    if (!backing)
        return;
    ++gMock.backingReleaseCalls;
    if (--backing->refs == 0) {
        if (backing->owner && backing->releaseOwner)
            backing->releaseOwner(backing->owner);
        if (gMock.firstDstBacking == backing)
            gMock.firstDstBacking = nullptr;
        delete backing;
    }
}

int switch_gpu_backing_pending(switch_gpu_backing *, uint32_t access, uint32_t *engines, uint32_t *cpuOwners)
{
    *engines = 0;
    *cpuOwners = (gMock.reportBusyDst && (access & SWITCH_GPU_BACKING_WRITE)) ? 1u : 0u;
    return 0;
}

int switch_vic_wait(uint32_t fence)
{
    ++gMock.waitCalls;
    gMock.waitedFence = fence;
    return gMock.waitErr;
}

}  // extern "C"

SwitchVICMapping *switch_vic_mapping_acquire(switch_gpu_backing *backing, bool writable)
{
    const int idx = gMock.mappingAcquireCalls++;
    if (gMock.failMappingAt == idx)
        return nullptr;
    auto *m = new SwitchVICMapping();
    m->address = 0x20000000ULL + (backing->firstPa & 0x0fffffffULL);
    m->writable = writable;
    return m;
}

void switch_vic_mapping_release(SwitchVICMapping *mapping)
{
    if (!mapping)
        return;
    ++gMock.mappingReleaseCalls;
    delete mapping;
}

uint64_t switch_vic_mapping_address(const SwitchVICMapping *mapping)
{
    return mapping ? mapping->address : 0;
}

int switch_vic_submit_checked(const TegraVICJob *, uint32_t count, const TegraVICAcquire *,
                              const SwitchVICOwnership &ownership, void (*)(void *, int), void *, uint32_t *fence,
                              SwitchVICEvents *)
{
    ++gMock.submitCalls;
    EXPECT_EQ(count, 1u);
    gMock.lastUseCount = ownership.useCount;
    gMock.lastReadUses = 0;
    gMock.lastWriteUses = 0;
    for (uint32_t i = 0; i < ownership.useCount; ++i) {
        if (ownership.uses[i].access & SWITCH_GPU_BACKING_READ)
            ++gMock.lastReadUses;
        if (ownership.uses[i].access & SWITCH_GPU_BACKING_WRITE)
            ++gMock.lastWriteUses;
    }
    if (gMock.submitErr < 0)
        return gMock.submitErr;
    gMock.lastFence = 42u;
    *fence = gMock.lastFence;
    return 0;
}

namespace {

void expectZeroLeaks()
{
    EXPECT_EQ(gMock.releaseCalls, gMock.withAddressCalls - (gMock.failWithAddressAt >= 0 ? 1 : 0));
    EXPECT_EQ(gMock.completeCalls, gMock.prepareCalls - (gMock.failPrepareAt >= 0 ? 1 : 0));
    EXPECT_EQ(gMock.backingReleaseCalls, gMock.registerCalls - (gMock.failRegisterAt >= 0 ? 1 : 0));
    EXPECT_EQ(gMock.mappingReleaseCalls, gMock.mappingAcquireCalls - (gMock.failMappingAt >= 0 ? 1 : 0));
    EXPECT_EQ(gMock.firstDstBacking, nullptr);
}

SwitchVICUserBuffer makeRgb(uint32_t w, uint32_t h, uint32_t pitch, uint64_t addr)
{
    SwitchVICUserBuffer b = {};
    b.fourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    b.width = w;
    b.height = h;
    b.planeAddr[0] = addr;
    b.planePitch[0] = pitch;
    b.planeRows[0] = h;
    return b;
}

TEST(SwitchVICUserSubmit, ExactRangeCacheMaintenanceAndZeroLeaks)
{
    gMock = SubmitMock{};
    task_t task = reinterpret_cast<task_t>(0x1234);

    // 16x4 BGRA ROI (64B active per row) at +0x200 inside a 1024B-stride canvas.
    SwitchVICUserTransformRequest req = {};
    req.magic = SWITCH_VIC_USER_ABI_MAGIC;
    req.version = SWITCH_VIC_USER_ABI_VERSION;
    req.src = makeRgb(16, 4, 1024, 0x100000200ULL);
    req.dst = makeRgb(16, 4, 1024, 0x100100200ULL);

    EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnSuccess);
    EXPECT_EQ(gMock.submitCalls, 1);
    EXPECT_EQ(gMock.waitCalls, 1);
    EXPECT_EQ(gMock.waitedFence, 42u);
    EXPECT_EQ(gMock.lastUseCount, 2u);
    EXPECT_EQ(gMock.lastReadUses, 1u);
    EXPECT_EQ(gMock.lastWriteUses, 1u);
    EXPECT_EQ(gMock.syncCalls, 2);

    ASSERT_EQ(gMock.descCalls.size(), 2u);
    EXPECT_EQ(gMock.descCalls[0].addr, 0x100100000ULL);
    EXPECT_EQ(gMock.descCalls[0].len, 4096u);
    EXPECT_EQ(gMock.descCalls[0].dir, kIODirectionInOut);
    EXPECT_EQ(gMock.descCalls[1].addr, 0x100000000ULL);
    EXPECT_EQ(gMock.descCalls[1].len, 4096u);
    EXPECT_EQ(gMock.descCalls[1].dir, kIODirectionOut);

    // Strided ROI has 4 rows x 64 bytes (1 cache line per row):
    // 4 cvac on src, 4 civac on dst before submit, 4 ivac on dst after wait = 12 events total.
    // Zero touches to [0..0x200) or inter-row gaps [0x240..0x600)!
    ASSERT_EQ(gMock.cacheEvents.size(), 12u);
    for (uint32_t y = 0; y < 4; ++y) {
        EXPECT_EQ(gMock.cacheEvents[y].op, "cvac");
        EXPECT_EQ(gMock.cacheEvents[y].pa, 0x80000200ULL + y * 1024ULL);
        EXPECT_EQ(gMock.cacheEvents[4 + y].op, "civac");
        EXPECT_EQ(gMock.cacheEvents[4 + y].pa, 0x80100200ULL + y * 1024ULL);
        EXPECT_EQ(gMock.cacheEvents[8 + y].op, "ivac");
        EXPECT_EQ(gMock.cacheEvents[8 + y].pa, 0x80100200ULL + y * 1024ULL);
    }
    expectZeroLeaks();
}

TEST(SwitchVICUserSubmit, FailurePathsLeakNothing)
{
    task_t task = reinterpret_cast<task_t>(0x1234);
    SwitchVICUserTransformRequest req = {};
    req.magic = SWITCH_VIC_USER_ABI_MAGIC;
    req.version = SWITCH_VIC_USER_ABI_VERSION;
    req.src = makeRgb(64, 64, 256, 0x100000000ULL);
    req.dst = makeRgb(64, 64, 256, 0x100100000ULL);

    gMock = SubmitMock{};
    gMock.vicReady = false;
    EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnNotReady);
    EXPECT_EQ(gMock.withAddressCalls, 0);

    for (int step = 0; step < 2; ++step) {
        gMock = SubmitMock{};
        gMock.failWithAddressAt = step;
        EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnNoMemory);
        expectZeroLeaks();

        gMock = SubmitMock{};
        gMock.failPrepareAt = step;
        EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnBadArgument);
        expectZeroLeaks();

        gMock = SubmitMock{};
        gMock.failPageListAt = step;
        EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnBadArgument);
        expectZeroLeaks();

        gMock = SubmitMock{};
        gMock.failRegisterAt = step;
        EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnUnsupported);
        expectZeroLeaks();

        gMock = SubmitMock{};
        gMock.failMappingAt = step;
        EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnNoResources);
        expectZeroLeaks();
    }

    gMock = SubmitMock{};
    gMock.reportBusyDst = true;
    EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnBusy);
    EXPECT_TRUE(gMock.cacheEvents.empty());
    expectZeroLeaks();

    gMock = SubmitMock{};
    gMock.aliasSrcToDst = true;
    EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnUnsupported);
    EXPECT_EQ(gMock.submitCalls, 0);
    expectZeroLeaks();

    gMock = SubmitMock{};
    gMock.submitErr = -16;
    EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnBusy);
    EXPECT_EQ(gMock.waitCalls, 0);
    expectZeroLeaks();

    gMock = SubmitMock{};
    gMock.waitErr = -60;
    EXPECT_EQ(switch_vic_user_transform(&req, task), kIOReturnTimeout);
    // Destination must still be invalidated even after a failed/timed-out wait.
    EXPECT_EQ(gMock.syncCalls, 2);
    expectZeroLeaks();
}

TEST(SwitchVICUserSubmit, EightLayerComposeWiresSubmitsWaitsAndCleansUp)
{
    gMock = SubmitMock{};
    task_t task = reinterpret_cast<task_t>(0x5678);
    SwitchVICUserComposeRequest req = {};
    req.magic = SWITCH_VIC_USER_ABI_MAGIC;
    req.version = SWITCH_VIC_USER_ABI_VERSION;
    req.layerCount = TEGRA_VIC_COMPOSE_MAX_SLOTS;
    req.dst = makeRgb(128, 64, 512, 0x102000000ULL);
    for (uint32_t i = 0; i < TEGRA_VIC_COMPOSE_MAX_SLOTS; ++i) {
        auto &layer = req.layers[i];
        layer.src = makeRgb(64, 32, 256, 0x100000000ULL + static_cast<uint64_t>(i) * 0x10000ULL);
        layer.dstX = i * 8u;
        layer.dstY = 0;
        layer.dstW = 32u;
        layer.dstH = 32u;
        layer.blend = TEGRA_VIC_BLEND_PREMULTIPLIED;
        layer.alpha10 = 1023u;
    }

    EXPECT_EQ(switch_vic_user_compose(&req, task), kIOReturnSuccess);
    EXPECT_EQ(gMock.submitCalls, 1);
    EXPECT_EQ(gMock.waitCalls, 1);
    EXPECT_EQ(gMock.lastUseCount, 9u);
    EXPECT_EQ(gMock.lastWriteUses, 1u);
    EXPECT_EQ(gMock.lastReadUses, 8u);
    expectZeroLeaks();
}

}  // namespace
