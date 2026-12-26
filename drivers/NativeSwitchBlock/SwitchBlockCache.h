// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-owner unified 2Q read + write-back coalescing block cache for NativeSwitchBlock's APFS partition.
// Header-only and free of kernel types so host tests run this exact code. Caller owns synchronization, metadata
// arrays, and 4 MiB physically contiguous DMA slabs.
#ifndef SWITCH_BLOCK_CACHE_H
#define SWITCH_BLOCK_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if !defined(KERNEL) || (((defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)) && \
                         defined(SWITCH_STATS_IO) && SWITCH_STATS_IO)
#define SWITCH_BLOCK_CACHE_STATS 1
#define SWITCH_CACHE_STAT_ADD(field, delta) \
    do {                                    \
        st.field += (delta);                \
    } while (0)
#else
#define SWITCH_BLOCK_CACHE_STATS 0
#define SWITCH_CACHE_STAT_ADD(field, delta) \
    do {                                    \
    } while (0)
#endif

constexpr uint32_t kSwitchCacheSectorBytes = 512;
constexpr uint32_t kSwitchCacheBlockBytes = 4096;
constexpr uint32_t kSwitchCacheBlockSectors = kSwitchCacheBlockBytes / kSwitchCacheSectorBytes;
constexpr uint32_t kSwitchCacheSlabBytes = 4u << 20;
constexpr uint32_t kSwitchCacheSlabBlocks = kSwitchCacheSlabBytes / kSwitchCacheBlockBytes;
constexpr uint32_t kSwitchCacheSlabShift = 10;
constexpr uint32_t kSwitchCacheSlabMask = kSwitchCacheSlabBlocks - 1;
constexpr uint32_t kSwitchCacheMaxSlabs = 32;
constexpr uint32_t kSwitchCacheMinSlabs = 4;
constexpr uint32_t kSwitchCacheMaxSlots = kSwitchCacheMaxSlabs * kSwitchCacheSlabBlocks;
constexpr uint32_t kSwitchCacheHashBuckets = 65536;
constexpr uint32_t kSwitchCacheNoSlot = ~0u;
constexpr uint64_t kSwitchCacheNoBlock = ~0ULL;
constexpr uint32_t kSwitchCacheMaxPendingDiscards = 64;

enum SwitchCacheSlotState : uint8_t {
    kSlotFree = 0,
    kSlotCleanProbation = 1,
    kSlotCleanProtected = 2,
    kSlotDirty = 3,
    kSlotFlushing = 4,
    kSlotRetired = 5,
};

enum SwitchCacheSlotFlags : uint8_t {
    kSlotInHash = 1u << 0,
    // Overwritten in a strictly newer epoch (or discarded after seal): keep flushing its pre-barrier snapshot.
    kSlotSupersededCrossEpoch = 1u << 1,
    // Overwritten or discarded while kFlushing in the same unsealed epoch: free on completion, never retry.
    kSlotSupersededSameEpoch = 1u << 2,
    // Promoted to kSlotCleanProtected or flushed from dirty; eligible for Tier-2 eviction compression.
    kSlotWasProtected = 1u << 3,
};

enum SwitchCacheSlabState : uint8_t {
    kSlabEmpty = 0,
    kSlabActive = 1,
    kSlabDraining = 2,
};

enum SwitchCacheWriteResult : uint8_t {
    kWriteOk = 0,
    kWritePartialMiss = 1,
    kWriteCacheFull = 2,
    kWriteInvalid = 3,
};

struct SwitchCacheSlot {
    uint64_t blockIdx;
    uint64_t epoch;
    uint32_t hashNext;
    uint32_t lruPrev;
    uint32_t lruNext;
    uint8_t state;
    uint8_t flags;
    uint16_t reserved;
};

static_assert(sizeof(SwitchCacheSlot) == 32, "SwitchCacheSlot must stay compact (32 bytes)");

struct SwitchCacheSlab {
    uint8_t *va;
    uint64_t pa;
    void *handle;
    uint32_t dirtyCount;  // kSlotDirty + kSlotFlushing slots in this slab
    uint32_t cleanCount;  // kSlotCleanProbation + kSlotCleanProtected slots in this slab
    uint8_t state;
};

struct SwitchCacheSlabInfo {
    uint8_t *va;
    uint64_t pa;
    void *handle;
    uint32_t slabIdx;
};

struct SwitchCacheLookup {
    uint8_t *va;
    uint64_t pa;
    uint32_t slotIdx;
    bool dirty;

    bool hit() const
    {
        return va != nullptr;
    }
};

struct SwitchCacheFlushRun {
    uint64_t lba512;
    uint32_t sectorCount;
    uint32_t slotOffset;
    uint32_t blockCount;
};

struct SwitchCacheFlushBatch {
    SwitchCacheFlushRun *runs;
    uint32_t runCapacity;
    uint32_t runCount;
    uint32_t *slots;
    uint32_t slotCapacity;
    uint32_t slotCount;
    uint64_t epoch;
    bool epochComplete;
};

struct SwitchCacheDiscardResult {
    uint32_t cancelledDirty;
    uint32_t invalidatedClean;
    uint32_t deferredOlderEpoch;
};

struct SwitchBlockCacheConfig {
    uint32_t maxSlabs = kSwitchCacheMaxSlabs;
    uint32_t minSlabs = kSwitchCacheMinSlabs;
    uint32_t dirtyHighWatermarkPct = 60;
    uint32_t probationTargetPct = 25;
};

using SwitchCacheCleanEvictFn = void (*)(void *ctx, uint64_t blockIdx, const uint8_t *data);

#if SWITCH_BLOCK_CACHE_STATS
struct SwitchCacheStats {
    uint64_t readHits;
    uint64_t readMisses;
    uint64_t writeAbsorbed;
    uint64_t writeOverwriteCancelled;
    uint64_t writeSuperseded;
    uint64_t writePartialMiss;
    uint64_t writeCacheFull;
    uint64_t discardCancelledDirty;
    uint64_t discardInvalidatedClean;
    uint64_t ingestInserted;
    uint64_t ingestSkipped;
    uint64_t flushRuns;
    uint64_t flushBlocks;
    uint64_t flushFailed;
    uint64_t promotions;
    uint64_t evictions;
    uint64_t migratedDirty;
};
#endif

