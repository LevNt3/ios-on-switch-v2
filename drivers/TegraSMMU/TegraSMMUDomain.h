// SPDX-License-Identifier: BSD-2-Clause-Patent
// One Tegra210 MC SMMU address space (Linux iommu/tegra-smmu.c layout): a 4 KiB page directory of 1024 entries, each
// covering 4 MiB, and 4 KiB page tables of 1024 entries. A directory entry is its table's PFN | READ 31 | WRITE 30 |
// NONSECURE 29 | NEXT 28, or without NEXT a 4 MiB section: the section's PFN | READ | (WRITE) | NONSECURE (L4T's
// tegra-smmu.c, the Switch's Linux, maps, splits and walks them; mainline maps 4 KiB only); a table entry is the page's
// PFN | READ | (WRITE) | NONSECURE. Addresses are 32 bits.
//
// Plain state over the caller's physically contiguous, below-4-GiB table buffer: page 0 is the directory, the others are
// handed out as tables in order (so the tables reserve() installs for a range are consecutive pages). No IOKit: TegraVIC,
// the display's domain and test/smmu_domain_test.cpp share it. Every change records the bytes it wrote, the IOVAs whose
// page entries it wrote and whether it wrote the directory (takeChange): the caller cleans the bytes to memory, which
// the SMMU reads without snooping, then flushes the SMMU's caches of them (TegraSMMUPublish.h). The registers that
// select a directory are global, so attaching is TegraSMMU.h's job.
#pragma once
#include <stdint.h>

struct TegraSMMUDomain {
    static constexpr uint32_t kRead = 1u << 31, kWrite = 1u << 30, kNonSecure = 1u << 29, kNext = 1u << 28;
    static constexpr uint32_t kPfnMask = 0x3fffff, kEntries = 1024, kMaxDirtyRanges = 8;
    static constexpr uint64_t kPage = 4096, kSpan = 4ULL << 20, kLimit = 1ULL << 32, kPaLimit = 1ULL << 34;

    // The table bytes [low, high) written since the last take, from physical address pa on; the IOVAs [iovaLow,
    // iovaHigh) whose page entries they hold; directory: a directory entry among them, so any IOVA may have changed.
    struct Change {
        uintptr_t low, high;
        uint64_t pa, iovaLow, iovaHigh;
        bool directory;
    };

    struct DirtyRange {
        uintptr_t low, high;
        uint64_t pa, iovaLow, iovaHigh;
    };

    struct Changes {
        DirtyRange ranges[kMaxDirtyRanges];
        uint32_t count;
        uintptr_t dirtyLow, dirtyHigh;
        uintptr_t dirVa;
        uint64_t dirPa;
        uint64_t dirGroups;
        bool directory, overflow;
    };

    uint32_t *va = nullptr;
    uint64_t pa = 0;
    uint32_t pages = 0, used = 0, reservedForSplit = 0;
    uint32_t dynamicSections[kEntries / 32] = {};
    uint16_t savedTable[kEntries] = {};
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    uint32_t activeSections = 0, sectionPromotions = 0, sectionSplits = 0;
#endif
    uintptr_t dirtyLow = UINTPTR_MAX, dirtyHigh = 0;
    uint64_t iovaLow = UINT64_MAX, iovaHigh = 0;
    DirtyRange dirtyRanges[kMaxDirtyRanges] = {};
    uint32_t dirtyCount = 0;
    uint64_t dirGroups = 0;
    bool directoryDirty = false, dirtyOverflow = false;

    // tables: count 4 KiB pages at physical address tablesPa (page 0 becomes the empty directory). False when the buffer
    // cannot be one (unaligned, above 4 GiB, no room for a table).
    bool init(void *tables, uint64_t tablesPa, uint32_t count)
    {
        if (!tables || count < 2 || (tablesPa & (kPage - 1)) ||
            tablesPa + static_cast<uint64_t>(count) * kPage > kLimit)
            return false;
        va = static_cast<uint32_t *>(tables);
        pa = tablesPa;
        pages = count;
        used = 1;
        reservedForSplit = 0;
        for (uint32_t &w : dynamicSections)
            w = 0;
        for (uint16_t &s : savedTable)
            s = 0;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        activeSections = 0;
        sectionPromotions = 0;
        sectionSplits = 0;
#endif
        clearDirty();
        clear(va, kEntries);
        return true;
    }

