// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <future>
#include <string>
#include <thread>
#include <vector>
#include "switch_native_surface_stubs.h"
#include "../SwitchNativeSurface.cpp"
#include "../SwitchNativeSurfacePool.cpp"
#include "../SwitchNativeScanout.cpp"
#include "../SwitchNativeGpuView.cpp"
#include "../SwitchVICSurfaceAccess.cpp"
#include "../../../kernel/switch/iokit/memory_attachment.cpp"

std::vector<std::string> refusals;

extern "C" void switch_refusal(const char *domain, const char *reason_key, const char *, ...)
{
    refusals.push_back(std::string(domain) + " " + reason_key);
}

struct switch_gpu_backing {
    std::atomic<unsigned> refs{1};
    uint64_t pages[1024] = {};
    uint32_t pageCount = 1024, readers = 0, writers = 0, concurrentReaders = 0, concurrentWriters = 0;
    uint64_t content = 1;
    switch_gpu_backing_token producer = {11, 1, SWITCH_GPU_ENGINE_NVDEC, 7};
    std::vector<switch_gpu_backing_token> promises;
    void *owner = nullptr;
    void (*releaseOwner)(void *) = nullptr;
    bool heapOwned = false;
    std::mutex lock;
    std::condition_variable changed;
};

struct switch_gpu_cpu_lease {
    switch_gpu_backing *backing;
    uint32_t access;
};

namespace {
struct Surface : OSObject {
    IOMemoryDescriptor *memory;
    TegraVICSurfaceDesc desc = {};
    uint32_t id;
    uint64_t offset = 0;

    Surface(IOMemoryDescriptor *descriptor, uint32_t number) : memory(descriptor), id(number)
    {
        memory->retain();
    }

    ~Surface() override
    {
        memory->release();
    }
};

std::atomic<unsigned> transfers{0}, seeds{0}, descriptions{0}, registrations{0}, finishedViews{0};
int transferError = 0, generationError = 0, tokenRetainError = 0;
unsigned gpuReservations = 0, queuedTransfers = 0, cpuAcquisitions = 0, promiseTokenRefs = 0, gpuPageAllocs = 0,
         gpuPageFrees = 0;
bool reservingGpu = false;
bool ready = true;
bool surfaceUnwritten = true;
TegraVICSurfaceDesc convertedDesc;
std::function<void()> duringTransfer, duringGeneration, duringExport, duringWaitingReserve;
}

extern "C" int tgm_surface_unwritten(void *)
{
    return surfaceUnwritten ? 1 : 0;
}

bool switch_dma_pages_alloc(switch_dma_pages *out, size_t size, IOOptionBits)
{
    if (!out || !size)
        return false;
    *out = {};
    const uint32_t count = static_cast<uint32_t>((size + 4095) / 4096);
    out->pages = new uint64_t[count];
    for (uint32_t i = 0; i < count; ++i)
        out->pages[i] = 0x80000000ull + uint64_t(gpuPageAllocs) * 0x1000000ull + uint64_t(i) * 4096ull;
    out->count = count;
    out->size = size;
    ++gpuPageAllocs;
    return true;
}

void switch_dma_pages_free(switch_dma_pages *buffer)
{
    if (!buffer)
        return;
    delete[] buffer->pages;
    *buffer = {};
    ++gpuPageFrees;
}

extern "C" switch_gpu_backing *switch_gpu_backing_register(const uint64_t *pages, uint32_t count, uint32_t, void *owner,
                                                           void (*release_owner)(void *))
{
    if (!pages || !count || count > 1024)
        return nullptr;
    auto *backing = new switch_gpu_backing;
    memcpy(backing->pages, pages, count * sizeof(uint64_t));
    backing->pageCount = count;
    backing->producer = {};
    backing->owner = owner;
    backing->releaseOwner = release_owner;
    backing->heapOwned = true;
    return backing;
}

extern "C" void switch_gpu_surface_finish(void *descriptor)
{
    ++finishedViews;
    SwitchMemoryAttachment::leaveCpu(static_cast<IOMemoryDescriptor *>(descriptor));
}

extern "C" IOMemoryDescriptor *tegra_vic_ios_memory(OSObject *object)
{
    auto *surface = dynamic_cast<Surface *>(object);
    return surface ? surface->memory : nullptr;
}

extern "C" IOReturn switch_vic_surface_from_object(OSObject *object, uint32_t id, TegraVICSurface *out)
{
    ++descriptions;
    *out = {};
    auto *surface = dynamic_cast<Surface *>(object);
    if (!surface || (id && surface->id != id))
        return -22;
    surface->retain();
    *out = {surface, surface->memory, surface->desc, surface->offset, id, false};
    return 0;
}

extern "C" void tegra_vic_surface_release(TegraVICSurface *surface)
{
    if (surface->surface)
        surface->surface->release();
    *surface = {};
}

extern "C" void tegra_vic_surface_written(const TegraVICSurface *)
{
    ++seeds;
}

extern "C" bool tegra_vic_present_ready()
{
    return ready;
}

switch_gpu_backing *switch_vic_surface_backing_held(const TegraVICSurface *, switch_gpu_backing *held)
{
    ++held->refs;
    return held;
}

switch_gpu_backing *switch_vic_surface_backing(const TegraVICSurface *surface)
{
    ++registrations;
    auto *backing = surface->memory->backing;
    if (backing)
        ++backing->refs;
    return backing;
}

extern "C" void switch_gpu_backing_retain(switch_gpu_backing *backing)
{
    ++backing->refs;
}

extern "C" void switch_gpu_backing_release(switch_gpu_backing *backing)
{
    if (--backing->refs == 0 && backing->heapOwned) {
        if (backing->releaseOwner)
            backing->releaseOwner(backing->owner);
        delete backing;
    }
}

extern "C" void switch_gpu_backing_describe(switch_gpu_backing *backing, switch_gpu_backing_info *info)
{
    *info = {};
    info->pages = backing->pages;
    info->page_count = backing->pageCount;
    info->content_generation = backing->content;
}

extern "C" int switch_gpu_backing_cpu_acquire_owned(switch_gpu_backing *backing, uint64_t offset, uint64_t bytes,
                                                    uint32_t access, switch_gpu_cpu_lease **out)
{
    if (!reservingGpu)
        ++cpuAcquisitions;
    *out = nullptr;
    if (offset || bytes != uint64_t(backing->pageCount) * 4096 || !(access & kNoCache))
        return -22;
    const bool writable = access & kWrite, shared = access & kConcurrent;
    std::unique_lock held(backing->lock);
    auto conflict = [&] {
        return backing->writers > (shared ? backing->concurrentWriters : 0) ||
               (writable && backing->readers > (shared ? backing->concurrentReaders : 0));
    };
    if (conflict() && (access & kAvoidSync))
        return -16;
    backing->changed.wait(held, [&] {
        return !conflict();
    });
    ++(writable ? backing->writers : backing->readers);
    if (shared)
        ++(writable ? backing->concurrentWriters : backing->concurrentReaders);
    ++backing->refs;
    *out = new switch_gpu_cpu_lease{backing, access};
    return 0;
}

extern "C" int switch_gpu_backing_conversion_reserve(switch_gpu_backing *backing, uint32_t access, int avoid,
                                                     switch_gpu_cpu_lease **out)
{
    ++gpuReservations;
    if (!avoid && duringWaitingReserve)
        duringWaitingReserve();
    reservingGpu = true;
    const int error = switch_gpu_backing_cpu_acquire_owned(backing, 0, uint64_t(backing->pageCount) * 4096,
                                                           access | kNoCache | (avoid ? kAvoidSync : 0), out);
    reservingGpu = false;
    return error;
}

extern "C" int switch_gpu_backing_admission_ready(switch_gpu_backing *backing, uint32_t access)
{
    std::lock_guard held(backing->lock);
    return !backing->writers && (!(access & kWrite) || !backing->readers);
}

extern "C" int switch_gpu_backing_conversion_ready(switch_gpu_backing *backing, uint32_t access)
{
    return switch_gpu_backing_admission_ready(backing, access);
}

extern "C" void switch_gpu_admission_changed(void)
{}

extern "C" int switch_gpu_backing_export_read(switch_gpu_backing *backing, switch_gpu_backing_token *producer,
                                              switch_gpu_snapshot_lease *owned)
{
    if (duringExport)
        duringExport();
    *producer = backing->producer;
    *owned = {nullptr, backing, 0};
    return switch_gpu_backing_cpu_acquire_owned(backing, 0, uint64_t(backing->pageCount) * 4096,
                                                kRead | kNoCache | kAvoidSync, &owned->lease);
}

extern "C" int switch_gpu_backing_snapshot_release(switch_gpu_snapshot_lease *owned)
{
    const int error = switch_gpu_backing_cpu_release_owned(&owned->lease, 0);
    if (!error)
        *owned = {};
    return error;
}

