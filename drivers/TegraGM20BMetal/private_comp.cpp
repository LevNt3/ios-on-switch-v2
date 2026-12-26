// SPDX-License-Identifier: MIT
#include "lock.h"
#include "private_comp.h"
#include <os/log.h>
#include <algorithm>
#include <cstring>
#include <optional>
#include "fx/fx_image.h"
#include "fx/fx_mip_probe.h"
#include "gpu.h"
#include "level_view.h"
#include "multisample.h"
#include "srgb_pair.h"
#include "xr.h"

namespace gm20b {
namespace {

// `from`'s texels into `to`, the same layout on other memory, by the copy engine: each layer, and a multisampled image
// as the grid of its samples
void copyImages(BlitEncoder &b, const Texture &from, const Texture &to)
{
    Texture a = from, c = to;
    uint32_t sx, sy;
    sampleGrid(from.samples, sx, sy);
    for (Texture *grid : {&a, &c}) {
        grid->width <<= sx;
        grid->height <<= sy;
        grid->samples = 1;
    }
    for (uint32_t layer = 0; layer < std::max(from.layers, 1u); layer++)
        b.copyTexels(a, 0, 0, layer, c, 0, 0, layer, a.width, a.height);
}

}  // namespace

bool Device::compAvailableLocked(uint64_t bytes, uint32_t kind, uint64_t align) const
{
    if (compPool_.fits(kind, bytes, align))
        return true;
    const uint64_t need = compBytes(bytes);
    return std::any_of(comp_.ready.begin(), comp_.ready.end(), [&](const CompBo &r) {
        return r.kind == kind && r.bo.bytes >= need;
    });
}

void Device::compReturnUnused(const PrivateComp &comp)
{
    if (comp.span.valid()) {
        compPool_.release(comp.span, commits(), compClock());
        for (const auto &[texture, w] : privateWants_)
            if (w.kind == comp.kind && compPool_.fits(comp.kind, w.bytes)) {
                privateMoveDue_.store(true, std::memory_order_relaxed);
                break;
            }
        return;
    }
    if (comp.bo.handle)
        compReadyPush(comp.bo, comp.kind);
}

bool Device::takeCompressed(uint64_t bytes, uint32_t kind, PrivateComp &out, uint64_t align, bool preferPool)
{
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (probePlainPrivate.load(std::memory_order_relaxed) || probePlainMemory.load(std::memory_order_relaxed) ||
        k_.probeDirect.load(std::memory_order_relaxed))
        return false;
#endif
    out = {};
    const uint64_t maxPooled = compChunkMaxAlloc();
    const uint64_t chunkBytes = compChunkBytes();
    const bool poolEligible =
        bytes <= maxPooled && (preferPool || role_ == Role::RenderServer || compPool_.hasKind(kind));
    if (poolEligible) {
        CompSpan span;
        if (compPool_.alloc(kind, bytes, align, span)) {
            out.span = span;
            out.kind = kind;
            if (compPool_.freeBytes(kind) < chunkBytes / 4)
                compAskChunk(kind, chunkBytes);
            return true;
        }
        if (preferPool) {
            compAskChunk(kind, chunkBytes);
            return false;
        }
    } else if (compPool_.hasKind(kind)) {
        CompSpan span;
        if (compPool_.alloc(kind, bytes, align, span)) {
            out.span = span;
            out.kind = kind;
            return true;
        }
    }
    // its own whole comptag lines: a private texture's memory is its alone and never grows, as a backing's class does
    const uint64_t need = compBytes(bytes);
    auto it = comp_.fit(need, kind);
    if (it == comp_.ready.end()) {
        if ((role_ == Role::RenderServer || compPool_.hasKind(kind)) && bytes <= maxPooled && bytes <= chunkBytes)
            compAskChunk(kind, chunkBytes);
        else
            compAsk({need, kind});
        return false;
    }
    out.bo = it->bo;
    out.kind = kind;
    comp_.ready.erase(it);
    return true;
}

void Device::noteCompressed(const TextureAsk &ask, const PrivateComp &comp, uint64_t bytes, Texture &t)
{
    t.va = comp.va();
    t.cpu = nullptr;
    t.storage = {t.va, bytes, false};
    t.comptags = true;
    PrivateComp stored = comp;
    if (!stored.kind)
        stored.kind = ask.compressKind;
    t.privateComp.comp = stored;
    __atomic_store_n(&t.privateComp.kind, stored.kind, __ATOMIC_RELEASE);
    privateMade_.store(privateMade_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

bool Device::createCompressedTexture(uint32_t width, uint32_t height, uint32_t format, uint32_t kind, Texture &t)
{
    tgm_layout bl;
    if (!shape(width, height, format, t) || !t.renderable || !tgm_layout_tiled(t.width, t.height, t.bpp, &bl) ||
        compressedKind(t.bpp, 0) != kind)
        return false;
    std::lock_guard<gm20b::Mutex> l(lock_);
    PrivateComp comp;
    if (!takeCompressed(bl.bytes, kind, comp, bl.align))
        return false;
    if (!(t.tic = allocTic())) {
        compReturnUnused(comp);
        return false;
    }
    t.pitch = bl.row_bytes;
    t.blockLinear = true;
    t.blockHeight = bl.y_log2;
    t.layerBytes = bl.bytes;
    TextureAsk ask;
    ask.width = width;
    ask.height = height;
    ask.format = format;
    ask.tiled = true;
    ask.compressKind = kind;
    noteCompressed(ask, comp, bl.bytes, t);
    writeTic(t);
    SWITCH_METAL_DIAGNOSTIC(t.heldBytes = bl.bytes);
    SWITCH_METAL_DIAGNOSTIC(stats.textureBytes += bl.bytes);
    return true;
}

static void applyPreparedBase(const Device::PreparedHeapTexture &p, Texture &t, bool alreadyZeroed = false)
{
    if (!alreadyZeroed)
        t = {};
    t.width = p.width;
    t.height = p.height;
    t.format = p.format;
    t.pitch = p.pitch;
    t.bpp = p.bpp;
    t.renderable = p.renderable;
    t.blockLinear = p.blockLinear;
    t.blockHeight = p.blockHeight;
    t.layerBytes = p.layerBytes;
    t.type = p.type;
    t.depth = p.depth;
    t.blockDepth = p.blockDepth;
    t.layers = p.layers;
    t.samples = p.samples;
    t.zeta = p.zeta;
}

bool Device::prepareHeapTexture(const TextureAsk &ask, uint32_t compressKind, PreparedHeapTexture &out)
{
    out = {};
    if (ask.standIn || xrConversionOf(ask.format) || srgbPair(ask.format))
        return false;
    const bool okKind = (ask.kind == TextureAsk::Plain && ask.tiled) || ask.kind == TextureAsk::Mips ||
                        (ask.kind == TextureAsk::Array && ask.levels == 1) || ask.kind == TextureAsk::Multisample ||
                        (ask.kind == TextureAsk::Zeta && ask.levels == 1 && ask.layers <= 1 && ask.samples <= 1);
    if (!okKind)
        return false;
    uint64_t bytes = 0, align = 0;
    uint32_t plainKind = 0;
    Texture base;
    const bool needsChainLayout = ask.kind == TextureAsk::Mips || ask.kind == TextureAsk::Array;
    if (!layout(ask, base, bytes, align, plainKind, needsChainLayout ? &out.chainLayout : nullptr) ||
        !base.blockLinear || base.blockW > 1 || base.blockH > 1)
        return false;
    const FormatInfo *f = ask.kind == TextureAsk::Zeta ? nullptr : formatInfo(ask.format);
    if (ask.kind == TextureAsk::Mips) {
        if (!f)
            return false;
        out.hasChain = true;
        out.chainFmt2d = fx::twodChainFormat(ask.format);
        uint64_t h = 0xcbf29ce484222325ull;
        const auto mix = [&](uint64_t v) {
            h ^= v;
            h *= 0x100000001b3ull;
        };
        mix(out.chainLayout.width);
        mix(out.chainLayout.height);
        mix(out.chainLayout.levels);
        mix(out.chainLayout.bpp);
        mix(out.chainLayout.layers);
        mix(out.chainLayout.depth);
        mix(out.chainLayout.bytes);
        mix(out.chainLayout.arrayStride);
        mix(uint64_t(out.chainLayout.yLog2) | (uint64_t(out.chainLayout.zLog2) << 8));
        out.chainLayoutHash = h ? h : 1;
        fx::mipChainTic(out.chainLayout, 0, f->tic0, f->srgb, 0, ask.levels, out.tic);
        if (ask.storeViews) {
            out.storeWord0 = storeViewWord0(ask.format);
            if (out.storeWord0) {
                out.hasStoreViews = true;
                fx::mipChainTic(out.chainLayout, 0, out.storeWord0, false, 0, 1, out.storeTic0, fx::kTexTwoD);
                if (ask.levels > 1)
                    fx::mipChainTic(out.chainLayout, 0, out.storeWord0, false, 1, 1, out.storeTicLater, fx::kTexTwoD);
            }
        }
    } else if (ask.kind == TextureAsk::Array) {
        if (!f)
            return false;
        base.pitch = out.chainLayout.level[0].rowBytes;
        base.blockLinear = true;
        base.blockHeight = out.chainLayout.level[0].yLog2;
        base.type = ask.type;
        base.layers = out.chainLayout.layers;
        base.layerBytes = out.chainLayout.arrayStride;
        base.depth = out.chainLayout.depth;
        base.blockDepth = out.chainLayout.zLog2;
        fx::MipChain one;
        if (!fx::arrayLayout(base.width, base.height, base.layers, 1, base.bpp, one))
            return false;
        one.yLog2 = base.blockHeight;
        fx::mipChainTic(one, 0, f->tic0, f->srgb, 0, 1, out.tic, base.type);
    } else if (ask.kind == TextureAsk::Multisample) {
        if (!f || !multisampleHeader(base.width, base.height, base.samples, base.bpp, 0, f->tic0, f->srgb, out.tic))
            return false;
    } else if (ask.kind == TextureAsk::Zeta) {
        const uint32_t z = zetaFormatIndex(ask.format);
        if (z >= kZetaFormats)
            return false;
        fx::MipChain one;
        one.width = base.width;
        one.height = base.height;
        one.levels = 1;
        one.bpp = base.bpp;
        one.yLog2 = base.blockHeight;
        fx::mipChainTic(one, 0, kZetaFormatInfo[z].tic0, false, 0, 1, out.tic, fx::kTexTwoD);
    } else {
        if (!f)
            return false;
        fx::MipChain one;
        if (!fx::mipChainLayout(base.width, base.height, 1, base.bpp, one))
            return false;
        one.yLog2 = base.blockHeight;
        fx::mipChainTic(one, 0, f->tic0, f->srgb, 0, 1, out.tic, base.type);
    }
    out.width = base.width;
    out.height = base.height;
    out.format = base.format;
    out.pitch = base.pitch;
    out.bpp = base.bpp;
    out.renderable = base.renderable;
    out.blockLinear = base.blockLinear;
    out.blockHeight = base.blockHeight;
    out.layerBytes = base.layerBytes;
    out.type = base.type;
    out.depth = base.depth;
    out.blockDepth = base.blockDepth;
    out.layers = base.layers;
    out.samples = base.samples;
    out.zeta = base.zeta;
    out.bytes = bytes;
    out.align = align;
    out.compressKind = compressKind;
    out.arenaKind = plainKind;
    out.arenaBytes = plainKind == kPteKindPitch ? bytes : (bytes + kBlAlign - 1) & ~(kBlAlign - 1);
    out.arenaAlign = plainKind == kPteKindPitch ? align : std::max(align, kBlAlign);
    out.ok = true;
    return true;
}

void Device::finishPreparedHeapTexture(const PreparedHeapTexture &p, Texture &t, uint32_t tic, Texture::Chain *chain,
                                       bool reuseChain, RecycledHeapShell *shell, bool reuseTic)
{
    if (reuseTic)
        shell->tic = 0;
    if (reuseChain) {
        shell->chain = nullptr;
        shell->storeLevels = 0;
    }
    t.tic = tic;
    uint32_t w[8];
    memcpy(w, p.tic, sizeof w);
    ticAt(w, t.va);
    memcpy(tic_.cpu + 32 * t.tic, w, 32);
    if (chain) {
        if (!reuseChain || chain->layoutHash != p.chainLayoutHash) {
            chain->layout = p.chainLayout;
            chain->layoutHash = p.chainLayoutHash;
        }
        chain->va = t.va;
        chain->fmt2d = p.chainFmt2d;
        chain->storeWord0 = p.hasStoreViews ? p.storeWord0 : 0;
        if (p.hasStoreViews) {
            uint32_t level0[8];
            memcpy(level0, p.storeTic0, sizeof level0);
            ticAt(level0, t.va);
            uint32_t later[8];
            uint32_t later7Base = 0;
            if (p.chainLayout.levels > 1) {
                memcpy(later, p.storeTicLater, sizeof later);
                ticAt(later, t.va);
                later7Base = later[7] & ~0xffu;
            }
            for (uint32_t level = 0; level < p.chainLayout.levels; ++level) {
                const uint32_t levelTic = chain->levelStoreTic[level] ? chain->levelStoreTic[level] : allocTic();
                if (!levelTic)
                    break;
                if (!level) {
                    memcpy(tic_.cpu + 32 * levelTic, level0, 32);
                } else {
                    later[7] = later7Base | (level * 0x11u);
                    memcpy(tic_.cpu + 32 * levelTic, later, 32);
                }
                chain->levelStoreTic[level] = levelTic;
            }
        }
        t.chain = chain;
        SWITCH_METAL_DIAGNOSTIC(stats.chains++);
        SWITCH_METAL_DIAGNOSTIC(stats.chainBytes += chain->layout.bytes);
    }
    noteTicWrite();
}

bool Device::createPreparedHeapCompressed(const PreparedHeapTexture &p, Texture &t, uint32_t arena, uint64_t usedAfter,
                                          uint64_t heapLimit, bool *roomExceeded, RecycledHeapShell *shell,
                                          bool alreadyZeroed)
{
    if (!p.ok || !p.compressKind)
        return false;
    applyPreparedBase(p, t, alreadyZeroed);
    const bool reuseChain =
        p.hasChain && shell && shell->chain && (!p.hasStoreViews || shell->storeLevels == p.chainLayout.levels);
    Texture::Chain *chain = reuseChain ? shell->chain : (p.hasChain ? new Texture::Chain : nullptr);
    std::lock_guard<gm20b::Mutex> l(lock_);
    if (heapLimit) {
        const uint64_t arenaUsed = arena < arenas_.size() ? arenas_[arena].place.used() : 0;
        if (usedAfter + arenaUsed > heapLimit) {
            if (roomExceeded)
                *roomExceeded = true;
            if (!reuseChain)
                delete chain;
            return false;
        }
    }
    PrivateComp comp;
    if (!takeCompressed(p.bytes, p.compressKind, comp, p.align, true)) {
        if (!reuseChain)
            delete chain;
        return false;
    }
    const bool reuseTic = shell && shell->tic != 0;
    const uint32_t tic = reuseTic ? shell->tic : allocTic();
    if (!tic) {
        compReturnUnused(comp);
        if (!reuseChain)
            delete chain;
        return false;
    }
    t.va = comp.va();
    t.cpu = nullptr;
    t.storage = {t.va, p.bytes, false};
    t.comptags = true;
    PrivateComp stored = comp;
    if (!stored.kind)
        stored.kind = p.compressKind;
    t.privateComp.comp = stored;
    __atomic_store_n(&t.privateComp.kind, stored.kind, __ATOMIC_RELEASE);
    privateMade_.store(privateMade_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    finishPreparedHeapTexture(p, t, tic, chain, reuseChain, shell, reuseTic);
    SWITCH_METAL_DIAGNOSTIC(t.heldBytes = p.bytes);
    SWITCH_METAL_DIAGNOSTIC(stats.textureBytes += p.bytes);
    return true;
}

bool Device::createPreparedHeapArena(uint32_t arena, const PreparedHeapTexture &p, Texture &t, uint64_t heapUsed,
                                     uint64_t heapLimit, RecycledHeapShell *shell, bool alreadyZeroed)
{
    if (!p.ok)
        return false;
    applyPreparedBase(p, t, alreadyZeroed);
    const bool reuseChain =
        p.hasChain && shell && shell->chain && (!p.hasStoreViews || shell->storeLevels == p.chainLayout.levels);
    Texture::Chain *chain = reuseChain ? shell->chain : (p.hasChain ? new Texture::Chain : nullptr);
    DeferredFrees deferred(*this);
    std::unique_lock<gm20b::Mutex> l(lock_);
    const ArenaAt at{arena, std::nullopt};
    if (!arenaSpan(l, at, p.arenaBytes, p.arenaAlign, p.arenaKind, t)) {
        if (!reuseChain)
            delete chain;
        return false;
    }
    if (heapLimit && heapUsed + arenas_[arena].place.used() > heapLimit) {
        Lease *none = nullptr;
        freeSpan(l, t.span, memoryOf(t), none, deferred);
        if (!reuseChain)
            delete chain;
        return false;
    }
    const bool reuseTic = shell && shell->tic != 0;
    const uint32_t tic = reuseTic ? shell->tic : allocTic();
    if (!tic) {
        Lease *none = nullptr;
        freeSpan(l, t.span, memoryOf(t), none, deferred);
        if (!reuseChain)
            delete chain;
        return false;
    }
    t.va = t.span.va;
    if (t.zeta)
        t.storage = {t.span.va, p.arenaBytes, false, t.span.storage};
    else
        t.cpu = t.span.cpu;
    finishPreparedHeapTexture(p, t, tic, chain, reuseChain, shell, reuseTic);
    return true;
}

bool Device::recycleHeapTexture(Texture &t, RecycledHeapShell &out)
{
    out = {};
    if (t.view || !t.tic || t.xrPlanes || t.dirtyId || t.zeta || t.import || t.texelRows || t.callerPages ||
        t.standIn || t.storeView || t.sampled || t.luma || t.chroma || t.planarStandIn || t.stencilTemp ||
        t.sampleRows || t.ycbcrStore || t.window.bytes || t.volatileState || xrConversionOf(t.format))
        return false;
    DeferredFrees deferred(*this);
    std::unique_lock<gm20b::Mutex> l(lock_);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (t.comptags && !t.span.valid() && probeCompressed.count(t.va))
        return false;
#endif
    const auto hasDerived = [&](uint32_t tic) {
        return (!viewTics_.empty() && viewTics_.find(tic) != viewTics_.end()) ||
               (!attachmentViewTics_.empty() && attachmentViewTics_.find(tic) != attachmentViewTics_.end()) ||
               (!partTics_.empty() && partTics_.find(tic) != partTics_.end());
    };
    if (hasDerived(t.tic))
        return false;
    uint32_t storeLevels = 0;
    if (t.chain) {
        for (uint32_t i = 0; i < fx::kMaxLevels; ++i)
            if (t.chain->levelTic[i] || t.chain->levelCodesTic[i])
                return false;
        bool ended = false;
        for (uint32_t i = 0; i < fx::kMaxLevels; ++i) {
            const uint32_t st = t.chain->levelStoreTic[i];
            if (st) {
                if (ended || hasDerived(st))
                    return false;
                ++storeLevels;
            } else {
                ended = true;
            }
        }
    }
    memcpy(tic_.cpu + 32 * t.tic, tic_.cpu, 32);
    views_.freed(t.tic);
    out.tic = t.tic;
    t.tic = 0;
    if (t.chain) {
        for (uint32_t i = 0; i < storeLevels; ++i) {
            const uint32_t st = t.chain->levelStoreTic[i];
            memcpy(tic_.cpu + 32 * st, tic_.cpu, 32);
            views_.freed(st);
        }
        out.chain = t.chain;
        out.storeLevels = storeLevels;
        SWITCH_METAL_DIAGNOSTIC(stats.chains--);
        SWITCH_METAL_DIAGNOSTIC(stats.chainBytes -= t.chain->layout.bytes);
        t.chain = nullptr;
    }
    noteTicWrite();
    releasePrivateCompressed(t, deferred);
    freeSpan(l, t.span, memoryOf(t), t.lease, deferred);
    SWITCH_METAL_DIAGNOSTIC(stats.textureBytes -= t.heldBytes);
    t = {};
    return true;
}

void Device::destroyRecycledShell(RecycledHeapShell &shell)
{
    if (!shell.tic && !shell.chain)
        return;
    std::lock_guard<gm20b::Mutex> l(lock_);
    if (shell.tic)
        freeTic(shell.tic);
    if (shell.chain) {
        for (uint32_t i = 0; i < fx::kMaxLevels; ++i)
            if (shell.chain->levelStoreTic[i])
                freeTic(shell.chain->levelStoreTic[i]);
        delete shell.chain;
    }
    shell.tic = 0;
    shell.chain = nullptr;
    shell.storeLevels = 0;
}

bool Device::createHeapCompressedTexture(const TextureAsk &ask, uint32_t kind, Texture &t)
{
    PreparedHeapTexture prepared;
    if (!kind || !prepareHeapTexture(ask, kind, prepared))
        return false;
    return createPreparedHeapCompressed(prepared, t);
}

bool Device::createCompressedZeta(uint64_t bytes, uint32_t kind, Texture &t)
{
    PrivateComp bo;
    if (!takeCompressed(bytes, kind, bo))
        return false;
    if (!(t.tic = allocTic())) {
        compReturnUnused(bo);
        return false;
    }
    t.va = bo.va();
    t.storage = {bo.va(), bytes, false};
    t.comptags = true;
    t.privateComp.comp = bo;
    __atomic_store_n(&t.privateComp.kind, bo.kind, __ATOMIC_RELEASE);
    writeTic(t);
    SWITCH_METAL_DIAGNOSTIC(t.heldBytes = bytes);
    SWITCH_METAL_DIAGNOSTIC(stats.textureBytes += bytes);
    privateMade_.store(privateMade_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return true;
}

void Device::freeCompressedZeta(uint64_t va, DeferredFrees &deferred)
{
    const auto it = compZeta_.find(va);
    if (it == compZeta_.end())
        return;
    const PrivateComp comp = it->second;
    compZeta_.erase(it);
    compRelease(comp, deferred);
}

bool Device::privateCompressed(const Texture &t)
{
    return !t.zeta && __atomic_load_n(&t.privateComp.kind, __ATOMIC_ACQUIRE) != 0;
}

uint32_t Device::privateKind(const Texture &t)
{
    return __atomic_load_n(&t.privateComp.kind, __ATOMIC_ACQUIRE);
}

void Device::noteView(const Texture &of, Texture &view)
{
    if (of.comptags)
        return;
    for (auto &[texture, w] : privateWants_)
        if (of.va >= texture->va && of.va - texture->va < texture->storageRange().bytes) {
            w.views.push_back(&view);
            return;
        }
}

void Device::forgetView(const Texture &view)
{
    for (auto &[texture, w] : privateWants_)
        w.views.erase(std::remove(w.views.begin(), w.views.end(), &view), w.views.end());
}

void Device::releasePrivateCompressed(Texture &t, DeferredFrees &deferred)
{
    privateWants_.erase(&t);
    for (MovedPlain &m : movedPlain_)
        if (m.texture == &t)
            m.tics.clear();
    if (!t.privateComp.comp.kind)
        return;
    const PrivateComp comp = t.privateComp.comp;
    t.privateComp.comp = {};
    __atomic_store_n(&t.privateComp.kind, 0u, __ATOMIC_RELEASE);
    compRelease(comp, deferred);
}

void Device::compRelease(PrivateComp comp, DeferredFrees &deferred)
{
    if (comp.aliased || comp.span.valid()) {
        uint32_t emptyChunk = UINT32_MAX;
        const bool ok = comp.aliased ? compPool_.releaseAlias(comp.span.chunk, commits(), compClock(), &emptyChunk)
                                     : compPool_.release(comp.span, commits(), compClock(), &emptyChunk);
        if (!ok)
            return;
        if (emptyChunk != UINT32_MAX && !comp_.refused.empty()) {
            Bo detached;
            uint32_t detachedKind = 0;
            if (compPool_.detachChunkIfEmpty(emptyChunk, detached, detachedKind)) {
                if (!comp_.servesRefusals(detached.bytes, detachedKind)) {
                    SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
                    SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= detached.bytes);
                    deferred.add({detached});
                    deferred.noteCompFreed();
                    return;
                }
                compPool_.addChunk(detached, detachedKind, commits(), compClock());
            }
        }
        if (!comp.aliased)
            for (const auto &[texture, w] : privateWants_)
                if (w.kind == comp.kind && compPool_.fits(comp.kind, w.bytes)) {
                    privateMoveDue_.store(true, std::memory_order_relaxed);
                    break;
                }
        if (!stopping_ && emptyChunk != UINT32_MAX)
            compRearmIdle(compDeadline());
        return;
    }
    // Core Animation makes its large targets again at each app open and close (boot 21: its 1792x1472 BGRA8 zoom window
    // target), an app its depth texture at each resize: the memory stays made for the next texture of its kind until
    // compTrim finds it idle
    if (comp.kind && !stopping_ && comp_.servesRefusals(comp.bo.bytes, comp.kind)) {
        compReadyPush(comp.bo, comp.kind);
        backingsChanged();
        compRearmIdle(compDeadline());
        return;
    }
    SWITCH_METAL_DIAGNOSTIC(stats.compHeld--);
    SWITCH_METAL_DIAGNOSTIC(stats.compHeldBytes -= comp.bo.bytes);
    deferred.add({comp.bo});
    deferred.noteCompFreed();
}

void Device::compGaveBack(const CompWant *keepRefused)
{
    const bool hadRefused = !comp_.refused.empty();
    std::vector<CompWant> again;
    if (hadRefused) {
        const uint64_t maxPooled = compChunkMaxAlloc();
        const uint64_t chunkBytes = compChunkBytes();
        for (const auto &[texture, w] : privateWants_) {
            if (!w.views.empty())
                continue;
            const bool useChunk = (role_ == Role::RenderServer || compPool_.hasKind(w.kind)) && w.bytes <= maxPooled &&
                                  w.bytes <= chunkBytes;
            const CompWant ask =
                useChunk ? CompWant{compBytes(chunkBytes), w.kind, true} : CompWant{compBytes(w.bytes), w.kind, false};
            if (keepRefused && (ask == *keepRefused || ask.bytes >= keepRefused->bytes))
                continue;
            if (!compAvailableLocked(w.bytes, w.kind))
                again.push_back(ask);
        }
    }
    if (keepRefused) {
        comp_.refused.erase(std::remove_if(comp_.refused.begin(), comp_.refused.end(),
                                           [&](const CompWant &r) {
                                               return !(r == *keepRefused) && r.bytes < keepRefused->bytes;
                                           }),
                            comp_.refused.end());
    } else {
        comp_.freed();
    }
    if (stopping_)
        return;
    for (const CompWant &w : again)
        compAsk(w);
}

void Device::compReadyPush(const Bo &bo, uint32_t kind)
{
    comp_.ready.push_back({bo, kind, commits(), compClock()});
    for (const auto &[texture, w] : privateWants_)
        if (w.kind == kind && compBytes(w.bytes) <= bo.bytes) {
            privateMoveDue_.store(true, std::memory_order_relaxed);
            return;
        }
}

bool Device::wantCompressed(const Texture &t, uint32_t kind, void *owner)
{
    if (!kind || t.comptags || t.chain || !t.blockLinear || t.lease)
        return false;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (probePlainPrivate.load(std::memory_order_relaxed) || probePlainMemory.load(std::memory_order_relaxed) ||
        k_.probeDirect.load(std::memory_order_relaxed))
        return false;
#endif
    std::lock_guard<gm20b::Mutex> l(lock_);
    if (t.zeta ? !ownedZeta_.count(t.va) : memoryOf(t) != Memory::Bl || !t.span.valid())
        return false;
    PrivateWant &w = privateWants_[&t];
    w.kind = kind;
    w.bytes = t.storageRange().bytes;
    w.owner = owner;
    if (compAvailableLocked(w.bytes, kind))
        privateMoveDue_.store(true, std::memory_order_relaxed);
    return true;
}

bool Device::wantsCompressed(const Texture &t)
{
    std::lock_guard<gm20b::Mutex> l(lock_);
    return privateWants_.count(&t) != 0;
}

void Device::keepPlain(const Texture &t)
{
    std::lock_guard<gm20b::Mutex> l(lock_);
    privateWants_.erase(&t);
}

bool Device::keepPlainIfIdle(const Texture &t)
{
    std::lock_guard<gm20b::Mutex> l(lock_);
    const auto it = privateWants_.find(&t);
    if (it == privateWants_.end())
        return true;
    if (it->second.moving)
        return false;
    privateWants_.erase(it);
    return true;
}

void Device::privateMoves(void (*take)(void *owner))
{
    SWITCH_METAL_ENCODE_LOCK(l, lock_);
    privateMoveDue_.store(false, std::memory_order_relaxed);
    for (auto it = privateWants_.begin(); it != privateWants_.end();) {
        // one with a raw view stays plain for good (compressedFromPlain)
        if (!it->second.views.empty()) {
            it = privateWants_.erase(it);
            continue;
        }
        if (compAvailableLocked(it->second.bytes, it->second.kind))
            take(it->second.owner);
        ++it;
    }
}

const uint8_t *Device::headerNow(uint32_t tic) const
{
    for (const MovedPlain &m : movedPlain_)
        for (size_t i = 0; i < m.tics.size(); i++)
            if (m.tics[i] == tic)
                return m.headers.cpu + 32 * i;
    return tic_.cpu + 32 * tic;
}

void Device::headersOf(uint32_t tic, std::vector<uint32_t> &tics) const
{
    tics.push_back(tic);
    for (auto [it, end] = viewTics_.equal_range(tic); it != end; ++it)
        tics.push_back(it->second.second);
    for (auto [it, end] = attachmentViewTics_.equal_range(tic); it != end; ++it)
        tics.push_back(it->second.second);
    for (auto [it, end] = partTics_.equal_range(tic); it != end; ++it)
        headersOf(it->second.second, tics);
}

// The headers are rewritten by the move's job, after its copy: work submitted before it reads the plain memory through
// them, and a gpuResourceID or argument buffer naming one keeps its index and reads the compressed memory from that job on
bool Device::compressedFromPlain(Texture &t)
{
    PrivateComp taken;
    uint64_t bytes = 0;
    std::vector<uint32_t> tics;
    {
        std::lock_guard<gm20b::Mutex> l(lock_);
        const auto want = privateWants_.find(&t);
        if (want == privateWants_.end())
            return false;
        // a raw view may go before the move's job runs, and its header index be another texture's by then
        if (!want->second.views.empty()) {
            privateWants_.erase(want);
            return false;
        }
        if (!takeCompressed(want->second.bytes, want->second.kind, taken))
            return false;
        want->second.moving = true;
        bytes = want->second.bytes;
        headersOf(t.tic, tics);
    }
    const uint64_t compVa = taken.va();
    Buffer headers;
    const bool named = createBuffer(32 * tics.size(), headers, true, true, true);
    for (size_t i = 0; named && i < tics.size(); i++) {
        uint32_t w[8];
        memcpy(w, tic_.cpu + 32 * tics[i], 32);
        ticAt(w, ticAddress(w) - t.va + compVa);
        memcpy(headers.cpu + 32 * i, w, 32);
    }
    Texture comp = t;
    comp.va = compVa;
    comp.cpu = nullptr;
    comp.span = {};
    comp.storage = {compVa, bytes, false};
    comp.comptags = true;
    uint32_t seq = 0;
    CommandBuffer *rc = named ? begin() : nullptr;
    bool copied = rc != nullptr;
    if (copied) {
        rc->use(headers, false);
        rc->useAddress(tic_.va, tic_.bytes, true);
        BlitEncoder *b = rc->blit();
        copyImages(*b, t, comp);
        for (size_t i = 0; i < tics.size(); i++)
            b->copyBytes(headers.va + 32 * i, tic_.va + 32ull * tics[i], 32);
        b->end();
        copied = rc->commit(seq);
        if (!copied)
            rc->abandon();
    }
    DeferredFrees deferred(*this);
    std::unique_lock<gm20b::Mutex> l(lock_);
    std::vector<Texture *> views;
    if (const auto want = privateWants_.find(&t); want != privateWants_.end()) {
        views = std::move(want->second.views);
        privateWants_.erase(want);
    }
    if (!copied) {
        compReturnUnused(taken);
        if (named)
            freeSpan(l, headers.span, memoryOf(headers), headers.lease, deferred);
        os_log_error(OS_LOG_DEFAULT,
                     "SwitchMetal: a plain %ux%u texture of format %u could not move to compressed memory", t.width,
                     t.height, t.format);
        return false;
    }
    MovedPlain moved{&t, t.span, headers, std::move(tics), seq, channelGeneration()};
    const uint64_t from = t.va;
    t.va = compVa;
    t.cpu = nullptr;
    t.span = {};
    t.storage = comp.storage;
    t.comptags = true;
    if (t.zeta) {
        const auto owned = ownedZeta_.find(from);
        moved.zeta = owned->second.first;
        moved.span = owned->second.second;
        ownedZeta_.erase(owned);
    }
    t.privateComp.comp = taken;
    __atomic_store_n(&t.privateComp.kind, taken.kind, __ATOMIC_RELEASE);
    movedPlain_.push_back(std::move(moved));
    SWITCH_METAL_DIAGNOSTIC(stats.compressedMoves++);
    SWITCH_METAL_DIAGNOSTIC(stats.compressedMoveBytes += bytes);
    // made on another thread while the job was built, so no work names them yet: their headers change here
    for (Texture *v : views) {
        ticAt(reinterpret_cast<uint32_t *>(tic_.cpu + 32 * v->tic), v->va - from + t.va);
        v->va = v->va - from + t.va;
        v->cpu = nullptr;
        v->storage = t.storageRange();
        v->comptags = true;
    }
    noteTicWrite();
    SWITCH_METAL_DIAGNOSTIC(stats.privateCompressedMoves++);
    return true;
}

void Device::freeMovedPlain()
{
    DeferredFrees deferred(*this);
    std::unique_lock<gm20b::Mutex> l(lock_);
    SWITCH_METAL_ENCODE_COUNT(Locks);
    for (auto it = movedPlain_.begin(); it != movedPlain_.end();) {
        const bool lost = it->generation != channelGeneration();
        if (!lost && !done(it->seqno)) {
            ++it;
            continue;
        }
        // its job was on a channel since lost, which may have stopped before it: none of that channel's work runs now
        if (lost) {
            for (size_t i = 0; i < it->tics.size(); i++)
                memcpy(tic_.cpu + 32 * it->tics[i], it->headers.cpu + 32 * i, 32);
            noteTicWrite();
        }
        Lease *none = nullptr;
        if (it->zeta < kZetaFormats)
            tiledFree(zChunks_[it->zeta], it->span, deferred);
        else
            freeSpan(l, it->span, Memory::Bl, none, deferred);
        freeSpan(l, it->headers.span, memoryOf(it->headers), it->headers.lease, deferred);
        it = movedPlain_.erase(it);
    }
}

}  // namespace gm20b
