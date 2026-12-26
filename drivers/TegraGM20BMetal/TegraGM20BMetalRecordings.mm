// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#include "made_ahead.h"
#include "recent_peak.h"
#include "take_pool.h"

struct SwitchMetalRecording {
    SwitchMetalCommandPlan plan;
    gm20b::GrowList<SwitchMetalPass> passes;
    std::vector<SwitchMetalSegment> segs;
    SwitchMetalBytes bytes;
    std::deque<gm20b::RetirementWrites> retirements;
    gm20b::GrowList<uint8_t> shadow;
    gm20b::GrowList<uint64_t> extra;
    std::vector<id> owners;
    std::vector<uint32_t> ownerStamps;
    uint32_t ownerEpoch = 1;
    gm20b::PointerMap<bool> ownerKeys;
    SwitchMetalRenderSlots renderSlots;
    std::vector<MTLCommandBufferHandler> scheduledHandlers;
    std::vector<MTLCommandBufferHandler> completedHandlers;
    size_t kept = 0;
};

static constexpr size_t kKeptTotal = 16 << 20, kClientKeptTotal = 4 << 20, kKeptIdle = 4;
static constexpr uint32_t kKeptMost = 64;
static gm20b::TakePool<SwitchMetalRecording, kKeptMost> &gRecordings =
    *new gm20b::TakePool<SwitchMetalRecording, kKeptMost>;
static std::atomic<size_t> gRecordingBytes{0};

static bool recordingRenderServer()
{
    return gRM && gRM->raw && gRM->raw->role() == gm20b::Device::Role::RenderServer;
}