extern "C" int switch_gpu_backing_snapshot_read(switch_gpu_backing *backing, switch_gpu_backing_token *producer,
                                                switch_gpu_snapshot_lease *owned)
{
    return switch_gpu_backing_export_read(backing, producer, owned);
}

extern "C" int switch_gpu_backing_token_retain(const switch_gpu_backing_token *)
{
    if (tokenRetainError)
        return tokenRetainError;
    ++promiseTokenRefs;
    return 0;
}

extern "C" void switch_gpu_backing_token_release(const switch_gpu_backing_token *)
{
    EXPECT_GT(promiseTokenRefs, 0u);
    --promiseTokenRefs;
}

extern "C" int switch_gpu_backing_snapshot_read_promises(switch_gpu_backing *backing,
                                                         switch_gpu_backing_token *producer,
                                                         switch_gpu_snapshot_lease *owned,
                                                         switch_gpu_backing_token *promises, uint32_t capacity)
{
    if (backing->promises.size() > capacity)
        return -28;
    const int error = switch_gpu_backing_export_read(backing, producer, owned);
    if (error)
        return error;
    for (size_t i = 0; i < backing->promises.size(); ++i)
        promises[i] = backing->promises[i];
    return static_cast<int>(backing->promises.size());
}

extern "C" int switch_gpu_backing_snapshot_read_wait(switch_gpu_backing *backing, switch_gpu_backing_token *producer,
                                                     switch_gpu_snapshot_lease *owned);

extern "C" int switch_gpu_backing_snapshot_read_cpu(switch_gpu_backing *backing, switch_gpu_backing_token *producer,
                                                    switch_gpu_snapshot_lease *owned)
{
    return switch_gpu_backing_snapshot_read_wait(backing, producer, owned);
}

extern "C" int switch_gpu_backing_snapshot_read_wait(switch_gpu_backing *backing, switch_gpu_backing_token *producer,
                                                     switch_gpu_snapshot_lease *owned)
{
    if (duringExport)
        duringExport();
    *owned = {nullptr, backing, 0};
    const int error = switch_gpu_backing_cpu_acquire_owned(backing, 0, uint64_t(backing->pageCount) * 4096,
                                                           kRead | kNoCache, &owned->lease);
    if (!error)
        *producer = backing->producer;
    return error;
}

extern "C" int switch_gpu_backing_cpu_release_owned(switch_gpu_cpu_lease **owned, int wrote)
{
    EXPECT_EQ(wrote, 0);
    auto *lease = *owned;
    if (!lease)
        return -22;
    auto *backing = lease->backing;
    std::lock_guard held(backing->lock);
    --((lease->access & kWrite) ? backing->writers : backing->readers);
    if (lease->access & kConcurrent)
        --((lease->access & kWrite) ? backing->concurrentWriters : backing->concurrentReaders);
    --backing->refs;
    backing->changed.notify_all();
    delete lease;
    *owned = nullptr;
    return 0;
}

extern "C" int switch_gpu_backing_cpu_publish_generation(switch_gpu_backing *backing, switch_gpu_cpu_lease *owned,
                                                         volatile uint64_t *word, uint64_t expected, uint64_t next)
{
    if (duringGeneration)
        duringGeneration();
    if (generationError)
        return generationError;
    std::lock_guard held(backing->lock);
    if (!owned || owned->backing != backing || !(owned->access & kWrite) || backing->writers != 1 || backing->readers)
        return -22;
    return __atomic_compare_exchange_n(word, &expected, next, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)
               ? 0
               : SWITCH_GPU_BACKING_STALE;
}

extern "C" int switch_vic_present_surface_owned(const TegraVICPicture *picture, const TegraVICSurface *surface,
                                                switch_gpu_cpu_lease *owned, const char **)
{
    EXPECT_NE(picture->backing, owned->backing);
    EXPECT_TRUE(owned->access & kWrite);
    EXPECT_EQ(owned->backing->writers, 1u);
    EXPECT_EQ(owned->backing->readers, 0u);
    EXPECT_EQ(picture->surfaceID, surface->id);
    convertedDesc = surface->desc;
    ++transfers;
    if (duringTransfer)
        duringTransfer();
    return transferError;
}

extern "C" int switch_vic_present_surface_queue(const TegraVICPicture *picture, const TegraVICSurface *surface,
                                                switch_gpu_cpu_lease *owned, const char **why)
{
    ++queuedTransfers;
    const int error = switch_vic_present_surface_owned(picture, surface, owned, why);
    if (!error) {
        ++owned->backing->content;
        owned->backing->producer = {22, 1, SWITCH_GPU_ENGINE_VIC, 8};
    }
    return error;
}

unsigned turns = 0;
bool turnQueued = false;
SwitchVICEvents *turnEvents = nullptr;

// A request's events as the record holds them: its resolved waits, and what was done with its signals.
struct SwitchVICEvents {
    switch_gpu_backing_token tokens[2] = {};
    uint32_t tokenCount = 0;
    unsigned binds = 0, commits = 0, stages = 0, releases = 0;
    switch_gpu_backing_token boundTo = {};
    bool staged = false;
};

uint32_t switch_vic_events_tokens(SwitchVICEvents *work, const switch_gpu_backing_token **tokens)
{
    *tokens = work ? work->tokens : nullptr;
    return work ? work->tokenCount : 0;
}

int switch_vic_events_bind(SwitchVICEvents *work, const switch_gpu_backing_token *token)
{
    ++work->binds;
    work->boundTo = *token;
    return 0;
}

void switch_vic_events_commit(SwitchVICEvents *work)
{
    ++work->commits;
}

int switch_vic_events_stage(SwitchVICEvents *source, SwitchVICEvents **out)
{
    ++source->stages;
    *out = new SwitchVICEvents(*source);
    (*out)->staged = true;
    return 0;
}

void switch_vic_events_release(SwitchVICEvents **owned)
{
    if (!*owned)
        return;
    ++(*owned)->releases;
    if ((*owned)->staged)
        delete *owned;
    *owned = nullptr;
}

int switch_vic_turn_surface(const SwitchNativeSurfaceView &source, const TegraVICOp &op, uint32_t,
                            const TegraVICSurface *destination, switch_gpu_cpu_lease *owned, bool queue, const char **,
                            SwitchVICEvents *events)
{
    turnEvents = events;
    EXPECT_NE(source.native, owned->backing);
    EXPECT_TRUE(owned->access & kWrite);
    EXPECT_EQ(owned->backing, destination->memory->backing);
    EXPECT_EQ(op.transform, 7u);
    ++turns;
    turnQueued = queue;
    if (queue) {
        ++owned->backing->content;
        owned->backing->producer = {23, 1, SWITCH_GPU_ENGINE_VIC, 9};
    }
    return transferError;
}

namespace {
class NativeSurface : public testing::Test {
protected:
    switch_gpu_backing native, logical, replacement;
    IOMemoryDescriptor *memory = nullptr;
    Surface *object = nullptr;
    TegraVICSurface surface = {};
    TegraVICPicture picture = {};

    void SetUp() override
    {
        transfers = seeds = descriptions = registrations = 0;
        ready = true;
        gpuReservations = queuedTransfers = cpuAcquisitions = promiseTokenRefs = gpuPageAllocs = gpuPageFrees = 0;
        reservingGpu = false;
        surfaceUnwritten = true;
        transferError = generationError = tokenRetainError = 0;
        duringTransfer = duringGeneration = duringExport = duringWaitingReserve = {};
        memory = new IOMemoryDescriptor;
        memory->length = 1536 * 720 * 3 / 2;
        memory->backing = &logical;
        logical.pageCount = (memory->length + 4095) / 4096;
        object = new Surface(memory, 7);
        object->desc.fourcc = 0x34323076;
        object->desc.width = 1280;
        object->desc.height = 720;
        object->desc.planes = 2;
        object->desc.length = memory->length;
        object->desc.planeBytesPerRow[0] = object->desc.planeBytesPerRow[1] = 1536;
        object->desc.planeWidth[0] = 1280;
        object->desc.planeWidth[1] = 640;
        object->desc.planeHeight[0] = 720;
        object->desc.planeHeight[1] = 360;
        object->desc.planeOffset[1] = 1536 * 720;
        surface = {object, memory, object->desc, 0, 7, false};
        picture.backing = &native;
        picture.pages = native.pages;
        picture.pageCount = native.pageCount;
        picture.pitch = 1536;
        picture.rows = 736;
        picture.chromaOffset = picture.pitch * picture.rows;
        picture.bytes = uint64_t(picture.chromaOffset) * 3 / 2;
        picture.blockHeightLog2 = 1;
        picture.width = 1280;
        picture.height = 720;
        picture.surfaceID = 7;
        picture.sampleBytes = 1;
    }