    uint32_t *table(uint32_t index) const
    {
        return va + static_cast<uint64_t>(index) * kEntries;
    }

    uint64_t tablePa(uint32_t index) const
    {
        return pa + static_cast<uint64_t>(index) * kPage;
    }

    // PTB_DATA for this directory.
    uint32_t ptb() const
    {
        return static_cast<uint32_t>(pa >> 12) | kRead | kWrite | kNonSecure;
    }

    static constexpr bool validPa(uint64_t phys)
    {
        return phys < kPaLimit && (phys & (kPage - 1)) == 0;
    }

    static constexpr bool validSectionPa(uint64_t phys)
    {
        return phys < kPaLimit && (phys & (kSpan - 1)) == 0;
    }

    static uint32_t entry(uint64_t page, bool writable)
    {
        if (!validPa(page))
            return 0;
        return (static_cast<uint32_t>(page >> 12) & kPfnMask) | kRead | kNonSecure | (writable ? kWrite : 0);
    }

    uint32_t tableIndexOf(uint32_t pde) const
    {
        if (!(pde & kNext))
            return 0;
        const uint64_t at = static_cast<uint64_t>(pde & kPfnMask) << 12;
        if (at < pa + kPage || at >= pa + static_cast<uint64_t>(pages) * kPage)
            return 0;
        return static_cast<uint32_t>((at - pa) / kPage);
    }

    static bool tableIsEmpty(const uint32_t *t)
    {
        uint32_t any = 0;
        for (uint32_t e = 0; e < kEntries; ++e)
            any |= t[e];
        return any == 0;
    }

    // The table covering iova; installed (the next free page) when create. nullptr: out of range, out of tables, a
    // section, or a directory entry that is not one of this buffer's tables.
    uint32_t *tableFor(uint64_t iova, bool create)
    {
        if (!va || iova >= kLimit)
            return nullptr;
        uint32_t &pde = va[iova >> 22];
        if (pde != 0 && !(pde & kNext))
            return nullptr;
        if (!(pde & kNext)) {
            if (!create || used + reservedForSplit >= pages)
                return nullptr;
            const uint32_t index = used++;
            clearTable(table(index), iova & ~(kSpan - 1));
            pde = static_cast<uint32_t>(tablePa(index) >> 12) | kRead | kWrite | kNonSecure | kNext;
            touch(&pde, sizeof(pde));
        }
        const uint32_t index = tableIndexOf(pde);
        return index ? table(index) : nullptr;
    }

    uint32_t *pte(uint64_t iova, bool create)
    {
        uint32_t *t = tableFor(iova, create);
        return t ? &t[(iova >> 12) & (kEntries - 1)] : nullptr;
    }

    // The tables [iova, iova + bytes) touches: what reserve() installs for it in an empty domain.
    static constexpr uint32_t tablesFor(uint64_t iova, uint64_t bytes)
    {
        return bytes ? static_cast<uint32_t>((iova + bytes - 1) / kSpan - iova / kSpan + 1) : 0;
    }

    // Tables for [iova, iova + bytes), installed now; a range not yet covered gets consecutive pages. False when out of tables.
    bool reserve(uint64_t iova, uint64_t bytes)
    {
        if (!bytes)
            return true;
        if (!va || iova >= kLimit || bytes > kLimit - iova)
            return false;
        for (uint64_t at = iova & ~(kSpan - 1); at < iova + bytes; at += kSpan) {
            if (!tableFor(at, true))
                return false;
        }
        return true;
    }

    // The 4 MiB at iova (aligned, its directory entry empty) mapped to the 4 MiB at target (aligned) by one directory
    // entry.
    bool section(uint64_t iova, uint64_t target, bool writable)
    {
        if (!va || iova >= kLimit || (iova & (kSpan - 1)) != 0 || !validSectionPa(target) || va[iova >> 22] != 0)
            return false;
        va[iova >> 22] = entry(target, writable);
        touch(&va[iova >> 22], sizeof(uint32_t));
        noteIovaRange(iova, iova + kSpan);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        ++activeSections;
        ++sectionPromotions;
#endif
        return true;
    }

