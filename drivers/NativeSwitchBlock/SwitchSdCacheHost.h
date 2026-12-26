// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel host wrapper for SwitchBlockCache: owns the 4 MiB DMA-ready slab pool, IOLock, direct-write coherence table,
// synchronous epoch waiters, VM-pressure shrink, and lock-free worker wake summaries.
#ifndef SWITCH_SD_CACHE_HOST_H
#define SWITCH_SD_CACHE_HOST_H

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include <string.h>
#include "../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "SwitchBlockCache.h"
#include "SwitchSdFlushPolicy.h"
#include "SwitchWarmBlockCache.h"

constexpr uint32_t kSwitchSdCacheMaxCopyBytes = 256u * 1024u;
constexpr uint32_t kSwitchSdCacheMaxCopySectors = kSwitchSdCacheMaxCopyBytes / kSwitchCacheSectorBytes;
constexpr uint32_t kSwitchSdCacheMaxIngestBytes = 16u * 1024u;
constexpr uint32_t kSwitchSdCacheMaxIngestSectors = kSwitchSdCacheMaxIngestBytes / kSwitchCacheSectorBytes;
constexpr uint32_t kSwitchSdCacheMaxFlushRuns = 32u;
constexpr uint32_t kSwitchSdCacheUrgentBurstRuns = 4u;
constexpr uint32_t kSwitchSdCacheMaxFlushSlots = 1024u;
constexpr uint32_t kSwitchSdCacheBgFlushSlots = 256u;
constexpr uint32_t kSwitchSdCacheMaxDirectWrites = 32u;
constexpr uint32_t kSwitchSdCacheDirtyCapPct = 85u;

enum class SwitchSdCacheIoResult : uint8_t {
    kMiss = 0,
    kHit = 1,
    kError = 2,
};

struct SwitchSdCacheWriteOutcome {
    SwitchSdCacheIoResult result;
    bool wakeUrgent;
    bool armTimer;
    uint64_t timerDeadlineNs;
};

struct SwitchSdCacheSyncArgs {
    bool isRootWindow;
    bool barrierOnly;
    bool lowBattery;
    bool suspendOrShutdown;
    bool forceSync;
    bool hasDirectWrites;
    bool cardWritesDirty;
    uint64_t nowNs;
};

struct SwitchSdCacheSyncOutcome {
    SwitchSdSyncAction action;
    uint64_t targetEpoch;
    bool armTimer;
    uint64_t timerDeadlineNs;
};

struct SwitchSdCacheFlushFinish {
    bool epochAdvanced;
    bool drainedClean;
    bool needReclaim;
    uint64_t flushedEpoch;
};

#if SWITCH_BLOCK_CACHE_STATS
struct SwitchSdCacheHostStats {
    uint64_t readHitOps;
    uint64_t readHitBytes;
    uint64_t warmReadHitOps;
    uint64_t warmReadHitBytes;
    uint64_t writeAbsorbOps;
    uint64_t writeAbsorbBytes;
    uint64_t flushCmds;
    uint64_t flushSectors;
    uint64_t coalescedSyncs;
    uint64_t syncDrains;
    uint64_t shrinkReclaimed;
    uint64_t warmShrinkReclaimed;
};
#endif

// Heap-allocated by NativeSwitchBlock::setup() so sizeof(NativeSwitchBlock) stays below IOKit's 16 KiB limit.
// Lock ordering invariant: `lock` is NEVER nested with NativeSwitchBlock::queueLock, poolLock, or hwLock.
class SwitchSdCacheHost {
public:
    template <typename PageCheckFn>
    bool init(uint32_t targetMb, bool enableWriteBack, SwitchSdFlushMode flushMode, uint64_t maxDmaAddr,
              PageCheckFn &&isCacheableRange, uint32_t zcacheMb = kSwitchWarmDefaultMb)
    {
        if (!targetMb)
            return false;
        lock = IOLockAlloc();
        if (!lock)
            return false;

        uint32_t wantSlabs = (targetMb + 3u) / 4u;
        if (wantSlabs > kSwitchCacheMaxSlabs)
            wantSlabs = kSwitchCacheMaxSlabs;

        switch_dma_buffer allocs[kSwitchCacheMaxSlabs] = {};
        uint32_t gotSlabs = 0;
        for (uint32_t i = 0; i < wantSlabs; ++i) {
            switch_dma_buffer buf = {};
            if (!switch_dma_alloc(&buf, kSwitchCacheSlabBytes, kSwitchDMABelow4G))
                break;
            if (buf.pa + buf.size > maxDmaAddr || !isCacheableRange(buf.pa, buf.size)) {
                switch_dma_free(&buf);
                break;
            }
            allocs[gotSlabs++] = buf;
        }
        if (!gotSlabs) {
            destroy();
            return false;
        }

        const uint32_t minSlabs = gotSlabs < kSwitchCacheMinSlabs ? gotSlabs : kSwitchCacheMinSlabs;
        if (!allocMetadata(gotSlabs)) {
            freeBufferList(allocs, gotSlabs);
            destroy();
            return false;
        }

        SwitchBlockCacheConfig cfg = {};
        cfg.maxSlabs = gotSlabs;
        cfg.minSlabs = minSlabs;
        cfg.dirtyHighWatermarkPct = kSwitchSdCacheDirtyCapPct;
        cfg.probationTargetPct = 25u;
        if (!cache.init(slotTable, hashBuckets, kSwitchCacheHashBuckets, sortScratch, cfg)) {
            freeBufferList(allocs, gotSlabs);
            destroy();
            return false;
        }

        for (uint32_t i = 0; i < gotSlabs; ++i) {
            const int32_t idx = cache.addSlab(allocs[i].va, allocs[i].pa, nullptr);
            if (idx >= 0)
                slabBufs[idx] = allocs[i];
            else
                switch_dma_free(&allocs[i]);
        }

        initWarmCache(zcacheMb);

        policy.configure(flushMode);
        writeBackOn = enableWriteBack && (flushMode != SwitchSdFlushMode::kFlushStrict);
        minSlabsCfg = minSlabs;
        ready = true;
        syncAtomicsLocked();
        return true;
    }

