// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unit, crash-consistency, and randomized fuzz tests for SwitchBlockCache.h.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "../SwitchBlockCache.h"

namespace {

constexpr uint64_t kSlabBasePa = 0x80000000ULL;
constexpr uint64_t kSlabStridePa = 0x00400000ULL;

constexpr size_t sectorBytes(uint64_t sectors)
{
    return static_cast<size_t>(sectors * kSwitchCacheSectorBytes);
}

constexpr size_t blockBytes(uint64_t blocks)
{
    return static_cast<size_t>(blocks * kSwitchCacheBlockBytes);
}

constexpr uint64_t blockLba(uint64_t blockIdx)
{
    return blockIdx * kSwitchCacheBlockSectors;
}

void fillPattern(uint8_t *buf, size_t bytes, uint64_t seed)
{
    uint64_t x = seed ^ 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < bytes; ++i) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        buf[i] = static_cast<uint8_t>((x * 0x2545f4914f6cdd1dULL) >> 56);
    }
}

std::vector<uint8_t> makeBlock(uint64_t seed)
{
    std::vector<uint8_t> buf(kSwitchCacheBlockBytes);
    fillPattern(buf.data(), buf.size(), seed);
    return buf;
}

std::vector<uint8_t> makeSectors(uint32_t sectors, uint64_t seed)
{
    std::vector<uint8_t> buf(sectorBytes(sectors));
    fillPattern(buf.data(), buf.size(), seed);
    return buf;
}

struct TestRig {
    SwitchBlockCacheConfig cfg;
    std::vector<SwitchCacheSlot> slots;
    std::vector<uint32_t> buckets;
    std::vector<uint32_t> scratch;
    std::vector<std::unique_ptr<uint8_t[]>> slabMem;
    std::vector<uint64_t> slabPas;
    std::vector<uint32_t> slabIds;
    std::vector<bool> slabRegistered;
    SwitchBlockCache cache;

    TestRig(uint32_t maxSlabs, uint32_t initialSlabs, uint32_t bucketCount = 4096, uint32_t minSlabs = 1,
            uint32_t highWaterPct = 60, uint32_t probationPct = 25)
        : cfg{maxSlabs, minSlabs, highWaterPct, probationPct},
          slots(static_cast<size_t>(maxSlabs) * kSwitchCacheSlabBlocks), buckets(bucketCount),
          scratch(static_cast<size_t>(maxSlabs) * kSwitchCacheSlabBlocks), slabMem(maxSlabs), slabPas(maxSlabs),
          slabIds(maxSlabs), slabRegistered(maxSlabs, false)
    {
        EXPECT_TRUE(cache.init(slots.data(), buckets.data(), bucketCount, scratch.data(), cfg));
        for (uint32_t i = 0; i < maxSlabs; ++i) {
            slabMem[i] = std::make_unique<uint8_t[]>(kSwitchCacheSlabBytes);
            memset(slabMem[i].get(), 0x5a, kSwitchCacheSlabBytes);
            slabPas[i] = kSlabBasePa + static_cast<uint64_t>(i) * kSlabStridePa;
            slabIds[i] = i + 100u;
        }
        for (uint32_t i = 0; i < initialSlabs; ++i)
            EXPECT_GE(registerPoolSlab(i), 0);
    }

    int32_t registerPoolSlab(uint32_t poolIdx)
    {
        const int32_t s = cache.addSlab(slabMem[poolIdx].get(), slabPas[poolIdx], &slabIds[poolIdx]);
        if (s >= 0)
            slabRegistered[poolIdx] = true;
        return s;
    }

    void markFreed(const SwitchCacheSlabInfo &info)
    {
        const uint32_t poolIdx = *static_cast<uint32_t *>(info.handle) - 100u;
        EXPECT_LT(poolIdx, slabRegistered.size());
        EXPECT_TRUE(slabRegistered[poolIdx]);
        EXPECT_EQ(info.va, slabMem[poolIdx].get());
        EXPECT_EQ(info.pa, slabPas[poolIdx]);
        slabRegistered[poolIdx] = false;
    }

    uint32_t registeredCount() const
    {
        uint32_t n = 0;
        for (const bool reg : slabRegistered)
            n += reg ? 1u : 0u;
        return n;
    }
};

void applyBatchToDisk(const SwitchBlockCache &cache, const SwitchCacheFlushBatch &batch, std::vector<uint8_t> &disk)
{
    for (uint32_t r = 0; r < batch.runCount; ++r) {
        const SwitchCacheFlushRun &run = batch.runs[r];
        EXPECT_EQ(run.sectorCount, run.blockCount * kSwitchCacheBlockSectors);
        for (uint32_t i = 0; i < run.blockCount; ++i) {
            const uint32_t slotIdx = batch.slots[run.slotOffset + i];
            const uint64_t b = run.lba512 / kSwitchCacheBlockSectors + i;
            EXPECT_EQ(cache.slotBlockIdx(slotIdx), b);
            const size_t diskOff = blockBytes(b);
            ASSERT_LE(diskOff + kSwitchCacheBlockBytes, disk.size());
            memcpy(disk.data() + diskOff, cache.slotVa(slotIdx), kSwitchCacheBlockBytes);
        }
    }
}