    // Promotes an L2 table PDE to a 4 MiB section while retaining the table page index in savedTable[pdi] so full unmap
    // restores the empty table and partial unmap splits without allocating.
    bool promoteReservedSection(uint32_t pdi, uint64_t target, bool writable, bool allowOverwrite = false)
    {
        const uint32_t index = tableIndexOf(va[pdi]);
        if (!index || index > UINT16_MAX || !validSectionPa(target))
            return false;
        uint32_t *t = table(index);
        const uint64_t spanBase = static_cast<uint64_t>(pdi) << 22;
        if (!tableIsEmpty(t)) {
            if (!allowOverwrite)
                return false;
            clearTable(t, spanBase);
        }
        savedTable[pdi] = static_cast<uint16_t>(index);
        va[pdi] = entry(target, writable);
        touch(&va[pdi], sizeof(uint32_t));
        noteIovaRange(spanBase, spanBase + kSpan);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        ++activeSections;
        ++sectionPromotions;
#endif
        return true;
    }

    bool canIdentityRange(uint64_t first, uint64_t end, bool writable) const
    {
        if (!va || first >= kLimit || end > kLimit || first >= end)
            return false;
        const uint32_t firstPdi = static_cast<uint32_t>(first >> 22);
        const uint32_t lastPdi = static_cast<uint32_t>((end - 1) >> 22);
        uint32_t needed = 0;
        for (uint32_t pdi = firstPdi; pdi <= lastPdi; ++pdi) {
            const uint64_t spanBase = static_cast<uint64_t>(pdi) << 22;
            const bool full = first <= spanBase && end >= spanBase + kSpan;
            const uint32_t pde = va[pdi];
            if (pde == 0) {
                if (!full)
                    ++needed;
            } else if ((pde & kNext) != 0) {
                if (!tableIndexOf(pde))
                    return false;
            } else {
                if ((static_cast<uint64_t>(pde & kPfnMask) << 12) != spanBase)
                    return false;
                if (!full && pde != entry(spanBase, writable) && !savedTable[pdi] && !isDynamicSection(pdi))
                    ++needed;
            }
        }
        return used + reservedForSplit <= pages && needed <= pages - used - reservedForSplit;
    }

    // [at, at + bytes) mapped to itself (bytes rounded up to pages), promoting aligned 4 MiB runs to sections.
    bool identity(uint64_t at, uint64_t bytes, bool writable)
    {
        if (!bytes)
            return true;
        if (!va || at >= kLimit || bytes > kLimit - at)
            return false;
        const uint64_t first = at & ~(kPage - 1);
        const uint64_t end = (at + bytes + kPage - 1) & ~(kPage - 1);
        if (!canIdentityRange(first, end, writable))
            return false;
        for (uint64_t page = first; page < end;) {
            const uint32_t pdi = static_cast<uint32_t>(page >> 22);
            if ((page & (kSpan - 1)) == 0 && end - page >= kSpan) {
                const uint32_t pde = va[pdi];
                const uint32_t want = entry(page, writable);
                if (pde == 0) {
                    if (!section(page, page, writable))
                        return false;
                } else if ((pde & kNext) != 0) {
                    if (!promoteReservedSection(pdi, page, writable, true))
                        return false;
                } else if (pde != want) {
                    va[pdi] = want;
                    touch(&va[pdi], sizeof(uint32_t));
                    noteIovaRange(page, page + kSpan);
                }
                page += kSpan;
                continue;
            }
            const uint32_t pde = va[pdi];
            if (pde != 0 && !(pde & kNext)) {
                const uint64_t spanBase = page & ~(kSpan - 1);
                if (pde == entry(spanBase, writable)) {
                    const uint64_t spanEnd = spanBase + kSpan;
                    page = end < spanEnd ? end : spanEnd;
                    continue;
                }
                if (!splitSection(pdi))
                    return false;
            }
            uint32_t *p = pte(page, true);
            if (!p)
                return false;
            setPte(p, page, entry(page, writable));
            page += kPage;
        }
        return true;
    }

    bool isDynamicSection(uint32_t pdi) const
    {
        return (dynamicSections[pdi / 32] & (1u << (pdi % 32))) != 0u;
    }

