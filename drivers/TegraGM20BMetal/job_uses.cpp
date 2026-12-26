// SPDX-License-Identifier: MIT
#include "gpu.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <algorithm>

namespace gm20b {

static bool trySurfaceSeed(const Import *imp, uint32_t &seed)
{
    if (!imp || !imp->id || !imp->owner || CFGetTypeID(imp->owner) != IOSurfaceGetTypeID())
        return false;
    seed = IOSurfaceGetSeed(static_cast<IOSurfaceRef>(const_cast<void *>(imp->owner)));
    return true;
}

static bool importContains(const Import *import, uint64_t va, uint64_t bytes)
{
    if (!import || !bytes)
        return false;
    const uint64_t base = import->bo.vaBase ? import->bo.vaBase : import->bo.va;
    return va >= base && va - base <= import->bo.bytes && bytes <= import->bo.bytes - (va - base);
}

// A use of a member goes with the set and is only recorded, should the member leave the set before the job is submitted
bool CommandBuffer::useMember(uint64_t va, uint64_t bytes, bool write, bool hostWritten)
{
    const SetMember *m = dev_->member(va, bytes);
    if (!m)
        return false;
    if (write && !(m->access & TegraGM20BSurfaceWrite))
        dev_->set_.promote(dev_->k_, m->handle);
    const uint32_t access = write ? uint32_t(TegraGM20BSurfaceWrite) : uint32_t(TegraGM20BSurfaceRead);
    if (!memberUses_.empty() && memberUses_.back().handle == m->handle)
        memberUses_.back().access |= access;
    else
        memberUses_.push_back({m->handle, access});
    memberHostWritten_ |= hostWritten;
    return true;
}

void CommandBuffer::useStorage(uint64_t va, uint64_t bytes, bool write, bool hostWritten, const ArenaStorage *arena)
{
    if (!va || !bytes || !dev_->k_.exactJobs())
        return;
    const auto name = [&](uint64_t first, uint64_t length) {
        if (useMember(first, length, write, hostWritten))
            return;
        SWITCH_METAL_ENCODE_COUNT(UseAdds);
        scratch_->surfaces.addAddress(first, length, write,
                                      (hostWritten ? TegraGM20BSurfaceHostWritten : 0u) |
                                          (length <= UINT32_MAX ? uint32_t(TegraGM20BSurfaceRange) : 0u));
    };
    if (!arena || arena->rest.empty()) {
        name(va, bytes);
        return;
    }
    arena->each([&](const StoragePiece &piece) {
        const uint64_t first = std::max(va, piece.va), last = std::min(va + bytes, piece.va + piece.bytes);
        if (first < last)
            name(first, last - first);
    });
}

// lock_ held. A heap's arena is one BO (its parts, once trimmed), named whole for reading (useHeap's resources are
// read-only), host-written for a heap the CPU writes: its write-combined pages leave no CPU line behind, the GPU's L2 may
// hold stale ones. A private heap's arena goes with the set instead. Each resource the heap made outside its arena is a use
// of its own.
void CommandBuffer::nameHeaps(std::unique_lock<gm20b::Mutex> &l)
{
    Device &d = *dev_;
    for (const HeapUse &entry : heaps_) {
        const HeapMembers *heap = entry.heap;
        const bool write = entry.write;
        const uint32_t access = write ? uint32_t(TegraGM20BSurfaceWrite) : uint32_t(TegraGM20BSurfaceRead);
        uint64_t heapDirtyGen = 0;
        const bool heapDirty = heap->cpuDirty(heapDirtyGen);
        if (heapDirty)
            dirtyHeaps_.push_back({heap, heapDirtyGen});
        const bool arenaDirty = heap->hostVisible() && heapDirty;
        const uint32_t written = arenaDirty ? uint32_t(TegraGM20BSurfaceHostWritten) : 0u;
        if (write && heap->hostVisible())
            externalWrites_ = true;
        const auto name = [&](const Bo &bo) {
            if (!bo.handle)
                return;
            if (d.member(bo)) {
                if (write || arenaDirty)
                    useMember(bo.va, bo.bytes, write, arenaDirty);
                return;
            }
            SWITCH_METAL_ENCODE_COUNT(UseAdds);
            scratch_->surfaces.addAccess(bo.handle, access | written);
        };
        if (heap->arena() < d.arenas_.size()) {
            d.waitArena(l, heap->arena());
            const Device::Arena &a = d.arenas_[heap->arena()];
            if (a.used && !a.purged) {
                if (a.multiKindGen && a.multiKindGen->load(std::memory_order_acquire) != 0)
                    arenaKindInvalidate_ = true;
                name(a.bo);
                for (const auto &[offset, part] : a.parts)
                    name(part);
            }
        }
        heap->each([&](const HeapMember &m) {
            SWITCH_METAL_ENCODE_COUNT(UseAdds);
            const bool cachedHost = m.hostVisible && !m.gpuVolatile;
            const bool memberDirty = cachedHost && heapDirty;
            if (write) {
                externalWrites_ |= cachedHost;
                volatileWrites_ |= m.hostVisible && m.gpuVolatile;
            }
            if (!useMember(m.va, m.bytes, write, memberDirty))
                scratch_->surfaces.addAddress(m.va, m.bytes, write,
                                              (memberDirty ? uint32_t(TegraGM20BSurfaceHostWritten) : 0u) |
                                                  (m.bytes <= UINT32_MAX ? uint32_t(TegraGM20BSurfaceRange) : 0u));
        });
    }
}

void CommandBuffer::useAddress(uint64_t va, uint64_t bytes, bool write)
{
    SWITCH_METAL_ENCODE_SPAN(Use);
    SWITCH_METAL_ENCODE_COUNT(Uses);
    if (va && write && inRender_)
        passBufferWrites_ = true;
    if (va && dev_->k_.exactJobs() && !useMember(va, bytes ? bytes : 1, write, false)) {
        SWITCH_METAL_ENCODE_COUNT(UseAdds);
        scratch_->surfaces.addAddress(va, bytes ? bytes : 1, write,
                                      bytes && bytes <= UINT32_MAX ? TegraGM20BSurfaceRange : 0u);
    }
}

bool CommandBuffer::hasEncodedWork() const
{
    if (!segments_.empty() || encodersOpened_ > 1)
        return true;
    return activeBlit_ && activeBlit_->emitted();
}

void CommandBuffer::requestKindSwitch()
{
    kindSwitchGen_++;
    if (activeBlit_) {
        activeBlit_->crossKinds();
        pendingKindSwitch_ = false;
    } else {
        pendingKindSwitch_ = true;
    }
}

void CommandBuffer::noteArenaKindSlow(const ArenaStorage *arena)
{
    const uint64_t gen = arena->multiKindGen->load(std::memory_order_acquire);
    if (!gen)
        return;
    const uint64_t bytes = arena->bytes();
    KindRanges &cbRanges = cbArenaKinds_[arena->arenaId];
    const bool sameCbCross = cbRanges.overlapsOther(arena->offset, bytes, arena->kind, kindSwitchGen_);
    bool priorCbCross = false;
    if (!sameCbCross) {
        if (auto it = dev_->arenaKindUses_.find(arena->arenaId); it != dev_->arenaKindUses_.end())
            priorCbCross = it->second.overlapsOther(arena->offset, bytes, arena->kind, dev_->l2InvalidatedBeforeCb_);
    }
    const uint64_t seenDev = dev_->arenaCrossSeen(arena->arenaId);
    const uint64_t seenCb = cbCrossSeen_[arena->arenaId];
    const bool unseenCross = gen > std::max(seenDev, seenCb);
    if (sameCbCross) {
        requestKindSwitch();
    } else if (priorCbCross) {
        if (!arenaKindInvalidate_ && !kindSwitchGen_)
            arenaKindInvalidate_ = true;
    } else if (unseenCross) {
        if (hasEncodedWork())
            requestKindSwitch();
        else
            arenaKindInvalidate_ = true;
    }
    if (unseenCross)
        cbCrossSeen_[arena->arenaId] = gen;
    cbRanges.record(arena->offset, bytes, arena->kind, kindSwitchGen_);
}

void CommandBuffer::useBufferSlow(const Buffer &buffer, bool write, bool noted)
{
    SWITCH_METAL_ENCODE_COUNT(Uses);
    // Ahead of the memo: a buffer named once is written again after a release, which then has host-visible data to flush
    publication_.wrote(write && buffer.hostVisible);
    // ahead of the memo too: a buffer named written by a draw that writes nothing is written by a later one
    if (write && noted && !namingResources_) {
        scratch_->bufferWrites.note(buffer.va, buffer.length);
        if (inRender_)
            passBufferWrites_ = true;
    }
    if (named_.named(&buffer, buffer.va, buffer.length, buffer.import, write)) {
        noteArenaKind(buffer.span.storage);
        return;
    }
    noteArenaKind(buffer.span.storage);
    SWITCH_METAL_ENCODE_SPAN(Use);
    const bool cachedHost = buffer.hostVisible && !buffer.gpuVolatile;
    bool hostWritten = false;
    if (cachedHost && (buffer.import || buffer.span.valid())) {
        const uint64_t dirty = __atomic_load_n(&buffer.cpuDirtyGen, __ATOMIC_ACQUIRE);
        const uint64_t seen = __atomic_load_n(&buffer.cpuSeenGen, __ATOMIC_ACQUIRE);
        if (dirty != seen) {
            dirtyBuffers_.push_back({&buffer, dirty});
            hostWritten = true;
        }
    }
    if (buffer.import) {
        const Import *imp = buffer.import;
        const uint64_t impDirty = __atomic_load_n(&imp->cpuDirtyGen, __ATOMIC_ACQUIRE);
        const uint64_t impSeen = __atomic_load_n(&imp->cpuSeenGen, __ATOMIC_ACQUIRE);
        const bool genDirty = impDirty != impSeen;
        uint32_t seed = 0;
        const bool seedDirty = trySurfaceSeed(imp, seed) && seed != __atomic_load_n(&imp->lastSeed, __ATOMIC_ACQUIRE);
        if (genDirty || seedDirty) {
            dirtyImports_.push_back({imp, impDirty, seed, seedDirty});
            if (cachedHost || imp->id)
                hostWritten = true;
        }
    } else if (cachedHost && !buffer.span.valid()) {
        hostWritten = true;
    }
    externalWrites_ |= write && cachedHost;
    volatileWrites_ |= write && buffer.hostVisible && buffer.gpuVolatile;
    const bool ranged = dev_->k_.exactJobs() && buffer.length && buffer.length <= UINT32_MAX;
    if (!ranged || !importContains(buffer.import, buffer.va, buffer.length)) {
        if (buffer.import)
            scratch_->surfaces.addAccess(buffer.import->bo.handle,
                                         (write ? uint32_t(TegraGM20BSurfaceWrite) : uint32_t(TegraGM20BSurfaceRead)) |
                                             (hostWritten ? uint32_t(TegraGM20BSurfaceHostWritten) : 0u));
    }
    useStorage(buffer.va, buffer.length, write, hostWritten, buffer.span.storage);
}

void CommandBuffer::useTextureSlow(const Texture &texture, bool write)
{
    SWITCH_METAL_ENCODE_COUNT(Uses);
    const auto range = texture.storageRange();
    if (write) {
        publication_.wrote(range.hostVisible || (texture.import && !texture.import->id) || texture.callerPages);
        if (!namingResources_) {
            texture.noteWrite();
            scratch_->zcullPlanes.wrote(range.va ? range.va : texture.va, range.bytes ? range.bytes : 1);
            if (range.va || texture.va)
                scratch_->textureWrites.note(range.va ? range.va : texture.va, range.bytes ? range.bytes : 1);
        }
    }
    if (named_.named(&texture, texture.va, range.bytes, texture.import, write)) {
        noteArenaKind(range.arena);
        return;
    }
    noteArenaKind(range.arena);
    SWITCH_METAL_ENCODE_SPAN(Use);
    const Texture *view = write ? writeTexture(&texture) : readTexture(&texture);
    if (write && !namingResources_ && view != &texture)
        view->noteWrite();
    const auto storage = view == &texture ? range : view->storageRange();
    const bool hostVisible = storage.hostVisible || (view->import && !view->import->id);
    const bool gpuVolatile = storage.gpuVolatile && !(view->import && !view->import->id);
    const bool cachedHost = hostVisible && !gpuVolatile;
    bool hostWritten = false;
    const auto checkTex = [&](const Texture *t) {
        if (t->import)
            return;
        if (!t->dirtyId) {
            hostWritten = true;
            return;
        }
        const uint64_t dirty = __atomic_load_n(&t->cpuDirtyGen, __ATOMIC_ACQUIRE);
        if (dirty == t->cpuSeenGen.gen)
            return;
        const auto it = dev_->textureCpuSeen_.find(t->dirtyId);
        const uint64_t seen = it == dev_->textureCpuSeen_.end() ? 0 : it->second;
        if (dirty != seen) {
            dirtyTextures_.push_back({t->dirtyId, dirty});
            hostWritten = true;
        } else {
            t->cpuSeenGen.gen = seen;
        }
    };
    if (cachedHost) {
        checkTex(&texture);
        if (view != &texture)
            checkTex(view);
    }
    const auto checkImport = [&](const Import *imp) {
        if (!imp)
            return;
        const uint64_t impDirty = __atomic_load_n(&imp->cpuDirtyGen, __ATOMIC_ACQUIRE);
        const uint64_t impSeen = __atomic_load_n(&imp->cpuSeenGen, __ATOMIC_ACQUIRE);
        const bool genDirty = impDirty != impSeen;
        uint32_t seed = 0;
        const bool seedDirty = trySurfaceSeed(imp, seed) && seed != __atomic_load_n(&imp->lastSeed, __ATOMIC_ACQUIRE);
        if (genDirty || seedDirty) {
            dirtyImports_.push_back({imp, impDirty, seed, seedDirty});
            if (cachedHost || imp->id)
                hostWritten = true;
        }
    };
    checkImport(view->import);
    if (texture.import && texture.import != view->import)
        checkImport(texture.import);
    const bool ranged = dev_->k_.exactJobs() && storage.bytes && storage.bytes <= UINT32_MAX;
    if (!ranged || !importContains(view->import, storage.va, storage.bytes)) {
        if (view->import)
            scratch_->surfaces.addAccess(view->import->bo.handle,
                                         (write ? uint32_t(TegraGM20BSurfaceWrite) : uint32_t(TegraGM20BSurfaceRead)) |
                                             (hostWritten ? uint32_t(TegraGM20BSurfaceHostWritten) : 0u));
    }
    // a write into a copied no-copy texture goes on to its caller's pages (TegraGM20BMetalEncodeBlit.mm copyToCallerPages)
    externalWrites_ |= (cachedHost || texture.callerPages || view->nativeGeneration != 0) && write;
    volatileWrites_ |= write && hostVisible && gpuVolatile && !texture.callerPages;
    if (view->va)
        useStorage(storage.bytes ? storage.va : view->va, storage.bytes ? storage.bytes : 1, write, hostWritten,
                   storage.arena);
}

}  // namespace gm20b
