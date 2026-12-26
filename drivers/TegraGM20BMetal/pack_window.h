// SPDX-License-Identifier: MIT
#pragma once
#include "TegraGM20BABI.h"
#include "pack.h"
#include "program_pages.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace gm20b {

inline constexpr uint32_t kPackWindowMaxCpuRanges = 8;
inline constexpr uint64_t kPackWindowMaxCpuWireBytes = 64ULL << 20;

static_assert(kPackWindowMaxCpuRanges <= TegraGM20BMaxPackCpuRanges, "pack CPU ranges fit ABI struct");
static_assert(kPackMapGrain == kProgramGrain && kPackProgramPrefetchBytes == kProgramPrefetchBytes,
              "pack map grain matches program pages");

inline bool packWindowEligible(const PackHeader &h, uint64_t windowBytes)
{
    const uint64_t heapOff = h.section[PackHeap].offset;
    const uint64_t heapBytes = h.section[PackHeap].bytes;
    const uint64_t tier0Bytes = h.tier0[PackHeap];
    return h.version == kPackVersion && heapBytes != 0 && tier0Bytes != 0 && (heapOff % kPackTierAlign) == 0 &&
           (tier0Bytes % kPackTierAlign) == 0 && tier0Bytes <= heapBytes && heapBytes <= windowBytes;
}

inline bool packWindowMatchesReply(const PackHeader &h, const TegraGM20BAbiPackImageMapReply &reply,
                                   uint64_t expectedVa, uint64_t windowBytes)
{
    return reply.status == TegraGM20BPackStatusReady && reply.gpu_va == expectedVa && reply.stack == h.stack &&
           reply.tier0_heap_bytes != 0 && reply.tier0_heap_bytes == h.tier0[PackHeap] &&
           reply.heap_bytes == h.section[PackHeap].bytes && reply.tier0_heap_bytes <= windowBytes &&
           (reply.tier0_heap_bytes % kProgramGrain) == 0;
}

inline bool packWindowContainsProgram(const PackProgram &p, uint64_t packWindowBytes)
{
    return packWindowBytes != 0 && p.bytes != 0 && uint64_t(p.heapOffset) <= packWindowBytes &&
           uint64_t(p.bytes) + kProgramPrefetchBytes <= packWindowBytes - p.heapOffset;
}

inline bool packWindowContainsSegment(const PackSegment &s, uint64_t packWindowBytes)
{
    return packWindowBytes != 0 && s.words != 0 && (s.heapOffset & 15u) == 0 &&
           uint64_t(s.heapOffset) <= packWindowBytes && uint64_t(s.words) * 4 <= packWindowBytes - s.heapOffset;
}

inline constexpr PackSectionId kPackWindowCpuRangePriority[] = {
    PackFastKeys, PackPipelines, PackPrograms, PackSegments, PackVariants, PackBlob,
    PackStrings,  PackSplits,    PackIterated, PackInit,     PackBaseline, PackSamplers,
};

struct PackWindowCpuSpan {
    const void *region;
    uint64_t start;
    uint64_t end;
};

inline uint32_t packWindowCoalesceCpuSpans(const std::vector<PackWindowCpuSpan> &wanted, uint32_t cap,
                                           uint64_t maxBytes, TegraGM20BAbiPackCpuRange *out)
{
    std::vector<PackWindowCpuSpan> intervals;
    intervals.reserve(cap + 1);

    for (const PackWindowCpuSpan &span : wanted) {
        if (span.end <= span.start)
            continue;

        std::vector<PackWindowCpuSpan> merged = intervals;
        merged.push_back(span);
        std::sort(merged.begin(), merged.end(), [](const PackWindowCpuSpan &a, const PackWindowCpuSpan &b) {
            if (a.region != b.region)
                return a.region < b.region;
            return a.start != b.start ? a.start < b.start : a.end < b.end;
        });

        std::vector<PackWindowCpuSpan> coalesced;
        coalesced.reserve(merged.size());
        uint64_t bytes = 0;
        for (const PackWindowCpuSpan &s : merged) {
            if (!coalesced.empty() && coalesced.back().region == s.region && s.start <= coalesced.back().end) {
                if (s.end > coalesced.back().end) {
                    bytes += s.end - coalesced.back().end;
                    coalesced.back().end = s.end;
                }
            } else {
                coalesced.push_back(s);
                bytes += s.end - s.start;
            }
        }
        if (coalesced.size() > cap || bytes > maxBytes)
            continue;
        intervals = std::move(coalesced);
    }

    std::sort(intervals.begin(), intervals.end(), [](const PackWindowCpuSpan &a, const PackWindowCpuSpan &b) {
        return a.start < b.start;
    });
    const uint32_t count = uint32_t(intervals.size());
    for (uint32_t i = 0; i < count; ++i)
        out[i] = {intervals[i].start, intervals[i].end - intervals[i].start};
    return count;
}