    void markDynamicSection(uint32_t pdi)
    {
        const uint32_t bit = 1u << (pdi % 32);
        if ((dynamicSections[pdi / 32] & bit) == 0u) {
            dynamicSections[pdi / 32] |= bit;
            ++reservedForSplit;
        }
    }

    void clearDynamicSection(uint32_t pdi)
    {
        const uint32_t bit = 1u << (pdi % 32);
        if ((dynamicSections[pdi / 32] & bit) != 0u) {
            dynamicSections[pdi / 32] &= ~bit;
            --reservedForSplit;
        }
    }

    static bool isContiguousSpan(const uint64_t *pagesPa, uint32_t offset)
    {
        for (uint32_t k = 1; k < kEntries; ++k) {
            if (pagesPa[offset + k] != pagesPa[offset] + static_cast<uint64_t>(k) * kPage)
                return false;
        }
        return true;
    }

    static bool hasAlignedSectionSpan(const uint64_t *pagesPa, uint32_t count)
    {
        if (!pagesPa || count < kEntries)
            return false;
        for (uint32_t i = 0; i + kEntries <= count; i += kEntries) {
            if (validSectionPa(pagesPa[i]) && isContiguousSpan(pagesPa, i))
                return true;
        }
        return false;
    }

    bool canMapRange(uint64_t iova, uint32_t count, const uint64_t *pagesPa = nullptr) const
    {
        if (!va || !count || (iova & (kPage - 1)) != 0 || iova >= kLimit ||
            static_cast<uint64_t>(count) > (kLimit - iova) / kPage)
            return false;
        if (pagesPa) {
            for (uint32_t i = 0; i < count; ++i) {
                if (!validPa(pagesPa[i]))
                    return false;
            }
        }
        const uint32_t firstPdi = static_cast<uint32_t>(iova >> 22);
        const uint32_t lastPdi = static_cast<uint32_t>((iova + static_cast<uint64_t>(count - 1) * kPage) >> 22);
        uint32_t needed = 0;
        for (uint32_t pdi = firstPdi; pdi <= lastPdi; ++pdi) {
            const uint32_t pde = va[pdi];
            if (pde != 0 && !(pde & kNext))
                return false;
            if ((pde & kNext) != 0 && !tableIndexOf(pde))
                return false;
            if (pde == 0)
                ++needed;
        }
        return used + reservedForSplit <= pages && needed <= pages - used - reservedForSplit;
    }

    bool splitSection(uint32_t pdi)
    {
        uint32_t &pde = va[pdi];
        if (pde == 0 || (pde & kNext) != 0)
            return false;
        const uint32_t saved = savedTable[pdi];
        const bool dynamic = isDynamicSection(pdi);
        uint32_t index = 0;
        if (saved) {
            index = saved;
            savedTable[pdi] = 0;
        } else {
            if ((!dynamic && used + reservedForSplit >= pages) || used >= pages)
                return false;
            if (dynamic)
                clearDynamicSection(pdi);
            index = used++;
        }
        const uint64_t base = static_cast<uint64_t>(pde & kPfnMask) << 12;
        const bool writable = (pde & kWrite) != 0;
        const uint64_t spanBase = static_cast<uint64_t>(pdi) << 22;
        uint32_t *t = table(index);
        for (uint32_t e = 0; e < kEntries; ++e)
            t[e] = entry(base + static_cast<uint64_t>(e) * kPage, writable);
        touch(t, kPage);
        recordSpan(t, kEntries, spanBase, spanBase + kSpan);
        pde = static_cast<uint32_t>(tablePa(index) >> 12) | kRead | kWrite | kNonSecure | kNext;
        touch(&pde, sizeof(pde));
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        if (activeSections)
            --activeSections;
        ++sectionSplits;
#endif
        return true;
    }

