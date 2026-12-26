// SPDX-License-Identifier: MIT
// Compressed memory for the driver's memoryless attachments (comp.h)
#include "lock.h"
#include "comp.h"

#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include "fx/fx_image.h"
#include "follow.h"
#include "gpu.h"
#include "zeta.h"

namespace gm20b {
namespace {

os_log_t compLog()
{
    static os_log_t log = os_log_create("com.brunostjohn.switch.TegraGM20BMetal", "gm20b");
    return log;
}

// A memoryless attachment's backing layout as Device::backing makes it: the zeta's, or one block-linear level of colour at
// its sample count (plainBacking's)
bool backingLayout(const Texture &m, Texture &t, fx::MipChain &c, uint64_t &bytes)
{
    t = Texture();
    if (m.zeta) {
        uint64_t align = 0;
        return zetaShape(m.width, m.height, m.format, m.samples, t, bytes, align);
    }
    const FormatInfo *f = formatInfo(m.format);
    if (!f || !(m.samples > 1 ? fx::msLayout(m.width, m.height, m.samples, m.bpp, c)
                              : fx::mipChainLayout(m.width, m.height, 1, m.bpp, c)))
        return false;
    t.width = m.width;
    t.height = m.height;
    t.format = m.format;
    t.bpp = m.bpp;
    t.samples = m.samples;
    t.renderable = f->rt != 0;
    t.pitch = c.level[0].rowBytes;
    t.blockLinear = true;
    t.blockHeight = c.level[0].yLog2;
    t.layerBytes = uint64_t(c.level[0].rowBytes) * c.level[0].rows;
    bytes = c.bytes;
    return true;
}

}  // namespace

int Kernel::allocCompressible(uint64_t bytes, Bo &bo)
{
    TegraGM20BAbiBoAlloc a = {bytes, kCompAlignLog2, TegraGM20BBoCompressible};
    TegraGM20BAbiBoAllocReply r = {};
    bo = {};
    const int kr = call(TegraGM20BMethodBoAlloc, &a, sizeof a, &r, sizeof r);
    if (kr == KERN_SUCCESS) {
        bo.handle = r.handle;
        bo.token = r.map_token;
        bo.bytes = bytes;
    }
    return kr;
}

int Kernel::bindCompressed(Bo &bo, uint32_t kind)
{
    const uint64_t va = allocVa(bo.bytes, kCompGranule);
    if (!va)
        return kIOReturnNoSpace;
    TegraGM20BAbiVmBind b = {};
    b.count = 1;
    b.ops[0] = {TegraGM20BBindMap, kind, bo.handle, 0, va, bo.bytes};
    const size_t in = offsetof(TegraGM20BAbiVmBind, ops) + sizeof(b.ops[0]);
    if (const int kr = call(TegraGM20BMethodVmBind, &b, in, nullptr, 0); kr != KERN_SUCCESS) {
        freeVa(va, bo.bytes);
        return kr;
    }
    bo.va = bo.vaBase = va;
    return KERN_SUCCESS;
}

uint32_t Device::compKind(const Texture &m, bool blockLinear, bool copied) const
{
    bool zetaProbe = false;
#if SWITCH_METAL_DIAGNOSTICS
    zetaProbe = probeZetaKinds.load(std::memory_order_relaxed);
#endif
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (probePlainMemory.load(std::memory_order_relaxed))
        return 0;
#endif
    return backingKind((k_.info().flags & TegraGM20BInfoCompression) != 0, blockLinear, m.zeta ? m.format : 0, m.bpp,
                       std::max<uint32_t>(m.samples, 1), copied, zetaProbe);
}

void Device::compAsk(const CompWant &w)
{
    if (comp_.asked(w))
        return;
    comp_.wanted.push_back(w);
    compStart();
}

void Device::compAskChunk(uint32_t kind, uint64_t bytes)
{
    if (!kind || !bytes)
        return;
    compAsk({compBytes(bytes), kind, true});
}

void Device::compWarmRenderServer()
{
    if (!(k_.info().flags & TegraGM20BInfoCompression))
        return;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (probePlainPrivate.load(std::memory_order_relaxed) || probePlainMemory.load(std::memory_order_relaxed) ||
        k_.probeDirect.load(std::memory_order_relaxed))
        return;
#endif
    const uint64_t chunkBytes = compChunkBytes();
    for (const uint32_t kind : {uint32_t(kCompKindC32), uint32_t(kCompKindC64)}) {
        {
            std::lock_guard<gm20b::Mutex> l(lock_);
            if (closing_ || stopping_ || compPool_.hasKind(kind))
                continue;
        }
        Bo bo;
        if (k_.allocCompressible(chunkBytes, bo) != KERN_SUCCESS)
            continue;
        if (k_.bindCompressed(bo, kind) != KERN_SUCCESS) {
            k_.free(bo);
            continue;
        }
        set_.add(k_, bo, TegraGM20BSurfaceWrite);
        bool drop = false;
        {
            std::lock_guard<gm20b::Mutex> l(lock_);
            if (closing_ || stopping_) {
                drop = true;
            } else {
                compPool_.addChunk(bo, kind, commits(), compClock());
                SWITCH_METAL_DIAGNOSTIC(stats.compMade++);
                SWITCH_METAL_DIAGNOSTIC(stats.compHeld++);
                SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes += bo.bytes);
            }
        }
        if (drop)
            k_.free(bo);
    }
}

