// SPDX-License-Identifier: MIT
#include "lock.h"
#include "gpu.h"

#include <algorithm>

#include "gm20b_gpu_internal.h"

namespace gm20b {

std::vector<Device::Chunk> &Device::chunkVec(ChunkVec vec, uint32_t zetaIndex)
{
    switch (vec) {
    case ChunkVec::Pool:
        return chunks_;
    case ChunkVec::Bl:
        return blChunks_;
    case ChunkVec::Zeta:
        return zChunks_[zetaIndex];
    case ChunkVec::Wc:
        return wcChunks_;
    case ChunkVec::VolatileWc:
        return volatileWcChunks_;
    }
    return chunks_;
}

uint32_t Device::chunkPteKind(ChunkVec vec, uint32_t zetaIndex)
{
    switch (vec) {
    case ChunkVec::Pool:
    case ChunkVec::Wc:
    case ChunkVec::VolatileWc:
        return kPteKindPitch;
    case ChunkVec::Bl:
        return fx::kBlockLinearKind;
    case ChunkVec::Zeta:
        return zetaIndex < kZetaFormats ? kZetaFormatInfo[zetaIndex].kind : kPteKindPitch;
    }
    return kPteKindPitch;
}

uint32_t Device::chunkSetAccess(ChunkVec vec)
{
    return vec == ChunkVec::Pool ? TegraGM20BSurfaceRead : TegraGM20BSurfaceWrite;
}

bool Device::hasTransientChunksLocked() const
{
    const auto busy = [](const std::vector<Chunk> &chunks) {
        return std::any_of(chunks.begin(), chunks.end(), [](const Chunk &ch) {
            return ch.park == ChunkPark::Parking || ch.park == ChunkPark::Unparking;
        });
    };
    if (busy(chunks_) || busy(blChunks_) || busy(wcChunks_) || busy(volatileWcChunks_))
        return true;
    for (const std::vector<Chunk> &z : zChunks_)
        if (busy(z))
            return true;
    return false;
}

void Device::collectParkableChunksLocked(std::vector<ParkCandidate> &out)
{
    auto stage = [&](ChunkVec vec, uint32_t zetaIndex, uint32_t index, Chunk &ch) {
        if (ch.park != ChunkPark::Live || !ch.bo.handle || ch.bo.control)
            return;
        if (ch.used && ch.volatileUsed != ch.used)
            return;
        const bool wc = vec == ChunkVec::Wc || vec == ChunkVec::VolatileWc;
        if (!wc && !ch.memory)
            return;
        const bool volatileLive = ch.used != 0;
        const uint64_t mapped = ch.bo.mapped;
        ch.park = ChunkPark::Parking;
        ch.parkedVa = ch.memory ? uint64_t(uintptr_t(ch.memory)) : uint64_t(uintptr_t(ch.bo.cpu));
        ch.memory = nullptr;
        if (!volatileLive)
            ch.free.clear();
        if (vec == ChunkVec::Pool && !ch.dedicated)
            poolFree_ -= (ch.bytes - ch.used);
        if (wc) {
            retiring_.wcBytes.fetch_add(ch.bytes, std::memory_order_relaxed);
            if (!ch.dedicated)
                retiring_.wcSharedBytes.fetch_add(ch.bytes, std::memory_order_relaxed);
            retiring_.wcMapped.fetch_add(mapped, std::memory_order_relaxed);
        } else {
            retiring_.chunkBytes.fetch_add(ch.bytes, std::memory_order_relaxed);
            retiring_.chunkCount.fetch_add(1, std::memory_order_relaxed);
            SWITCH_METAL_DIAGNOSTIC(stats.poolBytes -= ch.bytes);
            SWITCH_METAL_DIAGNOSTIC(stats.poolChunks--);
        }
        out.push_back({vec, zetaIndex, index, ch.bo, ch.bytes, ch.used, ch.pitchVa, mapped, ch.dedicated,
                       ch.hostTouched, volatileLive, false});
    };

    for (const Spare &sp : spares_)
        if (sp.chunk < chunks_.size())
            stage(ChunkVec::Pool, 0, sp.chunk, chunks_[sp.chunk]);
    spares_.clear();

    for (uint32_t i = 0; i < chunks_.size(); ++i)
        stage(ChunkVec::Pool, 0, i, chunks_[i]);
    for (uint32_t i = 0; i < blChunks_.size(); ++i)
        stage(ChunkVec::Bl, 0, i, blChunks_[i]);
    for (uint32_t z = 0; z < kZetaFormats; ++z)
        for (uint32_t i = 0; i < zChunks_[z].size(); ++i)
            stage(ChunkVec::Zeta, z, i, zChunks_[z][i]);
    for (uint32_t i = 0; i < wcChunks_.size(); ++i)
        stage(ChunkVec::Wc, 0, i, wcChunks_[i]);
    for (uint32_t i = 0; i < volatileWcChunks_.size(); ++i)
        stage(ChunkVec::VolatileWc, 0, i, volatileWcChunks_[i]);
    if (!out.empty())
        ++offLockChunkOps_;
}

void Device::finishParkChunks(std::vector<ParkCandidate> &candidates)
{
    if (candidates.empty())
        return;
    std::vector<uint64_t> handles;
    handles.reserve(candidates.size());
    for (const ParkCandidate &cand : candidates)
        handles.push_back(cand.bo.handle);
    // Kernel BoPark refuses BOs still attached to a resource set.
    set_.remove(k_, handles);

    for (ParkCandidate &cand : candidates) {
        if (k_.park(cand.bo.handle, !cand.volatileLive) == KERN_SUCCESS) {
            cand.parked = true;
            continue;
        }
        if (cand.volatileLive) {
            if (!cand.hostTouched) {
                const uint32_t setAccess = chunkSetAccess(cand.vec);
                if (cand.pitchVa) {
                    Bo view = cand.bo;
                    view.va = view.vaBase = cand.pitchVa;
                    set_.addLater({{&cand.bo, setAccess}, {&view, TegraGM20BSurfaceWrite}});
                } else {
                    set_.addLater({{&cand.bo, setAccess}});
                }
            }
            continue;
        }
        k_.free(cand.bo);
        if (cand.pitchVa)
            k_.releaseVa(cand.pitchVa, cand.bytes);
    }

    std::unique_lock<gm20b::Mutex> l(lock_);
    std::vector<size_t> toFreeOnClose;
    for (size_t i = 0; i < candidates.size(); ++i) {
        ParkCandidate &cand = candidates[i];
        if (cand.vec == ChunkVec::Wc || cand.vec == ChunkVec::VolatileWc) {
            retiring_.wcBytes.fetch_sub(cand.bytes, std::memory_order_relaxed);
            if (!cand.dedicated)
                retiring_.wcSharedBytes.fetch_sub(cand.bytes, std::memory_order_relaxed);
            retiring_.wcMapped.fetch_sub(cand.mapped, std::memory_order_release);
        } else {
            retiring_.chunkBytes.fetch_sub(cand.bytes, std::memory_order_relaxed);
            retiring_.chunkCount.fetch_sub(1, std::memory_order_relaxed);
        }
        Chunk &ch = chunkVec(cand.vec, cand.zetaIndex)[cand.index];
        if (cand.parked && !closing_) {
            ch.park = ChunkPark::Parked;
            ch.bo.parked = true;
            ch.bo.cpu = nullptr;
            ch.bo.mapped = 0;
            if (cand.volatileLive)
                ch.volatileParked = true;
            SWITCH_METAL_DIAGNOSTIC(stats.parkedChunks++);
            SWITCH_METAL_DIAGNOSTIC(stats.parkedChunkBytes += cand.bytes);
            SWITCH_METAL_DIAGNOSTIC(stats.chunkParks++);
        } else if (cand.parked && closing_) {
            toFreeOnClose.push_back(i);
        } else if (cand.volatileLive) {
            ch.park = ChunkPark::Live;
            ch.memory = cand.bo.cpu;
            ch.parkedVa = 0;
            if (cand.vec == ChunkVec::Pool && !cand.dedicated)
                poolFree_ += (cand.bytes - cand.used);
            if (cand.vec != ChunkVec::Wc && cand.vec != ChunkVec::VolatileWc) {
                SWITCH_METAL_DIAGNOSTIC(stats.poolBytes += cand.bytes);
                SWITCH_METAL_DIAGNOSTIC(stats.poolChunks++);
            }
        } else {
            ch = Chunk();
        }
    }
    // Keep ChunkPark::Parking and offLockChunkOps_ held until all closing_ frees finish so ~Device() cannot race.
    if (!toFreeOnClose.empty()) {
        l.unlock();
        for (size_t idx : toFreeOnClose) {
            ParkCandidate &cand = candidates[idx];
            cand.bo.parked = true;
            cand.bo.cpu = nullptr;
            cand.bo.mapped = 0;
            k_.free(cand.bo);
            if (cand.pitchVa)
                k_.releaseVa(cand.pitchVa, cand.bytes);
        }
        l.lock();
        for (size_t idx : toFreeOnClose) {
            const ParkCandidate &cand = candidates[idx];
            chunkVec(cand.vec, cand.zetaIndex)[cand.index] = Chunk();
        }
    }
    --offLockChunkOps_;
    chunkReady_.notify_all();
}

bool Device::tryUnparkChunk(std::unique_lock<gm20b::Mutex> &l, ChunkVec vec, uint32_t zetaIndex, uint64_t bytes,
                            bool dedicated, uint64_t align, uint32_t setAccess, uint32_t &index, bool &resident,
                            uint64_t maxBytes)
{
    index = ~0u;
    resident = false;
    if (!k_.supportsBoPark() || closing_)
        return false;
    std::vector<Chunk> &chunks = chunkVec(vec, zetaIndex);
    uint32_t best = ~0u;
    for (uint32_t i = 0; i < chunks.size(); ++i) {
        const Chunk &ch = chunks[i];
        if (ch.park != ChunkPark::Parked || ch.used || ch.dedicated != dedicated)
            continue;
        if (dedicated ? ch.bytes != bytes : (ch.bytes < bytes || (maxBytes && ch.bytes > maxBytes)))
            continue;
        if (align && (ch.bo.va & (align - 1)))
            continue;
        if (best == ~0u || ch.bytes < chunks[best].bytes)
            best = i;
    }
    if (best == ~0u)
        return false;

    Chunk &claimed = chunks[best];
    claimed.park = ChunkPark::Unparking;
    ++offLockChunkOps_;
    Bo bo = claimed.bo;
    const uint64_t chBytes = claimed.bytes;
    const uint64_t pitchVa = claimed.pitchVa;
    const bool hostTouched = claimed.hostTouched;
    SWITCH_METAL_DIAGNOSTIC(stats.parkedChunks--);
    SWITCH_METAL_DIAGNOSTIC(stats.parkedChunkBytes -= chBytes);
    l.unlock();

    uint64_t addr = 0, mappedBytes = 0;
    uint32_t status = 0;
    const int kr = k_.unpark(bo.handle, addr, mappedBytes, status);
    if (kr == KERN_SUCCESS && status == TegraGM20BUnparkResident && addr != 0) {
        bo.parked = false;
        bo.cpu = reinterpret_cast<uint8_t *>(uintptr_t(addr));
        bo.mapped = mappedBytes;
    }
    const bool gotResident =
        kr == KERN_SUCCESS && status == TegraGM20BUnparkResident && addr != 0 && mappedBytes >= chBytes;
    if (gotResident) {
        if (!hostTouched) {
            if (pitchVa) {
                Bo view = bo;
                view.va = view.vaBase = pitchVa;
                set_.addLater({{&bo, setAccess}, {&view, TegraGM20BSurfaceWrite}});
            } else {
                set_.addLater({{&bo, setAccess}});
            }
        }
    } else {
        k_.free(bo);
        if (pitchVa)
            k_.releaseVa(pitchVa, chBytes);
    }

    l.lock();
    if (gotResident && !closing_) {
        Chunk &slot = chunkVec(vec, zetaIndex)[best];
        slot.bo = bo;
        slot.memory = bo.cpu;
        slot.parkedVa = 0;
        slot.park = ChunkPark::Live;
        slot.highWater = chBytes;
        if (!dedicated) {
            slot.free.clear();
            slot.free[0] = chBytes;
        }
        if (vec == ChunkVec::Pool && !dedicated)
            poolFree_ += chBytes;
        if (vec != ChunkVec::Wc && vec != ChunkVec::VolatileWc) {
            SWITCH_METAL_DIAGNOSTIC(stats.poolBytes += chBytes);
            SWITCH_METAL_DIAGNOSTIC(stats.poolChunks++);
        }
        SWITCH_METAL_DIAGNOSTIC(stats.chunkUnparksResident++);
        --offLockChunkOps_;
        chunkReady_.notify_all();
        index = best;
        resident = true;
        return true;
    }
    if (gotResident && closing_) {
        // Keep ChunkPark::Unparking and offLockChunkOps_ held across off-lock teardown free.
        l.unlock();
        k_.free(bo);
        if (pitchVa)
            k_.releaseVa(pitchVa, chBytes);
        l.lock();
        chunkVec(vec, zetaIndex)[best] = Chunk();
        --offLockChunkOps_;
        chunkReady_.notify_all();
        return false;
    }
    chunkVec(vec, zetaIndex)[best] = Chunk();
    if (kr == KERN_SUCCESS && status == TegraGM20BUnparkReclaimed)
        SWITCH_METAL_DIAGNOSTIC(stats.chunkUnparksReclaimed++);
    --offLockChunkOps_;
    chunkReady_.notify_all();
    return !closing_;
}

bool Device::unparkVolatileChunkLocked(std::unique_lock<gm20b::Mutex> &l, ChunkVec vec, uint32_t zetaIndex,
                                       uint32_t index)
{
    auto &chunks = chunkVec(vec, zetaIndex);
    if (index >= chunks.size())
        return false;
    chunkReady_.wait(l, [&] {
        const Chunk &c = chunkVec(vec, zetaIndex)[index];
        return c.park != ChunkPark::Parking && c.park != ChunkPark::Unparking;
    });
    Chunk &ch = chunkVec(vec, zetaIndex)[index];
    if (ch.park == ChunkPark::Live)
        return true;
    if (ch.park != ChunkPark::Parked || closing_)
        return false;

    ch.park = ChunkPark::Unparking;
    ++offLockChunkOps_;
    Bo oldBo = ch.bo;
    const uint64_t chBytes = ch.bytes;
    const uint64_t chUsed = ch.used;
    const uint64_t pitchVa = ch.pitchVa;
    const uint64_t parkedVa = ch.parkedVa;
    const bool hostTouched = ch.hostTouched;
    const bool dedicated = ch.dedicated;
    const bool wc = vec == ChunkVec::Wc || vec == ChunkVec::VolatileWc;
    const bool gpuVolatile = vec == ChunkVec::VolatileWc;
    const uint32_t kind = chunkPteKind(vec, zetaIndex);
    const uint32_t setAccess = chunkSetAccess(vec);
    SWITCH_METAL_DIAGNOSTIC(stats.parkedChunks--);
    SWITCH_METAL_DIAGNOSTIC(stats.parkedChunkBytes -= chBytes);
    l.unlock();

    uint64_t addr = 0, mappedBytes = 0;
    uint32_t status = 0;
    const int kr = k_.unpark(oldBo.handle, addr, mappedBytes, status);
    Bo liveBo;
    bool ok = false;
    bool reclaimed = false;
    if (kr == KERN_SUCCESS && status == TegraGM20BUnparkResident && addr == parkedVa && mappedBytes >= chBytes) {
        liveBo = oldBo;
        liveBo.parked = false;
        liveBo.cpu = reinterpret_cast<uint8_t *>(uintptr_t(addr));
        liveBo.mapped = mappedBytes;
        ok = true;
    } else if (kr == KERN_SUCCESS && status == TegraGM20BUnparkReclaimed) {
        reclaimed = true;
        Bo fresh;
        bool made = k_.alloc(chBytes, wc, fresh, kind, kChunkVaAlign, gpuVolatile, false, false, oldBo.va);
        if (made && pitchVa)
            made = k_.bindAlias(fresh, pitchVa, kPteKindPitch);
        if (made && k_.mapAt(fresh.token, chBytes, parkedVa)) {
            fresh.cpu = reinterpret_cast<uint8_t *>(uintptr_t(parkedVa));
            fresh.mapped = chBytes;
            // Transfer GPU VA ownership from the reclaimed BO to fresh before freeing oldBo.
            fresh.vaReserved = oldBo.vaReserved;
            oldBo.vaReserved = true;
            k_.free(oldBo);
            liveBo = fresh;
            ok = true;
        } else if (fresh.handle) {
            k_.free(fresh);
        }
    }
    if (ok && !hostTouched) {
        if (pitchVa) {
            Bo view = liveBo;
            view.va = view.vaBase = pitchVa;
            set_.addLater({{&liveBo, setAccess}, {&view, TegraGM20BSurfaceWrite}});
        } else {
            set_.addLater({{&liveBo, setAccess}});
        }
    }

    l.lock();
    if (ok && !closing_) {
        Chunk &slot = chunkVec(vec, zetaIndex)[index];
        slot.bo = liveBo;
        slot.memory = liveBo.cpu;
        slot.parkedVa = 0;
        slot.park = ChunkPark::Live;
        slot.volatileParked = false;
        if (vec == ChunkVec::Pool && !dedicated)
            poolFree_ += (chBytes - chUsed);
        if (!wc) {
            SWITCH_METAL_DIAGNOSTIC(stats.poolBytes += chBytes);
            SWITCH_METAL_DIAGNOSTIC(stats.poolChunks++);
        }
        if (reclaimed) {
            ++slot.purgeEpoch;
            SWITCH_METAL_DIAGNOSTIC(stats.chunkUnparksReclaimed++);
        } else {
            SWITCH_METAL_DIAGNOSTIC(stats.chunkUnparksResident++);
        }
        --offLockChunkOps_;
        chunkReady_.notify_all();
        return true;
    }
    if (ok && closing_) {
        l.unlock();
        k_.free(liveBo);
        if (pitchVa)
            k_.releaseVa(pitchVa, chBytes);
        l.lock();
        chunkVec(vec, zetaIndex)[index] = Chunk();
        --offLockChunkOps_;
        chunkReady_.notify_all();
        return false;
    }
    Chunk &slot = chunkVec(vec, zetaIndex)[index];
    slot.park = ChunkPark::Parked;
    SWITCH_METAL_DIAGNOSTIC(stats.parkedChunks++);
    SWITCH_METAL_DIAGNOSTIC(stats.parkedChunkBytes += chBytes);
    --offLockChunkOps_;
    chunkReady_.notify_all();
    return false;
}

Device::PurgeState Device::setSpanPurgeable(ChunkVec vec, uint32_t zetaIndex, const Span &span, bool &volatileState,
                                            bool &purged, uint64_t &volatileEpoch, PurgeState state,
                                            bool allowImmediatePark)
{
    std::vector<ParkCandidate> immediate;
    PurgeState prev = PurgeState::NonVolatile;
    {
        std::unique_lock<gm20b::Mutex> l(lock_);
        auto &chunks = chunkVec(vec, zetaIndex);
        if (!span.valid() || span.chunk >= chunks.size())
            return PurgeState::NonVolatile;
        chunkReady_.wait(l, [&] {
            const Chunk &c = chunkVec(vec, zetaIndex)[span.chunk];
            return c.park != ChunkPark::Parking && c.park != ChunkPark::Unparking;
        });
        Chunk &ch = chunkVec(vec, zetaIndex)[span.chunk];
        const bool wasVolatile = volatileState;
        const bool wasPurged = purged || (wasVolatile && ch.purgeEpoch != volatileEpoch);
        prev = wasPurged ? PurgeState::Empty : (wasVolatile ? PurgeState::Volatile : PurgeState::NonVolatile);
        if (state == PurgeState::KeepCurrent) {
            if (wasPurged)
                purged = true;
            return prev;
        }
        if (state == PurgeState::NonVolatile) {
            if (volatileState) {
                volatileState = false;
                ch.volatileUsed = ch.volatileUsed >= span.bytes ? ch.volatileUsed - span.bytes : 0;
            }
            if (ch.park == ChunkPark::Parked) {
                if (!unparkVolatileChunkLocked(l, vec, zetaIndex, span.chunk)) {
                    Chunk &after = chunkVec(vec, zetaIndex)[span.chunk];
                    volatileState = true;
                    after.volatileUsed += span.bytes;
                    return PurgeState::Empty;
                }
                const Chunk &after = chunkVec(vec, zetaIndex)[span.chunk];
                if (wasVolatile && after.purgeEpoch != volatileEpoch)
                    prev = PurgeState::Empty;
            }
            purged = false;
            return prev;
        }
        if (!volatileState) {
            volatileState = true;
            ch.volatileUsed += span.bytes;
            volatileEpoch = ch.purgeEpoch;
        }
        if (state == PurgeState::Empty) {
            purged = true;
            const bool wc = vec == ChunkVec::Wc || vec == ChunkVec::VolatileWc;
            if (allowImmediatePark && k_.supportsBoPark() && !closing_ && ch.park == ChunkPark::Live && ch.used > 0 &&
                ch.volatileUsed == ch.used && ch.bo.handle && !ch.bo.control && (wc || ch.memory)) {
                const uint64_t mapped = ch.bo.mapped;
                ch.park = ChunkPark::Parking;
                ch.parkedVa = ch.memory ? uint64_t(uintptr_t(ch.memory)) : uint64_t(uintptr_t(ch.bo.cpu));
                ch.memory = nullptr;
                if (vec == ChunkVec::Pool && !ch.dedicated)
                    poolFree_ -= (ch.bytes - ch.used);
                if (wc) {
                    retiring_.wcBytes.fetch_add(ch.bytes, std::memory_order_relaxed);
                    if (!ch.dedicated)
                        retiring_.wcSharedBytes.fetch_add(ch.bytes, std::memory_order_relaxed);
                    retiring_.wcMapped.fetch_add(mapped, std::memory_order_relaxed);
                } else {
                    retiring_.chunkBytes.fetch_add(ch.bytes, std::memory_order_relaxed);
                    retiring_.chunkCount.fetch_add(1, std::memory_order_relaxed);
                    SWITCH_METAL_DIAGNOSTIC(stats.poolBytes -= ch.bytes);
                    SWITCH_METAL_DIAGNOSTIC(stats.poolChunks--);
                }
                immediate.push_back({vec, zetaIndex, span.chunk, ch.bo, ch.bytes, ch.used, ch.pitchVa, mapped,
                                     ch.dedicated, ch.hostTouched, true, false});
                ++offLockChunkOps_;
            }
        }
    }
    if (!immediate.empty())
        finishParkChunks(immediate);
    return prev;
}

Device::PurgeState Device::setBufferPurgeable(Buffer &b, PurgeState state, bool allowImmediatePark)
{
    if (b.arena || b.import || !b.span.valid())
        return PurgeState::NonVolatile;
    const ChunkVec vec = b.wc ? (b.gpuVolatile ? ChunkVec::VolatileWc : ChunkVec::Wc) : ChunkVec::Pool;
    const PurgeState prev =
        setSpanPurgeable(vec, 0, b.span, b.volatileState, b.purged, b.volatileEpoch, state, allowImmediatePark);
    if (state == PurgeState::NonVolatile && prev == PurgeState::Empty)
        b.markCpuDirty();
    return prev;
}

Device::PurgeState Device::setTexturePurgeable(Texture &t, PurgeState state, bool allowImmediatePark)
{
    if (t.arena || t.import || t.view || t.memoryless)
        return PurgeState::NonVolatile;
    ChunkVec vec = ChunkVec::Pool;
    uint32_t zetaIndex = 0;
    Span span = t.span;
    if (span.valid()) {
        vec = t.blockLinear ? ChunkVec::Bl : t.wc ? ChunkVec::Wc : ChunkVec::Pool;
    } else if (t.zeta) {
        std::lock_guard<gm20b::Mutex> l(lock_);
        const auto it = ownedZeta_.find(t.va);
        if (it == ownedZeta_.end())
            return PurgeState::NonVolatile;
        vec = ChunkVec::Zeta;
        zetaIndex = it->second.first;
        span = it->second.second;
    } else {
        return PurgeState::NonVolatile;
    }
    const PurgeState prev =
        setSpanPurgeable(vec, zetaIndex, span, t.volatileState, t.purged, t.volatileEpoch, state, allowImmediatePark);
    if (state == PurgeState::NonVolatile && prev == PurgeState::Empty)
        t.markCpuDirty();
    return prev;
}

bool Device::ensureBufferResident(Buffer &b)
{
    if (b.arena || b.import || !b.span.valid())
        return true;
    const ChunkVec vec = b.wc ? (b.gpuVolatile ? ChunkVec::VolatileWc : ChunkVec::Wc) : ChunkVec::Pool;
    std::unique_lock<gm20b::Mutex> l(lock_);
    auto &chunks = chunkVec(vec, 0);
    if (b.span.chunk >= chunks.size())
        return false;
    if (chunks[b.span.chunk].park == ChunkPark::Live)
        return true;
    const bool ok = unparkVolatileChunkLocked(l, vec, 0, b.span.chunk);
    if (ok)
        b.markCpuDirty();
    return ok;
}

bool Device::ensureTextureResident(Texture &t)
{
    if (t.arena || t.import || t.view || t.memoryless)
        return true;
    std::unique_lock<gm20b::Mutex> l(lock_);
    ChunkVec vec = ChunkVec::Pool;
    uint32_t zetaIndex = 0;
    uint32_t chunkIndex = ~0u;
    if (t.span.valid()) {
        vec = t.blockLinear ? ChunkVec::Bl : t.wc ? ChunkVec::Wc : ChunkVec::Pool;
        chunkIndex = t.span.chunk;
    } else if (t.zeta) {
        const auto it = ownedZeta_.find(t.va);
        if (it == ownedZeta_.end())
            return true;
        vec = ChunkVec::Zeta;
        zetaIndex = it->second.first;
        chunkIndex = it->second.second.chunk;
    } else {
        return true;
    }
    auto &chunks = chunkVec(vec, zetaIndex);
    if (chunkIndex >= chunks.size())
        return false;
    if (chunks[chunkIndex].park == ChunkPark::Live)
        return true;
    const bool ok = unparkVolatileChunkLocked(l, vec, zetaIndex, chunkIndex);
    if (ok)
        t.markCpuDirty();
    return ok;
}

bool Device::releaseVolatileSpanLocked(std::unique_lock<gm20b::Mutex> &l, ChunkVec vec, uint32_t zetaIndex, Span &span,
                                       bool &volatileState, DeferredFrees &deferred)
{
    auto &chunks = chunkVec(vec, zetaIndex);
    if (!span.valid() || span.chunk >= chunks.size())
        return false;
    chunkReady_.wait(l, [&] {
        const Chunk &c = chunkVec(vec, zetaIndex)[span.chunk];
        return c.park != ChunkPark::Parking && c.park != ChunkPark::Unparking;
    });
    Chunk &ch = chunkVec(vec, zetaIndex)[span.chunk];
    if (volatileState) {
        volatileState = false;
        ch.volatileUsed = ch.volatileUsed >= span.bytes ? ch.volatileUsed - span.bytes : 0;
    }
    if (ch.park != ChunkPark::Parked)
        return false;
    ch.used = ch.used >= span.bytes ? ch.used - span.bytes : 0;
    if (!ch.dedicated)
        coalesceFree(ch.free, span.offset, span.bytes);
    if (ch.used == 0) {
        SWITCH_METAL_DIAGNOSTIC(stats.parkedChunks--);
        SWITCH_METAL_DIAGNOSTIC(stats.parkedChunkBytes -= ch.bytes);
        deferred.add({ch.bo, ch.pitchVa, ch.pitchVa ? ch.bytes : 0});
        ch = Chunk();
    }
    span = {};
    return true;
}

void Device::releaseParkedChunksOnClose()
{
    DeferredFrees deferred(*this);
    std::unique_lock<gm20b::Mutex> l(lock_);
    chunkReady_.wait(l, [&] {
        return !hasTransientChunksLocked() && offLockChunkOps_ == 0;
    });
    auto detachParked = [&](std::vector<Chunk> &chunks) {
        for (Chunk &ch : chunks) {
            if (ch.park != ChunkPark::Parked)
                continue;
            SWITCH_METAL_DIAGNOSTIC(stats.parkedChunks--);
            SWITCH_METAL_DIAGNOSTIC(stats.parkedChunkBytes -= ch.bytes);
            deferred.add({ch.bo, ch.pitchVa, ch.pitchVa ? ch.bytes : 0});
            ch = Chunk();
        }
    };
    detachParked(chunks_);
    detachParked(blChunks_);
    for (std::vector<Chunk> &z : zChunks_)
        detachParked(z);
    detachParked(wcChunks_);
    detachParked(volatileWcChunks_);
}

}  // namespace gm20b