class SwitchBlockCache {
public:
    bool init(SwitchCacheSlot *slotTable, uint32_t *hashBuckets, uint32_t bucketCount, uint32_t *scratch,
              SwitchBlockCacheConfig config = SwitchBlockCacheConfig())
    {
        if (!slotTable || !hashBuckets || !scratch || !bucketCount || (bucketCount & (bucketCount - 1)) != 0 ||
            !config.maxSlabs || config.maxSlabs > kSwitchCacheMaxSlabs || !config.dirtyHighWatermarkPct ||
            config.dirtyHighWatermarkPct > 100 || config.probationTargetPct > 100) {
            return false;
        }
        if (!config.minSlabs)
            config.minSlabs = 1;
        if (config.minSlabs > config.maxSlabs)
            config.minSlabs = config.maxSlabs;

        cfg = config;
        slots = slotTable;
        buckets = hashBuckets;
        sortScratch = scratch;
        hashMask = bucketCount - 1;
        totalSlotCap = cfg.maxSlabs * kSwitchCacheSlabBlocks;

        for (uint32_t i = 0; i < bucketCount; ++i)
            buckets[i] = kSwitchCacheNoSlot;
        for (uint32_t i = 0; i < totalSlotCap; ++i)
            resetSlot(i, kSlotRetired);
        for (uint32_t i = 0; i < kSwitchCacheMaxSlabs; ++i)
            slabs[i] = {nullptr, 0, nullptr, 0, 0, kSlabEmpty};

        freeList = {};
        probationList = {};
        protectedList = {};
        dirtyList = {};
        activeSlabCount = 0;
        drainingSlabCount = 0;
        liveSlotCount = 0;
        dirtyCount = 0;
        flushingCount = 0;
        currentEpochDirtyCount = 0;
        currentEpochFlushingCount = 0;
        currentEpoch = 1;
        flushedEpoch = 0;
        flushBarrierEpoch = 0;
        pendingDiscardCount = 0;
#if SWITCH_BLOCK_CACHE_STATS
        st = {};
#endif
        return true;
    }

    void setCleanEvictCallback(SwitchCacheCleanEvictFn fn, void *ctx)
    {
        cleanEvictFn = fn;
        cleanEvictCtx = ctx;
    }

    int32_t addSlab(uint8_t *va, uint64_t pa, void *handle)
    {
        if (!va || !slots)
            return -1;
        for (uint32_t s = 0; s < cfg.maxSlabs; ++s) {
            if (slabs[s].state != kSlabEmpty)
                continue;
            slabs[s] = {va, pa, handle, 0, 0, kSlabActive};
            ++activeSlabCount;
            liveSlotCount += kSwitchCacheSlabBlocks;
            const uint32_t base = s << kSwitchCacheSlabShift;
            for (uint32_t i = 0; i < kSwitchCacheSlabBlocks; ++i) {
                resetSlot(base + i, kSlotFree);
                listPush(freeList, base + i, false);
            }
            return static_cast<int32_t>(s);
        }
        return -1;
    }

    uint32_t shrinkToSlabs(uint32_t targetSlabs, SwitchCacheSlabInfo *outFreed = nullptr, uint32_t maxFreed = 0)
    {
        if (targetSlabs < cfg.minSlabs)
            targetSlabs = cfg.minSlabs;

        // Pass 1 marks all tail slabs draining and strips free/clean slots before Pass 2 migrates dirty slots,
        // so a dirty slot never migrates into another shrinking slab.
        uint32_t marked[kSwitchCacheMaxSlabs];
        uint32_t markedCount = 0;
        for (uint32_t i = cfg.maxSlabs; i > 0 && activeSlabCount > targetSlabs; --i) {
            const uint32_t s = i - 1;
            if (slabs[s].state != kSlabActive)
                continue;
            beginDrainSlab(s);
            marked[markedCount++] = s;
        }
        for (uint32_t i = 0; i < markedCount; ++i)
            evacuateDirtyInSlab(marked[i]);
        return reclaimDrainedSlabs(outFreed, maxFreed);
    }

    uint32_t reclaimDrainedSlabs(SwitchCacheSlabInfo *outFreed, uint32_t maxFreed)
    {
        if (!outFreed || !maxFreed || !drainingSlabCount)
            return 0;
        uint32_t freed = 0;
        for (uint32_t s = cfg.maxSlabs; s > 0 && freed < maxFreed; --s) {
            const uint32_t idx = s - 1;
            if (slabs[idx].state != kSlabDraining || slabs[idx].dirtyCount != 0)
                continue;
            outFreed[freed++] = {slabs[idx].va, slabs[idx].pa, slabs[idx].handle, idx};
            slabs[idx] = {nullptr, 0, nullptr, 0, 0, kSlabEmpty};
            --drainingSlabCount;
        }
        return freed;
    }

    SwitchCacheLookup lookupBlock(uint64_t blockIdx, bool touchLru = true)
    {
        const uint32_t idx = hashLookup(blockIdx);
        if (idx == kSwitchCacheNoSlot) {
            SWITCH_CACHE_STAT_ADD(readMisses, 1);
            return {nullptr, 0, kSwitchCacheNoSlot, false};
        }
        if (touchLru)
            touchClean(idx);
        SWITCH_CACHE_STAT_ADD(readHits, 1);
        const bool dirty = (slots[idx].state == kSlotDirty || slots[idx].state == kSlotFlushing);
        return {slotVa(idx), slotPa(idx), idx, dirty};
    }