void Device::compPrearmHeap()
{
    if (!(k_.info().flags & TegraGM20BInfoCompression))
        return;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (probePlainPrivate.load(std::memory_order_relaxed) || probePlainMemory.load(std::memory_order_relaxed) ||
        k_.probeDirect.load(std::memory_order_relaxed))
        return;
#endif
    std::lock_guard<gm20b::Mutex> l(lock_);
    if (!closing_ && !stopping_ && !compPool_.hasKind(kCompKindC32))
        compAskChunk(kCompKindC32, compChunkBytes());
}

void Device::compStart()
{
    if (!compThread_.joinable())
        compThread_ = std::thread([this] {
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            pthread_setname_np("com.brunostjohn.switch.gm20b.comp");
            followers().join();  // it binds under lock_, which the committer's render thread waits for
            std::unique_lock<gm20b::Mutex> l(lock_);
            const auto asked = [&] {
                return stopping_ || !comp_.wanted.empty() || compRearm_ || zbc_.pending();
            };
            for (;;) {
                // what a process that commits nothing stopped using goes when it turns stale, not at its next commit
                const uint64_t at = compIdle_.sleeps(compDeadline());
                if (at)
                    compWake_.wait_until(l, std::chrono::steady_clock::time_point(std::chrono::nanoseconds(at)), asked);
                else
                    compWake_.wait(l, asked);
                compIdle_.woke();
                if (stopping_)
                    return;
                compRearm_ = false;
                compMake(l);
                zbcMake(l);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
                compSettledRun(l);
#endif
                if (stopping_)
                    return;
                DeferredFrees deferred(*this);
                trimBackings(deferred);
                if (!deferred.empty()) {
                    l.unlock();
                    deferred.flush();
                    l.lock();
                }
            }
        });
    compWake_.notify_one();
}

void Device::compRearmIdle(uint64_t dueNs)
{
    if (stopping_ || !dueNs)
        return;
    if (!compThread_.joinable()) {
        compRearm_ = true;
        compStart();
        return;
    }
    if (!compIdle_.wakes(dueNs))
        return;
    compRearm_ = true;
    compWake_.notify_one();
}

void Device::compLookNow()
{
    if (stopping_)
        return;
    compRearm_ = true;
    if (!compThread_.joinable())
        compStart();
    else
        compWake_.notify_one();
}

void Device::compPrearm(const Texture &m)
{
    if (m.samples < 2)
        return;
    std::lock_guard<gm20b::Mutex> l(lock_);
    const uint32_t kind = compKind(m, true, false);
    Texture t;
    fx::MipChain c;
    uint64_t bytes = 0;
    if (!kind || !backingLayout(m, t, c, bytes))
        return;
    const uint64_t need = compBytes(bytes);
    if (comp_.fit(need, kind) == comp_.ready.end())
        compAsk({compClassBytes(need), kind});
}