    void TearDown() override
    {
        if (object)
            object->release();
        if (memory)
            memory->release();
        EXPECT_EQ(native.refs, 1u);
        EXPECT_EQ(logical.refs, 1u);
        EXPECT_EQ(replacement.refs, 1u);
        EXPECT_EQ(promiseTokenRefs, 0u);
    }

    int prepareCpu(Surface *input, uint32_t options, switch_gpu_backing **backing, switch_gpu_cpu_lease **owned)
    {
        const int entered = SwitchMemoryAttachment::enterCpu(input->memory, options & 2);
        if (entered)
            return entered;
        return switch_native_surface_prepare(input, input->id, nullptr, options, backing, owned);
    }

    int prepareGpu(uint32_t options, switch_gpu_backing **backing, switch_gpu_cpu_lease **owned)
    {
        const int entered = SwitchMemoryAttachment::enterCpu(memory, options & 2);
        if (entered)
            return entered;
        return switch_native_surface_prepare_gpu(object, object->id, nullptr, options, backing, owned);
    }

    void finishCpu(Surface *input, switch_gpu_backing *backing, switch_gpu_cpu_lease **owned)
    {
        if (*owned)
            switch_gpu_backing_cpu_release_owned(owned, 0);
        if (backing)
            switch_gpu_backing_release(backing);
        SwitchMemoryAttachment::leaveCpu(input->memory);
    }
};

TEST_F(NativeSurface, UnattachedCpuAccessDoesNoPageWalkOrGeometryWork)
{
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(backing, nullptr);
    EXPECT_EQ(owned, nullptr);
    EXPECT_EQ(registrations, 0u);
    EXPECT_EQ(descriptions, 0u);
    finishCpu(object, backing, &owned);
}

TEST_F(NativeSurface, PublicationRetainsDecoderAllocationAndGuardedViews)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_EQ(transfers, 0u);
    EXPECT_EQ(seeds, 1u);
    EXPECT_EQ(native.readers, 1u);
    SwitchNativeSurfaceView view = {};
    const unsigned finished = finishedViews;
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    EXPECT_EQ(finishedViews, finished + 1);
    EXPECT_EQ(view.logical, &logical);
    EXPECT_EQ(view.native, &native);
    EXPECT_EQ(view.guard.backing, &logical);
    EXPECT_EQ(view.representation.backing, &logical);
    EXPECT_EQ(view.producer.engine, uint32_t(SWITCH_GPU_ENGINE_NVDEC));
    EXPECT_EQ(view.producer.value, 11u);
    EXPECT_EQ(*view.guard.generation, view.guard.expected);
    EXPECT_EQ(*view.representation.generation, view.representation.expected);
    EXPECT_EQ(view.layout.planes[0].height, 736u);
    EXPECT_EQ(view.crop.height, 720u);
    switch_gpu_cpu_lease *writeLease = nullptr;
    EXPECT_EQ(acquire(&native, kWrite | kAvoidSync, &writeLease), -16);
    switch_native_surface_release(&view);
}

// Core Animation's portrait destination for a landscape video: a whole 720x1280 '420v' surface the picture turned by
// transform 7 fills (SwitchVICTurn.h).
class TurnedSurface : public NativeSurface {
protected:
    IOMemoryDescriptor *turnedMemory = nullptr;
    Surface *turnedObject = nullptr;
    TegraVICSurface turned = {};
    TegraVICOp op = {};
    SwitchVICEvents request;

    void SetUp() override
    {
        NativeSurface::SetUp();
        turns = 0;
        turnQueued = false;
        turnEvents = nullptr;
        request = {};
        request.tokens[0] = {900, 2, SWITCH_GPU_ENGINE_GM20B, 41};
        request.tokens[1] = {901, 3, SWITCH_GPU_ENGINE_VIC, 42};
        request.tokenCount = 2;
        turnedMemory = new IOMemoryDescriptor;
        turnedMemory->length = 768 * 1280 * 3 / 2;
        turnedMemory->backing = &replacement;
        replacement.pageCount = (turnedMemory->length + 4095) / 4096;
        turnedObject = new Surface(turnedMemory, 8);
        auto &d = turnedObject->desc;
        d.fourcc = 0x34323076;
        d.width = 720;
        d.height = 1280;
        d.planes = 2;
        d.length = turnedMemory->length;
        d.planeBytesPerRow[0] = d.planeBytesPerRow[1] = 768;
        d.planeWidth[0] = 720;
        d.planeWidth[1] = 360;
        d.planeHeight[0] = 1280;
        d.planeHeight[1] = 640;
        d.planeOffset[1] = 768 * 1280;
        turned = {turnedObject, turnedMemory, d, 0, 8, false};
        op.srcW = 1280ull << 16;
        op.srcH = 720ull << 16;
        op.dstW = 720;
        op.dstH = 1280;
        op.transform = 7;
    }

    void TearDown() override
    {
        turnedObject->release();
        turnedMemory->release();
        NativeSurface::TearDown();
    }

    int publishTurned(SwitchVICEvents *events = nullptr)
    {
        SwitchNativeSurfaceView source = {};
        int error = native.readers ? 0 : switch_native_surface_publish(&surface, &picture);
        if (!error)
            error = switch_native_surface_acquire(&surface, &source, false);
        if (!error)
            error = switch_native_surface_publish_turned(&turned, source, op, 0, nullptr, events);
        switch_native_surface_release(&source);
        return error;
    }
};

TEST_F(TurnedSurface, TheDestinationIsTheDecodersPictureTurnedForTheDisplayOnly)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    const unsigned held = native.refs;
    ASSERT_EQ(publishTurned(), 0);
    EXPECT_EQ(native.refs, held + 2);  // the destination holds the decoder's picture as its source does, and its lease
    EXPECT_EQ(native.readers, 2u);
    EXPECT_EQ(turns, 0u);  // no VIC work
    SwitchNativeSurfaceView view = {};
    EXPECT_EQ(switch_native_surface_acquire(&turned, &view, false), -95);
    ASSERT_EQ(switch_native_surface_acquire(&turned, &view, false, true), 0);
    EXPECT_EQ(view.native, &native);
    EXPECT_EQ(view.logical, &replacement);
    EXPECT_EQ(view.turn.transform, 7u);
    EXPECT_EQ(view.turn.width, 1280u);
    EXPECT_EQ(view.turn.height, 720u);
    EXPECT_EQ(view.layout.planes[0].height, 736u);
    switch_native_surface_release(&view);
}

// TegraVIC reserves a job's destination for writing when it queues the job, so the external display does not latch it
// before VIC is done, and its engine thread holds that reservation while it records the turn. The record is made under
// it: a reservation of its own would wait on the job's for ever.
TEST_F(TurnedSurface, ARecordMadeUnderTheJobsReservationTakesNoSecondOne)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchVICWriteReservation held = {};
    switch_vic_surface_reserve_write(&turned, &held);
    ASSERT_NE(held.lease, nullptr);
    ASSERT_EQ(held.backing, &replacement);
    const unsigned reservations = gpuReservations;
    SwitchNativeSurfaceView source = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &source, false), 0);
    auto published = std::async(std::launch::async, [&] {
        return switch_native_surface_publish_turned(&turned, source, op, 0, nullptr, nullptr, &held);
    });
    const bool waited = published.wait_for(std::chrono::seconds(5)) != std::future_status::ready;
    if (waited)
        switch_vic_surface_release_write(&held);  // lets the stuck publication through so the test can end
    EXPECT_FALSE(waited) << "the record waited on the job's own reservation";
    EXPECT_EQ(published.get(), 0);
    switch_native_surface_release(&source);
    EXPECT_EQ(gpuReservations, reservations);
    EXPECT_EQ(replacement.writers, waited ? 0u : 1u);
    switch_vic_surface_release_write(&held);
    EXPECT_EQ(replacement.writers, 0u);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&turned, &view, false, true), 0);
    EXPECT_EQ(view.native, &native);
    EXPECT_EQ(view.turn.transform, 7u);
    switch_native_surface_release(&view);
}

