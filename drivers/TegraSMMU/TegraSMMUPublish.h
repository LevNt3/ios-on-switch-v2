// SPDX-License-Identifier: BSD-2-Clause-Patent
// A change to an attached domain (TegraSMMUDomain.h) made visible to its engines: the table bytes written go to memory
// (the SMMU does not snoop the CPU's caches; op is the caller's clean or clean-and-invalidate), then the SMMU drops its
// cached copies. Page and directory entries flush only their 64-byte PTC groups and the ASID's TLB
// (switch_smmu_flush_range); only overflow or > kFlushCollapseLines collapses to tegra_smmu_flush. Nothing written,
// nothing flushed.
#pragma once
#include "TegraSMMU.h"
#include "TegraSMMUDomain.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"

namespace switch_smmu_detail {
constexpr uint64_t kPtcGroupBytes = 32, kPtcSixteenBytes = 64, kTlbSectionBytes = 4ULL << 20;
constexpr uint64_t kFlushCollapseLines = SWITCH_SMMU_FLUSH_COLLAPSE_LINES;

inline void cleanChanges(const TegraSMMUDomain::Changes &changes, switch_dcache_op op)
{
    if (changes.overflow || (!changes.count && !changes.dirGroups)) {
        switch_dcache_lines(op, reinterpret_cast<const void *>(changes.dirtyLow), changes.dirtyHigh - changes.dirtyLow);
    } else {
        for (uint64_t groups = changes.dirGroups; groups;) {
            const uint32_t first = static_cast<uint32_t>(__builtin_ctzll(groups));
            const uint64_t shifted = groups >> first;
            const uint32_t run = shifted == ~0ULL ? 64u - first : static_cast<uint32_t>(__builtin_ctzll(~shifted));
            switch_dcache_lines(
                op, reinterpret_cast<const void *>(changes.dirVa + static_cast<uintptr_t>(first) * kPtcSixteenBytes),
                static_cast<size_t>(run) * kPtcSixteenBytes);
            if (first + run >= 64u)
                break;
            groups &= ~(((1ULL << run) - 1ULL) << first);
        }
        for (uint32_t i = 0; i < changes.count; ++i)
            switch_dcache_lines(op, reinterpret_cast<const void *>(changes.ranges[i].low),
                                changes.ranges[i].high - changes.ranges[i].low);
    }
    switch_dcache_sync();
}

inline void flushDirGroups(uint32_t asid, uint64_t dirPa, uint64_t dirGroups)
{
    while (dirGroups) {
        const uint32_t first = static_cast<uint32_t>(__builtin_ctzll(dirGroups));
        const uint64_t shifted = dirGroups >> first;
        const uint32_t run = shifted == ~0ULL ? 64u - first : static_cast<uint32_t>(__builtin_ctzll(~shifted));
        const uint64_t remaining = first + run >= 64u ? 0ULL : (dirGroups & ~(((1ULL << run) - 1ULL) << first));
        const uint64_t pa = dirPa + static_cast<uint64_t>(first) * kPtcSixteenBytes;
        const uint64_t bytes = static_cast<uint64_t>(run) * kPtcSixteenBytes;
        switch_smmu_flush_range(asid, pa, bytes, 0, remaining ? 0 : TegraSMMUDomain::kLimit);
        dirGroups = remaining;
    }
}

inline void flushChanges(const TegraSMMUDomain::Changes &changes, uint32_t asid, bool wholeGranules)
{
    if (changes.overflow || (!changes.count && !changes.dirGroups)) {
        tegra_smmu_flush(asid);
        return;
    }
    if (!changes.dirGroups && changes.count == 1) {
        const auto &r = changes.ranges[0];
        uint64_t startPa = r.pa, bytes = r.high - r.low;
        if (wholeGranules) {
            const uint64_t endPa = (startPa + bytes + kPtcSixteenBytes - 1) & ~(kPtcSixteenBytes - 1);
            startPa &= ~(kPtcSixteenBytes - 1);
            bytes = endPa - startPa;
        }
        switch_smmu_flush_range(asid, startPa, bytes, r.iovaLow, r.iovaHigh - r.iovaLow);
        return;
    }
    uint64_t ptcSteps = static_cast<uint64_t>(__builtin_popcountll(changes.dirGroups)) * 2ULL;
    for (uint32_t i = 0; i < changes.count; ++i) {
        const auto &r = changes.ranges[i];
        const uint64_t ptcStart = r.pa & ~(kPtcSixteenBytes - 1);
        uint64_t ptcEnd = r.pa + (r.high - r.low);
        if (wholeGranules)
            ptcEnd = (ptcEnd + kPtcSixteenBytes - 1) & ~(kPtcSixteenBytes - 1);
        ptcSteps += (ptcEnd - ptcStart + kPtcGroupBytes - 1) / kPtcGroupBytes;
        if (ptcSteps > kFlushCollapseLines) {
            tegra_smmu_flush(asid);
            return;
        }
    }
    const bool hasDir = changes.dirGroups != 0;
    for (uint32_t i = 0; i < changes.count; ++i) {
        const auto &r = changes.ranges[i];
        uint64_t startPa = r.pa, bytes = r.high - r.low;
        if (wholeGranules) {
            const uint64_t endPa = (startPa + bytes + kPtcSixteenBytes - 1) & ~(kPtcSixteenBytes - 1);
            startPa &= ~(kPtcSixteenBytes - 1);
            bytes = endPa - startPa;
        }
        switch_smmu_flush_range(asid, startPa, bytes, hasDir ? 0 : r.iovaLow, hasDir ? 0 : r.iovaHigh - r.iovaLow);
    }
    if (hasDir)
        flushDirGroups(asid, changes.dirPa, changes.dirGroups);
}
}  // namespace switch_smmu_detail

inline void switch_smmu_publish(TegraSMMUDomain &domain, uint32_t asid, switch_dcache_op op)
{
    TegraSMMUDomain::Changes changes = {};
    if (!domain.takeChanges(&changes))
        return;
    switch_smmu_detail::cleanChanges(changes, op);
    switch_smmu_detail::flushChanges(changes, asid, false);
}

// Fresh 64 KiB-granule mappings in a pre-reserved window: Tegra210 SMMU fills PTC/TLB only on client access and unmap
// flushes both 32-byte atoms of every freed granule before reuse, so no stale PTC or TLB entry exists.
inline void switch_smmu_publish_fresh(TegraSMMUDomain &domain, uint32_t asid, switch_dcache_op op)
{
    TegraSMMUDomain::Changes changes = {};
    if (!domain.takeChanges(&changes))
        return;
    switch_smmu_detail::cleanChanges(changes, op);
    if (changes.directory) {
        if (changes.overflow || !changes.dirGroups) {
            tegra_smmu_flush(asid);
        } else {
            switch_smmu_detail::flushDirGroups(asid, changes.dirPa, changes.dirGroups);
        }
    }
}

// Unmap of 64 KiB granules: flush full 64-byte PTE groups (both 32-byte atoms) before granules return to the space.
inline void switch_smmu_publish_granules(TegraSMMUDomain &domain, uint32_t asid, switch_dcache_op op)
{
    TegraSMMUDomain::Changes changes = {};
    if (!domain.takeChanges(&changes))
        return;
    switch_smmu_detail::cleanChanges(changes, op);
    switch_smmu_detail::flushChanges(changes, asid, true);
}
