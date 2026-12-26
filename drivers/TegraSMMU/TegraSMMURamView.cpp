// SPDX-License-Identifier: BSD-2-Clause-Patent
// See TegraSMMURamView.h.
#include <IOKit/IOLib.h>
#include "TegraSMMU.h"
#include "TegraSMMURamView.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"

namespace {
void lockIf(IOLock *lock)
{
    if (lock)
        IOLockLock(lock);
}

void unlockIf(IOLock *lock)
{
    if (lock)
        IOLockUnlock(lock);
}

struct StagedTable {
    TegraSMMUIdentityTable *table = nullptr;
    uint16_t *users = nullptr;
    TegraSMMURamViewChunk *chunk = nullptr;

    bool any() const
    {
        return table != nullptr || users != nullptr || chunk != nullptr;
    }

    bool ready(bool needChunk) const
    {
        return table != nullptr && users != nullptr && (!needChunk || chunk != nullptr);
    }

    bool alloc(bool needChunk, uint32_t chunkTables)
    {
        if (!table)
            table = IONew(TegraSMMUIdentityTable, 1);
        if (!users) {
            users = IONew(uint16_t, TegraSMMUDomain::kEntries);
            if (users)
                bzero(users, TegraSMMUDomain::kEntries * sizeof(uint16_t));
        }
        if (needChunk && !chunk)
            chunk = TegraSMMURamViewEnv::allocChunk(chunkTables);
        return ready(needChunk);
    }

    void free()
    {
        if (table)
            IODelete(table, TegraSMMUIdentityTable, 1);
        if (users)
            IODelete(users, uint16_t, TegraSMMUDomain::kEntries);
        if (chunk)
            TegraSMMURamViewEnv::freeChunk(chunk);
        table = nullptr;
        users = nullptr;
        chunk = nullptr;
    }
};
}  // namespace

TegraSMMURamViewChunk *TegraSMMURamViewEnv::allocChunk(uint32_t tables)
{
    uint32_t count = tables < kChunkTables ? kChunkTables : tables;
    if (count > kReserveChunkTables)
        count = kReserveChunkTables;
    auto *chunk = IONew(TegraSMMURamViewChunk, 1);
    if (!chunk)
        return nullptr;
    *chunk = {};
    if (!switch_dma_alloc(&chunk->buffer, static_cast<size_t>(count) * TegraSMMUDomain::kPage)) {
        IODelete(chunk, TegraSMMURamViewChunk, 1);
        return nullptr;
    }
    chunk->capacity = static_cast<uint32_t>(chunk->buffer.size / TegraSMMUDomain::kPage);
    return chunk;
}

void TegraSMMURamViewEnv::freeChunk(TegraSMMURamViewChunk *chunk)
{
    if (!chunk)
        return;
    switch_dma_free(&chunk->buffer);
    IODelete(chunk, TegraSMMURamViewChunk, 1);
}

TegraSMMUIdentityTable *TegraSMMURamViewEnv::takeTable(TegraSMMUIdentityTable *table, uint16_t *users)
{
    const uint64_t at = static_cast<uint64_t>(chunks->used++) * TegraSMMUDomain::kPage;
    *table = {reinterpret_cast<uint32_t *>(chunks->buffer.va + at),
              chunks->buffer.pa + at,
              0,
              users,
              0,
              0,
              nullptr,
              0,
              0,
              0,
              {},
              0,
              false};
    return table;
}

TegraSMMUIdentityTable *TegraSMMURamViewEnv::makeTable()
{
    if (staged) {
        TegraSMMUIdentityTable *table = staged;
        staged = nullptr;
        return table;
    }
    if (!hasFreePage()) {
        TegraSMMURamViewChunk *fresh = allocChunk(kChunkTables);
        if (!fresh)
            return nullptr;
        addChunk(fresh);
    }
    StagedTable fresh;
    if (!fresh.alloc(false, kChunkTables)) {
        fresh.free();
        return nullptr;
    }
    return takeTable(fresh.table, fresh.users);
}

void TegraSMMURamViewEnv::clean(const void *va, size_t bytes)
{
    switch_dcache_clean_lines(va, bytes);
}

void TegraSMMURamViewEnv::sync()
{
    switch_dcache_sync();
}