TEST(SwitchBlockCacheTest, InitValidationAndSlabGeometry)
{
    SwitchBlockCache cache;
    std::vector<SwitchCacheSlot> slots(static_cast<size_t>(kSwitchCacheSlabBlocks) * 2);
    std::vector<uint32_t> buckets(1024);
    std::vector<uint32_t> scratch(static_cast<size_t>(kSwitchCacheSlabBlocks) * 2);

    EXPECT_FALSE(cache.init(nullptr, buckets.data(), 1024, scratch.data()));
    EXPECT_FALSE(cache.init(slots.data(), nullptr, 1024, scratch.data()));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1000, scratch.data()));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1024, nullptr));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1024, scratch.data(), {0, 1, 60, 25}));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1024, scratch.data(), {33, 1, 60, 25}));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1024, scratch.data(), {2, 1, 0, 25}));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1024, scratch.data(), {2, 1, 101, 25}));
    EXPECT_FALSE(cache.init(slots.data(), buckets.data(), 1024, scratch.data(), {2, 1, 60, 101}));

    TestRig rig(2, 2, 1024, 1);
    EXPECT_EQ(rig.cache.activeSlabs(), 2u);
    EXPECT_EQ(rig.cache.liveSlots(), 2048u);
    EXPECT_EQ(rig.cache.freeSlots(), 2048u);
    EXPECT_EQ(rig.cache.addSlab(rig.slabMem[0].get(), rig.slabPas[0], &rig.slabIds[0]), -1);

    const std::vector<uint8_t> blk = makeBlock(42);
    ASSERT_EQ(rig.cache.writeSectors(blockLba(10), 8, blk.data()), kWriteOk);
    const SwitchCacheLookup hit = rig.cache.lookupBlock(10);
    ASSERT_TRUE(hit.hit());
    EXPECT_TRUE(hit.dirty);
    EXPECT_EQ(hit.va, rig.cache.slotVa(hit.slotIdx));
    EXPECT_EQ(hit.pa, rig.cache.slotPa(hit.slotIdx));
    const uint32_t slabIdx = hit.slotIdx >> kSwitchCacheSlabShift;
    const uint64_t offInSlab = static_cast<uint64_t>(hit.slotIdx & kSwitchCacheSlabMask) * kSwitchCacheBlockBytes;
    EXPECT_EQ(hit.pa, rig.slabPas[slabIdx] + offInSlab);
    EXPECT_EQ(memcmp(hit.va, blk.data(), kSwitchCacheBlockBytes), 0);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, ReadWriteHitMissAndOverlay)
{
    TestRig rig(2, 2, 1024, 1);
    const std::vector<uint8_t> w0 = makeBlock(101);
    const std::vector<uint8_t> w1 = makeBlock(102);
    const std::vector<uint8_t> w2 = makeBlock(103);

    ASSERT_EQ(rig.cache.writeSectors(0, 8, w0.data()), kWriteOk);
    ASSERT_EQ(rig.cache.writeSectors(16, 8, w2.data()), kWriteOk);
    EXPECT_TRUE(rig.cache.ingestCleanBlock(1, w1.data()));

    std::vector<uint8_t> readBuf(sectorBytes(10), 0xee);
    EXPECT_FALSE(rig.cache.readSectors(20, 10, readBuf.data()));
    for (const uint8_t byte : readBuf)
        EXPECT_EQ(byte, 0xee);

    // Unaligned read spanning block 0 (dirty), block 1 (clean), and block 2 (dirty).
    std::vector<uint8_t> span(sectorBytes(14), 0);
    ASSERT_TRUE(rig.cache.readSectors(5, 14, span.data()));
    EXPECT_EQ(memcmp(span.data(), w0.data() + sectorBytes(5), sectorBytes(3)), 0);
    EXPECT_EQ(memcmp(span.data() + sectorBytes(3), w1.data(), sectorBytes(8)), 0);
    EXPECT_EQ(memcmp(span.data() + sectorBytes(11), w2.data(), sectorBytes(3)), 0);

    // Overlay dirty blocks onto a simulated stale disk read spanning blocks 0..3.
    std::vector<uint8_t> diskRead(sectorBytes(32), 0x33);
    EXPECT_EQ(rig.cache.overlayDirtySectors(0, 32, diskRead.data()), 2u);
    EXPECT_EQ(memcmp(diskRead.data(), w0.data(), kSwitchCacheBlockBytes), 0);
    for (size_t i = kSwitchCacheBlockBytes; i < blockBytes(2); ++i)
        EXPECT_EQ(diskRead[i], 0x33);
    EXPECT_EQ(memcmp(diskRead.data() + blockBytes(2), w2.data(), kSwitchCacheBlockBytes), 0);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, PartialSectorWritesAndAtomicity)
{
    TestRig rig(2, 2, 1024, 1);

    // Multi-block write ending in a partial uncached block must fail atomically with zero mutation.
    const std::vector<uint8_t> multi = makeSectors(10, 77);
    EXPECT_EQ(rig.cache.writeSectors(0, 10, multi.data()), kWritePartialMiss);
    EXPECT_EQ(rig.cache.dirtySlots(), 0u);
    EXPECT_FALSE(rig.cache.lookupBlock(0).hit());

    // Partial write on clean cached block upgrades to dirty and preserves untouched sectors.
    const std::vector<uint8_t> base = makeBlock(200);
    ASSERT_TRUE(rig.cache.ingestCleanBlock(5, base.data()));
    const std::vector<uint8_t> patch1 = makeSectors(2, 201);
    ASSERT_EQ(rig.cache.writeSectors(blockLba(5) + 2, 2, patch1.data()), kWriteOk);

    std::vector<uint8_t> expected1 = base;
    memcpy(expected1.data() + sectorBytes(2), patch1.data(), sectorBytes(2));
    std::vector<uint8_t> out(kSwitchCacheBlockBytes);
    ASSERT_TRUE(rig.cache.readSectors(blockLba(5), 8, out.data()));
    EXPECT_EQ(out, expected1);

    // Partial write in same epoch mutates in place; after seal, partial write supersedes cleanly.
    const std::vector<uint8_t> patch2 = makeSectors(1, 202);
    ASSERT_EQ(rig.cache.writeSectors(blockLba(5) + 7, 1, patch2.data()), kWriteOk);
    memcpy(expected1.data() + sectorBytes(7), patch2.data(), sectorBytes(1));
    EXPECT_EQ(rig.cache.dirtySlots(), 1u);

    const uint64_t ep1 = rig.cache.sealBarrierEpoch();
    EXPECT_EQ(ep1, 1u);

    const std::vector<uint8_t> patch3 = makeSectors(3, 203);
    ASSERT_EQ(rig.cache.writeSectors(blockLba(5) + 3, 3, patch3.data()), kWriteOk);
    EXPECT_EQ(rig.cache.dirtySlots(), 2u);

    std::vector<uint8_t> expected2 = expected1;
    memcpy(expected2.data() + sectorBytes(3), patch3.data(), sectorBytes(3));
    ASSERT_TRUE(rig.cache.readSectors(blockLba(5), 8, out.data()));
    EXPECT_EQ(out, expected2);

    // Flushing epoch 1 must emit expected1 (exact pre-barrier snapshot), NOT expected2.
    SwitchCacheFlushRun runs[4];
    uint32_t slotIds[8];
    SwitchCacheFlushBatch batch = {runs, 4, 0, slotIds, 8, 0, 0, false};
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_EQ(batch.epoch, 1u);
    EXPECT_TRUE(batch.epochComplete);
    ASSERT_EQ(batch.slotCount, 1u);
    EXPECT_EQ(memcmp(rig.cache.slotVa(batch.slots[0]), expected1.data(), kSwitchCacheBlockBytes), 0);
    EXPECT_TRUE(rig.cache.completeFlush(batch, true));
    EXPECT_EQ(rig.cache.flushedEpochId(), 1u);

    // Newest read still serves epoch 2's expected2.
    ASSERT_TRUE(rig.cache.readSectors(blockLba(5), 8, out.data()));
    EXPECT_EQ(out, expected2);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, OverwriteCancellationBackpressureAndSelfEvictionImmunity)
{
    TestRig rig(1, 1, 2048, 1, 60, 25);
    const uint32_t highWater = (kSwitchCacheSlabBlocks * 60u) / 100u;

    std::vector<uint8_t> lastData(kSwitchCacheBlockBytes);
    for (uint32_t i = 0; i < 50; ++i) {
        lastData = makeBlock(1000ULL + i);
        ASSERT_EQ(rig.cache.writeSectors(0, 8, lastData.data()), kWriteOk);
    }
    EXPECT_EQ(rig.cache.dirtySlots(), 1u);
#if SWITCH_BLOCK_CACHE_STATS
    EXPECT_EQ(rig.cache.stats().writeOverwriteCancelled, 49u);
#endif

    // Fill right up to the dirty high watermark.
    for (uint32_t b = 1; b < highWater; ++b) {
        const std::vector<uint8_t> blk = makeBlock(2000ULL + b);
        ASSERT_EQ(rig.cache.writeSectors(blockLba(b), 8, blk.data()), kWriteOk);
    }
    EXPECT_EQ(rig.cache.dirtySlots(), highWater);

    // New block must hit kWriteCacheFull without mutating cache.
    const std::vector<uint8_t> extra = makeBlock(9999);
    EXPECT_EQ(rig.cache.writeSectors(blockLba(highWater), 8, extra.data()), kWriteCacheFull);
    EXPECT_FALSE(rig.cache.lookupBlock(highWater).hit());

    // Overwriting an already-dirty currentEpoch block still succeeds at watermark.
    ASSERT_EQ(rig.cache.writeSectors(0, 8, extra.data()), kWriteOk);
    std::vector<uint8_t> readBack(kSwitchCacheBlockBytes);
    ASSERT_TRUE(rig.cache.readSectors(0, 8, readBack.data()));
    EXPECT_EQ(readBack, extra);
    EXPECT_EQ(rig.cache.check(), nullptr);

    // Self-eviction immunity: 100% watermark so only 1 clean slot remains (block 2001).
    TestRig tight(1, 1, 2048, 1, 100, 25);
    for (uint32_t b = 0; b < kSwitchCacheSlabBlocks - 1; ++b) {
        const std::vector<uint8_t> blk = makeBlock(3000ULL + b);
        ASSERT_EQ(tight.cache.writeSectors(blockLba(b), 8, blk.data()), kWriteOk);
    }
    const std::vector<uint8_t> cleanBlk = makeBlock(4001);
    ASSERT_TRUE(tight.cache.ingestCleanBlock(2001, cleanBlk.data()));
    EXPECT_EQ(tight.cache.freeSlots(), 0u);
    EXPECT_EQ(tight.cache.probationSlots(), 1u);

    // Write spanning miss block 2000 (full) + clean block 2001 (partial): must NOT evict 2001!
    const std::vector<uint8_t> span = makeSectors(10, 4002);
    EXPECT_EQ(tight.cache.writeSectors(blockLba(2000), 10, span.data()), kWriteCacheFull);
    ASSERT_TRUE(tight.cache.readSectors(blockLba(2001), 8, readBack.data()));
    EXPECT_EQ(readBack, cleanBlk);
    EXPECT_EQ(tight.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, DiscardCancellationDeferredOlderEpochAndInFlightFlush)
{
    TestRig rig(2, 2, 2048, 1);
    const std::vector<uint8_t> d0 = makeBlock(10);
    const std::vector<uint8_t> d1 = makeBlock(11);
    const std::vector<uint8_t> d2 = makeBlock(12);
    const std::vector<uint8_t> c3 = makeBlock(13);

    ASSERT_EQ(rig.cache.writeSectors(0, 8, d0.data()), kWriteOk);
    ASSERT_EQ(rig.cache.sealBarrierEpoch(), 1u);
    ASSERT_EQ(rig.cache.writeSectors(8, 8, d1.data()), kWriteOk);
    ASSERT_EQ(rig.cache.writeSectors(16, 8, d2.data()), kWriteOk);
    ASSERT_TRUE(rig.cache.ingestCleanBlock(3, c3.data()));

    // Unaligned discard [2, 26) completely covers blocks 1 and 2, NOT block 0 (partial) or block 3 (partial).
    const SwitchCacheDiscardResult r1 = rig.cache.discardSectors(2, 24);
    EXPECT_EQ(r1.cancelledDirty, 2u);
    EXPECT_EQ(r1.invalidatedClean, 0u);
    EXPECT_EQ(r1.deferredOlderEpoch, 0u);
    EXPECT_TRUE(rig.cache.lookupBlock(0).hit());
    EXPECT_FALSE(rig.cache.lookupBlock(1).hit());
    EXPECT_FALSE(rig.cache.lookupBlock(2).hit());
    EXPECT_TRUE(rig.cache.lookupBlock(3).hit());

    // Discard block 0 (older sealed epoch 1) and block 3 (clean).
    const SwitchCacheDiscardResult r2 = rig.cache.discardSectors(0, 8);
    EXPECT_EQ(r2.deferredOlderEpoch, 1u);
    const SwitchCacheDiscardResult r3 = rig.cache.discardSectors(24, 8);
    EXPECT_EQ(r3.invalidatedClean, 1u);
    EXPECT_FALSE(rig.cache.lookupBlock(0).hit());
    EXPECT_FALSE(rig.cache.lookupBlock(3).hit());

    // Pending discards must wait for sealed epoch 1 to flush before popping.
    uint64_t discLba = 0;
    uint32_t discSects = 0;
    EXPECT_FALSE(rig.cache.popReadyDiscard(&discLba, &discSects));

    // Overwrite block 1 before discard pops: must cancel block 1 from pending discard.
    ASSERT_EQ(rig.cache.writeSectors(8, 8, d1.data()), kWriteOk);

    // Flush epoch 1: block 0's pre-barrier snapshot still flushes, then frees without entering clean cache.
    SwitchCacheFlushRun runs[4];
    uint32_t slotIds[8];
    SwitchCacheFlushBatch batch = {runs, 4, 0, slotIds, 8, 0, 0, false};
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_EQ(batch.epoch, 1u);
    EXPECT_EQ(runs[0].lba512, 0u);
    EXPECT_EQ(memcmp(rig.cache.slotVa(batch.slots[0]), d0.data(), kSwitchCacheBlockBytes), 0);
    EXPECT_TRUE(rig.cache.completeFlush(batch, true));
    EXPECT_FALSE(rig.cache.lookupBlock(0).hit());

    // Ready discards pop now and must NOT contain overwritten block 1 (LBA 8).
    uint32_t popped = 0;
    while (rig.cache.popReadyDiscard(&discLba, &discSects)) {
        ++popped;
        EXPECT_FALSE(discLba <= 8 && discLba + discSects > 8);
    }
    EXPECT_GE(popped, 2u);

    // Discard an in-flight kFlushing block in currentEpoch and complete with failure: must free cleanly.
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_EQ(rig.cache.flushingSlots(), 1u);
    const SwitchCacheDiscardResult r4 = rig.cache.discardSectors(8, 8);
    EXPECT_EQ(r4.cancelledDirty, 1u);
    EXPECT_FALSE(rig.cache.popReadyDiscard(&discLba, &discSects));
    EXPECT_FALSE(rig.cache.completeFlush(batch, false));
    EXPECT_EQ(rig.cache.dirtySlots(), 0u);
    EXPECT_EQ(rig.cache.flushingSlots(), 0u);
    EXPECT_TRUE(rig.cache.popReadyDiscard(&discLba, &discSects));

    // Large discard (> totalSlotCap) uses the bounded slot-scan path.
    ASSERT_EQ(rig.cache.writeSectors(blockLba(1000), 8, d0.data()), kWriteOk);
    const SwitchCacheDiscardResult r5 = rig.cache.discardSectors(0, 100000u * 8u);
    EXPECT_EQ(r5.cancelledDirty, 1u);
    EXPECT_EQ(rig.cache.dirtySlots(), 0u);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, TwoQScanResistanceProtectsHotMetadata)
{
    TestRig rig(2, 2, 4096, 1, 60, 25);
    constexpr uint32_t kHotCount = 512;

    // Ingest 512 hot metadata blocks and read each once to promote probation -> protected.
    for (uint32_t b = 0; b < kHotCount; ++b) {
        const std::vector<uint8_t> blk = makeBlock(50000ULL + b);
        ASSERT_TRUE(rig.cache.ingestCleanBlock(b, blk.data()));
    }
    EXPECT_EQ(rig.cache.probationSlots(), kHotCount);
    EXPECT_EQ(rig.cache.protectedSlots(), 0u);

    for (uint32_t b = 0; b < kHotCount; ++b)
        ASSERT_TRUE(rig.cache.lookupBlock(b).hit());
    EXPECT_EQ(rig.cache.protectedSlots(), kHotCount);
    EXPECT_EQ(rig.cache.probationSlots(), 0u);

    // Stream 10,000 sequential blocks (nearly 5x total cache size).
    std::vector<uint8_t> streamBlk(kSwitchCacheBlockBytes);
    for (uint32_t i = 0; i < 10000; ++i) {
        fillPattern(streamBlk.data(), streamBlk.size(), 90000ULL + i);
        ASSERT_TRUE(rig.cache.ingestCleanBlock(10000ULL + i, streamBlk.data()));
    }

    // Every hot metadata block must survive the sequential scan intact.
    std::vector<uint8_t> out(kSwitchCacheBlockBytes);
    for (uint32_t b = 0; b < kHotCount; ++b) {
        ASSERT_TRUE(rig.cache.readSectors(blockLba(b), 8, out.data()));
        EXPECT_EQ(out, makeBlock(50000ULL + b));
    }
    EXPECT_EQ(rig.cache.protectedSlots(), kHotCount);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, GapHarvestNeverClobbersDirtyOrFlushing)
{
    TestRig rig(2, 2, 2048, 1);
    const std::vector<uint8_t> dirtyA = makeBlock(6001);
    const std::vector<uint8_t> flushB = makeBlock(6002);
    const std::vector<uint8_t> cleanC = makeBlock(6003);

    ASSERT_EQ(rig.cache.writeSectors(blockLba(1), 8, flushB.data()), kWriteOk);
    SwitchCacheFlushRun runs[4];
    uint32_t slotIds[4];
    SwitchCacheFlushBatch batch = {runs, 4, 0, slotIds, 4, 0, 0, false};
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);

    ASSERT_EQ(rig.cache.writeSectors(0, 8, dirtyA.data()), kWriteOk);
    ASSERT_TRUE(rig.cache.ingestCleanBlock(2, cleanC.data()));

    // Gap-harvest 5 blocks (0..4) containing stale disk bytes.
    const std::vector<uint8_t> staleDisk = makeSectors(5 * 8, 6999);
    const uint32_t inserted = rig.cache.ingestCleanSectors(0, 5 * 8, staleDisk.data());
    EXPECT_EQ(inserted, 2u);

    std::vector<uint8_t> out(kSwitchCacheBlockBytes);
    ASSERT_TRUE(rig.cache.readSectors(0, 8, out.data()));
    EXPECT_EQ(out, dirtyA);
    ASSERT_TRUE(rig.cache.readSectors(8, 8, out.data()));
    EXPECT_EQ(out, flushB);
    EXPECT_EQ(rig.cache.probationSlots(), 3u);
    EXPECT_EQ(rig.cache.protectedSlots(), 0u);
    ASSERT_TRUE(rig.cache.readSectors(blockLba(3), 8, out.data()));
    EXPECT_EQ(memcmp(out.data(), staleDisk.data() + blockBytes(3), kSwitchCacheBlockBytes), 0);

    rig.cache.completeFlush(batch, true);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, AuSortedSequentialFlushAndZeroCopyPa)
{
    TestRig rig(2, 2, 4096, 1);

    // Write 268 blocks across AU boundaries (auSectors = 64 => 8 blocks/AU) in scrambled order.
    std::vector<uint64_t> blocks;
    for (uint64_t b = 4; b < 12; ++b)
        blocks.push_back(b);
    for (uint64_t b = 100; b < 360; b += 2)
        blocks.push_back(b);
    for (uint64_t b = 101; b < 360; b += 2)
        blocks.push_back(b);

    std::mt19937_64 rng(0x12345678ULL);
    std::shuffle(blocks.begin(), blocks.end(), rng);
    for (const uint64_t b : blocks) {
        const std::vector<uint8_t> data = makeBlock(70000ULL + b);
        ASSERT_EQ(rig.cache.writeSectors(blockLba(b), 8, data.data()), kWriteOk);
    }
    ASSERT_EQ(rig.cache.sealBarrierEpoch(), 1u);

    constexpr uint32_t kAuSectors = 64;
    constexpr uint32_t kMaxRunSectors = 32;
    SwitchCacheFlushRun runs[64];
    uint32_t slotIds[128];
    uint64_t prevEndLba = 0;
    uint32_t totalFlushed = 0;
    bool sawEpochComplete = false;

    while (rig.cache.flushedEpochId() < 1) {
        SwitchCacheFlushBatch batch = {runs, 64, 0, slotIds, 128, 0, 0, false};
        const uint32_t n = rig.cache.extractFlushRuns(&batch, kMaxRunSectors, kAuSectors);
        ASSERT_GT(n, 0u);
        EXPECT_EQ(batch.epoch, 1u);
        for (uint32_t r = 0; r < n; ++r) {
            const SwitchCacheFlushRun &run = runs[r];
            EXPECT_GE(run.lba512, prevEndLba);
            EXPECT_LE(run.sectorCount, kMaxRunSectors);
            EXPECT_EQ(run.lba512 / kAuSectors, (run.lba512 + run.sectorCount - 1) / kAuSectors);
            for (uint32_t i = 0; i < run.blockCount; ++i) {
                const uint32_t s = batch.slots[run.slotOffset + i];
                const uint64_t b = run.lba512 / 8 + i;
                EXPECT_EQ(rig.cache.slotBlockIdx(s), b);
                EXPECT_EQ(memcmp(rig.cache.slotVa(s), makeBlock(70000ULL + b).data(), kSwitchCacheBlockBytes), 0);
                const uint32_t slabIdx = s >> kSwitchCacheSlabShift;
                const uint64_t expectedPa =
                    rig.slabPas[slabIdx] + static_cast<uint64_t>(s & kSwitchCacheSlabMask) * kSwitchCacheBlockBytes;
                EXPECT_EQ(rig.cache.slotPa(s), expectedPa);
            }
            prevEndLba = run.lba512 + run.sectorCount;
            totalFlushed += run.blockCount;
        }
        sawEpochComplete = batch.epochComplete;
        const bool advanced = rig.cache.completeFlush(batch, true);
        EXPECT_EQ(advanced, sawEpochComplete);
        EXPECT_EQ(rig.cache.check(), nullptr);
    }
    EXPECT_TRUE(sawEpochComplete);
    EXPECT_EQ(totalFlushed, blocks.size());
}