    bool readSectors(uint64_t lba512, uint32_t count512, uint8_t *dstBytes)
    {
        if (!count512)
            return true;
        if (!dstBytes || lba512 > ~0ULL - count512)
            return false;
        const uint64_t firstBlock = lba512 / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba512 + count512 - 1) / kSwitchCacheBlockSectors;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            if (hashLookup(b) == kSwitchCacheNoSlot) {
                SWITCH_CACHE_STAT_ADD(readMisses, 1);
                return false;
            }
        }
        size_t dstOff = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            const uint32_t idx = hashLookup(b);
            touchClean(idx);
            uint32_t byteOff = 0;
            uint32_t byteLen = 0;
            blockSlice(b, lba512, count512, &byteOff, &byteLen);
            memcpy(dstBytes + dstOff, slotVa(idx) + byteOff, byteLen);
            dstOff += byteLen;
        }
        SWITCH_CACHE_STAT_ADD(readHits, 1);
        return true;
    }

    uint32_t overlayDirtySectors(uint64_t lba512, uint32_t count512, uint8_t *dstBytes) const
    {
        if (!count512 || !dstBytes || lba512 > ~0ULL - count512 || (!dirtyCount && !flushingCount))
            return 0;
        const uint64_t firstBlock = lba512 / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba512 + count512 - 1) / kSwitchCacheBlockSectors;
        size_t dstOff = 0;
        uint32_t overlaid = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            uint32_t byteOff = 0;
            uint32_t byteLen = 0;
            blockSlice(b, lba512, count512, &byteOff, &byteLen);
            const uint32_t idx = hashLookup(b);
            if (idx != kSwitchCacheNoSlot && (slots[idx].state == kSlotDirty || slots[idx].state == kSlotFlushing)) {
                memcpy(dstBytes + dstOff, slotVa(idx) + byteOff, byteLen);
                ++overlaid;
            }
            dstOff += byteLen;
        }
        return overlaid;
    }

    template <typename FillFn> bool ingestCleanBlockWith(uint64_t blockIdx, FillFn &&fillFn)
    {
        if (blockIdx == kSwitchCacheNoBlock)
            return false;
        if (hashLookup(blockIdx) != kSwitchCacheNoSlot) {
            SWITCH_CACHE_STAT_ADD(ingestSkipped, 1);
            return false;
        }
        const uint32_t idx = allocSlot();
        if (idx == kSwitchCacheNoSlot) {
            SWITCH_CACHE_STAT_ADD(ingestSkipped, 1);
            return false;
        }
        if (!fillFn(slotVa(idx))) {
            releaseSlot(idx);
            SWITCH_CACHE_STAT_ADD(ingestSkipped, 1);
            return false;
        }
        slots[idx].blockIdx = blockIdx;
        slots[idx].epoch = 0;
        slots[idx].state = kSlotCleanProbation;
        slots[idx].flags = 0;
        hashInsert(idx);
        listPush(probationList, idx, true);
        ++slabs[idx >> kSwitchCacheSlabShift].cleanCount;
        SWITCH_CACHE_STAT_ADD(ingestInserted, 1);
        return true;
    }

    bool ingestCleanBlock(uint64_t blockIdx, const uint8_t *data)
    {
        if (!data)
            return false;
        return ingestCleanBlockWith(blockIdx, [data](uint8_t *dst) {
            memcpy(dst, data, kSwitchCacheBlockBytes);
            return true;
        });
    }

    uint32_t ingestCleanSectors(uint64_t lba512, uint32_t count512, const uint8_t *data)
    {
        if (!count512 || !data || lba512 > ~0ULL - count512)
            return 0;
        const uint64_t firstBlock = ceilBlock(lba512);
        const uint64_t endBlock = (lba512 + count512) / kSwitchCacheBlockSectors;
        uint32_t inserted = 0;
        for (uint64_t b = firstBlock; b < endBlock; ++b) {
            const uint64_t byteOff = (b * kSwitchCacheBlockSectors - lba512) * kSwitchCacheSectorBytes;
            if (ingestCleanBlock(b, data + byteOff))
                ++inserted;
        }
        return inserted;
    }

    SwitchCacheWriteResult writeSectors(uint64_t lba512, uint32_t count512, const uint8_t *srcBytes)
    {
        if (!count512 || !srcBytes || lba512 > ~0ULL - count512)
            return kWriteInvalid;
        const uint64_t firstBlock = lba512 / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba512 + count512 - 1) / kSwitchCacheBlockSectors;

        const SwitchCacheWriteResult pre = preflightWrite(firstBlock, lastBlock, lba512, count512);
        if (pre != kWriteOk)
            return pre;

        if (pendingDiscardCount)
            cancelPendingDiscards(firstBlock, lastBlock + 1);

        // Pass 1 mutates clean and same-epoch dirty slots in-place so Pass 2 allocations cannot evict a clean
        // block belonging to this write.
        commitWriteInPlace(firstBlock, lastBlock, lba512, count512, srcBytes);
        commitWriteAllocating(firstBlock, lastBlock, lba512, count512, srcBytes);
        return kWriteOk;
    }

    uint64_t sealBarrierEpoch()
    {
        if (!currentEpochDirtyCount && !currentEpochFlushingCount)
            return flushBarrierEpoch;
        flushBarrierEpoch = currentEpoch;
        ++currentEpoch;
        currentEpochDirtyCount = 0;
        currentEpochFlushingCount = 0;
        return flushBarrierEpoch;
    }

    SwitchCacheDiscardResult discardSectors(uint64_t lba512, uint32_t count512)
    {
        SwitchCacheDiscardResult res = {};
        if (!count512 || lba512 > ~0ULL - count512)
            return res;
        const uint64_t firstBlock = ceilBlock(lba512);
        const uint64_t endBlock = (lba512 + count512) / kSwitchCacheBlockSectors;
        if (endBlock <= firstBlock)
            return res;

        const uint64_t span = endBlock - firstBlock;
        if (span <= totalSlotCap) {
            for (uint64_t b = firstBlock; b < endBlock; ++b) {
                const uint32_t idx = hashLookup(b);
                if (idx != kSwitchCacheNoSlot)
                    discardSlot(idx, &res);
            }
        } else {
            for (uint32_t idx = 0; idx < totalSlotCap; ++idx) {
                if ((slots[idx].flags & kSlotInHash) && slots[idx].blockIdx >= firstBlock &&
                    slots[idx].blockIdx < endBlock) {
                    discardSlot(idx, &res);
                }
            }
        }
        recordPendingDiscard(firstBlock, span);
        return res;
    }

    bool popReadyDiscard(uint64_t *outLba512, uint32_t *outSectorCount)
    {
        if (!outLba512 || !outSectorCount || !pendingDiscardCount)
            return false;
        for (uint32_t i = 0; i < pendingDiscardCount; ++i) {
            PendingDiscard &d = pendingDiscardBuf[i];
            if (d.readyAfterEpoch > flushedEpoch || (d.readyAfterEpoch == flushedEpoch && flushingCount != 0))
                continue;
            constexpr uint64_t kMaxBlocksPerPop = 0x10000000ULL;
            const uint64_t takeBlocks = d.blockCount < kMaxBlocksPerPop ? d.blockCount : kMaxBlocksPerPop;
            *outLba512 = d.firstBlock * kSwitchCacheBlockSectors;
            *outSectorCount = static_cast<uint32_t>(takeBlocks * kSwitchCacheBlockSectors);
            d.firstBlock += takeBlocks;
            d.blockCount -= takeBlocks;
            if (!d.blockCount)
                pendingDiscardBuf[i] = pendingDiscardBuf[--pendingDiscardCount];
            return true;
        }
        return false;
    }

    uint32_t extractFlushRuns(SwitchCacheFlushBatch *batch, uint32_t maxSectors, uint32_t auSectors)
    {
        if (!batch)
            return 0;
        batch->runCount = 0;
        batch->slotCount = 0;
        batch->epoch = flushedEpoch + 1;
        batch->epochComplete = false;
        if (!batch->runs || !batch->runCapacity || !batch->slots || !batch->slotCapacity ||
            maxSectors < kSwitchCacheBlockSectors) {
            return 0;
        }

        const uint64_t targetEpoch = flushedEpoch + 1;
        uint32_t count = 0;
        for (uint32_t idx = dirtyList.head; idx != kSwitchCacheNoSlot && slots[idx].epoch == targetEpoch;
             idx = slots[idx].lruNext) {
            sortScratch[count++] = idx;
        }
        if (!count)
            return 0;

        heapSortSlots(sortScratch, count);
        emitSortedRuns(batch, count, maxSectors / kSwitchCacheBlockSectors, auSectors);
        batch->epochComplete = !hasDirtyInEpoch(targetEpoch) && (targetEpoch <= flushBarrierEpoch);
        SWITCH_CACHE_STAT_ADD(flushRuns, batch->runCount);
        SWITCH_CACHE_STAT_ADD(flushBlocks, batch->slotCount);
        return batch->runCount;
    }

    bool completeFlush(const SwitchCacheFlushBatch &batch, bool ok)
    {
        for (uint32_t i = 0; i < batch.slotCount; ++i)
            finishFlushSlot(batch.slots[i], ok);
        SWITCH_CACHE_STAT_ADD(flushFailed, (!ok && batch.slotCount) ? 1u : 0u);
        const uint64_t targetEpoch = flushedEpoch + 1;
        if (targetEpoch <= flushBarrierEpoch && flushingCount == 0 && !hasDirtyInEpoch(targetEpoch)) {
            ++flushedEpoch;
            return true;
        }
        return false;
    }

    uint8_t *slotVa(uint32_t slotIdx) const
    {
        const uint32_t s = slotIdx >> kSwitchCacheSlabShift;
        return slabs[s].va + (static_cast<size_t>(slotIdx & kSwitchCacheSlabMask) * kSwitchCacheBlockBytes);
    }

    uint64_t slotPa(uint32_t slotIdx) const
    {
        const uint32_t s = slotIdx >> kSwitchCacheSlabShift;
        return slabs[s].pa + (static_cast<uint64_t>(slotIdx & kSwitchCacheSlabMask) * kSwitchCacheBlockBytes);
    }

    uint64_t slotBlockIdx(uint32_t slotIdx) const
    {
        return slots[slotIdx].blockIdx;
    }

    uint64_t currentEpochId() const
    {
        return currentEpoch;
    }

    uint64_t flushedEpochId() const
    {
        return flushedEpoch;
    }

    uint64_t flushBarrierEpochId() const
    {
        return flushBarrierEpoch;
    }

    uint32_t activeSlabs() const
    {
        return activeSlabCount;
    }

    uint32_t liveSlots() const
    {
        return liveSlotCount;
    }

    uint32_t dirtySlots() const
    {
        return dirtyCount;
    }

    uint32_t flushingSlots() const
    {
        return flushingCount;
    }

    uint32_t probationSlots() const
    {
        return probationList.count;
    }

    uint32_t protectedSlots() const
    {
        return protectedList.count;
    }

    uint32_t freeSlots() const
    {
        return freeList.count;
    }

    bool hasDrainingSlabs() const
    {
        return drainingSlabCount != 0;
    }

    uint32_t drainingDirtySlots() const
    {
        if (!drainingSlabCount)
            return 0;
        uint32_t sum = 0;
        for (uint32_t i = 0; i < cfg.maxSlabs; ++i) {
            if (slabs[i].state == kSlabDraining)
                sum += slabs[i].dirtyCount;
        }
        return sum;
    }

    uint32_t pendingDiscards() const
    {
        return pendingDiscardCount;
    }

    bool needsFlush() const
    {
        return dirtyCount != 0 || flushedEpoch < flushBarrierEpoch;
    }