void TegraSMMURamViewEnv::flushAsid(uint32_t asid)
{
    tegra_smmu_flush(asid);
}

void TegraSMMURamViewEnv::flush(uint32_t asid, const switch_smmu_table_flush *tables, uint32_t count)
{
    switch_smmu_flush_tables(asid, tables, count);
}

bool TegraSMMURamView::init(uint32_t asidLow, uint32_t asidHigh, bool needLock)
{
    if (ready_)
        return true;
    IOLock *lock = needLock ? IOLockAlloc() : nullptr;
    if ((needLock && !lock) || !switch_dma_alloc(&low_, TegraSMMUDomain::kPage) ||
        !switch_dma_alloc(&high_, TegraSMMUDomain::kPage) ||
        !core_.init(&env_, asidLow, reinterpret_cast<uint32_t *>(low_.va), low_.pa, asidHigh,
                    reinterpret_cast<uint32_t *>(high_.va), high_.pa)) {
        switch_dma_free(&low_);
        switch_dma_free(&high_);
        if (lock)
            IOLockFree(lock);
        return false;
    }
    lock_ = lock;
    ready_ = true;
    return true;
}

int TegraSMMURamView::attach(uint32_t asidReg, uint32_t translationReg, uint32_t translationBits, bool alwaysTranslated,
                             uint32_t asid2, uint32_t ptb2, char *line, size_t size)
{
    const uint32_t fault = tegra_smmu_fault_ptb();
    if (!ready_ || !fault) {
        snprintf(line, size, "no memory for the view's directories or the fault directory");
        return -1;
    }
    const uint32_t asids[4] = {core_.halves[0].asid, core_.halves[1].asid, asid2 ? asid2 : TEGRA_SMMU_ASID_FAULT,
                               TEGRA_SMMU_ASID_FAULT};
    const uint32_t ptbs[4] = {core_.ptb(0), core_.ptb(1), asid2 ? ptb2 : fault, fault};
    return tegra_smmu_attach_split(asids, ptbs, asidReg, translationReg, translationBits, alwaysTranslated, line, size);
}

int TegraSMMURamView::attachNarrow(uint32_t asidReg, uint32_t translationReg, uint32_t translationBits, char *line,
                                   size_t size)
{
    if (!ready_) {
        snprintf(line, size, "no memory for the view's directories");
        return -1;
    }
    return tegra_smmu_attach(core_.halves[0].asid, core_.ptb(0), asidReg, translationReg, translationBits, line, size);
}

bool TegraSMMURamView::ensureSlotLocked(uint64_t pa, uint32_t chunkTables)
{
    if (core_.hasTable(pa))
        return true;
    StagedTable staged;
    bool ok = false;
    for (;;) {
        if (core_.hasTable(pa)) {
            ok = true;
            break;
        }
        const bool needChunk = !env_.hasFreePage();
        if (!staged.ready(needChunk)) {
            unlockIf(lock_);
            const bool allocOk = staged.alloc(needChunk, chunkTables);
            lockIf(lock_);
            if (!allocOk) {
                ok = core_.hasTable(pa);
                break;
            }
            continue;
        }
        if (staged.chunk && !env_.hasFreePage()) {
            env_.addChunk(staged.chunk);
            staged.chunk = nullptr;
        }
        if (!env_.hasFreePage())
            continue;
        env_.staged = env_.takeTable(staged.table, staged.users);
        staged.table = nullptr;
        staged.users = nullptr;
        ok = core_.ensureTable(pa);
        break;
    }
    if (staged.any()) {
        unlockIf(lock_);
        staged.free();
        lockIf(lock_);
    }
    return ok;
}

bool TegraSMMURamView::ensureRangeLocked(uint64_t pa, uint64_t bytes, uint32_t chunkTables)
{
    using Core = TegraSMMUIdentityCore<TegraSMMURamViewEnv>;
    if (!Core::inRam(pa, bytes))
        return false;
    const uint64_t first = pa & ~(Core::kSpan - 1);
    const uint64_t end = (pa + bytes + Core::kPage - 1) & ~(Core::kPage - 1);
    for (uint64_t at = first; at < end; at += Core::kSpan) {
        if (!ensureSlotLocked(at, chunkTables))
            return false;
    }
    return true;
}