Device::Backing *Device::compBacking(const Texture &m, uint32_t tag, uint32_t kind)
{
    Texture t;
    fx::MipChain c;
    uint64_t bytes = 0;
    if (!backingLayout(m, t, c, bytes))
        return nullptr;
    const uint64_t need = compBytes(bytes);
    CompMem *mem = comp_.largest(tag, kind);
    if (!mem || mem->bo.bytes < need) {
        auto it = comp_.fit(need, kind);
        if (it == comp_.ready.end()) {
            compAsk({compClassBytes(need), kind});
            SWITCH_METAL_DIAGNOSTIC(stats.compMisses++);
            return nullptr;
        }
        comp_.mems.push_back(std::make_unique<CompMem>(CompMem{it->bo, kind, tag, 0}));
        mem = comp_.mems.back().get();
        comp_.ready.erase(it);
        backingsChanged();
    }
    t.va = mem->bo.va;
    t.storage = {t.va, bytes, false};
    t.comptags = true;
    // a zeta's too: a depth resolve or a turn copy samples it, and recording threads read t.tic unlocked
    if (!(t.tic = allocTic()))
        return nullptr;
    if (m.zeta) {
        writeTic(t);
    } else {
        const FormatInfo *f = formatInfo(m.format);
        uint32_t w[8];
        fx::mipChainTic(c, t.va, f->tic0, f->srgb, 0, 1, w);
        memcpy(tic_.cpu + 32 * t.tic, w, 32);
        noteTicWrite();
    }
    auto *b = new Backing;
    b->texture = t;
    b->tag = tag;
    b->comp = mem;
    b->usedNs = compClock();
    mem->views++;
    SWITCH_METAL_DIAGNOSTIC(stats.compViews++);
    return b;
}

uint64_t Device::compEvictIdleReady(const CompWant &w, bool comptagExhausted, std::vector<Bo> &evict)
{
    std::vector<bool> claimed(comp_.ready.size(), false);
    for (const auto &[texture, pw] : privateWants_) {
        if (!pw.views.empty())
            continue;
        const uint64_t need = compBytes(pw.bytes);
        size_t best = comp_.ready.size();
        for (size_t i = 0; i < comp_.ready.size(); ++i) {
            if (claimed[i])
                continue;
            const CompBo &r = comp_.ready[i];
            if (r.kind == pw.kind && r.bo.bytes >= need &&
                (best == comp_.ready.size() || r.bo.bytes < comp_.ready[best].bo.bytes))
                best = i;
        }
        if (best < comp_.ready.size())
            claimed[best] = true;
    }
    uint64_t freedBytes = 0;
    std::vector<CompBo> kept;
    kept.reserve(comp_.ready.size());
    for (size_t i = 0; i < comp_.ready.size(); ++i) {
        const CompBo &r = comp_.ready[i];
        const bool fitsW = r.kind == w.kind && r.bo.bytes >= w.bytes;
        const bool needMore = comptagExhausted || freedBytes < w.bytes;
        if (!claimed[i] && !fitsW && needMore) {
            SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
            SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= r.bo.bytes);
            evict.push_back(r.bo);
            freedBytes += r.bo.bytes;
        } else {
            kept.push_back(r);
        }
    }
    comp_.ready.swap(kept);
    const size_t before = evict.size();
    freedBytes += compPool_.takeEmptyForShortage(w, comptagExhausted, freedBytes, evict);
    for (size_t i = before; i < evict.size(); ++i) {
        SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
        SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= evict[i].bytes);
    }
    return freedBytes;
}