static void swapRecording(SwitchMetalCommandBuffer *b, SwitchMetalRecording &r)
{
    b->_plan.swapClean(r.plan);
    b->_passes.swap(r.passes);
    b->_segs.swap(r.segs);
    b->_bytes.chunks.swap(r.bytes.chunks);
    std::swap(b->_bytes.at, r.bytes.at);
    std::swap(b->_bytes.used, r.bytes.used);
    std::swap(b->_bytes.curCpu, r.bytes.curCpu);
    std::swap(b->_bytes.curLen, r.bytes.curLen);
    std::swap(b->_bytes.curOk, r.bytes.curOk);
    b->_retirements.swap(r.retirements);
    b->_shadow.swap(r.shadow);
    b->_extra.swap(r.extra);
    b->_owners.swap(r.owners);
    b->_ownerStamps.swap(r.ownerStamps);
    std::swap(b->_ownerEpoch, r.ownerEpoch);
    b->_ownerKeys.swap(r.ownerKeys);
    b->_renderSlots.swapClean(r.renderSlots);
    b->_scheduledHandlers.swap(r.scheduledHandlers);
    b->_completedHandlers.swap(r.completedHandlers);
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
static std::atomic<uint64_t> gRecordingMisses{0}, gRecordingDropsLarge{0}, gRecordingDropsTotal{0},
    gRecordingDropsSlots{0};
#define SWITCH_METAL_RECORDING_COUNT(counter) (counter).fetch_add(1, std::memory_order_relaxed)

SwitchMetalRecordingCounts gm20bRecordingCounts()
{
    return {gRecordingMisses.load(std::memory_order_relaxed), gRecordingDropsLarge.load(std::memory_order_relaxed),
            gRecordingDropsTotal.load(std::memory_order_relaxed), gRecordingDropsSlots.load(std::memory_order_relaxed)};
}
#else
#define SWITCH_METAL_RECORDING_COUNT(counter)
#endif

void gm20bTakeRecording(SwitchMetalCommandBuffer *b)
{
    uint32_t node;
    SwitchMetalRecording *r = gRecordings.take(node);
    if (!r) {
        SWITCH_METAL_RECORDING_COUNT(gRecordingMisses);
        b->_owners.reserve(256);
        b->_ownerEpoch = 1;
        b->_plan.setSlotLookup(gm20bPlanSlotOf);
        return;
    }
    swapRecording(b, *r);
    if (!b->_ownerEpoch)
        b->_ownerEpoch = 1;
    b->_plan.setSlotLookup(gm20bPlanSlotOf);
    gRecordingBytes.fetch_sub(r->kept, std::memory_order_relaxed);
    r->kept = 0;
    gRecordings.giveBack(node);
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
// facadecost's: setBytes chunks made for a command buffer the pool had none for, and made ahead, and the bytes of every
// setBytes chunk alive (kept, in a recording or in flight)
static std::atomic<uint64_t> gChunkMisses{0}, gChunksMadeAhead{0}, gChunkBytesLive{0};
#define SWITCH_METAL_CHUNK_COUNT(counter, value) counter.fetch_add(uint64_t(value), std::memory_order_relaxed)
#else
#define SWITCH_METAL_CHUNK_COUNT(counter, value)
#endif

// setBytes chunks are made in whole steps of kRMBytesChunk, up to kChunkMost, and kept by how many steps they hold
static constexpr uint64_t kChunkMost = 1 << 20;
static constexpr uint32_t kChunkClasses = uint32_t(kChunkMost / kRMBytesChunk);

static uint64_t wholeChunkSteps(uint64_t bytes)
{
    return (bytes + kRMBytesChunk - 1) / kRMBytesChunk * kRMBytesChunk;
}

// Every chunk kept in class c holds at least c + 1 steps
static uint32_t chunkClass(uint64_t length)
{
    return uint32_t(std::min<uint64_t>(length, kChunkMost) / kRMBytesChunk - 1);
}

static void dropBytes(SwitchMetalBytes &s)
{
    for (gm20b::Buffer &k : s.chunks)
        if (k.va) {
            SWITCH_METAL_CHUNK_COUNT(gChunkBytesLive, -k.length);
            gRM->raw->destroyBuffer(k);
        } else
            free(k.cpu);
    s = {};
}

// A recording that outgrew its first chunk keeps one chunk of their total: the next command buffer of its shape names one
// chunk to its job, not one for each 64 KB of its setBytes. Not past kChunkMost, which the pool would not keep.
static void coalesceBytes(SwitchMetalBytes &s)
{
    if (s.chunks.size() < 2)
        return;
    uint64_t length = 0;
    for (const gm20b::Buffer &k : s.chunks) {
        if (!k.va)
            return;
        length += k.length;
    }
    length = wholeChunkSteps(length);
    if (length > kChunkMost)
        return;
    gm20b::Buffer one;
    if (!gRM->raw->createControlBuffer(length, one))
        return;
    SWITCH_METAL_CHUNK_COUNT(gChunkBytesLive, one.length);
    dropBytes(s);
    s.chunks.push_back(one);
}

// Finished command buffers' setBytes chunks for the next to fill, given back at completion rather than with the recording
// at dealloc: command buffers an app keeps after they complete hold none of the GPU pool's control memory. As many are kept
// as were in flight at once, up to kChunksKept and kChunkBytesKept bytes, each up to kChunkMost (a command buffer of more
// setBytes frees its own, as its recording); gRawRelease gives back all but kChunksIdle.
static constexpr uint32_t kChunksKept = 64, kChunksIdle = 4;
static constexpr uint64_t kChunkBytesKept = 16 << 20, kClientChunkBytesKept = 8 << 20;
static gm20b::TakePool<gm20b::Buffer, kChunksKept, kChunkClasses> &gBytesChunks =
    *new gm20b::TakePool<gm20b::Buffer, kChunksKept, kChunkClasses>;
static std::atomic<uint64_t> gBytesChunkBytes{0};

static std::atomic<bool> gBytesGrowing{false};
// The pool's releases (releaseRecordings), and how many chunks the last one left
static gm20b::ReleaseEpoch gBytesReleases;
static std::atomic<uint32_t> gBytesKeptByRelease{0};

// The most setBytes a recent command buffer used, in whole steps up to kChunkMost: what every chunk is made at and what a
// take asks the pool for, so no command buffer of a shape seen lately outgrows its chunk and has two coalesced on the
// completion thread. Two seconds of a client's frames.
static gm20b::RecentPeak<120> &gBytesNeed = *new gm20b::RecentPeak<120>(kRMBytesChunk);

static void keepBytesChunk(const gm20b::Buffer &chunk)
{
    uint32_t node;
    const uint64_t maxBytes = recordingRenderServer() ? kChunkBytesKept : kClientChunkBytesKept;
    const bool keeps = chunk.va && chunk.length >= kRMBytesChunk && chunk.length <= kChunkMost;
    const bool fits =
        keeps && gBytesChunkBytes.fetch_add(chunk.length, std::memory_order_relaxed) + chunk.length <= maxBytes;
    gm20b::Buffer *slot = fits ? gBytesChunks.room(node) : nullptr;
    if (!slot) {
        if (keeps)
            gBytesChunkBytes.fetch_sub(chunk.length, std::memory_order_relaxed);
        SwitchMetalBytes one;
        one.chunks.push_back(chunk);
        dropBytes(one);
        return;
    }
    *slot = chunk;
    gBytesChunks.keep(node, chunkClass(chunk.length));
}

// Down to `keep` chunks, `most` of them at most, the smallest first: they are the ones the need has outgrown
static void drainBytesChunksTo(uint32_t keep, uint32_t most = UINT32_MAX)
{
    uint32_t size = 0;
    for (uint32_t taken = 0; taken < most && gBytesChunks.kept() > keep && size < kChunkClasses; taken++) {
        uint32_t node;
        gm20b::Buffer *kept = nullptr;
        while (size < kChunkClasses && !(kept = gBytesChunks.take(node, size)))
            size++;
        if (!kept)
            break;
        gBytesChunkBytes.fetch_sub(kept->length, std::memory_order_relaxed);
        SwitchMetalBytes one;
        one.chunks.push_back(*kept);
        dropBytes(one);
        *kept = {};
        gBytesChunks.giveBack(node);
    }
}

#if SWITCH_METAL_DIAGNOSTICS
std::atomic<void (*)(SwitchMetalGrowStage)> gm20bBytesGrowProbe{nullptr};

static void growProbe(SwitchMetalGrowStage stage)
{
    if (const auto probe = gm20bBytesGrowProbe.load(std::memory_order_acquire))
        probe(stage);
}
#else
static void growProbe(SwitchMetalGrowStage)
{}
#endif

static void growBytesChunks(void *context)
{
    const gm20b::ReleaseEpoch::Stamp asked = uintptr_t(context);
    growProbe(SwitchMetalGrowStage::Begins);
    gm20b::Buffer chunk;
    if (!gBytesReleases.outlived(asked) && gRM->raw->createControlBuffer(gBytesNeed.current(), chunk)) {
        SWITCH_METAL_CHUNK_COUNT(gChunksMadeAhead, 1);
        SWITCH_METAL_CHUNK_COUNT(gChunkBytesLive, chunk.length);
        growProbe(SwitchMetalGrowStage::Made);
        gBytesReleases.handOver(
            asked,
            [&] {
                keepBytesChunk(chunk);
            },
            [] {
                // one chunk, as many as it made, and never below what the release kept (a pool takes any chunk)
                drainBytesChunksTo(gBytesKeptByRelease.load(std::memory_order_relaxed), 1);
            });
    }
    gBytesGrowing.store(false, std::memory_order_release);
    growProbe(SwitchMetalGrowStage::Ends);
}

static bool bytesChunkHolds(uint64_t need)
{
    for (uint32_t size = chunkClass(need); size < kChunkClasses; size++)
        if (gBytesChunks.kept(size))
            return true;
    return false;
}

// The pool is grown by a chunk of the need, on the utility queue, when a completion that gave chunks back leaves it at its
// last chunk or none, or with none that holds the need: the completion side decides, so a recording thread only ever
// takes a chunk (or, finding none, makes its own: a miss). The grow sizes its chunk when it runs, but a busy device can
// hold it for frames between that and its chunk's publish, so what it made may no longer hold the need; that chunk
// still counts towards the last one, or each grow behind a moving need would ask for another at once. Nothing orders the
// grow against a release; the pool's release epoch gives back what it makes after one.
static void growBytesChunksAhead()
{
    if ((gBytesChunks.kept() <= 1 || !bytesChunkHolds(gBytesNeed.current())) &&
        !gBytesGrowing.exchange(true, std::memory_order_acq_rel))
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
                         reinterpret_cast<void *>(uintptr_t(gBytesReleases.asked())), growBytesChunks);
}

void gm20bBytesDone(SwitchMetalCommandBuffer *cb)
{
    SwitchMetalBytes &s = cb->_bytes;
    const bool gaveBack = !s.chunks.empty();
    if (gaveBack) {
        uint64_t used = s.used;
        for (size_t i = 0; i < s.at && i < s.chunks.size(); i++)
            used += s.chunks.own(i).length;
        gBytesNeed.note(std::min(wholeChunkSteps(used), kChunkMost));
    }
    coalesceBytes(s);
    for (const gm20b::Buffer &k : s.chunks)
        keepBytesChunk(k);
    s.chunks.clear();  // its capacity goes on with the recording to the next command buffer
    s.at = 0;
    s.used = 0;
    s.resetCursor();
    if (gaveBack)
        growBytesChunksAhead();
}

// The smallest kept chunk that holds `length` and the need, else one made at that size (a miss)
bool gm20bTakeBytesChunk(uint64_t length, gm20b::Buffer &chunk)
{
    const uint64_t wanted = wholeChunkSteps(std::max(length, gBytesNeed.current()));
    for (uint32_t size = chunkClass(wanted); wanted <= kChunkMost && size < kChunkClasses; size++) {
        uint32_t node;
        if (gm20b::Buffer *kept = gBytesChunks.take(node, size)) {
            chunk = *kept;
            *kept = {};
            gBytesChunks.giveBack(node);
            gBytesChunkBytes.fetch_sub(chunk.length, std::memory_order_relaxed);
            return true;
        }
    }
    if (!gRM->raw->createControlBuffer(wanted, chunk))
        return false;
    SWITCH_METAL_CHUNK_COUNT(gChunkMisses, 1);
    SWITCH_METAL_CHUNK_COUNT(gChunkBytesLive, chunk.length);
    return true;
}

void gm20bRecordingDone(SwitchMetalCommandBuffer *b)
{
    if (b->_recordingReturned)
        return;
    b->_recordingReturned = true;
    b->_recycledRenderEncoder = nil;
    b->_recycledComputeEncoder = nil;
    constexpr size_t kMaxKeptStampSlots = 2048;
    b->_plan.trimStampStorage(kMaxKeptStampSlots);
    if (b->_ownerStamps.capacity() > kMaxKeptStampSlots) {
        std::vector<uint32_t>().swap(b->_ownerStamps);
        b->_ownerEpoch = 1;
    }
    constexpr size_t kKeptBytes = 1 << 20;  // (a command buffer of a few megabytes of setBytes: its own, freed)
    uint64_t bytes = 0;
    for (const gm20b::Buffer &k : b->_bytes.chunks)
        bytes += k.va ? k.length : kKeptBytes;  // (heap chunks are not kept)
    bytes += b->_plan.storageBytes() + b->_segs.capacity() * sizeof(SwitchMetalSegment) + b->_extra.capacity() * 8 +
             b->_shadow.capacity() + b->_ownerStamps.capacity() * sizeof(uint32_t);
    if (bytes > kKeptBytes) {
        SWITCH_METAL_RECORDING_COUNT(gRecordingDropsLarge);
        b->_plan.clear();
        SwitchMetalRecording dropped;
        swapRecording(b, dropped);
        dropBytes(dropped.bytes);
        return;
    }
    uint32_t node;
    const size_t maxTotal = recordingRenderServer() ? kKeptTotal : kClientKeptTotal;
    const bool fits = gRecordingBytes.fetch_add(bytes, std::memory_order_relaxed) + bytes <= maxTotal;
    SwitchMetalRecording *r = fits ? gRecordings.room(node) : nullptr;
    if (!r) {
        SWITCH_METAL_RECORDING_COUNT(*(fits ? &gRecordingDropsSlots : &gRecordingDropsTotal));
        gRecordingBytes.fetch_sub(bytes, std::memory_order_relaxed);
        b->_plan.clear();
        SwitchMetalRecording dropped;
        swapRecording(b, dropped);
        dropBytes(dropped.bytes);
        return;
    }
    b->_plan.clear();
    b->_renderSlots.reset();
    swapRecording(b, *r);
    r->kept = bytes;
    r->passes.clear();
    r->segs.clear();
    r->bytes.at = 0;
    r->bytes.used = 0;
    r->shadow.clear();
    r->extra.clear();
    r->owners.clear();
    if (!++r->ownerEpoch) {
        std::fill(r->ownerStamps.begin(), r->ownerStamps.end(), 0u);
        r->ownerEpoch = 1;
    }
    r->ownerKeys.clear();
    r->scheduledHandlers.clear();
    r->completedHandlers.clear();
    coalesceBytes(r->bytes);
    gRecordings.keep(node);
}

void releaseRecordings(bool dropAll)
{
    const uint32_t keepChunks = dropAll ? 0u : kChunksIdle;
    const uint32_t keepRecordings = dropAll ? 0u : kKeptIdle;
    gBytesKeptByRelease.store(keepChunks, std::memory_order_relaxed);
    gBytesReleases.releasing();
    drainBytesChunksTo(keepChunks);
    if (dropAll)
        gBytesNeed.reset();
    while (gRecordings.kept() > keepRecordings) {
        uint32_t node;
        SwitchMetalRecording *r = gRecordings.take(node);
        if (!r)
            break;
        gRecordingBytes.fetch_sub(r->kept, std::memory_order_relaxed);
        dropBytes(r->bytes);
        *r = SwitchMetalRecording();
        gRecordings.giveBack(node);
    }
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
@interface SwitchMetalCommandBuffer (Recordings)
@end
@implementation SwitchMetalCommandBuffer (Recordings)

// facadecost's: the setBytes chunks' misses and those made ahead since the process began, their live bytes now, and the
// chunks the pool keeps now
+ (NSDictionary<NSString *, NSNumber *> *)switchMetalBytesChunkStats
{
    return @{
        @"misses" : @(gChunkMisses.load(std::memory_order_relaxed)),
        @"made_ahead" : @(gChunksMadeAhead.load(std::memory_order_relaxed)),
        @"live_bytes" : @(gChunkBytesLive.load(std::memory_order_relaxed)),
        @"kept" : @(gBytesChunks.kept()),
    };
}

@end
#endif
