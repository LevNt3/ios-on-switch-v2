// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "../SwitchBlockCache.h"
#include "../SwitchBlockLz4.h"
#include "../SwitchWarmBlockCache.h"

namespace {

using Block = std::array<uint8_t, kSwitchLz4BlockBytes>;

Block makeZeroBlock()
{
    Block b = {};
    return b;
}

Block makeRandomBlock(std::mt19937_64 &rng)
{
    Block b = {};
    for (size_t i = 0; i < b.size(); i += 8) {
        const uint64_t v = rng();
        memcpy(b.data() + i, &v, 8);
    }
    return b;
}

Block makeStructuredBlock(uint64_t seed)
{
    Block b = {};
    uint64_t x = seed * 0x9e3779b97f4a7c15ULL + 1ULL;
    for (size_t i = 0; i < b.size(); i += 64) {
        b[i] = static_cast<uint8_t>(seed & 0xffu);
        b[i + 1] = static_cast<uint8_t>((seed >> 8) & 0xffu);
        b[i + 2] = static_cast<uint8_t>(i >> 6);
        b[i + 3] = 0x5au;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        const uint32_t tag = static_cast<uint32_t>(x & 0xffffu);
        memcpy(b.data() + i + 8, &tag, sizeof(tag));
        memcpy(b.data() + i + 16, "APFS_BTREE_NODE", 15);
    }
    return b;
}

Block makePeriodicBlock(size_t period, uint64_t seed)
{
    Block b = {};
    for (size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<uint8_t>(((i % period) * 37u + seed) & 0xffu);
    return b;
}

struct WarmRig {
    std::vector<SwitchWarmEntry> entries;
    std::vector<uint32_t> buckets;
    std::vector<uint8_t> compScratch;
    std::vector<uint16_t> lz4Hash;
    std::vector<std::unique_ptr<uint8_t[]>> arenaMem;
    SwitchWarmBlockCache warm;

    explicit WarmRig(uint32_t arenas, uint32_t entryCap = 4096, uint32_t bucketCount = 4096)
        : entries(entryCap), buckets(bucketCount), compScratch(kSwitchLz4BlockBytes), lz4Hash(kSwitchLz4HashSize)
    {
        EXPECT_TRUE(
            warm.init(entries.data(), entryCap, buckets.data(), bucketCount, compScratch.data(), lz4Hash.data()));
        for (uint32_t i = 0; i < arenas; ++i) {
            arenaMem.push_back(std::make_unique<uint8_t[]>(kSwitchWarmArenaBytes));
            EXPECT_EQ(warm.addArena(arenaMem.back().get()), static_cast<int32_t>(i));
        }
    }
};

TEST(SwitchBlockLz4Test, ZeroBlockCompressesToZeroBytes)
{
    const Block src = makeZeroBlock();
    std::array<uint8_t, kSwitchLz4BlockBytes> comp = {};
    std::array<uint16_t, kSwitchLz4HashSize> hash = {};
    const uint16_t n = switchBlockLz4Compress(src.data(), comp.data(), kSwitchLz4MaxCompressedBytes, hash.data());
    EXPECT_EQ(n, 0u);

    Block dst = {};
    dst.fill(0xee);
    EXPECT_TRUE(switchBlockLz4Decompress(nullptr, 0, dst.data()));
    EXPECT_EQ(dst, src);
}

TEST(SwitchBlockLz4Test, RoundTripStructuredAndPeriodicBlocks)
{
    std::array<uint8_t, kSwitchLz4BlockBytes> comp = {};
    std::array<uint16_t, kSwitchLz4HashSize> hash = {};
    const size_t periods[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 31, 64, 255, 512, 1024};
    for (size_t p : periods) {
        const Block src = makePeriodicBlock(p, p * 13u + 7u);
        const uint16_t n = switchBlockLz4Compress(src.data(), comp.data(), kSwitchLz4MaxCompressedBytes, hash.data());
        ASSERT_GT(n, 0u) << "period=" << p;
        ASSERT_LE(n, kSwitchLz4MaxCompressedBytes) << "period=" << p;
        Block dst = {};
        dst.fill(0xa5);
        ASSERT_TRUE(switchBlockLz4Decompress(comp.data(), n, dst.data())) << "period=" << p;
        EXPECT_EQ(dst, src) << "period=" << p;
    }

    for (uint64_t seed = 0; seed < 128; ++seed) {
        const Block src = makeStructuredBlock(seed);
        const uint16_t n = switchBlockLz4Compress(src.data(), comp.data(), kSwitchLz4MaxCompressedBytes, hash.data());
        ASSERT_GT(n, 0u);
        ASSERT_LE(n, kSwitchLz4MaxCompressedBytes);
        Block dst = {};
        ASSERT_TRUE(switchBlockLz4Decompress(comp.data(), n, dst.data()));
        EXPECT_EQ(dst, src);
    }

    // Sparse block with a single non-zero byte at the very end exercises long literal/zero runs.
    Block tailByte = makeZeroBlock();
    tailByte[kSwitchLz4BlockBytes - 1] = 0x7f;
    const uint16_t tn = switchBlockLz4Compress(tailByte.data(), comp.data(), kSwitchLz4MaxCompressedBytes, hash.data());
    ASSERT_GT(tn, 0u);
    ASSERT_LT(tn, 64u);
    Block out = {};
    ASSERT_TRUE(switchBlockLz4Decompress(comp.data(), tn, out.data()));
    EXPECT_EQ(out, tailByte);
}

TEST(SwitchBlockLz4Test, RejectsIncompressibleRandomData)
{
    std::mt19937_64 rng(0x123456789abcdef0ULL);
    std::array<uint8_t, kSwitchLz4BlockBytes> comp = {};
    std::array<uint16_t, kSwitchLz4HashSize> hash = {};
    for (int i = 0; i < 64; ++i) {
        const Block src = makeRandomBlock(rng);
        const uint16_t n = switchBlockLz4Compress(src.data(), comp.data(), kSwitchLz4MaxCompressedBytes, hash.data());
        EXPECT_EQ(n, kSwitchLz4Incompressible);
    }
}

TEST(SwitchBlockLz4Test, CorruptStreamsFailCleanly)
{
    Block dst = {};
    EXPECT_FALSE(switchBlockLz4Decompress(nullptr, 10, dst.data()));
    EXPECT_FALSE(switchBlockLz4Decompress(dst.data(), 10, nullptr));

    const uint8_t truncLit[] = {0xf0, 0xff};
    EXPECT_FALSE(switchBlockLz4Decompress(truncLit, sizeof(truncLit), dst.data()));

    const uint8_t zeroOff[] = {0x40, 1, 2, 3, 4, 0x00, 0x00};
    EXPECT_FALSE(switchBlockLz4Decompress(zeroOff, sizeof(zeroOff), dst.data()));

    const uint8_t oobOff[] = {0x40, 1, 2, 3, 4, 0x05, 0x00};
    EXPECT_FALSE(switchBlockLz4Decompress(oobOff, sizeof(oobOff), dst.data()));

    const uint8_t shortOut[] = {0x40, 1, 2, 3, 4};
    EXPECT_FALSE(switchBlockLz4Decompress(shortOut, sizeof(shortOut), dst.data()));

    std::mt19937_64 rng(0xdeadbeefcafeULL);
    std::array<uint8_t, 512> junk = {};
    for (int i = 0; i < 2000; ++i) {
        const size_t len = 1u + (rng() % junk.size());
        for (size_t j = 0; j < len; ++j)
            junk[j] = static_cast<uint8_t>(rng() & 0xffu);
        (void)switchBlockLz4Decompress(junk.data(), len, dst.data());
    }
}

TEST(SwitchWarmBlockCacheTest, BasicInsertLookupZeroAndUpdate)
{
    WarmRig rig(2);
    const Block zero = makeZeroBlock();
    const Block a = makeStructuredBlock(1);
    const Block b = makeStructuredBlock(2);
    std::mt19937_64 rng(42);
    const Block rnd = makeRandomBlock(rng);

    EXPECT_TRUE(rig.warm.insert(10, zero.data()));
    EXPECT_EQ(rig.warm.activeEntries(), 1u);
    EXPECT_EQ(rig.warm.storedPayloadBytes(), 0u);

    EXPECT_TRUE(rig.warm.insert(11, a.data()));
    EXPECT_EQ(rig.warm.activeEntries(), 2u);
    EXPECT_GT(rig.warm.storedPayloadBytes(), 0u);

    EXPECT_FALSE(rig.warm.insert(12, rnd.data()));
    EXPECT_FALSE(rig.warm.contains(12));

    Block out = {};
    EXPECT_TRUE(rig.warm.lookup(10, out.data()));
    EXPECT_EQ(out, zero);
    EXPECT_TRUE(rig.warm.lookup(11, out.data()));
    EXPECT_EQ(out, a);

    EXPECT_TRUE(rig.warm.insert(11, b.data()));
    EXPECT_EQ(rig.warm.activeEntries(), 2u);
    EXPECT_TRUE(rig.warm.lookup(11, out.data()));
    EXPECT_EQ(out, b);

    EXPECT_EQ(rig.warm.invalidateBlock(11), 1u);
    EXPECT_FALSE(rig.warm.contains(11));
    EXPECT_FALSE(rig.warm.lookup(11, out.data()));
}

TEST(SwitchWarmBlockCacheTest, RingRolloverAndEntryCapExhaustion)
{
    // Small entry cap with all-zero blocks exercises entry exhaustion while arena bytes used == 0.
    WarmRig zeroRig(2, 64, 128);
    const Block zero = makeZeroBlock();
    for (uint64_t b = 0; b < 200; ++b)
        EXPECT_TRUE(zeroRig.warm.insert(b, zero.data()));
    EXPECT_GT(zeroRig.warm.activeEntries(), 0u);
    EXPECT_LE(zeroRig.warm.activeEntries(), 64u);
    Block out = {};
    EXPECT_TRUE(zeroRig.warm.lookup(199, out.data()));
    EXPECT_EQ(out, zero);

    WarmRig rig(2, 4096, 4096);
    for (uint64_t b = 0; b < 3000; ++b) {
        const Block blk = makeStructuredBlock(b);
        EXPECT_TRUE(rig.warm.insert(b, blk.data()));
    }
    EXPECT_GT(rig.warm.activeEntries(), 0u);
    EXPECT_LE(rig.warm.storedPayloadBytes(), 2u * kSwitchWarmArenaBytes);
    for (uint64_t b = 2900; b < 3000; ++b) {
        ASSERT_TRUE(rig.warm.lookup(b, out.data())) << "block=" << b;
        EXPECT_EQ(out, makeStructuredBlock(b));
    }
}

TEST(SwitchWarmBlockCacheTest, InvalidateRangeAndBoundary)
{
    WarmRig rig(2);
    for (uint64_t b = 100; b < 150; ++b)
        EXPECT_TRUE(rig.warm.insert(b, makeStructuredBlock(b).data()));

    EXPECT_EQ(rig.warm.invalidateRange(110, 119), 10u);
    EXPECT_EQ(rig.warm.activeEntries(), 40u);
    for (uint64_t b = 110; b <= 119; ++b)
        EXPECT_FALSE(rig.warm.contains(b));

    // Span wider than liveCount takes the arena scan path, including UINT64_MAX without overflow.
    EXPECT_EQ(rig.warm.invalidateRange(130, ~0ULL), 20u);
    EXPECT_EQ(rig.warm.activeEntries(), 20u);
    for (uint64_t b = 100; b < 110; ++b)
        EXPECT_TRUE(rig.warm.contains(b));
    for (uint64_t b = 120; b < 130; ++b)
        EXPECT_TRUE(rig.warm.contains(b));
    for (uint64_t b = 130; b < 150; ++b)
        EXPECT_FALSE(rig.warm.contains(b));
}

TEST(SwitchWarmBlockCacheTest, ShrinkArenasDownToZero)
{
    WarmRig rig(4);
    for (uint64_t b = 0; b < 4000; ++b)
        (void)rig.warm.insert(b, makeStructuredBlock(b).data());
    EXPECT_EQ(rig.warm.activeArenas(), 4u);

    uint8_t *freed[4] = {};
    EXPECT_EQ(rig.warm.shrinkArenas(2, freed, 4), 2u);
    EXPECT_EQ(rig.warm.activeArenas(), 2u);
    EXPECT_EQ(freed[0], rig.arenaMem[3].get());
    EXPECT_EQ(freed[1], rig.arenaMem[2].get());

    EXPECT_TRUE(rig.warm.insert(99999, makeStructuredBlock(99999).data()));
    Block out = {};
    EXPECT_TRUE(rig.warm.lookup(99999, out.data()));
    EXPECT_EQ(out, makeStructuredBlock(99999));

    EXPECT_EQ(rig.warm.shrinkArenas(10, freed, 4), 2u);
    EXPECT_EQ(rig.warm.activeArenas(), 0u);
    EXPECT_EQ(rig.warm.activeEntries(), 0u);
    EXPECT_EQ(rig.warm.storedPayloadBytes(), 0u);
    EXPECT_FALSE(rig.warm.insert(1, makeStructuredBlock(1).data()));
    EXPECT_FALSE(rig.warm.lookup(1, out.data()));
}

TEST(SwitchWarmBlockCacheTest, TwoTierGoldenModelFuzz)
{
    constexpr uint32_t kDiskBlocks = 3000;
    std::vector<Block> disk(kDiskBlocks);
    std::mt19937_64 rng(0x5741524d3441ULL);
    for (uint32_t b = 0; b < kDiskBlocks; ++b) {
        if ((b % 10u) == 0u)
            disk[b] = makeZeroBlock();
        else if ((b % 7u) == 0u)
            disk[b] = makeRandomBlock(rng);
        else
            disk[b] = makeStructuredBlock(b);
    }

    SwitchBlockCacheConfig cfg = {};
    cfg.maxSlabs = 1;
    cfg.minSlabs = 1;
    cfg.dirtyHighWatermarkPct = 70;
    cfg.probationTargetPct = 25;
    std::vector<SwitchCacheSlot> slots(kSwitchCacheSlabBlocks);
    std::vector<uint32_t> t1Buckets(4096);
    std::vector<uint32_t> scratch(kSwitchCacheSlabBlocks);
    auto slabMem = std::make_unique<uint8_t[]>(kSwitchCacheSlabBytes);

    SwitchBlockCache t1;
    ASSERT_TRUE(t1.init(slots.data(), t1Buckets.data(), 4096, scratch.data(), cfg));
    ASSERT_EQ(t1.addSlab(slabMem.get(), 0x80000000ULL, nullptr), 0);

    WarmRig t2(3, 4096, 4096);
    t1.setCleanEvictCallback(
        [](void *ctx, uint64_t blockIdx, const uint8_t *data) {
            auto *w = static_cast<SwitchWarmBlockCache *>(ctx);
            (void)w->insert(blockIdx, data);
        },
        &t2.warm);

    std::vector<SwitchCacheFlushRun> runs(16);
    std::vector<uint32_t> flushSlots(256);
    uint64_t t2Hits = 0;
    Block out = {};

    for (uint32_t step = 0; step < 15000; ++step) {
        const uint32_t op = static_cast<uint32_t>(rng() % 100u);
        const uint64_t b = rng() % kDiskBlocks;

        if (op < 55u) {
            const SwitchCacheLookup l1 = t1.lookupBlock(b, true);
            if (l1.hit()) {
                ASSERT_EQ(memcmp(l1.va, disk[b].data(), kSwitchCacheBlockBytes), 0) << "step=" << step << " b=" << b;
                // Strict Tier-1 / Tier-2 exclusivity invariant.
                ASSERT_FALSE(t2.warm.contains(b)) << "step=" << step << " b=" << b;
            } else if (t2.warm.lookup(b, out.data())) {
                ++t2Hits;
                ASSERT_EQ(out, disk[b]) << "step=" << step << " b=" << b;
            } else {
                (void)t2.warm.invalidateBlock(b);
                (void)t1.ingestCleanBlock(b, disk[b].data());
            }
        } else if (op < 80u) {
            const uint32_t cnt = 1u + static_cast<uint32_t>(rng() % 4u);
            const uint32_t clamped = (b + cnt > kDiskBlocks) ? static_cast<uint32_t>(kDiskBlocks - b) : cnt;
            std::vector<uint8_t> buf(static_cast<size_t>(clamped) * kSwitchCacheBlockBytes);
            for (uint32_t i = 0; i < clamped; ++i) {
                const Block nb = (rng() % 5u == 0u) ? makeZeroBlock() : makeStructuredBlock(step * 17ULL + i);
                memcpy(buf.data() + static_cast<size_t>(i) * kSwitchCacheBlockBytes, nb.data(), kSwitchCacheBlockBytes);
            }
            const SwitchCacheWriteResult wr = t1.writeSectors(b * 8ULL, clamped * 8u, buf.data());
            if (wr == kWriteOk) {
                (void)t2.warm.invalidateRange(b, b + clamped - 1ULL);
                for (uint32_t i = 0; i < clamped; ++i)
                    memcpy(disk[b + i].data(), buf.data() + static_cast<size_t>(i) * kSwitchCacheBlockBytes,
                           kSwitchCacheBlockBytes);
            }
        } else if (op < 90u) {
            const uint32_t cnt = 1u + static_cast<uint32_t>(rng() % 8u);
            const uint32_t clamped = (b + cnt > kDiskBlocks) ? static_cast<uint32_t>(kDiskBlocks - b) : cnt;
            (void)t2.warm.invalidateRange(b, b + clamped - 1ULL);
            (void)t1.discardSectors(b * 8ULL, clamped * 8u);
        } else {
            SwitchCacheFlushBatch batch = {};
            batch.runs = runs.data();
            batch.runCapacity = static_cast<uint32_t>(runs.size());
            batch.slots = flushSlots.data();
            batch.slotCapacity = static_cast<uint32_t>(flushSlots.size());
            if (t1.extractFlushRuns(&batch, 256u * 8u, 0u) > 0)
                (void)t1.completeFlush(batch, true);
        }
    }

    EXPECT_GT(t2Hits, 500u);
    EXPECT_EQ(t1.check(), nullptr);
}

TEST(SwitchWarmBlockCacheTest, ProbationOneHitScanSkipsWarmCacheAndProtectedGraduates)
{
    SwitchBlockCacheConfig cfg = {};
    cfg.maxSlabs = 1;
    cfg.minSlabs = 1;
    cfg.dirtyHighWatermarkPct = 70;
    cfg.probationTargetPct = 25;
    std::vector<SwitchCacheSlot> slots(kSwitchCacheSlabBlocks);
    std::vector<uint32_t> t1Buckets(4096);
    std::vector<uint32_t> scratch(kSwitchCacheSlabBlocks);
    auto slabMem = std::make_unique<uint8_t[]>(kSwitchCacheSlabBytes);

    SwitchBlockCache t1;
    ASSERT_TRUE(t1.init(slots.data(), t1Buckets.data(), 4096, scratch.data(), cfg));
    ASSERT_EQ(t1.addSlab(slabMem.get(), 0x80000000ULL, nullptr), 0);

    WarmRig t2(2, 4096, 4096);
    uint64_t evictCalls = 0;

    struct Ctx {
        SwitchWarmBlockCache *warm;
        uint64_t *calls;
    } ctx{&t2.warm, &evictCalls};

    t1.setCleanEvictCallback(
        [](void *raw, uint64_t blockIdx, const uint8_t *data) {
            auto *c = static_cast<Ctx *>(raw);
            ++(*c->calls);
            (void)c->warm->insert(blockIdx, data);
        },
        &ctx);

    for (uint64_t b = 0; b < 3000; ++b)
        ASSERT_TRUE(t1.ingestCleanBlock(b, makeStructuredBlock(b).data()));
    EXPECT_EQ(evictCalls, 0u);
    EXPECT_EQ(t2.warm.activeEntries(), 0u);

    for (uint64_t b = 10000; b < 11000; ++b) {
        ASSERT_TRUE(t1.ingestCleanBlock(b, makeStructuredBlock(b).data()));
        ASSERT_TRUE(t1.lookupBlock(b, true).hit());
    }
    for (uint64_t b = 20000; b < 22000; ++b)
        ASSERT_TRUE(t1.ingestCleanBlock(b, makeStructuredBlock(b).data()));

    EXPECT_GT(evictCalls, 0u);
    EXPECT_GT(t2.warm.activeEntries(), 0u);
    Block out = {};
    uint32_t warmHits = 0;
    for (uint64_t b = 10000; b < 11000; ++b) {
        if (t2.warm.lookup(b, out.data())) {
            ASSERT_EQ(out, makeStructuredBlock(b));
            ++warmHits;
        }
    }
    EXPECT_GT(warmHits, 0u);
    EXPECT_EQ(t1.check(), nullptr);
}

}  // namespace