void Device::compMake(std::unique_lock<gm20b::Mutex> &l)
{
    auto allocAndBind = [&](const CompWant &w, Bo &bo, bool &made) -> int {
        int kr = k_.allocCompressible(w.bytes, bo);
        made = kr == KERN_SUCCESS;
        if (!made)
            return kr;
        kr = k_.bindCompressed(bo, w.kind);
        if (kr != KERN_SUCCESS) {
            k_.free(bo);
            bo = {};
            return kr;
        }
        return KERN_SUCCESS;
    };
    while (!comp_.wanted.empty() && !stopping_) {
        const CompWant w = comp_.wanted.front();
        Bo bo;
        bool made = false;
        l.unlock();
        int kr = allocAndBind(w, bo, made);
        if (kr == KERN_SUCCESS)
            set_.add(k_, bo, TegraGM20BSurfaceWrite);
        l.lock();
        if (stopping_) {
            if (bo.handle) {
                l.unlock();
                k_.free(bo);
                l.lock();
            }
            break;
        }
        uint64_t evictedBytes = 0;
        if (kr != KERN_SUCCESS && compShortage(kr) && (!comp_.ready.empty() || compPool_.liveChunkCount() != 0)) {
            if (!w.chunk && comp_.fit(w.bytes, w.kind) != comp_.ready.end()) {
                if (auto it = std::find(comp_.wanted.begin(), comp_.wanted.end(), w); it != comp_.wanted.end())
                    comp_.wanted.erase(it);
                continue;
            }
            std::vector<Bo> evict;
            evictedBytes = compEvictIdleReady(w, kr == kIOReturnNoResources, evict);
            if (!evict.empty()) {
                l.unlock();
                for (Bo &e : evict)
                    k_.free(e);
                kr = allocAndBind(w, bo, made);
                if (kr == KERN_SUCCESS)
                    set_.add(k_, bo, TegraGM20BSurfaceWrite);
                l.lock();
                if (stopping_) {
                    if (bo.handle) {
                        l.unlock();
                        k_.free(bo);
                        l.lock();
                    }
                    break;
                }
            }
        }
        if (auto it = std::find(comp_.wanted.begin(), comp_.wanted.end(), w); it != comp_.wanted.end())
            comp_.wanted.erase(it);
        if (kr == KERN_SUCCESS) {
            if (w.chunk) {
                compPool_.addChunk(bo, w.kind, commits(), compClock());
                for (const auto &[texture, pw] : privateWants_)
                    if (pw.kind == w.kind && compPool_.fits(w.kind, pw.bytes)) {
                        privateMoveDue_.store(true, std::memory_order_relaxed);
                        break;
                    }
            } else {
                compReadyPush(bo, w.kind);
            }
            if (evictedBytes)
                compGaveBack();
            backingsChanged();
            SWITCH_METAL_DIAGNOSTIC(stats.compMade++);
            SWITCH_METAL_DIAGNOSTIC(stats.compHeld++);
            SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes += bo.bytes);
            continue;
        }
        SWITCH_METAL_DIAGNOSTIC(stats.compFailed++);
        const bool shortage = compShortage(kr);
        if (comp_.refuse(w, shortage)) {
            os_log_error(compLog(),
                         "SwitchMetal: compressed memory %llu KiB kind 0x%x not made (%{public}s, 0x%x): %{public}s",
                         (unsigned long long)(w.bytes >> 10), w.kind,
                         !made                        ? "compressible BoAlloc"
                         : kr == kIOReturnNoResources ? "no comptags left"
                         : kr == kIOReturnNoSpace     ? "no GPU VA"
                                                      : "compressed VmBind",
                         unsigned(kr),
                         shortage ? "those backings stay uncompressed until this process gives compressed memory back"
                                  : "that backing stays uncompressed");
#if SWITCH_METAL_DIAGNOSTICS
            uint64_t ready = 0;
            for (const CompBo &r : comp_.ready)
                ready += r.bo.bytes;
            os_log(
                compLog(),
                "SwitchMetal: at that refusal this process holds %llu KiB of compressed memory, %llu KiB of it in %zu "
                "made buffers no backing took",
                (unsigned long long)(stats.compHeldBytes.load() >> 10), (unsigned long long)(ready >> 10),
                comp_.ready.size());
#endif
        }
        if (evictedBytes)
            compGaveBack(shortage ? &w : nullptr);
    }
}

void Device::compStop()
{
    compWake_.notify_all();
    if (compThread_.joinable())
        compThread_.join();
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    std::unique_lock<gm20b::Mutex> l(lock_);
    compSettledRun(l);
#endif
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
void Device::compWhenSettled(std::function<void()> settled)
{
    {
        std::lock_guard<gm20b::Mutex> l(lock_);
        if (compUnsettled()) {
            compSettled_.push_back(std::move(settled));
            return;
        }
    }
    settled();
}

bool Device::compUnsettled()
{
    return !stopping_ && (!comp_.wanted.empty() || zbc_.unanswered());
}

// `l` holds lock_, dropped around the calls: a caller may make textures, which take it. An ask that came while zbcMake
// had it dropped leaves them for the loop's next pass.
void Device::compSettledRun(std::unique_lock<gm20b::Mutex> &l)
{
    if (compSettled_.empty() || compUnsettled())
        return;
    std::vector<std::function<void()>> settled;
    settled.swap(compSettled_);
    l.unlock();
    for (const auto &f : settled)
        f();
    l.lock();
}
#endif

void Device::compFree(Backing &b, DeferredFrees &deferred)
{
    if (b.texture.tic)
        freeTic(b.texture.tic);
    SWITCH_METAL_DIAGNOSTIC(stats.compViews--);
    CompMem *mem = b.comp;
    b.comp = nullptr;
    if (--mem->views)
        return;
    SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
    SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= mem->bo.bytes);
    deferred.add({mem->bo});
    deferred.noteCompFreed();
    comp_.mems.erase(std::find_if(comp_.mems.begin(), comp_.mems.end(), [&](const std::unique_ptr<CompMem> &m) {
        return m.get() == mem;
    }));
}