// A decoder publishing onto a VIC job's destination holds the destination's gate while it waits for the destination's
// reservation, which the job holds. The job's access to its destination does not wait for the gate while holding it:
// it gives the reservation up, the publication goes through, and then the job enters.
TEST_F(NativeSurface, AJobsDestinationAccessGivesItsReservationToAPublisherWaitingForIt)
{
    SwitchVICWriteReservation held = {};
    switch_vic_surface_reserve_write(&surface, &held);
    ASSERT_NE(held.lease, nullptr);
    std::promise<void> parked;
    std::atomic<bool> once{false};
    duringWaitingReserve = [&] {
        if (!once.exchange(true))
            parked.set_value();
    };
    auto published = std::async(std::launch::async, [&] {
        return switch_native_surface_publish(&surface, &picture);
    });
    ASSERT_EQ(parked.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    duringWaitingReserve = {};
    auto entered = std::async(std::launch::async, [&] {
        SwitchVICSurfaceAccess access = {};
        const int error = switch_vic_surface_access_destination(&surface, &access, &held);
        switch_vic_surface_release_access(&access);
        return error;
    });
    const bool waited = entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready;
    if (waited)
        switch_vic_surface_release_write(&held);  // frees the publication, and the job behind it, so the test can end
    EXPECT_FALSE(waited) << "the job waited for a gate whose holder waited for the job's reservation";
    EXPECT_EQ(published.get(), 0);
    EXPECT_EQ(entered.get(), 0);
    EXPECT_FALSE(held.lease);
    EXPECT_EQ(logical.writers, 0u);
}

// An IOSurface CPU lock of the destination while the job is queued enters as a CPU user and then waits for the job's
// reservation. The record is refused rather than waiting for that user to leave, and the job copies.
TEST_F(TurnedSurface, ARecordUnderTheJobsReservationDoesNotWaitForACpuLockWaitingOnIt)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchVICWriteReservation held = {};
    switch_vic_surface_reserve_write(&turned, &held);
    ASSERT_NE(held.lease, nullptr);
    auto locker = std::async(std::launch::async, [&] {
        if (SwitchMemoryAttachment::enterCpu(turnedMemory, false))
            return -1;
        switch_gpu_cpu_lease *lease = nullptr;
        const int error = acquire(&replacement, kWrite, &lease);
        if (!error)
            switch_gpu_backing_cpu_release_owned(&lease, 0);
        SwitchMemoryAttachment::leaveCpu(turnedMemory);
        return error;
    });
    while (!SwitchMemoryAttachment::cpuUsers(turnedMemory))
        std::this_thread::yield();
    SwitchNativeSurfaceView source = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &source, false), 0);
    auto published = std::async(std::launch::async, [&] {
        return switch_native_surface_publish_turned(&turned, source, op, 0, nullptr, nullptr, &held);
    });
    const bool waited = published.wait_for(std::chrono::seconds(5)) != std::future_status::ready;
    switch_vic_surface_release_write(&held);  // the job's end; also frees a publication stuck behind the locker
    EXPECT_FALSE(waited) << "the record waited on a CPU user that waits on the job's reservation";
    EXPECT_EQ(published.get(), waited ? 0 : -16);
    EXPECT_EQ(locker.get(), 0);
    switch_native_surface_release(&source);
    SwitchNativeSurfaceView view = {};
    if (!waited) {
        EXPECT_NE(switch_native_surface_acquire(&turned, &view, false, true), 0);
    }
    EXPECT_EQ(replacement.writers, 0u);
}

// The display's acquire of a turned destination (SwitchLandscapeSelection.h): the decoder's picture, read-leased, with
// the turn; without `turns` the destination is not a picture the display may scan as it is.
TEST_F(TurnedSurface, TheDisplayAcquiresTheTurnedPictureItself)
{
    ASSERT_EQ(publishTurned(), 0);
    const unsigned readers = native.readers;
    SwitchNativeScanout scanout = {};
    EXPECT_EQ(switch_native_scanout_acquire(turnedObject, &scanout), -95);
    EXPECT_FALSE(scanout.lease);
    ASSERT_EQ(switch_native_scanout_acquire(turnedObject, &scanout, true), 0);
    EXPECT_EQ(scanout.view.native, &native);
    EXPECT_EQ(scanout.view.turn.transform, 7u);
    EXPECT_EQ(scanout.view.turn.width, 1280u);
    EXPECT_TRUE(scanout.lease);
    EXPECT_EQ(native.readers, readers + 1);
    EXPECT_EQ(turns, 0u);
    switch_native_scanout_release(&scanout);
    EXPECT_EQ(native.readers, readers);
}

// A writer made the destination's rows after its turn was recorded (VIC's copy while the display holds portrait): the
// display's turned acquire finds no picture to scan, as for a destination nothing was published to, and shows the rows
// rather than wait for a publication that may never come.
TEST_F(TurnedSurface, ADestinationWrittenAfterItsTurnHasNoPictureForTheDisplay)
{
    ASSERT_EQ(publishTurned(), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(turnedObject, 0, &backing, &owned), 0);
    finishCpu(turnedObject, backing, &owned);
    const unsigned readers = native.readers;
    SwitchNativeScanout scanout = {};
    EXPECT_EQ(switch_native_scanout_acquire(turnedObject, &scanout, true), -2);
    EXPECT_FALSE(scanout.lease);
    EXPECT_EQ(scanout.view.native, nullptr);
    EXPECT_EQ(native.readers, readers);
}

// The request's waits come with the picture to every reader: the display orders the frame after them as after the
// picture's producer.
TEST_F(TurnedSurface, TheRequestsWaitsOrderTheDisplaysScan)
{
    ASSERT_EQ(publishTurned(&request), 0);
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_acquire(turnedObject, &scanout, true), 0);
    ASSERT_EQ(scanout.view.waitCount, 2u);
    switch_gpu_backing_token tokens[3] = {};
    ASSERT_EQ(switch_native_scanout_dependencies(scanout, tokens, 3), 3u);
    EXPECT_EQ(tokens[0].value, scanout.view.producer.value);
    EXPECT_EQ(tokens[1].value, 900u);
    EXPECT_EQ(tokens[2].value, 901u);
    switch_native_scanout_release(&scanout);
}

// The display's latch delivers the signals, bound to the picture's completion, once; a reader after it still waits
// for the request's waits but signals nothing.
TEST_F(TurnedSurface, TheDisplaysLatchDeliversTheSignalsOnce)
{
    ASSERT_EQ(publishTurned(&request), 0);
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_acquire(turnedObject, &scanout, true), 0);
    switch_native_scanout_deliver(&scanout);
    switch_native_scanout_deliver(&scanout);
    EXPECT_EQ(request.binds, 1u);
    EXPECT_EQ(request.commits, 1u);
    EXPECT_EQ(request.boundTo.value, scanout.view.producer.value);
    switch_native_scanout_release(&scanout);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(turnedObject, 1, &backing, &owned), 0);
    ASSERT_NE(turnEvents, nullptr);
    EXPECT_NE(turnEvents, &request);
    EXPECT_EQ(request.stages, 1u);
    EXPECT_EQ(request.commits, 1u);
    finishCpu(turnedObject, backing, &owned);
}

// A reader before the display: its VIC job takes the request's signals (they go with the rows), the display's latch
// delivers nothing more.
TEST_F(TurnedSurface, AReaderBeforeTheDisplayTakesTheSignals)
{
    ASSERT_EQ(publishTurned(&request), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(turnedObject, 1, &backing, &owned), 0);
    EXPECT_EQ(turnEvents, &request);
    finishCpu(turnedObject, backing, &owned);
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_acquire(turnedObject, &scanout, true), 0);
    switch_native_scanout_deliver(&scanout);
    EXPECT_EQ(request.binds, 0u);
    EXPECT_EQ(request.commits, 0u);
    switch_native_scanout_release(&scanout);
}

// Replaced on its destination before anything showed or read it (a dropped frame): the signals go then, and the
// record lets go of the events.
TEST_F(TurnedSurface, ADroppedRecordStillSignals)
{
    ASSERT_EQ(publishTurned(&request), 0);
    EXPECT_EQ(request.commits, 0u);
    ASSERT_EQ(publishTurned(), 0);
    EXPECT_EQ(request.binds, 1u);
    EXPECT_EQ(request.commits, 1u);
    EXPECT_EQ(request.releases, 1u);
}

TEST_F(TurnedSurface, APictureTheDecoderReplacedIsNotRecorded)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView source = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &source, false), 0);
    native.producer.value = 12;  // the decoder wrote the buffer again after the source was acquired
    EXPECT_EQ(switch_native_surface_publish_turned(&turned, source, op, 0), SWITCH_GPU_BACKING_STALE);
    switch_native_surface_release(&source);
    SwitchNativeSurfaceView view = {};
    EXPECT_EQ(switch_native_surface_acquire(&turned, &view, false, true), -2);  // nothing on the destination
    EXPECT_EQ(turns, 0u);
}

TEST_F(TurnedSurface, ACpuReaderGetsRowsVicTurnsOnce)
{
    ASSERT_EQ(publishTurned(), 0);
    for (unsigned index = 0; index != 2; ++index) {
        switch_gpu_backing *backing = nullptr;
        switch_gpu_cpu_lease *owned = nullptr;
        ASSERT_EQ(prepareCpu(turnedObject, 1, &backing, &owned), 0);
        EXPECT_EQ(owned->backing, &replacement);
        EXPECT_EQ(turns, 1u);
        EXPECT_FALSE(turnQueued);
        EXPECT_EQ(transfers, 0u);  // never the picture copied unturned
        finishCpu(turnedObject, backing, &owned);
    }
}