    // count pages (physical addresses) from iova on; their tables must exist or be installable.
    bool map(uint64_t iova, const uint64_t *pagesPa, uint32_t count, bool writable)
    {
        if (!count)
            return true;
        if (!pagesPa || !canMapRange(iova, count, pagesPa))
            return false;
        for (uint32_t i = 0; i < count;) {
            const uint64_t at = iova + static_cast<uint64_t>(i) * kPage;
            const uint32_t pdi = static_cast<uint32_t>(at >> 22);
            if (((at | pagesPa[i]) & (kSpan - 1)) == 0 && count - i >= kEntries && isContiguousSpan(pagesPa, i)) {
                if (va[pdi] == 0 && used + reservedForSplit < pages && section(at, pagesPa[i], writable)) {
                    markDynamicSection(pdi);
                    i += kEntries;
                    continue;
                }
                if ((va[pdi] & kNext) != 0 && promoteReservedSection(pdi, pagesPa[i], writable, false)) {
                    i += kEntries;
                    continue;
                }
            }
            uint32_t *p = pte(at, true);
            if (!p) {
                if (i > 0)
                    unmap(iova, i);
                return false;
            }
            setPte(p, at, entry(pagesPa[i], writable));
            ++i;
        }
        return true;
    }

    void unmap(uint64_t iova, uint32_t count)
    {
        if (!va || !count || iova >= kLimit)
            return;
        for (uint32_t i = 0; i < count;) {
            const uint64_t at = iova + static_cast<uint64_t>(i) * kPage;
            if (at >= kLimit)
                break;
            const uint32_t pdi = static_cast<uint32_t>(at >> 22);
            uint32_t &pde = va[pdi];
            if (pde != 0 && !(pde & kNext)) {
                if ((at & (kSpan - 1)) == 0 && count - i >= kEntries) {
                    if (savedTable[pdi]) {
                        const uint32_t index = savedTable[pdi];
                        savedTable[pdi] = 0;
                        pde = static_cast<uint32_t>(tablePa(index) >> 12) | kRead | kWrite | kNonSecure | kNext;
                    } else {
                        pde = 0;
                        clearDynamicSection(pdi);
                    }
                    touch(&pde, sizeof(pde));
                    noteIovaRange(at, at + kSpan);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
                    if (activeSections)
                        --activeSections;
#endif
                    i += kEntries;
                    continue;
                }
                if (!splitSection(pdi))
                    return;
            }
            if (uint32_t *p = pte(at, false); p && *p)
                setPte(p, at, 0);
            ++i;
        }
    }

    // The physical address iova translates to; UINT64_MAX when unmapped (the SMMU would fault).
    uint64_t translate(uint64_t iova) const
    {
        if (!va || iova >= kLimit)
            return UINT64_MAX;
        const uint32_t pde = va[iova >> 22];
        if (!(pde & kNext))
            return (pde & kRead) ? (static_cast<uint64_t>(pde & kPfnMask) << 12) + (iova & (kSpan - 1)) : UINT64_MAX;
        const uint64_t at = static_cast<uint64_t>(pde & kPfnMask) << 12;
        if (at < pa + kPage || at >= pa + static_cast<uint64_t>(pages) * kPage)
            return UINT64_MAX;
        const uint32_t e = table(static_cast<uint32_t>((at - pa) / kPage))[(iova >> 12) & (kEntries - 1)];
        return (e & kRead) ? (static_cast<uint64_t>(e & kPfnMask) << 12) | (iova & (kPage - 1)) : UINT64_MAX;
    }

    // What changed since the last take (takeDirty, takeChange or takeChanges); false when nothing did.
    bool takeChange(Change *out)
    {
        if (dirtyLow >= dirtyHigh)
            return false;
        *out = {dirtyLow, dirtyHigh, pa + (dirtyLow - reinterpret_cast<uintptr_t>(va)),
                iovaLow,  iovaHigh,  directoryDirty};
        clearDirty();
        return true;
    }

    bool takeChanges(Changes *out)
    {
        if (dirtyLow >= dirtyHigh)
            return false;
        out->count = dirtyCount;
        for (uint32_t i = 0; i < dirtyCount; ++i)
            out->ranges[i] = dirtyRanges[i];
        out->dirtyLow = dirtyLow;
        out->dirtyHigh = dirtyHigh;
        out->dirVa = reinterpret_cast<uintptr_t>(va);
        out->dirPa = pa;
        out->dirGroups = dirGroups;
        out->directory = directoryDirty;
        out->overflow = dirtyOverflow;
        clearDirty();
        return true;
    }

    // The bytes written since the last take, for a caller that cleans them and then attaches (which flushes all).
    bool takeDirty(uintptr_t *low, uintptr_t *high)
    {
        Change change{};
        if (!takeChange(&change))
            return false;
        *low = change.low;
        *high = change.high;
        return true;
    }