#if SWITCH_BLOCK_CACHE_STATS
    const SwitchCacheStats &stats() const
    {
        return st;
    }
#endif

    const char *check() const
    {
        if (flushedEpoch > flushBarrierEpoch || flushBarrierEpoch >= currentEpoch)
            return "epoch ordering";
        if (liveSlotCount != activeSlabCount * kSwitchCacheSlabBlocks || dirtyList.count != dirtyCount)
            return "slot or dirty count";
        if (const char *err = checkList(freeList, kSlotFree, true, false))
            return err;
        if (const char *err = checkList(probationList, kSlotCleanProbation, true, false))
            return err;
        if (const char *err = checkList(protectedList, kSlotCleanProtected, true, false))
            return err;
        if (const char *err = checkList(dirtyList, kSlotDirty, false, true))
            return err;
        if (const char *err = checkSlotsAndSlabs())
            return err;
        if (const char *err = checkHashTable())
            return err;
        if (flushedEpoch < flushBarrierEpoch && !flushingCount && !hasDirtyInEpoch(flushedEpoch + 1))
            return "empty sealed epoch";
        return nullptr;
    }

private:
    struct SwitchCacheList {
        uint32_t head = kSwitchCacheNoSlot;
        uint32_t tail = kSwitchCacheNoSlot;
        uint32_t count = 0;
    };

    struct PendingDiscard {
        uint64_t firstBlock;
        uint64_t blockCount;
        uint64_t readyAfterEpoch;
    };

    struct CheckTotals {
        uint32_t slabDirty;
        uint32_t slabClean;
        uint32_t flushSeen;
        uint32_t curDirty;
        uint32_t curFlush;
    };

    SwitchBlockCacheConfig cfg = {};
    SwitchCacheSlot *slots = nullptr;
    uint32_t *buckets = nullptr;
    uint32_t *sortScratch = nullptr;
    uint32_t hashMask = 0;
    uint32_t totalSlotCap = 0;

    SwitchCacheSlab slabs[kSwitchCacheMaxSlabs] = {};
    SwitchCacheList freeList = {};
    SwitchCacheList probationList = {};
    SwitchCacheList protectedList = {};
    SwitchCacheList dirtyList = {};

    uint32_t activeSlabCount = 0;
    uint32_t drainingSlabCount = 0;
    uint32_t liveSlotCount = 0;
    uint32_t dirtyCount = 0;
    uint32_t flushingCount = 0;
    uint32_t currentEpochDirtyCount = 0;
    uint32_t currentEpochFlushingCount = 0;

    uint64_t currentEpoch = 1;
    uint64_t flushedEpoch = 0;
    uint64_t flushBarrierEpoch = 0;

    PendingDiscard pendingDiscardBuf[kSwitchCacheMaxPendingDiscards] = {};
    uint32_t pendingDiscardCount = 0;
    SwitchCacheCleanEvictFn cleanEvictFn = nullptr;
    void *cleanEvictCtx = nullptr;

#if SWITCH_BLOCK_CACHE_STATS
    SwitchCacheStats st = {};