TEST_F(TurnedSurface, AGpuReaderQueuesTheTurn)
{
    ASSERT_EQ(publishTurned(), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    const int entered = SwitchMemoryAttachment::enterCpu(turnedMemory, false);
    ASSERT_EQ(entered, 0);
    ASSERT_EQ(switch_native_surface_prepare_gpu(turnedObject, 8, nullptr, 1, &backing, &owned), 0);
    EXPECT_EQ(turns, 1u);
    EXPECT_TRUE(turnQueued);
    EXPECT_EQ(replacement.producer.engine, uint32_t(SWITCH_GPU_ENGINE_VIC));
    finishCpu(turnedObject, backing, &owned);
}

TEST_F(TurnedSurface, OnlyAQuarterTurnOntoAWholeYuvDestinationIsRecorded)
{
    SwitchNativeSurfaceTurn turn = {};
    const SwitchNativeSurfaceCrop crop = {0, 0, 1280, 720};
    EXPECT_EQ(switch_vic_turn_of(op, turned.desc, crop, turn), nullptr);
    EXPECT_EQ(turn.transform, 7u);
    TegraVICOp other = op;
    other.transform = 3;
    EXPECT_NE(switch_vic_turn_of(other, turned.desc, crop, turn), nullptr);
    other = op;
    other.dstH = 1000;
    EXPECT_NE(switch_vic_turn_of(other, turned.desc, crop, turn), nullptr);
    other = op;
    other.srcX = 1ull << 16;
    other.srcW -= 1ull << 16;
    EXPECT_NE(switch_vic_turn_of(other, turned.desc, crop, turn), nullptr);
    other = op;
    other.srcW += 1;
    EXPECT_NE(switch_vic_turn_of(other, turned.desc, crop, turn), nullptr);
    other = op;
    other.srcH = 722ull << 16;
    EXPECT_NE(switch_vic_turn_of(other, turned.desc, crop, turn), nullptr);
    TegraVICSurfaceDesc bgra = turned.desc;
    bgra.fourcc = TEGRA_VIC_FOURCC('B', 'G', 'R', 'A');
    bgra.planes = 0;
    EXPECT_NE(switch_vic_turn_of(op, bgra, crop, turn), nullptr);
    TegraVICSurfaceDesc nv16 = turned.desc;  // Core Animation's detached-video destination on iPadOS 27
    nv16.fourcc = TEGRA_VIC_FOURCC('4', '2', '2', 'v');
    EXPECT_EQ(switch_vic_turn_of(op, nv16, crop, turn), nullptr);
    nv16.fourcc = TEGRA_VIC_FOURCC('x', '4', '2', '0');
    EXPECT_NE(switch_vic_turn_of(op, nv16, crop, turn), nullptr);
}

TEST_F(NativeSurface, ReadOnlyRowsMaterializeOnceAndReturnContinuousOwnership)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    for (unsigned index = 0; index != 2; ++index) {
        switch_gpu_backing *backing = nullptr;
        switch_gpu_cpu_lease *owned = nullptr;
        ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
        EXPECT_NE(owned, nullptr);
        EXPECT_EQ(owned->backing, &logical);
        EXPECT_EQ(transfers, 1u);
        EXPECT_EQ(seeds, 1u);
        EXPECT_EQ(native.readers, 1u);
        finishCpu(object, backing, &owned);
    }
}

TEST_F(NativeSurface, AvoidSyncRefusesMissingRowsWithoutKickingHardware)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    EXPECT_EQ(prepareCpu(object, 3, &backing, &owned), -16);
    EXPECT_EQ(transfers, 0u);
    EXPECT_EQ(backing, nullptr);
    EXPECT_EQ(owned, nullptr);
    finishCpu(object, backing, &owned);
}

TEST_F(NativeSurface, MutableCpuAccessInvalidatesRetainedNativeViewsBeforeExposingRows)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 0, &backing, &owned), 0);
    EXPECT_NE(*view.guard.generation, view.guard.expected);
    EXPECT_NE(*view.representation.generation, view.representation.expected);
    EXPECT_EQ(native.readers, 0u);
    EXPECT_EQ(transfers, 1u);
    SwitchNativeSurfaceView stale = {};
    EXPECT_EQ(switch_native_surface_acquire(&surface, &stale, false), SWITCH_GPU_BACKING_STALE);
    finishCpu(object, backing, &owned);
    switch_native_surface_release(&view);
}

TEST_F(NativeSurface, FailedMaterializationPreservesNativeAuthorityAndLayout)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView before = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &before, false), 0);
    transferError = -5;
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    EXPECT_EQ(prepareCpu(object, 0, &backing, &owned), -5);
    EXPECT_EQ(backing, nullptr);
    EXPECT_EQ(owned, nullptr);
    EXPECT_EQ(native.readers, 1u);
    EXPECT_EQ(*before.guard.generation, before.guard.expected);
    finishCpu(object, backing, &owned);
    switch_native_surface_release(&before);
}

TEST_F(NativeSurface, DescriptorRecycleStalesOldViewsAndReleasesOldDecoderLease)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView previous = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &previous, false), 0);
    picture.backing = &replacement;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_NE(*previous.guard.generation, previous.guard.expected);
    EXPECT_NE(*previous.representation.generation, previous.representation.expected);
    EXPECT_EQ(native.readers, 0u);
    EXPECT_EQ(replacement.readers, 1u);
    EXPECT_EQ(seeds, 2u);
    SwitchNativeSurfaceView next = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &next, false), 0);
    EXPECT_EQ(next.native, &replacement);
    switch_native_surface_release(&next);
    switch_native_surface_release(&previous);
}

// A replaced publication goes to the retired ring with its decoder backing given back; once no view holds it, a later
// publication reuses it (no new object per picture), and a view kept from before stays stale.
TEST_F(NativeSurface, RetiredPublicationsAreReusedOnlyOnceNoViewHoldsThem)
{
    const auto attached = [&] {
        auto *object = static_cast<SwitchNativeSurface *>(SwitchMemoryAttachment::copy(memory));
        object->release();
        return object;
    };
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurface *first = attached();
    SwitchNativeSurfaceView kept = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &kept, false), 0);
    const volatile uint64_t *keptWord = kept.guard.generation;
    const uint64_t keptExpected = kept.guard.expected;

    picture.backing = &replacement;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_EQ(first->native, nullptr);
    EXPECT_EQ(native.readers, 0u);
    picture.backing = &native;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_NE(attached(), first);

    switch_native_surface_release(&kept);
    picture.backing = &replacement;
    bool fresh = true;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture, nullptr, &fresh), 0);
    EXPECT_FALSE(fresh);
    SwitchNativeSurface *reused = attached();
    EXPECT_GT(reused->generation, 1u);
    EXPECT_EQ(reused->generation, reused->live);
    EXPECT_NE(*keptWord, keptExpected);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    EXPECT_EQ(view.native, &replacement);
    EXPECT_EQ(*view.guard.generation, view.guard.expected);
    switch_native_surface_release(&view);
}

// A client cycling its pool keeps one publication object a surface (boot 22's decode.native_export made 19 for its
// pool): the surface's own object takes the next picture when nothing but the attachment holds it, a view kept from
// its earlier picture stays stale, and that picture's decoder lease goes back.
TEST_F(NativeSurface, ASurfaceKeepsItsObjectWhileNothingElseHoldsIt)
{
    const auto attached = [&] {
        auto *held = static_cast<SwitchNativeSurface *>(SwitchMemoryAttachment::copy(memory));
        held->release();
        return held;
    };
    bool fresh = false, first = false;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture, nullptr, &fresh, &first), 0);
    EXPECT_TRUE(first);
    SwitchNativeSurface *own = attached();
    const uint64_t generation = own->generation;
    for (int round = 0; round < 3; ++round) {
        picture.backing = round % 2 ? &native : &replacement;
        fresh = first = true;
        ASSERT_EQ(switch_native_surface_publish(&surface, &picture, nullptr, &fresh, &first), 0);
        EXPECT_FALSE(fresh);
        EXPECT_FALSE(first);
        EXPECT_EQ(attached(), own);
    }
    EXPECT_GT(own->generation, generation);
    EXPECT_EQ(own->generation, own->live);
    EXPECT_EQ(native.readers, 0u);
    EXPECT_EQ(replacement.readers, 1u);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    EXPECT_EQ(view.native, &replacement);
    EXPECT_EQ(*view.guard.generation, view.guard.expected);
    switch_native_surface_release(&view);
}

