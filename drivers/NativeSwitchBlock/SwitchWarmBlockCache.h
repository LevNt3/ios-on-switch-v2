// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generational ring-arena LZ4-compressed clean-block cache (Tier 2 behind SwitchBlockCache).
// Header-only and free of kernel types so host tests run this exact code. Caller owns synchronization and buffers.
#ifndef SWITCH_WARM_BLOCK_CACHE_H
#define SWITCH_WARM_BLOCK_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "SwitchBlockCache.h"
#include "SwitchBlockLz4.h"

constexpr uint32_t kSwitchWarmArenaBytes = 256u << 10;
constexpr uint32_t kSwitchWarmMaxArenas = 128u;
constexpr uint32_t kSwitchWarmDefaultMb = 8u;
constexpr uint32_t kSwitchWarmHashBuckets = 32768u;
constexpr uint32_t kSwitchWarmMaxEntries = 32768u;
constexpr uint32_t kSwitchWarmNoEntry = ~0u;

struct SwitchWarmEntry {
    uint64_t blockIdx;
    uint32_t offset;
    uint32_t hashNext;
    uint32_t arenaNext;
    uint16_t compLen;
    uint8_t arenaIdx;
    uint8_t valid;
};

static_assert(sizeof(SwitchWarmEntry) == 24, "SwitchWarmEntry must stay compact (24 bytes)");

struct SwitchWarmArena {
    uint8_t *data;
    uint32_t used;
    uint32_t headEntry;
    uint32_t entryCount;
};

#if SWITCH_BLOCK_CACHE_STATS
#define SWITCH_WARM_STAT_ADD(field, delta) \
    do {                                   \
        st.field += (delta);               \
    } while (0)

struct SwitchWarmCacheStats {
    uint64_t hits;
    uint64_t misses;
    uint64_t inserts;
    uint64_t zeroBlocks;
    uint64_t incompressible;
    uint64_t evictions;
    uint64_t invalidations;
    uint64_t decodeErrors;
    uint64_t storedBytes;
    uint32_t liveEntries;
};
#else
#define SWITCH_WARM_STAT_ADD(field, delta) \
    do {                                   \
    } while (0)
#endif

class SwitchWarmBlockCache {
public:
    bool init(SwitchWarmEntry *entryTable, uint32_t entryCap, uint32_t *hashBuckets, uint32_t bucketCount,
              uint8_t *compBuf, uint16_t *lz4Hash)
    {
        if (!entryTable || !hashBuckets || !compBuf || !lz4Hash || !entryCap || entryCap > kSwitchWarmMaxEntries ||
            !bucketCount || (bucketCount & (bucketCount - 1u)) != 0) {
            return false;
        }
        entries = entryTable;
        entryCapacity = entryCap;
        buckets = hashBuckets;
        hashMask = bucketCount - 1u;
        compScratch = compBuf;
        lz4HashScratch = lz4Hash;

        for (uint32_t i = 0; i < bucketCount; ++i)
            buckets[i] = kSwitchWarmNoEntry;
        for (uint32_t i = 0; i < entryCap; ++i) {
            entries[i] = {};
            entries[i].hashNext = kSwitchWarmNoEntry;
            entries[i].arenaNext = (i + 1u < entryCap) ? (i + 1u) : kSwitchWarmNoEntry;
        }
        freeHead = 0;
        for (uint32_t i = 0; i < kSwitchWarmMaxArenas; ++i)
            arenas[i] = {nullptr, 0, kSwitchWarmNoEntry, 0};
        arenaCount = 0;
        writeCursor = 0;
        liveCount = 0;
        liveStoredBytes = 0;
#if SWITCH_BLOCK_CACHE_STATS
        st = {};
#endif
        return true;
    }

    int32_t addArena(uint8_t *buf)
    {
        if (!buf || !entries || arenaCount >= kSwitchWarmMaxArenas)
            return -1;
        const uint32_t idx = arenaCount++;
        arenas[idx] = {buf, 0, kSwitchWarmNoEntry, 0};
        return static_cast<int32_t>(idx);
    }

    bool contains(uint64_t blockIdx) const
    {
        if (!arenaCount || !liveCount || blockIdx == kSwitchCacheNoBlock)
            return false;
        return hashLookup(blockIdx) != kSwitchWarmNoEntry;
    }

    bool lookup(uint64_t blockIdx, uint8_t *dst4k)
    {
        if (!arenaCount || !liveCount || !dst4k || blockIdx == kSwitchCacheNoBlock) {
            SWITCH_WARM_STAT_ADD(misses, 1);
            return false;
        }
        const uint32_t idx = hashLookup(blockIdx);
        if (idx == kSwitchWarmNoEntry) {
            SWITCH_WARM_STAT_ADD(misses, 1);
            return false;
        }
        const SwitchWarmEntry &e = entries[idx];
        const uint8_t *src = e.compLen ? (arenas[e.arenaIdx].data + e.offset) : nullptr;
        if (!switchBlockLz4Decompress(src, e.compLen, dst4k)) {
            SWITCH_WARM_STAT_ADD(decodeErrors, 1);
            invalidateEntry(idx);
            return false;
        }
        SWITCH_WARM_STAT_ADD(hits, 1);
        return true;
    }