inline uint32_t packWindowCollectCpuRanges(const uint8_t *packBase, const PackHeader &h, uint64_t vmPageBytes,
                                           TegraGM20BAbiPackCpuRange *out, uint32_t maxRanges = kPackWindowMaxCpuRanges,
                                           uint64_t maxBytes = kPackWindowMaxCpuWireBytes)
{
    if (!packBase || !out || !maxRanges || !maxBytes || !vmPageBytes || (vmPageBytes & (vmPageBytes - 1)) != 0)
        return 0;
    const uint32_t cap = std::min<uint32_t>(maxRanges, TegraGM20BMaxPackCpuRanges);
    const uint64_t pageMask = vmPageBytes - 1;
    uint64_t fileBytes = sizeof(PackHeader);
    for (const PackSection &s : h.section)
        if (s.offset <= UINT64_MAX - s.bytes)
            fileBytes = std::max(fileBytes, s.offset + s.bytes);
    const uint64_t mappedEnd = (fileBytes + pageMask) & ~pageMask;
    const uintptr_t base = uintptr_t(packBase);
    if ((base & pageMask) != 0)
        return 0;

    std::vector<PackWindowCpuSpan> wanted;
    auto push = [&](uint64_t offset, uint64_t bytesWanted) {
        const uint64_t start = offset & ~pageMask;
        uint64_t end = (offset + bytesWanted + pageMask) & ~pageMask;
        if (end > mappedEnd)
            end = mappedEnd;
        if (end > start)
            wanted.push_back({packBase, uint64_t(base) + start, uint64_t(base) + end});
    };

    for (PackSectionId id : kPackWindowCpuRangePriority) {
        // every creation the pack lacks searches the fast keys of both tiers before it is known to miss
        const uint64_t clamped = id == PackFastKeys ? h.section[id].bytes : std::min(h.tier0[id], h.section[id].bytes);
        if (clamped && h.section[id].offset <= UINT64_MAX - clamped)
            push(h.section[id].offset, clamped);
        PackSegmentTable table = {};
        if (id == PackSegments && h.section[id].bytes >= sizeof table &&
            h.section[id].offset <= fileBytes - sizeof table) {
            memcpy(&table, packBase + h.section[id].offset, sizeof table);
            const uint64_t heapEnd = h.section[PackHeap].offset + h.tier0[PackHeap];
            const uint64_t at = h.section[PackHeap].offset + table.wordsOffset;
            if (table.wordsBytes && at + table.wordsBytes <= heapEnd)
                push(at, table.wordsBytes);
        }
    }
    return packWindowCoalesceCpuSpans(wanted, cap, maxBytes, out);
}

inline uint32_t packWindowCollectCpuRanges(const Pack &pack, uint64_t vmPageBytes, TegraGM20BAbiPackCpuRange *out,
                                           uint32_t maxRanges = kPackWindowMaxCpuRanges,
                                           uint64_t maxBytes = kPackWindowMaxCpuWireBytes)
{
    const PackHeader *hdr = pack.header();
    if (!hdr || !out || !maxRanges || !maxBytes || !vmPageBytes || (vmPageBytes & (vmPageBytes - 1)) != 0)
        return 0;
    const uint32_t cap = std::min<uint32_t>(maxRanges, TegraGM20BMaxPackCpuRanges);
    const uint64_t pageMask = vmPageBytes - 1;
    const PackHeader &h = *hdr;

    std::vector<PackWindowCpuSpan> wanted;
    auto pushMapped = [&](const Pack::Mapping *m, const uint8_t *ptr, uint64_t bytesWanted) -> bool {
        if (!m || !ptr || !bytesWanted)
            return true;
        const uintptr_t mapBase = uintptr_t(m->base);
        if ((mapBase & pageMask) != 0)
            return false;
        const uint64_t mappedLimit = (m->bytes + pageMask) & ~pageMask;
        const uint64_t rel = uint64_t(uintptr_t(ptr) - mapBase);
        const uint64_t start = rel & ~pageMask;
        uint64_t end = (rel + bytesWanted + pageMask) & ~pageMask;
        if (end > mappedLimit)
            end = mappedLimit;
        if (end > start)
            wanted.push_back({m, uint64_t(mapBase) + start, uint64_t(mapBase) + end});
        return true;
    };

    for (PackSectionId id : kPackWindowCpuRangePriority) {
        const uint64_t clamped = id == PackFastKeys ? h.section[id].bytes : std::min(h.tier0[id], h.section[id].bytes);
        if (clamped && !pushMapped(pack.sectionMapping(id), pack.section<uint8_t>(id), clamped))
            return 0;
        if (id == PackSegments) {
            uint32_t wordsAt = 0, wordsBytes = 0;
            if (pack.segmentWords(wordsAt, wordsBytes) && uint64_t(wordsAt) <= h.tier0[PackHeap] &&
                uint64_t(wordsBytes) <= h.tier0[PackHeap] - wordsAt) {
                if (!pushMapped(pack.sectionMapping(PackHeap), pack.section<uint8_t>(PackHeap) + wordsAt, wordsBytes))
                    return 0;
            }
        }
    }
    return packWindowCoalesceCpuSpans(wanted, cap, maxBytes, out);
}

}  // namespace gm20b