    void clearDirty()
    {
        dirtyLow = UINTPTR_MAX;
        dirtyHigh = 0;
        iovaLow = UINT64_MAX;
        iovaHigh = 0;
        dirtyCount = 0;
        dirGroups = 0;
        directoryDirty = false;
        dirtyOverflow = false;
    }

    void recordSpan(const uint32_t *p, uint32_t entries, uint64_t spanLow, uint64_t spanHigh)
    {
        if (dirtyOverflow || !entries)
            return;
        const uintptr_t at = reinterpret_cast<uintptr_t>(p);
        const uintptr_t end = at + static_cast<uintptr_t>(entries) * sizeof(*p);
        constexpr uintptr_t kGroupBytes = 64;
        constexpr uint64_t kGroupIova = 64ULL * 1024;
        auto merges = [&](const DirtyRange &r) {
            const uintptr_t rLow = r.low & ~(kGroupBytes - 1);
            const uintptr_t rHigh = (r.high + kGroupBytes - 1) & ~(kGroupBytes - 1);
            const uint64_t iLow = r.iovaLow & ~(kGroupIova - 1);
            const uint64_t iHigh = (r.iovaHigh + kGroupIova - 1) & ~(kGroupIova - 1);
            return at <= rHigh && end >= rLow && spanLow <= iHigh && spanHigh >= iLow;
        };
        auto extend = [&](DirtyRange &r) {
            if (at < r.low) {
                r.low = at;
                r.pa = pa + (at - reinterpret_cast<uintptr_t>(va));
            }
            if (end > r.high)
                r.high = end;
            if (spanLow < r.iovaLow)
                r.iovaLow = spanLow;
            if (spanHigh > r.iovaHigh)
                r.iovaHigh = spanHigh;
        };
        if (dirtyCount && merges(dirtyRanges[dirtyCount - 1])) {
            extend(dirtyRanges[dirtyCount - 1]);
            return;
        }
        for (uint32_t i = 0; i + 1 < dirtyCount; ++i) {
            if (merges(dirtyRanges[i])) {
                extend(dirtyRanges[i]);
                return;
            }
        }
        if (dirtyCount == kMaxDirtyRanges) {
            dirtyOverflow = true;
            return;
        }
        dirtyRanges[dirtyCount++] = {at, end, pa + (at - reinterpret_cast<uintptr_t>(va)), spanLow, spanHigh};
    }

    void noteIovaRange(uint64_t low, uint64_t high)
    {
        if (low < iovaLow)
            iovaLow = low;
        if (high > iovaHigh)
            iovaHigh = high;
    }

    void setPte(uint32_t *p, uint64_t iova, uint32_t value)
    {
        *p = value;
        touch(p, sizeof(*p));
        const uint64_t page = iova & ~(kPage - 1);
        noteIovaRange(page, page + kPage);
        recordSpan(p, 1, page, page + kPage);
    }

    void touch(const void *p, uintptr_t bytes)
    {
        if (!bytes)
            return;
        const uintptr_t at = reinterpret_cast<uintptr_t>(p), directory = reinterpret_cast<uintptr_t>(va);
        if (at < directory + kPage && at + bytes > directory) {
            directoryDirty = true;
            const uintptr_t start = at > directory ? at - directory : 0;
            const uintptr_t end = at + bytes < directory + kPage ? at + bytes - directory : kPage;
            const uint32_t firstGroup = static_cast<uint32_t>(start / 64u);
            const uint32_t lastGroup = static_cast<uint32_t>((end - 1u) / 64u);
            const uint32_t count = lastGroup - firstGroup + 1u;
            dirGroups |= count >= 64u ? ~0ULL : (((1ULL << count) - 1ULL) << firstGroup);
        }
        if (at < dirtyLow)
            dirtyLow = at;
        if (at + bytes > dirtyHigh)
            dirtyHigh = at + bytes;
    }

    void clear(uint32_t *p, uint32_t count)
    {
        for (uint32_t i = 0; i < count; ++i)
            p[i] = 0;
        touch(p, static_cast<uintptr_t>(count) * sizeof(*p));
    }

    void clearTable(uint32_t *t, uint64_t spanBase)
    {
        clear(t, kEntries);
        recordSpan(t, kEntries, spanBase, spanBase + kSpan);
    }
};