    bool insert(uint64_t blockIdx, const uint8_t *src4k)
    {
        if (!arenaCount || !src4k || blockIdx == kSwitchCacheNoBlock)
            return false;

        const uint32_t existing = hashLookup(blockIdx);
        if (existing != kSwitchWarmNoEntry)
            invalidateEntry(existing);

        const uint16_t compLen =
            switchBlockLz4Compress(src4k, compScratch, kSwitchLz4MaxCompressedBytes, lz4HashScratch);
        if (compLen == kSwitchLz4Incompressible) {
            SWITCH_WARM_STAT_ADD(incompressible, 1);
            return false;
        }

        const uint32_t stored = (static_cast<uint32_t>(compLen) + 7u) & ~7u;
        if (stored > kSwitchWarmArenaBytes)
            return false;

        if (!ensureSpace(stored))
            return false;

        const uint32_t eIdx = popFreeEntry();
        if (eIdx == kSwitchWarmNoEntry)
            return false;

        SwitchWarmArena &a = arenas[writeCursor];
        const uint32_t off = a.used;
        if (compLen > 0)
            memcpy(a.data + off, compScratch, compLen);
        a.used += stored;

        SwitchWarmEntry &e = entries[eIdx];
        e.blockIdx = blockIdx;
        e.offset = off;
        e.compLen = compLen;
        e.arenaIdx = static_cast<uint8_t>(writeCursor);
        e.valid = 1;
        e.arenaNext = a.headEntry;
        a.headEntry = eIdx;
        ++a.entryCount;

        hashInsert(eIdx);
        ++liveCount;
        liveStoredBytes += stored;
        SWITCH_WARM_STAT_ADD(inserts, 1);
        if (compLen == 0)
            SWITCH_WARM_STAT_ADD(zeroBlocks, 1);
        syncLiveStats();
        return true;
    }

    uint32_t invalidateBlock(uint64_t blockIdx)
    {
        if (!liveCount || blockIdx == kSwitchCacheNoBlock)
            return 0;
        const uint32_t idx = hashLookup(blockIdx);
        if (idx == kSwitchWarmNoEntry)
            return 0;
        invalidateEntry(idx);
        return 1;
    }

    uint32_t invalidateRange(uint64_t firstBlock, uint64_t lastBlock)
    {
        if (!liveCount || firstBlock > lastBlock)
            return 0;
        uint32_t removed = 0;
        const uint64_t diff = lastBlock - firstBlock;
        if (diff < liveCount) {
            for (uint64_t i = 0; i <= diff; ++i) {
                const uint32_t idx = hashLookup(firstBlock + i);
                if (idx != kSwitchWarmNoEntry) {
                    invalidateEntry(idx);
                    ++removed;
                }
            }
            return removed;
        }
        for (uint32_t a = 0; a < arenaCount; ++a) {
            uint32_t cur = arenas[a].headEntry;
            while (cur != kSwitchWarmNoEntry) {
                const uint32_t next = entries[cur].arenaNext;
                if (entries[cur].valid && entries[cur].blockIdx >= firstBlock && entries[cur].blockIdx <= lastBlock) {
                    invalidateEntry(cur);
                    ++removed;
                }
                cur = next;
            }
        }
        return removed;
    }

    uint32_t shrinkArenas(uint32_t dropCount, uint8_t **outFreed, uint32_t maxOut)
    {
        if (!arenaCount || !dropCount || !outFreed || !maxOut)
            return 0;
        uint32_t freed = 0;
        while (arenaCount > 0 && freed < dropCount && freed < maxOut) {
            const uint32_t idx = arenaCount - 1u;
            resetArena(idx);
            outFreed[freed++] = arenas[idx].data;
            arenas[idx] = {nullptr, 0, kSwitchWarmNoEntry, 0};
            --arenaCount;
        }
        if (arenaCount == 0 || writeCursor >= arenaCount)
            writeCursor = 0;
        syncLiveStats();
        return freed;
    }

    void clear()
    {
        for (uint32_t a = 0; a < arenaCount; ++a)
            resetArena(a);
        writeCursor = 0;
        syncLiveStats();
    }

    uint32_t activeArenas() const
    {
        return arenaCount;
    }

    uint32_t activeEntries() const
    {
        return liveCount;
    }

    uint64_t storedPayloadBytes() const
    {
        return liveStoredBytes;
    }