TEST(SwitchBlockCacheTest, FlushErrorRetryAndBackgroundSealRace)
{
    TestRig rig(2, 2, 2048, 1);
    const std::vector<uint8_t> v1 = makeBlock(8001);
    const std::vector<uint8_t> v2 = makeBlock(8002);
    const std::vector<uint8_t> v3 = makeBlock(8003);

    // Unsealed background flush + same-epoch overwrite + failure -> superseded old slot freed, no dup blockIdx.
    ASSERT_EQ(rig.cache.writeSectors(0, 8, v1.data()), kWriteOk);
    SwitchCacheFlushRun runs[4];
    uint32_t slotIds[8];
    SwitchCacheFlushBatch batch = {runs, 4, 0, slotIds, 8, 0, 0, false};
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_FALSE(batch.epochComplete);

    ASSERT_EQ(rig.cache.writeSectors(0, 8, v2.data()), kWriteOk);
    EXPECT_FALSE(rig.cache.completeFlush(batch, false));
    EXPECT_EQ(rig.cache.dirtySlots(), 1u);
    EXPECT_EQ(rig.cache.check(), nullptr);

    // Background flush completes after sealBarrierEpoch() arrives mid-flight -> completeFlush returns true!
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_FALSE(batch.epochComplete);
    EXPECT_EQ(rig.cache.sealBarrierEpoch(), 1u);
    ASSERT_EQ(rig.cache.writeSectors(0, 8, v3.data()), kWriteOk);
    EXPECT_TRUE(rig.cache.completeFlush(batch, true));
    EXPECT_EQ(rig.cache.flushedEpochId(), 1u);
    EXPECT_EQ(rig.cache.dirtySlots(), 1u);

    // Sealed epoch 2 fails first flush and succeeds on retry.
    EXPECT_EQ(rig.cache.sealBarrierEpoch(), 2u);
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_TRUE(batch.epochComplete);
    EXPECT_FALSE(rig.cache.completeFlush(batch, false));
    EXPECT_EQ(rig.cache.flushedEpochId(), 1u);
    ASSERT_EQ(rig.cache.extractFlushRuns(&batch, 1024, 0), 1u);
    EXPECT_EQ(memcmp(rig.cache.slotVa(batch.slots[0]), v3.data(), kSwitchCacheBlockBytes), 0);
    EXPECT_TRUE(rig.cache.completeFlush(batch, true));
    EXPECT_EQ(rig.cache.flushedEpochId(), 2u);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, DynamicSlabShrinkMigrationAndReclaim)
{
    TestRig rig(8, 8, 8192, 4, 80, 25);

    // Fill slabs 0..7 with clean and dirty blocks across multiple epochs.
    for (uint32_t b = 0; b < 5000; ++b)
        ASSERT_TRUE(rig.cache.ingestCleanBlock(b, makeBlock(100000ULL + b).data()));
    for (uint32_t b = 5000; b < 5300; ++b)
        ASSERT_EQ(rig.cache.writeSectors(blockLba(b), 8, makeBlock(200000ULL + b).data()), kWriteOk);
    ASSERT_EQ(rig.cache.sealBarrierEpoch(), 1u);

    // Extract 16 blocks (5000..5015) into kFlushing before shrinking.
    SwitchCacheFlushRun runs[16];
    uint32_t slotIds[16];
    SwitchCacheFlushBatch batch = {runs, 16, 0, slotIds, 16, 0, 0, false};
    ASSERT_GT(rig.cache.extractFlushRuns(&batch, 1024, 0), 0u);
    ASSERT_EQ(batch.slotCount, 16u);

    // Supersede blocks 5100..5149 in epoch 2.
    for (uint32_t b = 5100; b < 5150; ++b)
        ASSERT_EQ(rig.cache.writeSectors(blockLba(b), 8, makeBlock(300000ULL + b).data()), kWriteOk);

    // Request shrink below floor (1 < minSlabs=4): must clamp to 4 active slabs.
    SwitchCacheSlabInfo freed[8];
    const uint32_t firstFreed = rig.cache.shrinkToSlabs(1, freed, 8);
    EXPECT_EQ(rig.cache.activeSlabs(), 4u);
    EXPECT_EQ(firstFreed, 3u);
    EXPECT_TRUE(rig.cache.hasDrainingSlabs());
    EXPECT_EQ(rig.cache.drainingDirtySlots(), 16u);
    for (uint32_t i = 0; i < firstFreed; ++i)
        rig.markFreed(freed[i]);
    EXPECT_EQ(rig.cache.check(), nullptr);

    // Complete in-flight flush to disk and reclaim the last draining slab.
    std::vector<uint8_t> flushDisk(blockBytes(5400), 0);
    applyBatchToDisk(rig.cache, batch, flushDisk);
    rig.cache.completeFlush(batch, true);
    const uint32_t secondFreed = rig.cache.reclaimDrainedSlabs(freed, 8);
    EXPECT_EQ(secondFreed, 1u);
    for (uint32_t i = 0; i < secondFreed; ++i)
        rig.markFreed(freed[i]);
    EXPECT_EQ(rig.cache.activeSlabs(), 4u);
    EXPECT_FALSE(rig.cache.hasDrainingSlabs());
    EXPECT_EQ(rig.registeredCount(), 4u);

    // Flushed 5000..5015 are durable on flushDisk; remaining 5016..5299 migrated cleanly into active slabs 0..3.
    for (uint32_t b = 5000; b < 5016; ++b) {
        EXPECT_EQ(memcmp(flushDisk.data() + blockBytes(b), makeBlock(200000ULL + b).data(), kSwitchCacheBlockBytes), 0);
    }
    std::vector<uint8_t> out(kSwitchCacheBlockBytes);
    for (uint32_t b = 5016; b < 5300; ++b) {
        ASSERT_TRUE(rig.cache.readSectors(blockLba(b), 8, out.data()));
        const uint64_t seed = (b >= 5100 && b < 5150) ? (300000ULL + b) : (200000ULL + b);
        EXPECT_EQ(out, makeBlock(seed));
    }

    // Finish flushing epoch 1: migrated superseded snapshots for 5100..5149 must still carry epoch 1 bytes.
    std::vector<SwitchCacheFlushRun> e1Runs(64);
    std::vector<uint32_t> e1Slots(512);
    while (rig.cache.flushedEpochId() < 1) {
        SwitchCacheFlushBatch e1Batch = {e1Runs.data(), 64, 0, e1Slots.data(), 512, 0, 0, false};
        ASSERT_GT(rig.cache.extractFlushRuns(&e1Batch, 4096, 0), 0u);
        applyBatchToDisk(rig.cache, e1Batch, flushDisk);
        rig.cache.completeFlush(e1Batch, true);
    }
    for (uint32_t b = 5000; b < 5300; ++b) {
        EXPECT_EQ(memcmp(flushDisk.data() + blockBytes(b), makeBlock(200000ULL + b).data(), kSwitchCacheBlockBytes), 0);
    }

    // Now test unmigratable dirty blocks during shrink (active slabs full of dirty blocks).
    TestRig fullRig(6, 6, 8192, 4, 90, 25);
    for (uint32_t b = 0; b < 4500; ++b)
        ASSERT_EQ(fullRig.cache.writeSectors(blockLba(b), 8, makeBlock(400000ULL + b).data()), kWriteOk);
    ASSERT_EQ(fullRig.cache.sealBarrierEpoch(), 1u);

    const uint32_t imm = fullRig.cache.shrinkToSlabs(4, freed, 6);
    for (uint32_t i = 0; i < imm; ++i)
        fullRig.markFreed(freed[i]);
    EXPECT_EQ(fullRig.cache.activeSlabs(), 4u);
    EXPECT_TRUE(fullRig.cache.hasDrainingSlabs());
    EXPECT_GT(fullRig.cache.drainingDirtySlots(), 0u);
    EXPECT_EQ(fullRig.cache.check(), nullptr);

    std::vector<uint8_t> disk(blockBytes(4600), 0);
    std::vector<SwitchCacheFlushRun> fRuns(256);
    std::vector<uint32_t> fSlots(512);
    while (fullRig.cache.needsFlush()) {
        SwitchCacheFlushBatch fb = {fRuns.data(), 256, 0, fSlots.data(), 512, 0, 0, false};
        ASSERT_GT(fullRig.cache.extractFlushRuns(&fb, 2048, 65536), 0u);
        applyBatchToDisk(fullRig.cache, fb, disk);
        fullRig.cache.completeFlush(fb, true);
    }
    const uint32_t post = fullRig.cache.reclaimDrainedSlabs(freed, 6);
    for (uint32_t i = 0; i < post; ++i)
        fullRig.markFreed(freed[i]);
    EXPECT_FALSE(fullRig.cache.hasDrainingSlabs());
    EXPECT_EQ(fullRig.registeredCount(), 4u);
    for (uint32_t b = 0; b < 4500; ++b) {
        EXPECT_EQ(memcmp(disk.data() + blockBytes(b), makeBlock(400000ULL + b).data(), kSwitchCacheBlockBytes), 0);
    }
    EXPECT_EQ(fullRig.cache.check(), nullptr);
}