// A CPU read of the surface that was waiting on its preparation reads the new picture once the object is whole again.
TEST_F(NativeSurface, ARepublicationInPlaceLeavesTheRowsToBeMadeAgain)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    finishCpu(object, backing, &owned);
    const unsigned before = transfers;
    picture.backing = &replacement;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(transfers, before + 1);
    finishCpu(object, backing, &owned);
}

TEST_F(NativeSurface, FailedReplacementRestoresPreviousAuthority)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView previous = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &previous, false), 0);
    picture.backing = &replacement;
    generationError = -16;
    EXPECT_EQ(switch_native_surface_publish(&surface, &picture), -16);
    EXPECT_EQ(*previous.guard.generation, previous.guard.expected);
    EXPECT_EQ(native.readers, 1u);
    EXPECT_EQ(replacement.readers, 0u);
    EXPECT_EQ(seeds, 1u);
    SwitchNativeSurfaceView after = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &after, false), 0);
    EXPECT_EQ(after.native, &native);
    switch_native_surface_release(&after);
    switch_native_surface_release(&previous);
}

TEST_F(NativeSurface, DifferentlyFormattedAliasMaterializesCanonicalPitchRows)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    auto *alias = new Surface(memory, 8);
    alias->desc = object->desc;
    alias->desc.fourcc = 0x42475241;
    alias->offset = 4096;
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(alias, 1, &backing, &owned), 0);
    EXPECT_EQ(convertedDesc.fourcc, object->desc.fourcc);
    EXPECT_EQ(convertedDesc.length, memory->length);
    EXPECT_EQ(backing, &logical);
    finishCpu(alias, backing, &owned);
    alias->release();
}

TEST_F(NativeSurface, AliasWithDifferentGeometryCannotSampleNativePlanes)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    auto alias = surface;
    alias.desc.width = 32;
    SwitchNativeSurfaceView view = {};
    EXPECT_EQ(switch_native_surface_acquire(&alias, &view, false), -95);
    EXPECT_EQ(view.owner, nullptr);
}

TEST_F(NativeSurface, RefusesPartialDescriptorAndUnsupportedLazyConversion)
{
    auto alias = surface;
    alias.baseOffset = 4096;
    const char *why = nullptr;
    EXPECT_EQ(switch_native_surface_publish(&alias, &picture, &why), -22);
    EXPECT_STREQ(why, "native export into a surface at a base offset");
    alias = surface;
    alias.desc.length -= PAGE_SIZE;
    EXPECT_EQ(switch_native_surface_publish(&alias, &picture, &why), -22);
    EXPECT_STREQ(why, "native export into a surface whose allocation is not its descriptor's length");
    ready = false;
    EXPECT_EQ(switch_native_surface_publish(&surface, &picture, &why), -95);
    EXPECT_STREQ(why, "native export without VIC to materialize it");
    EXPECT_EQ(seeds, 0u);
    EXPECT_EQ(native.readers, 0u);
}

// The decoder's pool surfaces: an allocation that is no whole number of pages in a descriptor IOSurface rounded up.
TEST_F(NativeSurface, PublishesIntoPageRoundedDescriptor)
{
    memory->length += 2560;
    const char *why = "unset";
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture, &why), 0) << why;
    EXPECT_EQ(seeds, 1u);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    EXPECT_EQ(view.native, &native);
    switch_native_surface_release(&view);
}

TEST_F(NativeSurface, ConcurrentCpuViewsShareOneMaterializationAndContinuousReadReservations)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    std::promise<void> conversionStarted, completeConversion, finishUsers;
    auto converted = completeConversion.get_future().share();
    auto finish = finishUsers.get_future().share();
    std::mutex usersLock;
    std::condition_variable usersChanged;
    unsigned preparedUsers = 0;
    duringTransfer = [&] {
        conversionStarted.set_value();
        converted.wait();
    };
    auto reader = [&] {
        switch_gpu_backing *backing = nullptr;
        switch_gpu_cpu_lease *owned = nullptr;
        const int result = prepareCpu(object, 1, &backing, &owned);
        if (!result) {
            {
                std::lock_guard held(backing->lock);
                if (owned->access & kWrite) {
                    --backing->writers;
                    ++backing->readers;
                    ++backing->concurrentReaders;
                    owned->access = kRead | kNoCache | kConcurrent;
                    backing->changed.notify_all();
                }
            }
            {
                std::lock_guard held(usersLock);
                ++preparedUsers;
                usersChanged.notify_all();
            }
            finish.wait();
        }
        finishCpu(object, backing, &owned);
        return result;
    };
    auto first = std::async(std::launch::async, reader);
    conversionStarted.get_future().wait();
    auto second = std::async(std::launch::async, reader);
    completeConversion.set_value();
    {
        std::unique_lock held(usersLock);
        EXPECT_TRUE(usersChanged.wait_for(held, std::chrono::seconds(5), [&] {
            return preparedUsers == 2;
        }));
    }
    finishUsers.set_value();
    EXPECT_EQ(first.get(), 0);
    EXPECT_EQ(second.get(), 0);
    EXPECT_EQ(transfers, 1u);
    EXPECT_EQ(native.readers, 1u);
    EXPECT_EQ(logical.readers, 0u);
    EXPECT_EQ(logical.writers, 0u);
}

TEST_F(NativeSurface, RetainedViewOwnsAllocationAfterDescriptorAndSurfaceDestruction)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    object->release();
    object = nullptr;
    memory->release();
    memory = nullptr;
    EXPECT_EQ(native.readers, 1u);
    EXPECT_EQ(*view.guard.generation, view.guard.expected);
    switch_native_surface_release(&view);
    EXPECT_EQ(native.readers, 0u);
}

TEST_F(NativeSurface, AcquiredViewCannotEscapeFailedPublication)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    picture.backing = &replacement;
    generationError = -16;
    std::promise<void> replacing, releaseReplacement;
    auto finish = releaseReplacement.get_future().share();
    duringGeneration = [&] {
        replacing.set_value();
        finish.wait();
    };
    auto publisher = std::async(std::launch::async, [&] {
        return switch_native_surface_publish(&surface, &picture);
    });
    replacing.get_future().wait();
    SwitchNativeSurfaceView view = {};
    auto reader = std::async(std::launch::async, [&] {
        return switch_native_surface_acquire(&surface, &view, false);
    });
    EXPECT_EQ(reader.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
    releaseReplacement.set_value();
    EXPECT_EQ(publisher.get(), -16);
    EXPECT_EQ(reader.get(), 0);
    EXPECT_EQ(view.native, &native);
    EXPECT_EQ(*view.guard.generation, view.guard.expected);
    switch_native_surface_release(&view);
}

TEST_F(NativeSurface, PitchViewCreatedBeforeNativePublicationBecomesStale)
{
    auto *stamp = SwitchMemoryAttachment::generation(memory);
    ASSERT_NE(stamp, nullptr);
    const uint64_t pitchGeneration = __atomic_load_n(stamp, __ATOMIC_ACQUIRE);
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_NE(uint64_t(__atomic_load_n(stamp, __ATOMIC_ACQUIRE)), pitchGeneration);
    const uint64_t nativeGeneration = __atomic_load_n(stamp, __ATOMIC_ACQUIRE);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(uint64_t(__atomic_load_n(stamp, __ATOMIC_ACQUIRE)), nativeGeneration);
    finishCpu(object, backing, &owned);
    ASSERT_EQ(prepareCpu(object, 0, &backing, &owned), 0);
    EXPECT_NE(uint64_t(__atomic_load_n(stamp, __ATOMIC_ACQUIRE)), nativeGeneration);
    finishCpu(object, backing, &owned);
}
}  // namespace

TEST_F(NativeSurface, GpuReadQueuesMaterializationAndKeepsOwnershipUntilPublication)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    cpuAcquisitions = gpuReservations = 0;
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareGpu(1, &backing, &owned), 0);
    ASSERT_NE(owned, nullptr);
    EXPECT_EQ(backing, &logical);
    EXPECT_EQ(logical.writers, 1u);
    EXPECT_EQ(queuedTransfers, 1u);
    EXPECT_EQ(gpuReservations, 1u);
    EXPECT_EQ(cpuAcquisitions, 0u);
    finishCpu(object, backing, &owned);
    ASSERT_EQ(prepareGpu(1, &backing, &owned), 0);
    EXPECT_EQ(logical.readers, 1u);
    EXPECT_EQ(queuedTransfers, 1u);
    EXPECT_EQ(cpuAcquisitions, 0u);
    finishCpu(object, backing, &owned);
}