#endif

    static uint64_t ceilBlock(uint64_t lba512)
    {
        return (lba512 / kSwitchCacheBlockSectors) + (lba512 % kSwitchCacheBlockSectors ? 1ULL : 0ULL);
    }

    static void blockSlice(uint64_t blockIdx, uint64_t lba512, uint32_t count512, uint32_t *byteOff, uint32_t *byteLen)
    {
        const uint64_t blkStart = blockIdx * kSwitchCacheBlockSectors;
        const uint64_t offSect = lba512 > blkStart ? lba512 - blkStart : 0;
        const uint64_t availSect = kSwitchCacheBlockSectors - offSect;
        const uint64_t remSect = (lba512 + count512) - (blkStart + offSect);
        const uint64_t lenSect = remSect < availSect ? remSect : availSect;
        *byteOff = static_cast<uint32_t>(offSect * kSwitchCacheSectorBytes);
        *byteLen = static_cast<uint32_t>(lenSect * kSwitchCacheSectorBytes);
    }

    bool hasDirtyInEpoch(uint64_t epoch) const
    {
        return dirtyList.head != kSwitchCacheNoSlot && slots[dirtyList.head].epoch == epoch;
    }

    void resetSlot(uint32_t idx, uint8_t state)
    {
        slots[idx] = {kSwitchCacheNoBlock, 0, kSwitchCacheNoSlot, kSwitchCacheNoSlot, kSwitchCacheNoSlot, state, 0, 0};
    }

    uint32_t hashBucket(uint64_t blockIdx) const
    {
        uint64_t h = blockIdx * 0x9e3779b97f4a7c15ULL;
        h ^= h >> 33;
        return static_cast<uint32_t>(h) & hashMask;
    }

    uint32_t hashLookup(uint64_t blockIdx) const
    {
        for (uint32_t idx = buckets[hashBucket(blockIdx)]; idx != kSwitchCacheNoSlot; idx = slots[idx].hashNext) {
            if (slots[idx].blockIdx == blockIdx)
                return idx;
        }
        return kSwitchCacheNoSlot;
    }

    uint32_t *hashFindLink(uint32_t idx)
    {
        uint32_t *link = &buckets[hashBucket(slots[idx].blockIdx)];
        while (*link != kSwitchCacheNoSlot) {
            if (*link == idx)
                return link;
            link = &slots[*link].hashNext;
        }
        return nullptr;
    }

    void hashInsert(uint32_t idx)
    {
        const uint32_t b = hashBucket(slots[idx].blockIdx);
        slots[idx].hashNext = buckets[b];
        buckets[b] = idx;
        slots[idx].flags |= kSlotInHash;
    }

    void hashRemove(uint32_t idx)
    {
        if (!(slots[idx].flags & kSlotInHash))
            return;
        if (uint32_t *const link = hashFindLink(idx))
            *link = slots[idx].hashNext;
        slots[idx].hashNext = kSwitchCacheNoSlot;
        slots[idx].flags &= static_cast<uint8_t>(~kSlotInHash);
    }

    void hashReplace(uint32_t oldIdx, uint32_t newIdx)
    {
        if (uint32_t *const link = hashFindLink(oldIdx)) {
            slots[newIdx].hashNext = slots[oldIdx].hashNext;
            *link = newIdx;
        }
        slots[oldIdx].hashNext = kSwitchCacheNoSlot;
        slots[oldIdx].flags &= static_cast<uint8_t>(~kSlotInHash);
        slots[newIdx].flags |= kSlotInHash;
    }

    void listPush(SwitchCacheList &list, uint32_t idx, bool front)
    {
        if (front) {
            slots[idx].lruPrev = kSwitchCacheNoSlot;
            slots[idx].lruNext = list.head;
            if (list.head != kSwitchCacheNoSlot)
                slots[list.head].lruPrev = idx;
            else
                list.tail = idx;
            list.head = idx;
        } else {
            slots[idx].lruNext = kSwitchCacheNoSlot;
            slots[idx].lruPrev = list.tail;
            if (list.tail != kSwitchCacheNoSlot)
                slots[list.tail].lruNext = idx;
            else
                list.head = idx;
            list.tail = idx;
        }
        ++list.count;
    }

    void listUnlink(SwitchCacheList &list, uint32_t idx)
    {
        const uint32_t prev = slots[idx].lruPrev;
        const uint32_t next = slots[idx].lruNext;
        (prev != kSwitchCacheNoSlot ? slots[prev].lruNext : list.head) = next;
        (next != kSwitchCacheNoSlot ? slots[next].lruPrev : list.tail) = prev;
        slots[idx].lruPrev = kSwitchCacheNoSlot;
        slots[idx].lruNext = kSwitchCacheNoSlot;
        --list.count;
    }

    uint32_t listPop(SwitchCacheList &list, bool front)
    {
        const uint32_t idx = front ? list.head : list.tail;
        if (idx != kSwitchCacheNoSlot)
            listUnlink(list, idx);
        return idx;
    }

    void listReplace(SwitchCacheList &list, uint32_t oldIdx, uint32_t newIdx)
    {
        const uint32_t prev = slots[oldIdx].lruPrev;
        const uint32_t next = slots[oldIdx].lruNext;
        slots[newIdx].lruPrev = prev;
        slots[newIdx].lruNext = next;
        (prev != kSwitchCacheNoSlot ? slots[prev].lruNext : list.head) = newIdx;
        (next != kSwitchCacheNoSlot ? slots[next].lruPrev : list.tail) = newIdx;
        slots[oldIdx].lruPrev = kSwitchCacheNoSlot;
        slots[oldIdx].lruNext = kSwitchCacheNoSlot;
    }

    void unlinkClean(uint32_t idx)
    {
        listUnlink(slots[idx].state == kSlotCleanProbation ? probationList : protectedList, idx);
        --slabs[idx >> kSwitchCacheSlabShift].cleanCount;
    }

    void markSlotDirty(uint32_t idx, uint64_t blockIdx, bool insertHash)
    {
        slots[idx].blockIdx = blockIdx;
        slots[idx].epoch = currentEpoch;
        slots[idx].state = kSlotDirty;
        if (insertHash) {
            slots[idx].flags = 0;
            hashInsert(idx);
        }
        listPush(dirtyList, idx, false);
        ++slabs[idx >> kSwitchCacheSlabShift].dirtyCount;
        ++dirtyCount;
        ++currentEpochDirtyCount;
        SWITCH_CACHE_STAT_ADD(writeAbsorbed, 1);
    }

    uint32_t protectedLimit() const
    {
        const uint32_t totalDirty = dirtyCount + flushingCount;
        const uint32_t draining = drainingDirtySlots();
        const uint32_t activeDirty = totalDirty > draining ? totalDirty - draining : 0;
        const uint32_t cleanBudget = liveSlotCount > activeDirty ? liveSlotCount - activeDirty : 0;
        return (cleanBudget * (100u - cfg.probationTargetPct)) / 100u;
    }

    void enforceProtectedCap()
    {
        const uint32_t lim = protectedLimit();
        while (protectedList.count > lim && protectedList.count > 0) {
            const uint32_t demoted = listPop(protectedList, false);
            slots[demoted].state = kSlotCleanProbation;
            listPush(probationList, demoted, true);
        }
    }

    void touchClean(uint32_t idx)
    {
        if (slots[idx].state == kSlotCleanProbation) {
            listUnlink(probationList, idx);
            slots[idx].state = kSlotCleanProtected;
            slots[idx].flags |= kSlotWasProtected;
            listPush(protectedList, idx, true);
            SWITCH_CACHE_STAT_ADD(promotions, 1);
            enforceProtectedCap();
        } else if (slots[idx].state == kSlotCleanProtected && protectedList.head != idx) {
            listUnlink(protectedList, idx);
            listPush(protectedList, idx, true);
        }
    }

    uint32_t evictCleanSlot()
    {
        const bool takeProbation =
            probationList.count > 0 && (protectedList.count == 0 || protectedList.count <= protectedLimit());
        uint32_t victim = kSwitchCacheNoSlot;
        if (takeProbation) {
            victim = listPop(probationList, false);
        } else if (protectedList.count > 0) {
            victim = listPop(protectedList, false);
        } else {
            return kSwitchCacheNoSlot;
        }
        if ((slots[victim].flags & kSlotWasProtected) != 0 && cleanEvictFn &&
            slots[victim].blockIdx != kSwitchCacheNoBlock) {
            cleanEvictFn(cleanEvictCtx, slots[victim].blockIdx, slotVa(victim));
        }
        hashRemove(victim);
        --slabs[victim >> kSwitchCacheSlabShift].cleanCount;
        resetSlot(victim, kSlotFree);
        SWITCH_CACHE_STAT_ADD(evictions, 1);
        return victim;
    }

    uint32_t allocSlot()
    {
        return freeList.count > 0 ? listPop(freeList, true) : evictCleanSlot();
    }

    void releaseSlot(uint32_t idx)
    {
        if (slabs[idx >> kSwitchCacheSlabShift].state == kSlabActive) {
            resetSlot(idx, kSlotFree);
            listPush(freeList, idx, true);
        } else {
            resetSlot(idx, kSlotRetired);
        }
    }

    void beginDrainSlab(uint32_t s)
    {
        slabs[s].state = kSlabDraining;
        --activeSlabCount;
        ++drainingSlabCount;
        liveSlotCount -= kSwitchCacheSlabBlocks;
        const uint32_t base = s << kSwitchCacheSlabShift;
        for (uint32_t i = 0; i < kSwitchCacheSlabBlocks; ++i) {
            const uint32_t idx = base + i;
            const uint8_t state = slots[idx].state;
            if (state == kSlotFree) {
                listUnlink(freeList, idx);
                resetSlot(idx, kSlotRetired);
            } else if (state == kSlotCleanProbation || state == kSlotCleanProtected) {
                unlinkClean(idx);
                hashRemove(idx);
                resetSlot(idx, kSlotRetired);
            }
        }
    }

    bool migrateDirtySlot(uint32_t oldIdx)
    {
        const uint32_t newIdx = allocSlot();
        if (newIdx == kSwitchCacheNoSlot)
            return false;
        memcpy(slotVa(newIdx), slotVa(oldIdx), kSwitchCacheBlockBytes);
        slots[newIdx].blockIdx = slots[oldIdx].blockIdx;
        slots[newIdx].epoch = slots[oldIdx].epoch;
        slots[newIdx].state = kSlotDirty;
        slots[newIdx].flags = slots[oldIdx].flags & static_cast<uint8_t>(~kSlotInHash);
        if (slots[oldIdx].flags & kSlotInHash)
            hashReplace(oldIdx, newIdx);
        listReplace(dirtyList, oldIdx, newIdx);
        --slabs[oldIdx >> kSwitchCacheSlabShift].dirtyCount;
        ++slabs[newIdx >> kSwitchCacheSlabShift].dirtyCount;
        resetSlot(oldIdx, kSlotRetired);
        SWITCH_CACHE_STAT_ADD(migratedDirty, 1);
        return true;
    }

    void evacuateDirtyInSlab(uint32_t s)
    {
        if (!slabs[s].dirtyCount)
            return;
        const uint32_t base = s << kSwitchCacheSlabShift;
        for (uint32_t i = 0; i < kSwitchCacheSlabBlocks; ++i) {
            const uint32_t idx = base + i;
            if (slots[idx].state == kSlotDirty && !migrateDirtySlot(idx))
                break;
        }
    }

    SwitchCacheWriteResult preflightWrite(uint64_t firstBlock, uint64_t lastBlock, uint64_t lba512, uint32_t count512)
    {
        uint32_t newDirty = 0;
        uint32_t newSlots = 0;
        uint32_t cleanReused = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            uint32_t byteOff = 0;
            uint32_t byteLen = 0;
            blockSlice(b, lba512, count512, &byteOff, &byteLen);
            const uint32_t idx = hashLookup(b);
            if (idx == kSwitchCacheNoSlot) {
                if (byteLen != kSwitchCacheBlockBytes) {
                    SWITCH_CACHE_STAT_ADD(writePartialMiss, 1);
                    return kWritePartialMiss;
                }
                ++newDirty;
                ++newSlots;
            } else if (slots[idx].state == kSlotCleanProbation || slots[idx].state == kSlotCleanProtected) {
                ++newDirty;
                ++cleanReused;
            } else if (slots[idx].state == kSlotFlushing || slots[idx].epoch < currentEpoch) {
                ++newDirty;
                ++newSlots;
            }
        }
        const uint32_t allocatable = freeList.count + probationList.count + protectedList.count;
        const uint32_t highWater = (liveSlotCount * cfg.dirtyHighWatermarkPct) / 100u;
        const bool overWater = (newDirty > 0 && dirtyCount + flushingCount + newDirty > highWater);
        if (newSlots > allocatable - cleanReused || overWater) {
            SWITCH_CACHE_STAT_ADD(writeCacheFull, 1);
            return kWriteCacheFull;
        }
        return kWriteOk;
    }

    void commitWriteInPlace(uint64_t firstBlock, uint64_t lastBlock, uint64_t lba512, uint32_t count512,
                            const uint8_t *srcBytes)
    {
        size_t srcOff = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            uint32_t byteOff = 0;
            uint32_t byteLen = 0;
            blockSlice(b, lba512, count512, &byteOff, &byteLen);
            const uint32_t idx = hashLookup(b);
            if (idx != kSwitchCacheNoSlot) {
                const uint8_t state = slots[idx].state;
                if (state == kSlotCleanProbation || state == kSlotCleanProtected) {
                    unlinkClean(idx);
                    memcpy(slotVa(idx) + byteOff, srcBytes + srcOff, byteLen);
                    markSlotDirty(idx, b, false);
                } else if (state == kSlotDirty && slots[idx].epoch == currentEpoch) {
                    memcpy(slotVa(idx) + byteOff, srcBytes + srcOff, byteLen);
                    SWITCH_CACHE_STAT_ADD(writeAbsorbed, 1);
                    SWITCH_CACHE_STAT_ADD(writeOverwriteCancelled, 1);
                }
            }
            srcOff += byteLen;
        }
    }

    void commitWriteAllocating(uint64_t firstBlock, uint64_t lastBlock, uint64_t lba512, uint32_t count512,
                               const uint8_t *srcBytes)
    {
        size_t srcOff = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            uint32_t byteOff = 0;
            uint32_t byteLen = 0;
            blockSlice(b, lba512, count512, &byteOff, &byteLen);
            const uint32_t oldIdx = hashLookup(b);
            const bool isMiss = (oldIdx == kSwitchCacheNoSlot);
            const bool isSupersede =
                !isMiss && (slots[oldIdx].state == kSlotFlushing || slots[oldIdx].epoch < currentEpoch);
            if (!isMiss && !isSupersede) {
                srcOff += byteLen;
                continue;
            }
            const uint32_t dst = allocSlot();
            if (dst == kSwitchCacheNoSlot)
                return;
            uint8_t *const dstVa = slotVa(dst);
            if (isSupersede) {
                const uint8_t *const oldVa = slotVa(oldIdx);
                if (byteOff > 0)
                    memcpy(dstVa, oldVa, byteOff);
                if (byteOff + byteLen < kSwitchCacheBlockBytes) {
                    const uint32_t tailOff = byteOff + byteLen;
                    memcpy(dstVa + tailOff, oldVa + tailOff, kSwitchCacheBlockBytes - tailOff);
                }
                hashRemove(oldIdx);
                slots[oldIdx].flags |=
                    slots[oldIdx].epoch < currentEpoch ? kSlotSupersededCrossEpoch : kSlotSupersededSameEpoch;
                SWITCH_CACHE_STAT_ADD(writeSuperseded, 1);
            }
            memcpy(dstVa + byteOff, srcBytes + srcOff, byteLen);
            markSlotDirty(dst, b, true);
            srcOff += byteLen;
        }
    }

    void discardSlot(uint32_t idx, SwitchCacheDiscardResult *res)
    {
        const uint8_t state = slots[idx].state;
        const uint32_t s = idx >> kSwitchCacheSlabShift;
        hashRemove(idx);
        if (state == kSlotCleanProbation || state == kSlotCleanProtected) {
            unlinkClean(idx);
            releaseSlot(idx);
            ++res->invalidatedClean;
            SWITCH_CACHE_STAT_ADD(discardInvalidatedClean, 1);
            return;
        }
        if (state == kSlotDirty && slots[idx].epoch == currentEpoch) {
            listUnlink(dirtyList, idx);
            --slabs[s].dirtyCount;
            --dirtyCount;
            --currentEpochDirtyCount;
            releaseSlot(idx);
            ++res->cancelledDirty;
            SWITCH_CACHE_STAT_ADD(discardCancelledDirty, 1);
            return;
        }
        if (state == kSlotFlushing && slots[idx].epoch == currentEpoch) {
            slots[idx].flags |= kSlotSupersededSameEpoch;
            ++res->cancelledDirty;
            SWITCH_CACHE_STAT_ADD(discardCancelledDirty, 1);
            return;
        }
        slots[idx].flags |= kSlotSupersededCrossEpoch;
        ++res->deferredOlderEpoch;
    }

    void recordPendingDiscard(uint64_t firstBlock, uint64_t blockCount)
    {
        const uint64_t readyAfter = flushBarrierEpoch;
        if (pendingDiscardCount > 0) {
            PendingDiscard &last = pendingDiscardBuf[pendingDiscardCount - 1];
            if (last.readyAfterEpoch == readyAfter && last.firstBlock + last.blockCount == firstBlock) {
                last.blockCount += blockCount;
                return;
            }
        }
        if (pendingDiscardCount < kSwitchCacheMaxPendingDiscards)
            pendingDiscardBuf[pendingDiscardCount++] = {firstBlock, blockCount, readyAfter};
    }

    void cancelPendingDiscards(uint64_t wFirst, uint64_t wEnd)
    {
        for (uint32_t i = 0; i < pendingDiscardCount;) {
            PendingDiscard &d = pendingDiscardBuf[i];
            const uint64_t dFirst = d.firstBlock;
            const uint64_t dEnd = dFirst + d.blockCount;
            if (wEnd <= dFirst || wFirst >= dEnd) {
                ++i;
                continue;
            }
            if (wFirst <= dFirst && wEnd >= dEnd) {
                pendingDiscardBuf[i] = pendingDiscardBuf[--pendingDiscardCount];
                continue;
            }
            if (wFirst <= dFirst) {
                d.firstBlock = wEnd;
                d.blockCount = dEnd - wEnd;
            } else if (wEnd >= dEnd) {
                d.blockCount = wFirst - dFirst;
            } else {
                d.blockCount = wFirst - dFirst;
                if (pendingDiscardCount < kSwitchCacheMaxPendingDiscards)
                    pendingDiscardBuf[pendingDiscardCount++] = {wEnd, dEnd - wEnd, d.readyAfterEpoch};
            }
            ++i;
        }
    }

    void siftDown(uint32_t *arr, uint32_t start, uint32_t end) const
    {
        uint32_t root = start;
        while (root * 2 + 1 < end) {
            uint32_t child = root * 2 + 1;
            if (child + 1 < end && slots[arr[child]].blockIdx < slots[arr[child + 1]].blockIdx)
                ++child;
            if (slots[arr[root]].blockIdx >= slots[arr[child]].blockIdx)
                return;
            const uint32_t tmp = arr[root];
            arr[root] = arr[child];
            arr[child] = tmp;
            root = child;
        }
    }

    void heapSortSlots(uint32_t *arr, uint32_t count) const
    {
        if (count < 2)
            return;
        for (uint32_t i = count / 2; i > 0; --i)
            siftDown(arr, i - 1, count);
        for (uint32_t end = count - 1; end > 0; --end) {
            const uint32_t tmp = arr[0];
            arr[0] = arr[end];
            arr[end] = tmp;
            siftDown(arr, 0, end);
        }
    }

    void emitSortedRuns(SwitchCacheFlushBatch *batch, uint32_t count, uint32_t maxBlocksPerRun, uint32_t auSectors)
    {
        uint32_t pos = 0;
        while (pos < count && batch->runCount < batch->runCapacity && batch->slotCount < batch->slotCapacity) {
            const uint64_t startBlock = slots[sortScratch[pos]].blockIdx;
            const uint64_t startAu = auSectors ? (startBlock * kSwitchCacheBlockSectors) / auSectors : 0;
            const uint32_t runSlotOff = batch->slotCount;
            uint32_t runBlocks = 0;
            uint64_t expectedBlock = startBlock;

            while (pos < count && runBlocks < maxBlocksPerRun && batch->slotCount < batch->slotCapacity) {
                const uint32_t idx = sortScratch[pos];
                const uint64_t b = slots[idx].blockIdx;
                if (b != expectedBlock)
                    break;
                if (runBlocks > 0 && auSectors && ((b * kSwitchCacheBlockSectors) / auSectors) != startAu)
                    break;
                listUnlink(dirtyList, idx);
                slots[idx].state = kSlotFlushing;
                --dirtyCount;
                ++flushingCount;
                if (slots[idx].epoch == currentEpoch) {
                    --currentEpochDirtyCount;
                    ++currentEpochFlushingCount;
                }
                batch->slots[batch->slotCount++] = idx;
                ++runBlocks;
                ++expectedBlock;
                ++pos;
            }
            batch->runs[batch->runCount++] = {startBlock * kSwitchCacheBlockSectors,
                                              runBlocks * kSwitchCacheBlockSectors, runSlotOff, runBlocks};
        }
    }

    void finishFlushSlot(uint32_t idx, bool ok)
    {
        if (idx >= totalSlotCap || slots[idx].state != kSlotFlushing)
            return;
        --flushingCount;
        if (slots[idx].epoch == currentEpoch)
            --currentEpochFlushingCount;
        const uint32_t s = idx >> kSwitchCacheSlabShift;
        const bool draining = (slabs[s].state == kSlabDraining);
        const bool supersededSame = (slots[idx].flags & kSlotSupersededSameEpoch) != 0;
        const bool supersededCross = (slots[idx].flags & kSlotSupersededCrossEpoch) != 0;

        if (ok) {
            --slabs[s].dirtyCount;
            if (supersededSame || supersededCross) {
                releaseSlot(idx);
            } else if (draining) {
                hashRemove(idx);
                resetSlot(idx, kSlotRetired);
            } else {
                slots[idx].epoch = 0;
                slots[idx].state = kSlotCleanProtected;
                slots[idx].flags |= kSlotWasProtected;
                ++slabs[s].cleanCount;
                listPush(protectedList, idx, true);
                enforceProtectedCap();
            }
            return;
        }
        if (supersededSame) {
            --slabs[s].dirtyCount;
            releaseSlot(idx);
            return;
        }
        slots[idx].state = kSlotDirty;
        listPush(dirtyList, idx, true);
        ++dirtyCount;
        if (slots[idx].epoch == currentEpoch)
            ++currentEpochDirtyCount;
        if (draining)
            migrateDirtySlot(idx);
    }

    const char *checkList(const SwitchCacheList &list, uint8_t expectedState, bool requireActive,
                          bool checkEpochOrder) const
    {
        uint32_t seen = 0;
        uint32_t prev = kSwitchCacheNoSlot;
        uint64_t prevEpoch = 0;
        for (uint32_t idx = list.head; idx != kSwitchCacheNoSlot; prev = idx, idx = slots[idx].lruNext) {
            if (++seen > totalSlotCap || idx >= totalSlotCap)
                return "list loop or bounds";
            const SwitchCacheSlot &slot = slots[idx];
            if (slot.lruPrev != prev || slot.state != expectedState)
                return "list link or state";
            if (requireActive && slabs[idx >> kSwitchCacheSlabShift].state != kSlabActive)
                return "list slot not in active slab";
            if (checkEpochOrder) {
                if (slot.epoch <= flushedEpoch || slot.epoch > currentEpoch || slot.epoch < prevEpoch)
                    return "dirty list epoch order";
                prevEpoch = slot.epoch;
            }
        }
        return (seen == list.count && prev == list.tail) ? nullptr : "list tail or count";
    }

    const char *checkDirtyOrFlushingSlot(uint32_t idx, CheckTotals *totals) const
    {
        const SwitchCacheSlot &slot = slots[idx];
        ++totals->slabDirty;
        if (slot.state == kSlotFlushing) {
            ++totals->flushSeen;
            if (slot.epoch != flushedEpoch + 1)
                return "flushing slot wrong epoch";
            if (slot.epoch == currentEpoch)
                ++totals->curFlush;
        } else {
            if (slot.flags & kSlotSupersededSameEpoch)
                return "dirty slot same-epoch superseded";
            if (slot.epoch == currentEpoch)
                ++totals->curDirty;
        }
        const bool sup = (slot.flags & (kSlotSupersededCrossEpoch | kSlotSupersededSameEpoch)) != 0;
        if (sup && (slot.flags & kSlotInHash))
            return "superseded slot hashed";
        if (!sup && (!(slot.flags & kSlotInHash) || hashLookup(slot.blockIdx) != idx))
            return "active dirty slot missing from hash";
        return nullptr;
    }

    const char *checkOneSlot(uint32_t idx, CheckTotals *totals) const
    {
        const SwitchCacheSlot &slot = slots[idx];
        if (slot.state == kSlotDirty || slot.state == kSlotFlushing)
            return checkDirtyOrFlushingSlot(idx, totals);
        if (slot.state == kSlotCleanProbation || slot.state == kSlotCleanProtected) {
            ++totals->slabClean;
            if (!(slot.flags & kSlotInHash) || hashLookup(slot.blockIdx) != idx)
                return "clean slot missing from hash";
            return nullptr;
        }
        return (slot.flags & kSlotInHash) ? "free or retired slot hashed" : nullptr;
    }

    const char *checkSlotsAndSlabs() const
    {
        CheckTotals totals = {};
        uint32_t activeFound = 0;
        uint32_t drainFound = 0;
        for (uint32_t s = 0; s < cfg.maxSlabs; ++s) {
            if (slabs[s].state == kSlabActive)
                ++activeFound;
            else if (slabs[s].state == kSlabDraining)
                ++drainFound;
            totals.slabDirty = 0;
            totals.slabClean = 0;
            const uint32_t base = s << kSwitchCacheSlabShift;
            for (uint32_t i = 0; i < kSwitchCacheSlabBlocks; ++i) {
                if (const char *err = checkOneSlot(base + i, &totals))
                    return err;
            }
            if (totals.slabDirty != slabs[s].dirtyCount || totals.slabClean != slabs[s].cleanCount)
                return "slab slot counts";
            if (slabs[s].state != kSlabActive && totals.slabClean != 0)
                return "non-active slab holds clean";
        }
        if (activeFound != activeSlabCount || drainFound != drainingSlabCount)
            return "slab state counts";
        if (totals.flushSeen != flushingCount || totals.curDirty != currentEpochDirtyCount ||
            totals.curFlush != currentEpochFlushingCount) {
            return "epoch or flushing counts";
        }
        return nullptr;
    }

    const char *checkHashTable() const
    {
        uint32_t hashedInTable = 0;
        for (uint32_t b = 0; b <= hashMask; ++b) {
            for (uint32_t idx = buckets[b]; idx != kSwitchCacheNoSlot; idx = slots[idx].hashNext) {
                if (++hashedInTable > totalSlotCap || idx >= totalSlotCap)
                    return "hash loop or bounds";
                if (!(slots[idx].flags & kSlotInHash) || hashBucket(slots[idx].blockIdx) != b)
                    return "hash bucket mismatch";
                if (hashLookup(slots[idx].blockIdx) != idx)
                    return "duplicate blockIdx in hash";
            }
        }
        uint32_t hashedFlags = 0;
        for (uint32_t i = 0; i < totalSlotCap; ++i)
            hashedFlags += static_cast<uint32_t>((slots[i].flags & kSlotInHash) != 0);
        return hashedFlags == hashedInTable ? nullptr : "hash flag count";
    }
};

#undef SWITCH_CACHE_STAT_ADD

#endif