TEST(SwitchBlockCacheTest, SimulatedPowerLossCrashConsistency)
{
    constexpr uint32_t kBlocks = 64;
    constexpr uint32_t kEpochs = 6;
    TestRig rig(2, 2, 2048, 1);

    // Every block stores a tagged 4 KiB payload whose first 8 bytes encode (epoch << 32 | blockIdx).
    const auto makeTagged = [](uint64_t epochTag, uint64_t blockIdx, uint64_t salt) {
        std::vector<uint8_t> blk = makeBlock(epochTag * 100000ULL + blockIdx * 13ULL + salt);
        const uint64_t header = (epochTag << 32) | blockIdx;
        memcpy(blk.data(), &header, sizeof(header));
        return blk;
    };

    std::vector<uint8_t> durableDisk(blockBytes(kBlocks), 0);
    std::vector<uint8_t> cardVolatile(blockBytes(kBlocks), 0);
    std::vector<std::vector<uint8_t>> snapshots(kEpochs + 1);
    std::vector<uint8_t> golden(blockBytes(kBlocks), 0);
    snapshots[0] = golden;

    std::mt19937_64 rng(0xcafebabeULL);
    for (uint32_t ep = 1; ep <= kEpochs; ++ep) {
        for (uint32_t w = 0; w < 18; ++w) {
            const uint64_t b = (w < 10) ? (static_cast<uint64_t>(w) * 3) : (rng() % (kBlocks - 1));
            const std::vector<uint8_t> blk = makeTagged(ep, b, w);
            ASSERT_EQ(rig.cache.writeSectors(blockLba(b), 8, blk.data()), kWriteOk);
            memcpy(golden.data() + blockBytes(b), blk.data(), kSwitchCacheBlockBytes);

            if (w % 4 == 0) {
                const std::vector<uint8_t> part = makeSectors(2, static_cast<uint64_t>(ep) * 7000ULL + w);
                ASSERT_EQ(rig.cache.writeSectors(blockLba(b) + 1, 2, part.data()), kWriteOk);
                memcpy(golden.data() + blockBytes(b) + sectorBytes(1), part.data(), sectorBytes(2));
            }
        }
        // Dedicated block 63: full write in epoch 1, then cross-epoch partial-only overwrites in epochs 2..6.
        constexpr uint64_t kCrossBlock = kBlocks - 1;
        if (ep == 1) {
            const std::vector<uint8_t> initBlk = makeTagged(1, kCrossBlock, 777);
            ASSERT_EQ(rig.cache.writeSectors(blockLba(kCrossBlock), 8, initBlk.data()), kWriteOk);
            memcpy(golden.data() + blockBytes(kCrossBlock), initBlk.data(), kSwitchCacheBlockBytes);
        } else {
            const std::vector<uint8_t> crossPart = makeSectors(2, static_cast<uint64_t>(ep) * 9999ULL);
            ASSERT_EQ(rig.cache.writeSectors(blockLba(kCrossBlock) + 4, 2, crossPart.data()), kWriteOk);
            memcpy(golden.data() + blockBytes(kCrossBlock) + sectorBytes(4), crossPart.data(), sectorBytes(2));
        }
        ASSERT_EQ(rig.cache.sealBarrierEpoch(), ep);
        snapshots[ep] = golden;
        EXPECT_EQ(rig.cache.check(), nullptr);
    }

    // Flush in tiny batches (max 2 runs, 3 blocks) with periodic flush errors; verify crash invariant at EVERY step.
    SwitchCacheFlushRun runs[2];
    uint32_t slotIds[3];
    uint32_t durableEpoch = 0;
    uint32_t step = 0;

    while (rig.cache.flushedEpochId() < kEpochs) {
        SwitchCacheFlushBatch batch = {runs, 2, 0, slotIds, 3, 0, 0, false};
        const uint32_t n = rig.cache.extractFlushRuns(&batch, 16, 64);
        ASSERT_GT(n, 0u);
        EXPECT_EQ(batch.epoch, durableEpoch + 1);

        ++step;
        if (step % 7 == 0) {
            EXPECT_FALSE(rig.cache.completeFlush(batch, false));
            EXPECT_EQ(durableDisk, snapshots[durableEpoch]);
            EXPECT_EQ(rig.cache.check(), nullptr);
            continue;
        }

        // Write each run one by one to cardVolatile, checking crash invariants after EVERY single run!
        for (uint32_t r = 0; r < batch.runCount; ++r) {
            const SwitchCacheFlushRun &run = batch.runs[r];
            for (uint32_t i = 0; i < run.blockCount; ++i) {
                const uint32_t s = batch.slots[run.slotOffset + i];
                const uint64_t b = run.lba512 / 8 + i;
                memcpy(cardVolatile.data() + blockBytes(b), rig.cache.slotVa(s), kSwitchCacheBlockBytes);
            }
            EXPECT_EQ(durableDisk, snapshots[durableEpoch]);
            for (uint32_t b = 0; b < kBlocks; ++b) {
                uint64_t header = 0;
                memcpy(&header, cardVolatile.data() + blockBytes(b), sizeof(header));
                const uint64_t tagEpoch = header >> 32;
                EXPECT_LE(tagEpoch, durableEpoch + 1);
            }
        }

        const bool advanced = rig.cache.completeFlush(batch, true);
        EXPECT_EQ(advanced, batch.epochComplete);
        if (advanced) {
            durableDisk = cardVolatile;
            ++durableEpoch;
            EXPECT_EQ(durableDisk, snapshots[durableEpoch]);
        } else {
            EXPECT_EQ(durableDisk, snapshots[durableEpoch]);
        }
        EXPECT_EQ(rig.cache.check(), nullptr);
    }

    EXPECT_EQ(durableEpoch, kEpochs);
    EXPECT_EQ(durableDisk, snapshots[kEpochs]);
    EXPECT_EQ(rig.cache.dirtySlots(), 0u);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

struct FuzzModel {
    static constexpr uint32_t kBlocks = 512;
    static constexpr uint32_t kSectors = kBlocks * kSwitchCacheBlockSectors;
    TestRig rig;
    std::vector<uint8_t> golden;
    std::vector<uint8_t> disk;
    std::vector<uint8_t> validSector;
    std::mt19937_64 rng;

    FuzzModel()
        : rig(6, 4, 2048, 2, 60, 25), golden(blockBytes(kBlocks), 0), disk(blockBytes(kBlocks), 0),
          validSector(kSectors, 1), rng(0x5eed12345678ULL)
    {
        fillPattern(golden.data(), golden.size(), 1);
        disk = golden;
    }

    void doFlushStep(bool allowFail)
    {
        SwitchCacheFlushRun runs[16];
        uint32_t slotIds[32];
        SwitchCacheFlushBatch batch = {runs, 16, 0, slotIds, 32, 0, 0, false};
        const uint32_t maxSects = 8u * (1u + static_cast<uint32_t>(rng() % 8));
        const uint32_t auSects = (rng() % 2 == 0) ? 64u : 0u;
        if (!rig.cache.extractFlushRuns(&batch, maxSects, auSects))
            return;
        const bool ok = !allowFail || (rng() % 10 != 0);
        if (ok)
            applyBatchToDisk(rig.cache, batch, disk);
        rig.cache.completeFlush(batch, ok);
    }

    void doWrite()
    {
        const bool aligned = (rng() % 4 != 0);
        const uint32_t lba = aligned ? static_cast<uint32_t>((rng() % (kBlocks - 4)) * 8)
                                     : static_cast<uint32_t>(rng() % (kSectors - 24));
        const uint32_t sects =
            aligned ? static_cast<uint32_t>((1 + rng() % 4) * 8) : static_cast<uint32_t>(1 + rng() % 16);
        const std::vector<uint8_t> data = makeSectors(sects, rng());
        const SwitchCacheWriteResult res = rig.cache.writeSectors(lba, sects, data.data());
        if (res == kWriteOk) {
            memcpy(golden.data() + sectorBytes(lba), data.data(), data.size());
            for (uint32_t s = 0; s < sects; ++s)
                validSector[lba + s] = 1;
            return;
        }
        if (res == kWritePartialMiss) {
            const uint32_t firstB = lba / 8;
            const uint32_t lastB = (lba + sects - 1) / 8;
            for (uint32_t b = firstB; b <= lastB; ++b)
                rig.cache.ingestCleanBlock(b, disk.data() + blockBytes(b));
            if (rig.cache.writeSectors(lba, sects, data.data()) == kWriteOk) {
                memcpy(golden.data() + sectorBytes(lba), data.data(), data.size());
                for (uint32_t s = 0; s < sects; ++s)
                    validSector[lba + s] = 1;
            }
        } else if (res == kWriteCacheFull) {
            doFlushStep(false);
        }
    }

    void doRead()
    {
        const uint32_t lba = static_cast<uint32_t>(rng() % (kSectors - 24));
        const uint32_t sects = static_cast<uint32_t>(1 + rng() % 16);
        std::vector<uint8_t> buf(sectorBytes(sects), 0xcc);
        if (!rig.cache.readSectors(lba, sects, buf.data())) {
            memcpy(buf.data(), disk.data() + sectorBytes(lba), buf.size());
            rig.cache.overlayDirtySectors(lba, sects, buf.data());
            rig.cache.ingestCleanSectors(lba, sects, disk.data() + sectorBytes(lba));
        }
        for (uint32_t s = 0; s < sects; ++s) {
            if (!validSector[lba + s])
                continue;
            ASSERT_EQ(
                memcmp(buf.data() + sectorBytes(s), golden.data() + sectorBytes(lba + s), kSwitchCacheSectorBytes), 0);
        }
    }

    void doDiscard()
    {
        const uint32_t lba = static_cast<uint32_t>(rng() % (kSectors - 32));
        const uint32_t sects = static_cast<uint32_t>(1 + rng() % 32);
        rig.cache.discardSectors(lba, sects);
        const uint32_t firstB = (lba + 7) / 8;
        const uint32_t endB = (lba + sects) / 8;
        for (uint32_t b = firstB; b < endB; ++b) {
            for (uint32_t k = 0; k < 8; ++k)
                validSector[b * 8 + k] = 0;
        }
        uint64_t popLba = 0;
        uint32_t popSects = 0;
        while (rig.cache.popReadyDiscard(&popLba, &popSects)) {
            for (uint32_t s = 0; s < popSects; ++s)
                EXPECT_EQ(validSector[popLba + s], 0u);
        }
    }

    void doShrinkOrGrow()
    {
        SwitchCacheSlabInfo freed[6];
        if (rng() % 2 == 0) {
            const uint32_t target = 2u + static_cast<uint32_t>(rng() % 4);
            const uint32_t n = rig.cache.shrinkToSlabs(target, freed, 6);
            for (uint32_t i = 0; i < n; ++i)
                rig.markFreed(freed[i]);
        } else {
            const uint32_t n = rig.cache.reclaimDrainedSlabs(freed, 6);
            for (uint32_t i = 0; i < n; ++i)
                rig.markFreed(freed[i]);
            for (uint32_t i = 0; i < rig.slabRegistered.size(); ++i) {
                if (!rig.slabRegistered[i]) {
                    rig.registerPoolSlab(i);
                    break;
                }
            }
        }
    }
};

TEST(SwitchBlockCacheTest, RandomizedFuzzAgainstGoldenModel)
{
    FuzzModel fuzz;
    constexpr uint32_t kOps = 15000;
    for (uint32_t op = 0; op < kOps; ++op) {
        const uint32_t choice = static_cast<uint32_t>(fuzz.rng() % 100);
        if (choice < 40) {
            fuzz.doWrite();
        } else if (choice < 72) {
            fuzz.doRead();
        } else if (choice < 80) {
            fuzz.rig.cache.sealBarrierEpoch();
        } else if (choice < 92) {
            fuzz.doFlushStep(true);
        } else if (choice < 96) {
            fuzz.doDiscard();
        } else {
            fuzz.doShrinkOrGrow();
        }
        if (op < 2000 || op % 10 == 0)
            ASSERT_EQ(fuzz.rig.cache.check(), nullptr) << "failed at op " << op;
    }

    // Seal and drain everything to disk, then compare every valid sector bit-for-bit.
    fuzz.rig.cache.sealBarrierEpoch();
    while (fuzz.rig.cache.needsFlush())
        fuzz.doFlushStep(false);

    SwitchCacheSlabInfo freed[6];
    const uint32_t n = fuzz.rig.cache.reclaimDrainedSlabs(freed, 6);
    for (uint32_t i = 0; i < n; ++i)
        fuzz.rig.markFreed(freed[i]);

    EXPECT_EQ(fuzz.rig.cache.dirtySlots(), 0u);
    EXPECT_EQ(fuzz.rig.cache.flushingSlots(), 0u);
    EXPECT_FALSE(fuzz.rig.cache.hasDrainingSlabs());
    ASSERT_EQ(fuzz.rig.cache.check(), nullptr);

    for (uint32_t s = 0; s < FuzzModel::kSectors; ++s) {
        if (!fuzz.validSector[s])
            continue;
        ASSERT_EQ(
            memcmp(fuzz.disk.data() + sectorBytes(s), fuzz.golden.data() + sectorBytes(s), kSwitchCacheSectorBytes), 0)
            << "mismatch at sector " << s;
    }
}

TEST(SwitchBlockCacheTest, IngestCleanBlockWithDirectCopyAndFailureRollback)
{
    TestRig rig(1, 1);
    const std::vector<uint8_t> expected = makeBlock(42);
    EXPECT_TRUE(rig.cache.ingestCleanBlockWith(7, [&](uint8_t *dst) {
        memcpy(dst, expected.data(), kSwitchCacheBlockBytes);
        return true;
    }));
    const SwitchCacheLookup hit = rig.cache.lookupBlock(7, false);
    ASSERT_TRUE(hit.hit());
    EXPECT_FALSE(hit.dirty);
    EXPECT_EQ(memcmp(hit.va, expected.data(), kSwitchCacheBlockBytes), 0);

    bool called = false;
    EXPECT_FALSE(rig.cache.ingestCleanBlockWith(7, [&](uint8_t *) {
        called = true;
        return true;
    }));
    EXPECT_FALSE(called);

    const uint32_t freeBefore = rig.cache.freeSlots();
    EXPECT_FALSE(rig.cache.ingestCleanBlockWith(8, [](uint8_t *) {
        return false;
    }));
    EXPECT_FALSE(rig.cache.lookupBlock(8, false).hit());
    EXPECT_EQ(rig.cache.freeSlots(), freeBefore);
    EXPECT_EQ(rig.cache.check(), nullptr);
}

}  // namespace