uint64_t Device::compDeadline() const
{
    uint64_t at = 0;
    const auto due = [&](uint64_t ns) {
        at = at ? std::min(at, ns) : ns;
    };
    for (const Backing *b : backings_)
        if (b->retired)
            due(b->usedNs.load(std::memory_order_relaxed));  // once its last use completed
        else if (b->comp || b->plain)
            due(b->usedNs.load(std::memory_order_relaxed) + kCompIdleNs);
    for (const CompBo &r : comp_.ready)
        due(r.readyNs + kCompIdleNs);
    if (const uint64_t poolDue = compPool_.nextIdleDeadline())
        due(poolDue);
    return at ? std::max(at, compClock() + kCompRecheckNs) : 0;
}

void Device::compTrim(uint64_t now, DeferredFrees &deferred)
{
    bool probeKinds = true;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    probeKinds = probeMs4Cbr.load(std::memory_order_relaxed);
#endif
    for (auto it = comp_.ready.begin(); it != comp_.ready.end();) {
        if (readyStale(commits(), it->madeAt, now, it->readyNs) || (!probeKinds && probeOnlyKind(it->kind))) {
            SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
            SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= it->bo.bytes);
            deferred.add({it->bo});
            deferred.noteCompFreed();
            it = comp_.ready.erase(it);
            continue;
        }
        ++it;
    }
    std::vector<Bo> idleChunks;
    compPool_.takeIdle(commits(), now, probeKinds, idleChunks);
    for (const Bo &bo : idleChunks) {
        SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
        SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= bo.bytes);
        deferred.add({bo});
        deferred.noteCompFreed();
    }
}

int Kernel::zbcAdd(const TegraGM20BAbiZbc &entry)
{
    TegraGM20BAbiZbcReply r = {};
    return call(TegraGM20BMethodZbc, &entry, sizeof entry, &r, sizeof r);
}

bool Device::zbcHeld(const TegraGM20BAbiZbc &e)
{
    bool wanted = false;
    const bool held = zbc_.lookup(e, wanted);
    if (wanted) {
        std::lock_guard<gm20b::Mutex> l(lock_);
        compStart();
    }
    return held;
}

void Device::clearZbc(const Texture &t, bool full, const uint32_t v[4])
{
    if (!t.comptags)
        return;
    uint32_t l2_0 = 0;
    bool held = zbcBootColorL2(t.format, v, l2_0);
    TegraGM20BAbiZbc e;
    if (!held) {
        if (zbcColorEntry(t.format, v, e)) {
            held = full ? zbcHeld(e) : zbc_.isHeld(e);
            if (held)
                l2_0 = e.l2[0];
        } else if (full) {
            SWITCH_METAL_DIAGNOSTIC(stats.zbcInexact++);
        }
    }
    if (t.import && t.import->bo.handle) {
        uint32_t candidateL2 = l2_0;
        const bool candidate = held || zbcClearColorL2(t.format, v, candidateL2);
        t.import->noteZbcClear(full, candidate, candidateL2);
    }
    SWITCH_METAL_DIAGNOSTIC((full && held ? stats.zbcHits : stats.zbcMisses)++);
}

namespace {

struct CommandBufferZbcState {
    const void *cb = nullptr;
    uint32_t count = 0;
    bool overflow = false;
    ZbcClearRecord records[TegraGM20BMaxJobZbc];
};

gm20b::UnfairMutex gCbZbcLock;
std::vector<CommandBufferZbcState> gCbZbcStates;

}  // namespace

void noteCommandBufferZbcClear(const void *cb, const Import *imp, uint32_t format, bool full, const uint32_t ds[4])
{
    if (!cb || !imp || !imp->bo.handle)
        return;
    uint32_t l2_0 = 0;
    const bool hasColor = zbcClearColorL2(format, ds, l2_0);
    if (!full && !hasColor)
        return;
    std::lock_guard<gm20b::UnfairMutex> l(gCbZbcLock);
    CommandBufferZbcState *st = nullptr;
    for (CommandBufferZbcState &s : gCbZbcStates) {
        if (s.cb == cb) {
            st = &s;
            break;
        }
    }
    if (!st) {
        gCbZbcStates.push_back(CommandBufferZbcState{cb, 0, false, {}});
        st = &gCbZbcStates.back();
    }
    for (uint32_t i = 0; i < st->count; ++i) {
        if (st->records[i].handle == imp->bo.handle) {
            zbcNoteSurfaceClear(st->records[i], full, hasColor, l2_0);
            return;
        }
    }
    if (st->count >= TegraGM20BMaxJobZbc) {
        st->overflow = true;
        return;
    }
    ZbcClearRecord &rec = st->records[st->count++];
    rec = {};
    rec.handle = imp->bo.handle;
    zbcNoteSurfaceClear(rec, full, hasColor, l2_0);
}