TEST_F(NativeSurface, MutableGpuPreparationInvalidatesOldNativeViewsAfterQueuedConversion)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeSurfaceView view = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    cpuAcquisitions = 0;
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareGpu(0, &backing, &owned), 0);
    EXPECT_EQ(queuedTransfers, 1u);
    EXPECT_EQ(cpuAcquisitions, 0u);
    EXPECT_NE(*view.guard.generation, view.guard.expected);
    EXPECT_NE(*view.representation.generation, view.representation.expected);
    EXPECT_EQ(logical.writers, 1u);
    finishCpu(object, backing, &owned);
    switch_native_surface_release(&view);
}

TEST_F(NativeSurface, FailedGpuMaterializationPreservesNativeAuthority)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    transferError = -5;
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    EXPECT_EQ(prepareGpu(0, &backing, &owned), -5);
    EXPECT_EQ(backing, nullptr);
    EXPECT_EQ(owned, nullptr);
    finishCpu(object, backing, &owned);
    SwitchNativeSurfaceView view = {};
    EXPECT_EQ(switch_native_surface_acquire(&surface, &view, false), 0);
    switch_native_surface_release(&view);
}

TEST_F(NativeSurface, AvoidSyncGpuReadCanQueueWithoutWaitingAndCpuReadStillAcquires)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    cpuAcquisitions = 0;
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareGpu(3, &backing, &owned), 0);
    EXPECT_EQ(queuedTransfers, 1u);
    EXPECT_EQ(cpuAcquisitions, 0u);
    finishCpu(object, backing, &owned);
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(cpuAcquisitions, 1u);
    EXPECT_EQ(transfers, 1u);
    finishCpu(object, backing, &owned);
}

TEST_F(NativeSurface, ScanoutOwnsOldPhysicalFrameAfterMutablePitchDetach)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_acquire(object, &scanout), 0);
    EXPECT_EQ(scanout.view.native, &native);
    EXPECT_EQ(native.readers, 2u);
    EXPECT_EQ(logical.readers, 0u);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareGpu(0, &backing, &owned), 0);
    EXPECT_EQ(native.readers, 1u);
    EXPECT_NE(*scanout.view.guard.generation, scanout.view.guard.expected);
    finishCpu(object, backing, &owned);
    switch_native_scanout_release(&scanout);
    EXPECT_EQ(native.readers, 0u);
}

TEST_F(NativeSurface, ScanoutSnapshotRefusesConflictingLogicalWriterWithoutWaiting)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    switch_gpu_cpu_lease *writer = nullptr;
    ASSERT_EQ(switch_gpu_backing_conversion_reserve(&logical, kWrite, 1, &writer), 0);
    SwitchNativeScanout scanout = {};
    EXPECT_EQ(switch_native_scanout_acquire(object, &scanout), -16);
    EXPECT_FALSE(scanout.lease);
    EXPECT_EQ(scanout.view.native, nullptr);
    EXPECT_EQ(native.readers, 1u);
    EXPECT_EQ(switch_gpu_backing_cpu_release_owned(&writer, 0), 0);
}

TEST_F(NativeSurface, PitchScanoutQueuesOnceAndPinsTheExactVicProducer)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_pitch(object, &scanout), 0);
    EXPECT_EQ(queuedTransfers, 1u);
    EXPECT_EQ(scanout.view.native, &logical);
    EXPECT_EQ(scanout.view.producer.engine, uint32_t(SWITCH_GPU_ENGINE_VIC));
    EXPECT_EQ(scanout.view.producer.value, 22u);
    EXPECT_EQ(logical.readers, 1u);
    EXPECT_EQ(logical.writers, 0u);
    EXPECT_EQ(SwitchMemoryAttachment::cpuUsers(memory), 0u);
    switch_native_scanout_release(&scanout);
    EXPECT_EQ(logical.readers, 0u);
}

TEST_F(NativeSurface, ScanoutAcquireDoesNotWaitForAPublicationWaitingOnTheScreen)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    SwitchNativeScanout onScreen = {};
    ASSERT_EQ(switch_native_scanout_pitch(object, &onScreen), 0);
    ASSERT_EQ(logical.readers, 1u);
    picture.backing = &replacement;
    auto publisher = std::async(std::launch::async, [&] {
        return switch_native_surface_publish(&surface, &picture);
    });
    while (SwitchMemoryAttachment::enterExclusive(memory, true) == 0)
        SwitchMemoryAttachment::leaveExclusive(memory);
    SwitchNativeScanout next = {};
    auto display = std::async(std::launch::async, [&] {
        return switch_native_scanout_acquire(object, &next);
    });
    ASSERT_EQ(display.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(display.get(), -16);
    EXPECT_FALSE(next.lease);
    EXPECT_EQ(publisher.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
    switch_native_scanout_release(&onScreen);
    EXPECT_EQ(publisher.get(), 0);
    ASSERT_EQ(switch_native_scanout_acquire(object, &next), 0);
    EXPECT_EQ(next.view.native, &replacement);
    switch_native_scanout_release(&next);
}

TEST_F(NativeSurface, PitchMutationDuringSnapshotHandoffCannotChangeTheAcceptedImage)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    duringExport = [&] {
        ++logical.content;
    };
    SwitchNativeScanout scanout = {};
    EXPECT_EQ(switch_native_scanout_pitch(object, &scanout), SWITCH_GPU_BACKING_STALE);
    EXPECT_FALSE(scanout.lease);
    EXPECT_EQ(logical.readers, 0u);
    EXPECT_EQ(SwitchMemoryAttachment::cpuUsers(memory), 0u);
}

TEST_F(NativeSurface, GpuAdapterTransfersExactLeaseAndInvalidationGuards)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    const unsigned references = native.refs;
    switch_gpu_native_surface_view view = {};
    ASSERT_EQ(switch_native_surface_gpu_acquire(object, &view), 0);
    EXPECT_EQ(view.logical, &logical);
    EXPECT_EQ(view.native, &native);
    EXPECT_EQ(view.producer.value, 11u);
    EXPECT_EQ(view.layout.planes[0].height, 736u);
    EXPECT_EQ(view.crop_height, 720u);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 0, &backing, &owned), 0);
    EXPECT_NE(*view.payload.generation, view.payload.expected);
    EXPECT_NE(*view.representation.generation, view.representation.expected);
    finishCpu(object, backing, &owned);
    switch_native_surface_gpu_release(&view);
    EXPECT_EQ(view.owner, nullptr);
    EXPECT_EQ(native.refs, references - 1);
    switch_native_surface_gpu_release(&view);
}

// A pitch '420v' whose luma runs into its chroma takes no GPU view, and says which check refused it
TEST_F(NativeSurface, OverlappingPitchPlanesAreARefusedGpuView)
{
    refusals.clear();
    object->desc.planeOffset[1] = 1536 * 719;
    switch_gpu_native_surface_view view = {};
    EXPECT_EQ(switch_native_surface_gpu_acquire(object, &view), -22);
    EXPECT_EQ(view.native, nullptr);
    EXPECT_EQ(refusals, std::vector<std::string>{"native-view pitch-planes-overlap"});
}

TEST_F(NativeSurface, OrdinaryPitchGpuViewIsInvalidatedByFirstNativePublication)
{
    switch_gpu_native_surface_view view = {};
    const unsigned references = logical.refs;
    ASSERT_EQ(switch_native_surface_gpu_acquire(object, &view), 0);
    EXPECT_EQ(view.native, &logical);
    EXPECT_EQ(view.logical, &logical);
    EXPECT_EQ(logical.refs, references + 2);
    EXPECT_EQ(logical.readers, 0u);
    EXPECT_EQ(view.payload.generation, nullptr);
    EXPECT_EQ(view.layout.planes[0].layout, uint32_t(SWITCH_GPU_BACKING_PITCH));
    EXPECT_EQ(view.layout.planes[1].offset, object->desc.planeOffset[1]);
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_NE(*view.representation.generation, view.representation.expected);
    switch_native_surface_gpu_release(&view);
}

TEST_F(NativeSurface, DetachedGpuViewReturnsGuardedPitchWithoutRetainingCpuOwnership)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 0, &backing, &owned), 0);
    finishCpu(object, backing, &owned);
    switch_gpu_native_surface_view view = {};
    ASSERT_EQ(switch_native_surface_gpu_acquire(object, &view), 0);
    EXPECT_EQ(view.native, &logical);
    EXPECT_EQ(view.owner, nullptr);
    EXPECT_EQ(view.layout.planes[0].layout, uint32_t(SWITCH_GPU_BACKING_PITCH));
    EXPECT_EQ(logical.readers, 0u);
    EXPECT_EQ(logical.writers, 0u);
    EXPECT_EQ(*view.representation.generation, view.representation.expected);
    switch_native_surface_gpu_release(&view);
}