    void destroy()
    {
        ready = false;
        cache.setCleanEvictCallback(nullptr, nullptr);
        destroyWarmCache();
        for (uint32_t i = 0; i < kSwitchCacheMaxSlabs; ++i) {
            if (slabBufs[i].memory)
                switch_dma_free(&slabBufs[i]);
            slabBufs[i] = {};
        }
        freePtr(slotTable, slotTableBytes);
        freePtr(hashBuckets, kSwitchCacheHashBuckets * sizeof(uint32_t));
        freePtr(sortScratch, sortScratchBytes);
        freePtr(copyScratch, kSwitchSdCacheMaxCopyBytes);
        freePtr(flushRuns, kSwitchSdCacheMaxFlushRuns * sizeof(SwitchCacheFlushRun));
        freePtr(flushSlots, kSwitchSdCacheMaxFlushSlots * sizeof(uint32_t));
        if (lock) {
            IOLockFree(lock);
            lock = nullptr;
        }
    }

    template <typename StageFn> SwitchSdCacheIoResult tryReadHit(uint64_t lba, uint32_t sectors, StageFn &&stageFn)
    {
        if (!ready || !sectors || (lba & 7ULL) != 0 || (sectors & 7u) != 0)
            return SwitchSdCacheIoResult::kMiss;
        IOLockLock(lock);
        if (shutdown || suspended) {
            IOLockUnlock(lock);
            return SwitchSdCacheIoResult::kMiss;
        }
        const uint64_t firstBlock = lba >> 3;
        const uint64_t lastBlock = firstBlock + (sectors >> 3) - 1ULL;
        if (overlapsDirectWriteLocked(firstBlock, lastBlock) || !allBlocksHitLocked(firstBlock, lastBlock)) {
            IOLockUnlock(lock);
            return SwitchSdCacheIoResult::kMiss;
        }
        bool ok = true;
        bool missFallback = false;
#if SWITCH_BLOCK_CACHE_STATS
        bool usedWarm = false;
#endif
        uint32_t dstOff = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            const SwitchCacheLookup hit = cache.lookupBlock(b, true);
            if (hit.hit()) {
                if (!stageFn(dstOff, hit.va, kSwitchCacheBlockBytes, true)) {
                    ok = false;
                    break;
                }
            } else {
                if (!warmBlockScratch || !warmCache.lookup(b, warmBlockScratch)) {
                    missFallback = true;
                    break;
                }
#if SWITCH_BLOCK_CACHE_STATS
                usedWarm = true;
#endif
                if (!stageFn(dstOff, warmBlockScratch, kSwitchCacheBlockBytes, true)) {
                    ok = false;
                    break;
                }
            }
            dstOff += kSwitchCacheBlockBytes;
        }
#if SWITCH_BLOCK_CACHE_STATS
        if (ok && !missFallback) {
            ++hostStats.readHitOps;
            hostStats.readHitBytes += dstOff;
            if (usedWarm) {
                ++hostStats.warmReadHitOps;
                hostStats.warmReadHitBytes += dstOff;
            }
        }
#endif
        IOLockUnlock(lock);
        if (missFallback)
            return SwitchSdCacheIoResult::kMiss;
        return ok ? SwitchSdCacheIoResult::kHit : SwitchSdCacheIoResult::kError;
    }

    template <typename StageFn>
    SwitchSdCacheWriteOutcome tryWriteAbsorb(uint64_t lba, uint32_t sectors, uint64_t nowNs, bool lowBattery,
                                             const uint8_t *directKva, StageFn &&stageFn)
    {
        SwitchSdCacheWriteOutcome out = {SwitchSdCacheIoResult::kMiss, false, false, 0};
        if (!ready || !writeBackOn || lowBattery || !sectors || (lba & 7ULL) != 0 || (sectors & 7u) != 0 ||
            sectors > kSwitchSdCacheMaxCopySectors) {
            return out;
        }
        const uint32_t bytes = sectors * kSwitchCacheSectorBytes;
        IOLockLock(lock);
        if (shutdown || suspended) {
            IOLockUnlock(lock);
            return out;
        }
        const uint64_t firstBlock = lba >> 3;
        const uint64_t lastBlock = firstBlock + (sectors >> 3) - 1ULL;
        if (overlapsDirectWriteLocked(firstBlock, lastBlock)) {
            IOLockUnlock(lock);
            return out;
        }
        const uint8_t *src = directKva;
        if (!src) {
            if (!stageFn(0, copyScratch, bytes, false)) {
                IOLockUnlock(lock);
                out.result = SwitchSdCacheIoResult::kError;
                return out;
            }
            src = copyScratch;
        }
        const SwitchCacheWriteResult wr = cache.writeSectors(lba, sectors, src);
        if (wr != kWriteOk) {
            out.wakeUrgent = (wr == kWriteCacheFull);
            IOLockUnlock(lock);
            return out;
        }
        (void)warmCache.invalidateRange(firstBlock, lastBlock);
        if (nowNs > lastRootMutationNs)
            lastRootMutationNs = nowNs;
        const bool hadDeadline = policy.hasDeadline();
        const uint64_t deadline = policy.noteDirty(nowNs);
        const uint32_t totalDirty = cache.dirtySlots() + cache.flushingSlots();
        syncAtomicsLocked();
#if SWITCH_BLOCK_CACHE_STATS
        ++hostStats.writeAbsorbOps;
        hostStats.writeAbsorbBytes += bytes;
#endif
        out.result = SwitchSdCacheIoResult::kHit;
        out.wakeUrgent = policy.isDirtyOverUrgent(totalDirty, cache.liveSlots());
        out.armTimer = !hadDeadline;
        out.timerDeadlineNs = deadline;
        IOLockUnlock(lock);
        return out;
    }

    void beginDirectWrite(uint64_t lba, uint32_t sectors, uint64_t nowNs)
    {
        if (!ready || !sectors)
            return;
        const uint64_t firstBlock = lba / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba + sectors - 1ULL) / kSwitchCacheBlockSectors;
        IOLockLock(lock);
        (void)warmCache.invalidateRange(firstBlock, lastBlock);
        if (directWriteCount < kSwitchSdCacheMaxDirectWrites) {
            directWrites[directWriteCount++] = {firstBlock, lastBlock};
        } else {
            ++directWriteOverflow;
        }
        if (nowNs > lastRootMutationNs)
            lastRootMutationNs = nowNs;
        if (cache.dirtySlots() != 0 || cache.flushingSlots() != 0) {
            const uint64_t sealed = cache.sealBarrierEpoch();
            if (sealed > directDrainTargetEpoch)
                directDrainTargetEpoch = sealed;
            (void)policy.noteDirty(nowNs);
        }
        if (cache.flushBarrierEpochId() > directDrainTargetEpoch)
            directDrainTargetEpoch = cache.flushBarrierEpochId();
        if (policy.isCardFlushPending())
            directPreDrainCardFlush = true;
        syncAtomicsLocked();
        IOLockUnlock(lock);
    }

    void endDirectWrite(uint64_t lba, uint32_t sectors, uint64_t nowNs)
    {
        if (!ready || !sectors)
            return;
        const uint64_t firstBlock = lba / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba + sectors - 1ULL) / kSwitchCacheBlockSectors;
        IOLockLock(lock);
        bool removed = false;
        for (uint32_t i = 0; i < directWriteCount; ++i) {
            if (directWrites[i].firstBlock == firstBlock && directWrites[i].lastBlock == lastBlock) {
                directWrites[i] = directWrites[--directWriteCount];
                removed = true;
                break;
            }
        }
        if (!removed && directWriteOverflow > 0)
            --directWriteOverflow;
        if (nowNs > lastRootMutationNs)
            lastRootMutationNs = nowNs;
        syncAtomicsLocked();
        IOLockUnlock(lock);
    }

    void invalidateCleanRange(uint64_t lba, uint32_t sectors)
    {
        if (!ready || !sectors)
            return;
        const uint64_t firstBlock = lba / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba + sectors - 1ULL) / kSwitchCacheBlockSectors;
        IOLockLock(lock);
        (void)warmCache.invalidateRange(firstBlock, lastBlock);
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            const SwitchCacheLookup hit = cache.lookupBlock(b, false);
            if (hit.hit() && !hit.dirty)
                (void)cache.discardSectors(b * kSwitchCacheBlockSectors, kSwitchCacheBlockSectors);
        }
        drainPendingDiscardsLocked();
        syncAtomicsLocked();
        IOLockUnlock(lock);
    }

    template <typename StageFn>
    bool finishRootRead(uint64_t lba, uint32_t sectors, uint64_t queuedNs, const uint8_t *directKva, StageFn &&stageFn,
                        bool allowIngest = true)
    {
        if (!ready || !sectors)
            return true;
        const bool wantIngest =
            allowIngest && (lba & 7ULL) == 0 && (sectors & 7u) == 0 && sectors <= kSwitchSdCacheMaxIngestSectors;
        if (!wantIngest && __atomic_load_n(&approxDirty, __ATOMIC_ACQUIRE) == 0)
            return true;
        const uint64_t firstBlock = lba / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba + sectors - 1ULL) / kSwitchCacheBlockSectors;
        IOLockLock(lock);
        const bool canIngest = wantIngest && !shutdown && !suspended && queuedNs > lastRootMutationNs &&
                               !overlapsDirectWriteLocked(firstBlock, lastBlock) && hasAllocatableCleanSlotLocked();
        if (canIngest) {
            (void)warmCache.invalidateRange(firstBlock, lastBlock);
            if (directKva) {
                (void)cache.ingestCleanSectors(lba, sectors, directKva);
            } else {
                uint32_t srcOff = 0;
                for (uint64_t b = firstBlock; b <= lastBlock; ++b, srcOff += kSwitchCacheBlockBytes) {
                    (void)cache.ingestCleanBlockWith(b, [&](uint8_t *dst) {
                        return stageFn(srcOff, dst, kSwitchCacheBlockBytes, false);
                    });
                }
            }
        }
        bool ok = true;
        if (cache.dirtySlots() != 0 || cache.flushingSlots() != 0)
            ok = overlayDirtyLocked(lba, sectors, firstBlock, lastBlock, stageFn);
        IOLockUnlock(lock);
        return ok;
    }

    void discardRange(uint64_t lba, uint32_t sectors, uint64_t nowNs)
    {
        if (!ready || !sectors)
            return;
        const uint64_t firstBlock = lba / kSwitchCacheBlockSectors;
        const uint64_t lastBlock = (lba + sectors - 1ULL) / kSwitchCacheBlockSectors;
        IOLockLock(lock);
        (void)warmCache.invalidateRange(firstBlock, lastBlock);
        if (nowNs > lastRootMutationNs)
            lastRootMutationNs = nowNs;
        const SwitchCacheDiscardResult res = cache.discardSectors(lba, sectors);
        if (res.deferredOlderEpoch != 0 && cache.flushBarrierEpochId() > directDrainTargetEpoch)
            directDrainTargetEpoch = cache.flushBarrierEpochId();
        drainPendingDiscardsLocked();
        if (isCacheFullyCleanLocked())
            policy.noteClean();
        syncAtomicsLocked();
        IOLockUnlock(lock);
    }

    SwitchSdCacheSyncOutcome prepareSync(const SwitchSdCacheSyncArgs &args)
    {
        IOLockLock(lock);
        SwitchSdSyncContext ctx = {};
        ctx.isRootWindow = args.isRootWindow;
        ctx.writeBackEnabled = writeBackOn;
        ctx.barrierOnly = args.barrierOnly;
        ctx.lowBattery = args.lowBattery;
        ctx.suspendOrShutdown = args.suspendOrShutdown;
        ctx.forceSync = args.forceSync;
        ctx.hasDirectWrites = args.hasDirectWrites || directWriteCount != 0 || directWriteOverflow != 0;
        ctx.hasSealedEpochs = args.isRootWindow && (cache.flushedEpochId() < cache.flushBarrierEpochId());
        ctx.cardWritesDirty = args.cardWritesDirty;
        ctx.dirtyBlocks = args.isRootWindow ? (cache.dirtySlots() + cache.flushingSlots()) : 0u;
        ctx.capacityBlocks = cache.liveSlots();

        const SwitchSdSyncAction act = policy.decideSync(ctx);
        SwitchSdCacheSyncOutcome out = {act, cache.flushedEpochId(), false, 0};
        if (act != SwitchSdSyncAction::kNoOp && args.isRootWindow) {
            const bool hadDeadline = policy.hasDeadline();
            const uint64_t sealed = cache.sealBarrierEpoch();
            const bool willDirtyCard = args.cardWritesDirty || cache.dirtySlots() != 0 || cache.flushingSlots() != 0;
            const uint64_t deadline = policy.noteBarrierSealed(args.nowNs, willDirtyCard);
            out.targetEpoch = sealed;
            out.armTimer = (act == SwitchSdSyncAction::kSealAsync) && !hadDeadline;
            out.timerDeadlineNs = deadline;
#if SWITCH_BLOCK_CACHE_STATS
            if (act == SwitchSdSyncAction::kSealAsync)
                ++hostStats.coalescedSyncs;
            else
                ++hostStats.syncDrains;
#endif
            syncAtomicsLocked();
        }
        IOLockUnlock(lock);
        return out;
    }

    template <typename WakeFn> IOReturn waitForEpoch(uint64_t targetEpoch, bool needCardFlush, WakeFn &&wakeWorkerFn)
    {
        IOLockLock(lock);
        if (shutdown) {
            IOLockUnlock(lock);
            return kIOReturnNotReady;
        }
        if (cache.flushedEpochId() >= targetEpoch && (!needCardFlush || !policy.isCardFlushPending())) {
            IOLockUnlock(lock);
            return kIOReturnSuccess;
        }
        FlushWaiter waiter = {waiters, targetEpoch, kIOReturnSuccess, false};
        waiters = &waiter;
        ++waiterCount;
        syncAtomicsLocked();
        IOLockUnlock(lock);

        wakeWorkerFn();

        IOLockLock(lock);
        while (!waiter.finished)
            IOLockSleep(lock, &waiters, THREAD_UNINT);
        const IOReturn res = waiter.result;
        IOLockUnlock(lock);
        return res;
    }

    SwitchSdFlushDecision evaluateFlush(uint64_t nowNs, bool lowBattery, bool cardWritesDirty)
    {
        IOLockLock(lock);
        SwitchSdFlushContext ctx = {};
        ctx.nowNs = nowNs;
        ctx.dirtyBlocks = cache.dirtySlots() + cache.flushingSlots();
        ctx.capacityBlocks = cache.liveSlots();
        ctx.hasSealedEpochs = cache.flushedEpochId() < cache.flushBarrierEpochId();
        ctx.hasDrainingSlabs = cache.hasDrainingSlabs();
        ctx.hasWaiters = waiterCount != 0;
        ctx.hasDirectPreDrain = (directDrainTargetEpoch > cache.flushedEpochId()) || directPreDrainCardFlush;
        ctx.lowBattery = lowBattery;
        ctx.cardWritesDirty = cardWritesDirty;
        const SwitchSdFlushDecision dec = policy.evaluateFlush(ctx);
        IOLockUnlock(lock);
        return dec;
    }

    uint32_t extractFlushBatch(uint32_t maxWriteSectors, uint32_t auSectors, bool urgent,
                               SwitchCacheFlushBatch *outBatch, bool allowMultiRun = true)
    {
        IOLockLock(lock);
        outBatch->runs = flushRuns;
        const bool multiRun = urgent && allowMultiRun;
        outBatch->runCapacity = multiRun ? kSwitchSdCacheUrgentBurstRuns : 1u;
        outBatch->slots = flushSlots;
        outBatch->slotCapacity = multiRun ? kSwitchSdCacheMaxFlushSlots : kSwitchSdCacheBgFlushSlots;
        const uint32_t capSect = outBatch->slotCapacity * kSwitchCacheBlockSectors;
        const uint32_t maxSect = maxWriteSectors < capSect ? maxWriteSectors : capSect;
        const uint32_t runs = cache.extractFlushRuns(outBatch, maxSect, auSectors);
        syncAtomicsLocked();
        IOLockUnlock(lock);
        return runs;
    }

    SwitchSdCacheFlushFinish completeFlushRun(const SwitchCacheFlushBatch &subBatch, bool ok, uint64_t nowNs)
    {
        SwitchSdCacheFlushFinish fin = {};
        IOLockLock(lock);
        fin.epochAdvanced = cache.completeFlush(subBatch, ok);
        fin.flushedEpoch = cache.flushedEpochId();
        fin.drainedClean = (cache.dirtySlots() == 0 && cache.flushingSlots() == 0);
        fin.needReclaim = cache.hasDrainingSlabs();
        if (fin.epochAdvanced)
            drainPendingDiscardsLocked();
        if (!ok) {
            (void)policy.backoffDeadline(nowNs);
            directDrainTargetEpoch = cache.flushedEpochId();
            directPreDrainCardFlush = false;
            wakeWaitersLocked(kIOReturnIOError, cache.flushBarrierEpochId(), true);
        } else {
#if SWITCH_BLOCK_CACHE_STATS
            ++hostStats.flushCmds;
            hostStats.flushSectors += static_cast<uint64_t>(subBatch.slotCount) * kSwitchCacheBlockSectors;
#endif
            syncAtomicsLocked();
        }
        IOLockUnlock(lock);
        return fin;
    }

    void noteCardFlushedAndWake(bool ok, uint64_t nowNs)
    {
        IOLockLock(lock);
        if (ok) {
            if (cache.flushedEpochId() == cache.flushBarrierEpochId()) {
                policy.noteCardFlushed();
                if (cache.dirtySlots() == 0 && cache.flushingSlots() == 0)
                    policy.noteClean();
            }
            if (cache.flushedEpochId() >= directDrainTargetEpoch)
                directPreDrainCardFlush = false;
            wakeWaitersLocked(kIOReturnSuccess, cache.flushedEpochId(), false);
        } else {
            (void)policy.backoffDeadline(nowNs);
            directPreDrainCardFlush = false;
            wakeWaitersLocked(kIOReturnIOError, cache.flushBarrierEpochId(), true);
        }
        IOLockUnlock(lock);
    }

    uint32_t reclaimDrained()
    {
        switch_dma_buffer toFree[kSwitchCacheMaxSlabs] = {};
        uint32_t freeCount = 0;
        IOLockLock(lock);
        SwitchCacheSlabInfo infos[kSwitchCacheMaxSlabs] = {};
        const uint32_t n = cache.reclaimDrainedSlabs(infos, kSwitchCacheMaxSlabs);
        for (uint32_t i = 0; i < n; ++i) {
            toFree[freeCount++] = slabBufs[infos[i].slabIdx];
            slabBufs[infos[i].slabIdx] = {};
        }
#if SWITCH_BLOCK_CACHE_STATS
        hostStats.shrinkReclaimed += freeCount;
#endif
        syncAtomicsLocked();
        IOLockUnlock(lock);
        freeBufferList(toFree, freeCount);
        return freeCount;
    }

    uint32_t shrinkBy(uint32_t deltaSlabs, bool *outNeedWake)
    {
        if (outNeedWake)
            *outNeedWake = false;
        if (!ready || !deltaSlabs)
            return 0;
        uint8_t *warmToFree[kSwitchWarmMaxArenas] = {};
        uint32_t warmFreeCount = 0;
        switch_dma_buffer toFree[kSwitchCacheMaxSlabs] = {};
        uint32_t freeCount = 0;
        IOLockLock(lock);
        uint32_t remSlabs = deltaSlabs;
        const uint32_t warmCur = warmCache.activeArenas();
        if (warmCur > 0) {
            const uint32_t wantArenas = remSlabs > (kSwitchWarmMaxArenas / 16u) ? kSwitchWarmMaxArenas : remSlabs * 16u;
            warmFreeCount = warmCache.shrinkArenas(wantArenas, warmToFree, kSwitchWarmMaxArenas);
            for (uint32_t i = 0; i < warmFreeCount; ++i)
                warmArenaBufs[warmCur - 1u - i] = nullptr;
            const uint32_t warmSlabsFreed = (warmFreeCount + 15u) / 16u;
            remSlabs = remSlabs > warmSlabsFreed ? (remSlabs - warmSlabsFreed) : 0u;
#if SWITCH_BLOCK_CACHE_STATS
            hostStats.warmShrinkReclaimed += warmFreeCount;
#endif
        }
        const uint32_t cur = cache.activeSlabs();
        if (remSlabs > 0 && cur > minSlabsCfg) {
            const uint32_t target = (cur > remSlabs && cur - remSlabs > minSlabsCfg) ? (cur - remSlabs) : minSlabsCfg;
            SwitchCacheSlabInfo infos[kSwitchCacheMaxSlabs] = {};
            const uint32_t n = cache.shrinkToSlabs(target, infos, kSwitchCacheMaxSlabs);
            for (uint32_t i = 0; i < n; ++i) {
                toFree[freeCount++] = slabBufs[infos[i].slabIdx];
                slabBufs[infos[i].slabIdx] = {};
            }
#if SWITCH_BLOCK_CACHE_STATS
            hostStats.shrinkReclaimed += freeCount;
#endif
        }
        if (outNeedWake)
            *outNeedWake = cache.hasDrainingSlabs();
        syncAtomicsLocked();
        IOLockUnlock(lock);
        for (uint32_t i = 0; i < warmFreeCount; ++i)
            IOFree(warmToFree[i], kSwitchWarmArenaBytes);
        freeBufferList(toFree, freeCount);
        return freeCount + ((warmFreeCount + 15u) / 16u);
    }

    void setSuspended(bool value)
    {
        if (!ready)
            return;
        IOLockLock(lock);
        suspended = value;
        syncAtomicsLocked();
        IOLockUnlock(lock);
    }

    void setShutdown(bool value)
    {
        if (!ready)
            return;
        IOLockLock(lock);
        shutdown = value;
        if (value) {
            directWriteCount = 0;
            directWriteOverflow = 0;
            directDrainTargetEpoch = cache.flushedEpochId();
            directPreDrainCardFlush = false;
            wakeWaitersLocked(kIOReturnNotReady, ~0ULL, true);
        } else {
            syncAtomicsLocked();
        }
        IOLockUnlock(lock);
    }

    // Safe lock-free for slots currently in kSlotFlushing (their slab is pinned until completeFlush).
    uint8_t *slotVa(uint32_t slotIdx) const
    {
        return cache.slotVa(slotIdx);
    }

    uint64_t slotPa(uint32_t slotIdx) const
    {
        return cache.slotPa(slotIdx);
    }

    bool writeBackConfigured() const
    {
        return writeBackOn;
    }

    SwitchSdFlushMode flushMode() const
    {
        return policy.flushMode();
    }

    uint32_t activeSlabsApprox() const
    {
        return __atomic_load_n(&approxSlabs, __ATOMIC_ACQUIRE);
    }

    uint32_t activeWarmArenasApprox() const
    {
        return __atomic_load_n(&approxWarmArenas, __ATOMIC_ACQUIRE);
    }

    uint32_t warmCacheKibApprox() const
    {
        return activeWarmArenasApprox() * (kSwitchWarmArenaBytes >> 10);
    }

    bool hasShrinkableMemoryApprox() const
    {
        return activeWarmArenasApprox() != 0u || activeSlabsApprox() > minSlabsCfg;
    }

    uint32_t minSlabsCount() const
    {
        return minSlabsCfg;
    }

    bool hasAnyDirty() const
    {
        return __atomic_load_n(&approxDirty, __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&approxSealed, __ATOMIC_ACQUIRE);
    }

    bool needsDirectPreDrain() const
    {
        return __atomic_load_n(&approxDirectPreDrain, __ATOMIC_ACQUIRE);
    }

    bool hasWaiters() const
    {
        return __atomic_load_n(&approxWaiters, __ATOMIC_ACQUIRE) != 0;
    }

    bool hasUrgentWork(bool lowBattery) const
    {
        if (__atomic_load_n(&approxWaiters, __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(&approxDirectPreDrain, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&approxDraining, __ATOMIC_ACQUIRE)) {
            return true;
        }
        const uint32_t dirty = __atomic_load_n(&approxDirty, __ATOMIC_ACQUIRE);
        const uint32_t cap = __atomic_load_n(&approxCapacity, __ATOMIC_ACQUIRE);
        const bool sealed = __atomic_load_n(&approxSealed, __ATOMIC_ACQUIRE);
        const bool cardPending = __atomic_load_n(&approxCardFlushPending, __ATOMIC_ACQUIRE);
        if (lowBattery && (dirty != 0 || sealed || cardPending))
            return true;
        if (policy.flushMode() == SwitchSdFlushMode::kFlushStrict && (sealed || cardPending))
            return true;
        return cap != 0 &&
               static_cast<uint64_t>(dirty) * 100ULL >= static_cast<uint64_t>(cap) * kSwitchSdUrgentWatermarkPct;
    }

    bool isFlushDue(uint64_t nowNs, bool lowBattery) const
    {
        if (hasUrgentWork(lowBattery))
            return true;
        const uint64_t dl = __atomic_load_n(&approxFlushDeadlineNs, __ATOMIC_ACQUIRE);
        return dl != 0 && nowNs >= dl;
    }

    uint64_t nextFlushDeadlineNs() const
    {
        return __atomic_load_n(&approxFlushDeadlineNs, __ATOMIC_ACQUIRE);
    }

#if SWITCH_BLOCK_CACHE_STATS
    void snapshotStats(SwitchSdCacheHostStats *outHost, SwitchCacheStats *outCache,
                       SwitchWarmCacheStats *outWarm = nullptr)
    {
        IOLockLock(lock);
        if (outHost)
            *outHost = hostStats;
        if (outCache)
            *outCache = cache.stats();
        if (outWarm)
            *outWarm = warmCache.stats();
        IOLockUnlock(lock);
    }
#endif

private:
    struct DirectWriteRange {
        uint64_t firstBlock;
        uint64_t lastBlock;
    };

    struct FlushWaiter {
        FlushWaiter *next;
        uint64_t targetEpoch;
        IOReturn result;
        bool finished;
    };

    IOLock *lock = nullptr;
    SwitchBlockCache cache = {};
    SwitchWarmBlockCache warmCache = {};
    SwitchSdFlushPolicy policy = {};
    switch_dma_buffer slabBufs[kSwitchCacheMaxSlabs] = {};
    uint8_t *warmArenaBufs[kSwitchWarmMaxArenas] = {};

    SwitchCacheSlot *slotTable = nullptr;
    size_t slotTableBytes = 0;
    uint32_t *hashBuckets = nullptr;
    uint32_t *sortScratch = nullptr;
    size_t sortScratchBytes = 0;
    uint8_t *copyScratch = nullptr;
    SwitchCacheFlushRun *flushRuns = nullptr;
    uint32_t *flushSlots = nullptr;

    SwitchWarmEntry *warmEntries = nullptr;
    uint32_t *warmBuckets = nullptr;
    uint8_t *warmCompScratch = nullptr;
    uint16_t *warmLz4Hash = nullptr;
    uint8_t *warmBlockScratch = nullptr;

    DirectWriteRange directWrites[kSwitchSdCacheMaxDirectWrites] = {};
    uint32_t directWriteCount = 0;
    uint32_t directWriteOverflow = 0;
    uint64_t lastRootMutationNs = 0;
    uint64_t directDrainTargetEpoch = 0;
    bool directPreDrainCardFlush = false;

    FlushWaiter *waiters = nullptr;
    uint32_t waiterCount = 0;

    uint32_t minSlabsCfg = kSwitchCacheMinSlabs;
    bool writeBackOn = false;
    bool ready = false;
    bool suspended = false;
    bool shutdown = false;

    uint32_t approxDirty = 0;
    uint32_t approxCapacity = 0;
    uint32_t approxSlabs = 0;
    uint32_t approxWarmArenas = 0;
    uint32_t approxWaiters = 0;
    bool approxSealed = false;
    bool approxDraining = false;
    bool approxDirectPreDrain = false;
    bool approxCardFlushPending = false;
    uint64_t approxFlushDeadlineNs = 0;

#if SWITCH_BLOCK_CACHE_STATS
    SwitchSdCacheHostStats hostStats = {};
#endif

    template <typename T> static void freePtr(T *&ptr, size_t bytes)
    {
        if (ptr) {
            IOFree(ptr, bytes);
            ptr = nullptr;
        }
    }

    static void freeBufferList(switch_dma_buffer *list, uint32_t count)
    {
        for (uint32_t i = 0; i < count; ++i) {
            if (list[i].memory)
                switch_dma_free(&list[i]);
        }
    }

    bool allocMetadata(uint32_t slabs)
    {
        const uint32_t slotCap = slabs * kSwitchCacheSlabBlocks;
        const size_t runBytes = kSwitchSdCacheMaxFlushRuns * sizeof(SwitchCacheFlushRun);
        slotTableBytes = static_cast<size_t>(slotCap) * sizeof(SwitchCacheSlot);
        sortScratchBytes = static_cast<size_t>(slotCap) * sizeof(uint32_t);
        slotTable = static_cast<SwitchCacheSlot *>(IOMalloc(slotTableBytes));
        hashBuckets = static_cast<uint32_t *>(IOMalloc(kSwitchCacheHashBuckets * sizeof(uint32_t)));
        sortScratch = static_cast<uint32_t *>(IOMalloc(sortScratchBytes));
        copyScratch = static_cast<uint8_t *>(IOMalloc(kSwitchSdCacheMaxCopyBytes));
        flushRuns = static_cast<SwitchCacheFlushRun *>(IOMalloc(runBytes));
        flushSlots = static_cast<uint32_t *>(IOMalloc(kSwitchSdCacheMaxFlushSlots * sizeof(uint32_t)));
        return slotTable && hashBuckets && sortScratch && copyScratch && flushRuns && flushSlots;
    }

    void initWarmCache(uint32_t zcacheMb)
    {
        if (!zcacheMb)
            return;
        uint32_t wantArenas = zcacheMb > (kSwitchWarmMaxArenas / 4u) ? kSwitchWarmMaxArenas : (zcacheMb * 4u);
        warmEntries = static_cast<SwitchWarmEntry *>(IOMalloc(kSwitchWarmMaxEntries * sizeof(SwitchWarmEntry)));
        warmBuckets = static_cast<uint32_t *>(IOMalloc(kSwitchWarmHashBuckets * sizeof(uint32_t)));
        warmCompScratch = static_cast<uint8_t *>(IOMalloc(kSwitchLz4BlockBytes));
        warmLz4Hash = static_cast<uint16_t *>(IOMalloc(kSwitchLz4HashSize * sizeof(uint16_t)));
        warmBlockScratch = static_cast<uint8_t *>(IOMalloc(kSwitchLz4BlockBytes));
        if (!warmEntries || !warmBuckets || !warmCompScratch || !warmLz4Hash || !warmBlockScratch ||
            !warmCache.init(warmEntries, kSwitchWarmMaxEntries, warmBuckets, kSwitchWarmHashBuckets, warmCompScratch,
                            warmLz4Hash)) {
            destroyWarmCache();
            return;
        }
        for (uint32_t i = 0; i < wantArenas; ++i) {
            auto *const buf = static_cast<uint8_t *>(IOMalloc(kSwitchWarmArenaBytes));
            if (!buf)
                break;
            const int32_t idx = warmCache.addArena(buf);
            if (idx >= 0) {
                warmArenaBufs[idx] = buf;
            } else {
                IOFree(buf, kSwitchWarmArenaBytes);
                break;
            }
        }
        if (warmCache.activeArenas() == 0) {
            destroyWarmCache();
            return;
        }
        cache.setCleanEvictCallback(&SwitchSdCacheHost::onTier1CleanEvict, this);
    }

    void destroyWarmCache()
    {
        warmCache.clear();
        for (uint32_t i = 0; i < kSwitchWarmMaxArenas; ++i) {
            if (warmArenaBufs[i]) {
                IOFree(warmArenaBufs[i], kSwitchWarmArenaBytes);
                warmArenaBufs[i] = nullptr;
            }
        }
        freePtr(warmEntries, kSwitchWarmMaxEntries * sizeof(SwitchWarmEntry));
        freePtr(warmBuckets, kSwitchWarmHashBuckets * sizeof(uint32_t));
        freePtr(warmCompScratch, kSwitchLz4BlockBytes);
        freePtr(warmLz4Hash, kSwitchLz4HashSize * sizeof(uint16_t));
        freePtr(warmBlockScratch, kSwitchLz4BlockBytes);
    }

    static void onTier1CleanEvict(void *ctx, uint64_t blockIdx, const uint8_t *data)
    {
        auto *const self = static_cast<SwitchSdCacheHost *>(ctx);
        if (!self->shutdown && !self->suspended && self->warmCache.activeArenas() != 0)
            (void)self->warmCache.insert(blockIdx, data);
    }

    bool allBlocksHitLocked(uint64_t firstBlock, uint64_t lastBlock)
    {
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            if (!cache.lookupBlock(b, false).hit() && !warmCache.contains(b))
                return false;
        }
        return true;
    }

    bool overlapsDirectWriteLocked(uint64_t firstBlock, uint64_t lastBlock) const
    {
        if (directWriteOverflow != 0)
            return true;
        for (uint32_t i = 0; i < directWriteCount; ++i) {
            if (firstBlock <= directWrites[i].lastBlock && lastBlock >= directWrites[i].firstBlock)
                return true;
        }
        return false;
    }

    bool hasAllocatableCleanSlotLocked() const
    {
        return cache.freeSlots() != 0 || cache.probationSlots() != 0 || cache.protectedSlots() != 0;
    }

    bool isCacheFullyCleanLocked() const
    {
        return cache.dirtySlots() == 0 && cache.flushingSlots() == 0 &&
               cache.flushedEpochId() == cache.flushBarrierEpochId() && !policy.isCardFlushPending();
    }

    void drainPendingDiscardsLocked()
    {
        uint64_t tmpLba = 0;
        uint32_t tmpSect = 0;
        while (cache.popReadyDiscard(&tmpLba, &tmpSect)) {
        }
    }

    template <typename StageFn>
    bool overlayDirtyLocked(uint64_t lba, uint32_t sectors, uint64_t firstBlock, uint64_t lastBlock, StageFn &&stageFn)
    {
        uint32_t dstOff = 0;
        for (uint64_t b = firstBlock; b <= lastBlock; ++b) {
            const uint64_t blkStart = b * kSwitchCacheBlockSectors;
            const uint64_t offSect = lba > blkStart ? lba - blkStart : 0;
            const uint64_t availSect = kSwitchCacheBlockSectors - offSect;
            const uint64_t remSect = (lba + sectors) - (blkStart + offSect);
            const uint64_t lenSect = remSect < availSect ? remSect : availSect;
            const uint32_t byteOff = static_cast<uint32_t>(offSect * kSwitchCacheSectorBytes);
            const uint32_t byteLen = static_cast<uint32_t>(lenSect * kSwitchCacheSectorBytes);
            const SwitchCacheLookup hit = cache.lookupBlock(b, false);
            if (hit.hit() && hit.dirty && !stageFn(dstOff, hit.va + byteOff, byteLen, true))
                return false;
            dstOff += byteLen;
        }
        return true;
    }

    void wakeWaitersLocked(IOReturn result, uint64_t completedEpoch, bool wakeAll)
    {
        bool woke = false;
        FlushWaiter **pp = &waiters;
        while (*pp) {
            FlushWaiter *const w = *pp;
            if (wakeAll || w->targetEpoch <= completedEpoch) {
                *pp = w->next;
                w->next = nullptr;
                w->result = result;
                w->finished = true;
                --waiterCount;
                woke = true;
            } else {
                pp = &w->next;
            }
        }
        syncAtomicsLocked();
        if (woke)
            IOLockWakeup(lock, &waiters, false);
    }

    void syncAtomicsLocked()
    {
        __atomic_store_n(&approxDirty, cache.dirtySlots() + cache.flushingSlots(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxCapacity, cache.liveSlots(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxSlabs, cache.activeSlabs(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxWarmArenas, warmCache.activeArenas(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxWaiters, waiterCount, __ATOMIC_RELEASE);
        __atomic_store_n(&approxSealed, cache.flushedEpochId() < cache.flushBarrierEpochId(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxDraining, cache.hasDrainingSlabs(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxDirectPreDrain,
                         (directDrainTargetEpoch > cache.flushedEpochId()) || directPreDrainCardFlush,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&approxCardFlushPending, policy.isCardFlushPending(), __ATOMIC_RELEASE);
        __atomic_store_n(&approxFlushDeadlineNs, policy.flushDeadlineNs(), __ATOMIC_RELEASE);
    }
};

#endif