bool TegraSMMURamView::reserveTables(uint64_t limit)
{
    using Core = TegraSMMUIdentityCore<TegraSMMURamViewEnv>;
    if (limit <= Core::kRamBase)
        return true;
    const uint64_t end = limit < Core::kRamEnd ? limit : Core::kRamEnd;
    bool made = false;
    locked([&](auto &core) {
        made = true;
        for (uint64_t at = Core::kRamBase; at < end; at += Core::kSpan) {
            const uint64_t remaining = (end - at + Core::kSpan - 1) / Core::kSpan;
            const uint32_t chunkTables = remaining < TegraSMMURamViewEnv::kReserveChunkTables
                                             ? static_cast<uint32_t>(remaining < TegraSMMURamViewEnv::kChunkTables
                                                                         ? TegraSMMURamViewEnv::kChunkTables
                                                                         : remaining)
                                             : TegraSMMURamViewEnv::kReserveChunkTables;
            if (!ensureSlotLocked(at, chunkTables)) {
                made = false;
                break;
            }
        }
        core.commit();
    });
    return made;
}

bool TegraSMMURamView::hold(uint64_t pa, uint64_t bytes)
{
    using Core = TegraSMMUIdentityCore<TegraSMMURamViewEnv>;
    if (!Core::inRam(pa, bytes))
        return false;
    bool held = false;
    locked([&](auto &core) {
        if (!ensureRangeLocked(pa, bytes, TegraSMMURamViewEnv::kChunkTables))
            return;
        held = core.hold(pa, bytes);
    });
    return held;
}

void TegraSMMURamView::release(uint64_t pa, uint64_t bytes)
{
    bool released = false;
    locked([&](auto &core) {
        released = core.release(pa, bytes);
    });
    if (!released)
        panic("TegraSMMU: ASID %u: release of %#llx + %#llx, a page of which has no holder", core_.halves[0].asid,
              static_cast<unsigned long long>(pa), static_cast<unsigned long long>(bytes));
}

void TegraSMMURamView::commit()
{
    locked([](auto &core) {
        core.commit();
    });
}

bool TegraSMMURamView::holdPages(const uint64_t *pages, uint32_t count)
{
    using Core = TegraSMMUIdentityCore<TegraSMMURamViewEnv>;
    for (uint32_t i = 0; i < count; ++i) {
        if (!Core::inRam(pages[i], TegraSMMUDomain::kPage))
            return false;
    }
    uint32_t held = 0;
    locked([&](auto &core) {
        for (uint32_t i = 0; i < count; ++i) {
            if (!ensureSlotLocked(pages[i], TegraSMMURamViewEnv::kChunkTables))
                return;
        }
        while (held < count) {
            uint32_t run = 1;
            while (held + run < count && pages[held + run] == pages[held + run - 1] + TegraSMMUDomain::kPage)
                ++run;
            if (!core.hold(pages[held], static_cast<uint64_t>(run) * TegraSMMUDomain::kPage))
                break;
            held += run;
        }
        if (held < count) {
            for (uint32_t i = 0; i < held;) {
                uint32_t run = 1;
                while (i + run < held && pages[i + run] == pages[i + run - 1] + TegraSMMUDomain::kPage)
                    ++run;
                (void)core.release(pages[i], static_cast<uint64_t>(run) * TegraSMMUDomain::kPage);
                i += run;
            }
        }
        core.commit();
    });
    return held == count;
}

void TegraSMMURamView::releasePages(const uint64_t *pages, uint32_t count)
{
    bool released = true;
    locked([&](auto &core) {
        for (uint32_t i = 0; i < count;) {
            uint32_t run = 1;
            while (i + run < count && pages[i + run] == pages[i + run - 1] + TegraSMMUDomain::kPage)
                ++run;
            released &= core.release(pages[i], static_cast<uint64_t>(run) * TegraSMMUDomain::kPage);
            i += run;
        }
        core.commit();
    });
    if (!released)
        panic("TegraSMMU: ASID %u: release of %u pages from %#llx, one of which has no holder", core_.halves[0].asid,
              count, static_cast<unsigned long long>(count ? pages[0] : 0));
}