TEST_F(NativeSurface, WaitingPitchSnapshotCapturesTheCompletedCpuGenerationWithoutGpuWait)
{
    duringExport = [&] {
        ++logical.content;
        logical.producer = {};
    };
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_pitch_wait(object, &scanout), 0);
    EXPECT_EQ(scanout.allocation.content_generation, logical.content);
    EXPECT_EQ(scanout.view.producer.engine, 0u);
    EXPECT_EQ(logical.readers, 1u);
    EXPECT_EQ(SwitchMemoryAttachment::cpuUsers(memory), 0u);
    switch_native_scanout_release(&scanout);
    EXPECT_EQ(logical.readers, 0u);
}

TEST_F(NativeSurface, PublicationReservesMetadataWithoutAcquiringCpuAccessToOldGpuContent)
{
    const auto previous = logical.producer;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_EQ(gpuReservations, 1u);
    EXPECT_EQ(cpuAcquisitions, 1u);  // The export shim uses this to model its immutable native reservation.
    EXPECT_EQ(logical.producer.value, previous.value);
    EXPECT_EQ(logical.producer.engine, previous.engine);
    EXPECT_EQ(logical.writers, 0u);
    EXPECT_EQ(queuedTransfers, 0u);
    EXPECT_EQ(transfers, 0u);
}

TEST_F(NativeSurface, AdmissionReservesConversionWriteOnlyWhileNativePitchIsMissing)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    ASSERT_EQ(SwitchMemoryAttachment::enterCpu(memory, true), 0);
    logical.readers = 1;
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kRead, &logical), 0);
    logical.readers = 0;
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kRead, &logical), 1);
    EXPECT_EQ(transfers, 0u);
    SwitchMemoryAttachment::leaveCpu(memory);
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareGpu(1, &backing, &owned), 0);
    finishCpu(object, backing, &owned);
    ASSERT_EQ(SwitchMemoryAttachment::enterCpu(memory, true), 0);
    logical.readers = 1;
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kRead, &logical), 1);
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kWrite, &logical), 0);
    logical.readers = 0;
    SwitchMemoryAttachment::leaveCpu(memory);
}

TEST_F(NativeSurface, AdmissionDoesNotWaitForPreparationAndRejectsAnotherBacking)
{
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    ASSERT_EQ(SwitchMemoryAttachment::enterCpu(memory, true), 0);
    auto *payload = copy(memory);
    ASSERT_NE(payload, nullptr);
    ASSERT_EQ(beginPrepare(payload, true), 0);
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kRead, &logical), 0);
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kRead, &replacement), SWITCH_GPU_BACKING_STALE);
    endPrepare(payload);
    EXPECT_EQ(switch_native_surface_gpu_admission(object, kRead, &logical), 1);
    payload->release();
    SwitchMemoryAttachment::leaveCpu(memory);
}

TEST_F(NativeSurface, PitchScanoutCapturesAndRetainsWriterPromisesAtomically)
{
    logical.promises = {{42, 0, SWITCH_GPU_ENGINE_PROMISE, 2048}};
    SwitchNativeScanout scanout = {};
    ASSERT_EQ(switch_native_scanout_pitch(object, &scanout), 0);
    ASSERT_EQ(scanout.promiseCount, 1u);
    EXPECT_EQ(promiseTokenRefs, 1u);
    EXPECT_EQ(scanout.promises[0].engine, uint32_t(SWITCH_GPU_ENGINE_PROMISE));
    EXPECT_EQ(scanout.promises[0].queue, 2048u);
    EXPECT_EQ(scanout.promises[0].value, 42u);
    EXPECT_EQ(scanout.allocation.content_generation, logical.content + 1);
    switch_gpu_backing_token tokens[3 + SWITCH_GPU_BACKING_PROMISES] = {};
    const uint32_t count = switch_native_scanout_dependencies(scanout, tokens, 3 + SWITCH_GPU_BACKING_PROMISES);
    ASSERT_EQ(count, 2u);
    EXPECT_EQ(tokens[0].engine, logical.producer.engine);
    EXPECT_EQ(tokens[1].engine, uint32_t(SWITCH_GPU_ENGINE_PROMISE));
    EXPECT_EQ(tokens[1].value, 42u);

    logical.promises = {{43, 0, SWITCH_GPU_ENGINE_PROMISE, 2048}};
    SwitchNativeScanout replaced = {};
    ASSERT_EQ(switch_native_scanout_pitch(object, &replaced), 0);
    EXPECT_EQ(promiseTokenRefs, 2u);
    EXPECT_FALSE(switch_native_scanout_same_promises(scanout, replaced));
    switch_native_scanout_release(&replaced);
    EXPECT_EQ(promiseTokenRefs, 1u);

    logical.promises.clear();
    ++logical.content;
    SwitchNativeScanout after = {};
    ASSERT_EQ(switch_native_scanout_pitch(object, &after), 0);
    EXPECT_EQ(after.promiseCount, 0u);
    EXPECT_EQ(after.allocation.content_generation, scanout.allocation.content_generation);
    switch_native_scanout_release(&after);
    switch_native_scanout_release(&scanout);
    EXPECT_EQ(promiseTokenRefs, 0u);

    logical.promises = {{44, 0, SWITCH_GPU_ENGINE_PROMISE, 2048}};
    tokenRetainError = -19;
    EXPECT_EQ(switch_native_scanout_pitch(object, &scanout), -19);
    EXPECT_FALSE(scanout.lease);
    EXPECT_EQ(promiseTokenRefs, 0u);
}

TEST_F(NativeSurface, GpuWritableNativePublicationAllocatesOnceReusesAndRematerializesOnGpuWrite)
{
    switch_gpu_native_surface_view first = {}, second = {};
    ASSERT_EQ(switch_native_surface_gpu_acquire_write(object, &first), 0);
    EXPECT_EQ(gpuPageAllocs, 1u);
    EXPECT_NE(first.owner, nullptr);
    EXPECT_EQ(first.layout.planes[0].layout, uint32_t(SWITCH_GPU_BACKING_BLOCK_LINEAR));
    EXPECT_EQ(first.layout.planes[0].block_height_log2, 1u);
    EXPECT_EQ(first.layout.planes[0].pitch, 1280u);
    EXPECT_EQ(first.layout.planes[1].offset, 1280u * 736u);
    EXPECT_EQ(first.native->readers, 0u) << "GPU-owned native picture holds no blocking CPU read lease";

    // Second plane / recycled frame reuses the exact same BL2 allocation even once seed moved.
    surfaceUnwritten = false;
    ASSERT_EQ(switch_native_surface_gpu_acquire_write(object, &second), 0);
    EXPECT_EQ(gpuPageAllocs, 1u);
    EXPECT_EQ(second.native, first.native);
    EXPECT_EQ(second.owner, first.owner);

    // Direct NVENC acquire succeeds on the GPU-owned native picture; direct display scanout declines it.
    SwitchNativeSurfaceView nvenc = {};
    ASSERT_EQ(switch_native_surface_acquire(&surface, &nvenc, true), 0);
    EXPECT_EQ(nvenc.native, first.native);
    switch_native_surface_release(&nvenc);
    SwitchNativeScanout scanout = {};
    EXPECT_EQ(switch_native_scanout_acquire(object, &scanout), -2);

    // CPU read materializes once; a subsequent GPU write clears pitchValid so the next CPU read rematerializes.
    switch_gpu_backing *backing = nullptr;
    switch_gpu_cpu_lease *owned = nullptr;
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(transfers, 1u);
    finishCpu(object, backing, &owned);
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(transfers, 1u);
    finishCpu(object, backing, &owned);
    switch_native_surface_gpu_written(first.owner);
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(transfers, 2u);
    finishCpu(object, backing, &owned);

    // A concurrent GPU write during prepare leaves pitchValid false so the next CPU read sees the newer frame.
    switch_native_surface_gpu_written(first.owner);
    duringTransfer = [&] {
        switch_native_surface_gpu_written(first.owner);
    };
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(transfers, 3u);
    finishCpu(object, backing, &owned);
    duringTransfer = {};
    ASSERT_EQ(prepareCpu(object, 1, &backing, &owned), 0);
    EXPECT_EQ(transfers, 4u);
    finishCpu(object, backing, &owned);

    switch_native_surface_gpu_release(&second);
    switch_native_surface_gpu_release(&first);
}

TEST_F(NativeSurface, GpuWritableNativePublicationRefusesWrittenOrDecoderOwnedSurfaces)
{
    surfaceUnwritten = false;
    switch_gpu_native_surface_view view = {};
    EXPECT_EQ(switch_native_surface_gpu_acquire_write(object, &view), -2);
    EXPECT_EQ(gpuPageAllocs, 0u);

    surfaceUnwritten = true;
    ASSERT_EQ(switch_native_surface_publish(&surface, &picture), 0);
    EXPECT_EQ(switch_native_surface_gpu_acquire_write(object, &view), -2);
    EXPECT_EQ(gpuPageAllocs, 0u);
}