bool takeCommandBufferZbc(const void *cb, TegraGM20BAbiJobZbcEntry *out, uint32_t cap, uint32_t &count)
{
    count = 0;
    if (!cb)
        return true;
    std::lock_guard<gm20b::UnfairMutex> l(gCbZbcLock);
    for (size_t i = 0; i < gCbZbcStates.size(); ++i) {
        if (gCbZbcStates[i].cb != cb)
            continue;
        const CommandBufferZbcState st = gCbZbcStates[i];
        gCbZbcStates[i] = gCbZbcStates.back();
        gCbZbcStates.pop_back();
        if (st.overflow || st.count > cap)
            return false;
        for (uint32_t j = 0; j < st.count; ++j)
            out[j] = {st.records[j].handle, st.records[j].color, st.records[j].state, st.records[j].flags, {0, 0}};
        count = st.count;
        return true;
    }
    return true;
}

void clearCommandBufferZbc(const void *cb)
{
    if (!cb)
        return;
    std::lock_guard<gm20b::UnfairMutex> l(gCbZbcLock);
    for (size_t i = 0; i < gCbZbcStates.size(); ++i) {
        if (gCbZbcStates[i].cb != cb)
            continue;
        gCbZbcStates[i] = gCbZbcStates.back();
        gCbZbcStates.pop_back();
        return;
    }
}

void Device::clearZbcDepth(const Texture &t, bool full, float depth)
{
    if (!t.comptags || std::isnan(depth))
        return;
    bool held = zbcBootDepth(depth);
    TegraGM20BAbiZbc e;
    if (!held && full) {
        if (zbcDepthEntry(t.format, depth, e))
            held = zbcHeld(e);
        else
            SWITCH_METAL_DIAGNOSTIC(stats.zbcInexact++);
    }
    SWITCH_METAL_DIAGNOSTIC((full && held ? stats.zbcHits : stats.zbcMisses)++);
}

void Device::zbcMake(std::unique_lock<gm20b::Mutex> &l)
{
    TegraGM20BAbiZbc e;
    while (!stopping_ && zbc_.next(e)) {
        l.unlock();
        const int kr = k_.zbcAdd(e);
        l.lock();
        zbc_.answer(e, kr == KERN_SUCCESS);
        SWITCH_METAL_DIAGNOSTIC((kr == KERN_SUCCESS ? stats.zbcAdded : stats.zbcFull)++);
        if (kr == kIOReturnNoResources && zbc_.firstFull(e.type))
            os_log_error(
                compLog(),
                "SwitchMetal: %{public}s[%d] the GPU's ZBC %{public}s table is full (every process's, never emptied): "
                "full clears of compressed targets to values it lacks write their texels",
                getprogname(), getpid(), e.type == TegraGM20BZbcDepth ? "depth" : "colour");
        else if (kr != KERN_SUCCESS && kr != kIOReturnNoResources)
            os_log_error(compLog(),
                         "SwitchMetal: ZBC entry format 0x%x not added (0x%x): those clears write their texels",
                         e.format, unsigned(kr));
    }
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
// The 2CBR probe turned off: no texture asks for its kinds again, so what was asked for them goes, and what was made
void Device::dropProbeCompressedKinds()
{
    DeferredFrees deferred(*this);
    std::lock_guard<gm20b::Mutex> l(lock_);
    const auto probeOnly = [](const CompWant &w) {
        return probeOnlyKind(w.kind);
    };
    comp_.wanted.erase(std::remove_if(comp_.wanted.begin(), comp_.wanted.end(), probeOnly), comp_.wanted.end());
    comp_.refused.erase(std::remove_if(comp_.refused.begin(), comp_.refused.end(), probeOnly), comp_.refused.end());
    compTrim(compClock(), deferred);
}
#endif

}  // namespace gm20b