    uint64_t logicalBytes() const
    {
        return static_cast<uint64_t>(liveCount) * kSwitchLz4BlockBytes;
    }

#if SWITCH_BLOCK_CACHE_STATS
    SwitchWarmCacheStats stats() const
    {
        return st;
    }
#endif

private:
    SwitchWarmEntry *entries = nullptr;
    uint32_t entryCapacity = 0;
    uint32_t *buckets = nullptr;
    uint32_t hashMask = 0;
    uint8_t *compScratch = nullptr;
    uint16_t *lz4HashScratch = nullptr;

    SwitchWarmArena arenas[kSwitchWarmMaxArenas] = {};
    uint32_t arenaCount = 0;
    uint32_t writeCursor = 0;
    uint32_t freeHead = kSwitchWarmNoEntry;
    uint32_t liveCount = 0;
    uint64_t liveStoredBytes = 0;

#if SWITCH_BLOCK_CACHE_STATS
    SwitchWarmCacheStats st = {};
#endif

    uint32_t hashBucket(uint64_t blockIdx) const
    {
        uint64_t x = blockIdx;
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<uint32_t>(x) & hashMask;
    }

    uint32_t hashLookup(uint64_t blockIdx) const
    {
        uint32_t cur = buckets[hashBucket(blockIdx)];
        while (cur != kSwitchWarmNoEntry) {
            if (entries[cur].blockIdx == blockIdx)
                return cur;
            cur = entries[cur].hashNext;
        }
        return kSwitchWarmNoEntry;
    }

    void hashInsert(uint32_t idx)
    {
        const uint32_t b = hashBucket(entries[idx].blockIdx);
        entries[idx].hashNext = buckets[b];
        buckets[b] = idx;
    }

    void hashRemove(uint32_t idx)
    {
        const uint32_t b = hashBucket(entries[idx].blockIdx);
        uint32_t *pp = &buckets[b];
        while (*pp != kSwitchWarmNoEntry) {
            if (*pp == idx) {
                *pp = entries[idx].hashNext;
                entries[idx].hashNext = kSwitchWarmNoEntry;
                return;
            }
            pp = &entries[*pp].hashNext;
        }
    }

    uint32_t popFreeEntry()
    {
        const uint32_t idx = freeHead;
        if (idx != kSwitchWarmNoEntry) {
            freeHead = entries[idx].arenaNext;
            entries[idx].arenaNext = kSwitchWarmNoEntry;
        }
        return idx;
    }

    void pushFreeEntry(uint32_t idx)
    {
        entries[idx].blockIdx = kSwitchCacheNoBlock;
        entries[idx].offset = 0;
        entries[idx].hashNext = kSwitchWarmNoEntry;
        entries[idx].compLen = 0;
        entries[idx].arenaIdx = 0;
        entries[idx].valid = 0;
        entries[idx].arenaNext = freeHead;
        freeHead = idx;
    }

    void invalidateEntry(uint32_t idx)
    {
        if (!entries[idx].valid)
            return;
        hashRemove(idx);
        const uint32_t stored = (static_cast<uint32_t>(entries[idx].compLen) + 7u) & ~7u;
        entries[idx].valid = 0;
        --liveCount;
        liveStoredBytes -= stored;
        SWITCH_WARM_STAT_ADD(invalidations, 1);
        syncLiveStats();
    }

    void resetArena(uint32_t aIdx)
    {
        SwitchWarmArena &a = arenas[aIdx];
        uint32_t cur = a.headEntry;
        while (cur != kSwitchWarmNoEntry) {
            const uint32_t next = entries[cur].arenaNext;
            if (entries[cur].valid) {
                hashRemove(cur);
                const uint32_t stored = (static_cast<uint32_t>(entries[cur].compLen) + 7u) & ~7u;
                --liveCount;
                liveStoredBytes -= stored;
                SWITCH_WARM_STAT_ADD(evictions, 1);
            }
            pushFreeEntry(cur);
            cur = next;
        }
        a.headEntry = kSwitchWarmNoEntry;
        a.entryCount = 0;
        a.used = 0;
        syncLiveStats();
    }

    bool ensureSpace(uint32_t stored)
    {
        if (arenas[writeCursor].used + stored <= kSwitchWarmArenaBytes && freeHead != kSwitchWarmNoEntry)
            return true;

        for (uint32_t tries = 0; tries < arenaCount; ++tries) {
            writeCursor = (writeCursor + 1u) % arenaCount;
            resetArena(writeCursor);
            if (freeHead != kSwitchWarmNoEntry)
                return true;
        }
        return false;
    }

    void syncLiveStats()
    {
#if SWITCH_BLOCK_CACHE_STATS
        st.storedBytes = liveStoredBytes;
        st.liveEntries = liveCount;
#endif
    }
};

#undef SWITCH_WARM_STAT_ADD

#endif
