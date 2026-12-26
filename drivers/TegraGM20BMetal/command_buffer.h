// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "band_rates.h"
#include "barrier_forms.h"
#include "batch.h"
#include "blit_encoder.h"
#include "buffer_writes.h"
#include "counters.h"
#include "dirty_ranges.h"
#include "draw_refusal.h"
#include "draw_times.h"
#include "event_release.h"
#include "geometry.h"
#include "heap.h"
#include "heap_members.h"
#include "kernel.h"
#include "loop_copies.h"
#include "pass_desc.h"
#include "pass_hazard.h"
#include "pipeline.h"
#include "predication.h"
#include "probe_forms.h"
#include "scrub.h"
#include "push.h"
#include "reach.h"
#include "render_encoder.h"
#include "resource_set.h"
#include "resources.h"
#include "shared_events.h"
#include "split_batch.h"
#include "split_capture.h"
#include "split_reuse.h"
#include "state_segment.h"
#include "stats.h"
#include "stencil_bits.h"
#include "surfaces.h"
#include "tiled_cache.h"
#include "turn_copy.h"
#include "zcull_planes.h"
#include "zeta.h"

namespace gm20b {

struct CommandBufferScratch {
    DirtyRanges dirty;
    SurfaceList surfaces;
    ZcullPlanes zcullPlanes;
    PassChain chain;
    GeometrySnapshotPool geometryPool;
    RenderEncoder render;
    BlitEncoder blit;
    SplitPassPlan splitPlan;
    size_t splitPlanScannedTo = 0;
    SplitBatchPlanner splitBatches;
    SplitReuse splitReuse;
    BufferWrites bufferWrites;
    BufferWrites textureWrites;
    uint32_t zcullSlotZFormat[4] = {~0u, ~0u, ~0u, ~0u};
    HeldSegment heldSegmentAtBegin;
    uint32_t scrubBlits = 0;
};

class CommandBuffer {
public:
    Refusal refusal;  // the last refused draw's predicate and its values
    // null: a pass Metal's validation stops or no memory for its backings, `*why` the rule or error that stops it
    RenderEncoder *render(const PassDesc &pass, const char **why = nullptr);
    Refusal skipped;  // the last draw skipped as Apple's driver draws nothing for it
    uint32_t skips = 0;
    // turn_copy.h: each texel of `dst` from `src`'s at `map`, both of one texel size or depth format (a pass of the pack's
    // turn copy state; `src` given a texture header where it has none), over `dst`'s first width x height (0: all of an axis);
    // false: *why
    bool turnCopy(const Texture &dst, Texture &src, const TurnMap &map, const char **why,
                  const TurnMask *mask = nullptr, uint32_t width = 0, uint32_t height = 0);
    // The source's resource-owned header was prepared at admission or with its scratch backing.
    bool turnCopy(const Texture &dst, const Texture &src, const TurnMap &map, const char **why,
                  const TurnMask *mask = nullptr, uint32_t width = 0, uint32_t height = 0);
    // `dst`'s depth from `src`'s of another depth format of one extent (a Depth16Unorm's and a Depth32Float_Stencil8's), each
    // texel the float the texture unit reads of the source written as the destination's depth by the pack's turn depth
    // state of its format; its stencil kept. The source already has its resource-owned selected-level header. False: *why
    bool depthConvert(const Texture &dst, const Texture &src, const char **why);
    // reach.h: the tiles of `pass`'s render area (reachArea: within `width` x `height`, 0 where the pass names none) that
    // its draws reach, drawn again from `draws`; false: *why, out.memory where there was no memory for the reach target
    bool reach(const PassDesc &pass, uint32_t width, uint32_t height, DrawReplay &draws, PassReach &out,
               const char **why);
    // A block-linear image of `width` x `height` texels of `format` at `samples` samples, `layers` layers one layer's whole
    // tiles apart (Texture::layerBytes), the device's backing of tag `tag` for this command buffer: what a turn copy moves
    // texels through, a format stand-in's target (format_standin.h); null where none can be had
    Texture *turnScratch(uint32_t format, uint32_t width, uint32_t height, uint32_t tag, uint32_t samples = 1,
                         uint32_t layers = 1);
    Texture *copyScratch(uint64_t bytes);
    // stencil_bits.h: `src`'s stencil drawn into `e`'s zeta of `format` (its stencil cleared to 0 at the pass's start, or
    // `zeroFirst`: zeroed by a draw where `map`'s source rectangle reaches, the rest kept), each pixel's from `src`'s texel at
    // `map` or its `pick` sample; `view` the stencil header's texture, read until e's end()
    bool stencilBits(RenderEncoder &e, const Texture &src, Texture &view, uint32_t format, const TurnMap &map,
                     StencilSample pick, const char **why, bool zeroFirst = false);
    // `src`'s stencil bound for a stencil program into a zeta of `format`: its stencil header's texture `view` at 0, or with
    // `depth` `src` itself at 0 (its depth, read as its float's bits) and `view` at 1; `view` read until e's end()
    bool bindStencilSource(RenderEncoder &e, const Texture &src, Texture &view, uint32_t format, bool depth,
                           const char **why);
    // mip_passes.cpp: levels first + 1 .. last of the selected layers of chain `t` drawn by mip state `mip`, a pass each
    bool mipPasses(Texture &t, Pipeline &mip, uint32_t first, uint32_t last, uint32_t firstLayer, uint32_t layers,
                   uint32_t format, const char **why);
    // A multisampled zeta's stencil resolve into one-sample `into` of its format, over (0, 0, width, height): a pass of its own
    bool stencilResolve(Texture &into, const Texture &from, StencilSample pick, uint32_t width, uint32_t height,
                        const char **why);
    // zeta_colour.h: whether one draw of the colour ROP writes `into`'s stencil from `src` (its `pick` sample), and that
    // draw's pass: each texel from `src`'s at `map`, or its pick sample's stencil, over (0, 0, width, height) (0: all)
    bool zetaColourTakes(const Texture &into, const Texture &src, StencilSample pick);
    bool zetaColour(const Texture &into, const Texture &src, StencilSample pick, const TurnMap &map, uint32_t width,
                    uint32_t height, const char **why);
    BlitEncoder *blit();
    // `bytes` of GPU memory this command buffer's work writes and reads until it completes (the upload ring's, on 256
    // bytes); 0: none, the ring past what it can grow to, whose commit is then refused
    uint64_t transient(uint32_t bytes);

    // Metal's predication unit ended (predication.h)
    void endPredicationUnit()
    {
        predication_.endUnit();
        loops_ = {};
    }

    // `multisampled` resolved into `into` by the 2D engine (rule resolve.twod, resolve_rule.h), all of it, or
    // [0, width) x [0, height) of it, the render area, where those are given; false: not a sample grid the engine reads
    // at 2:1, nothing recorded
    bool resolveTwod(const Texture &multisampled, const Texture &into, bool exact = false, bool keepSamples = false,
                     uint32_t width = 0, uint32_t height = 0);
    bool downsampleGlassBackdrop(const Texture &src, const Texture &dst, const GlassScaleDecision &decision);
    // `resolved`, a one-sample image of `multisampled`'s format, into each sample of it over the render area by the 2D
    // engine (BlitEncoder::spreadTwod); false: a format the 2D engine takes none of, nothing recorded
    bool spreadSamples(const Texture &resolved, const Texture &multisampled, uint32_t width, uint32_t height);
    // Counter samples behind every encoder ended so far, each on its own engine, in a segment of their own
    void timestamps(const counters::Stamp *stamps, size_t count);

    // CPU lines the GPU reads in this submission (CPU-written cached memory): cleaned to memory before it is submitted.
    // `invalidate`: also dropped from the CPU's caches (memory the GPU writes, so no dirty line lands on it later).
    void clean(const void *cpu, uint64_t bytes, bool invalidate = false)
    {
        scratch_->dirty.add(cpu, bytes, invalidate);
    }

    // Bounded legal draw/dispatch batches, in channel order, without CPU waits between their Execs.
    // false with `partial`: the kernel refused a later Exec after earlier ones were submitted; those completed before it
    // returned, and the next command buffer gets a new channel (the GPU's state after them is not what the device tracks).
    bool commit(uint32_t &seqno);

    // releases: one per signal, the payload releaseEvent put in the pushes for it (0: its job's end signals it)
    void sharedEvents(std::vector<TegraGM20BAbiEventUse> waits, std::vector<TegraGM20BAbiEventUse> signals,
                      std::vector<uint32_t> releases = {})
    {
        sharedWaits_ = std::move(waits);
        sharedSignals_ = std::move(signals);
        sharedReleases_ = std::move(releases);
        sharedReleases_.resize(sharedSignals_.size());
    }

    // A kernel event's signal here, after the work encoded so far: `payload` into its word at `va` (event_release.h)
    void releaseEvent(uint64_t va, uint32_t payload);
    bool partial = false;
    bool admissionBlocked = false;
    // the commit's last job is quiet too (completion_source.h quietEnd); every job before it always is
    bool quietEnd = false;
    // the writer promises its last job keeps (Device::promise), and whether a job of the commit carried them
    std::vector<uint32_t> promises;
    bool promisesKept = false;
    int nativeError = 0;
    // A commit that submitted nothing more: the kernel's answer to the job it refused (0: none), else why none was sent
    int kernelResult = 0;
    const char *notSubmitted = nullptr;
    // Why the last commit submitted nothing more, as its error line and its command buffer's error give it
    void describeRefusal(char *line, size_t size) const;
    // Why a job was refused when it was the resource set: its generation ended and the kernel refused to make it again
    // (SetView::refused). The command buffer fails with it.
    std::string setRefused;
    std::shared_ptr<ResourceReadyCompletion> resourceReadiness(std::function<void()> ready, int &result);
    const Texture *readTexture(const Texture *texture);
    const Texture *writeTexture(const Texture *texture);
    void requirePitch(const Import *source, bool writes);
    // An import required pitch after a texture over it was read through its native image
    bool pitchAfterNativeRead() const;

    bool hasNativeReads() const
    {
        return !pitchImports_.empty() && (!nativeReads_.empty() || !nativeWrites_.empty());
    }

    bool nativeReadsCurrent() const;
    void invalidateNativeReads();
    void releaseNativeReads();

    void noteVolatileShaderInput()
    {
        volatileShaderInput_ = true;
    }

    void noteVolatileTexInput()
    {
        volatileTexInput_ = true;
    }

    void internalCompletion()
    {
        visibility_ = JobVisibility::Internal;
    }
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    void forceWholePrograms(bool force)
    {
        forceWholePrograms_ = force;
    }

    void splitProbe(SplitProbe probe)
    {
        splitProbe_ = probe;
    }

    // HW Test's bench: every draw the split plan would take if large enough is taken, without a plan
    void forceSplit(bool force)
    {
        splitForced_ = force;
    }

    // The split capture's records of this command buffer's draws (split_capture.h), handed over once
    std::vector<SplitCaptureRecord> takeSplitCaptures()
    {
        return std::move(splitCaptures_);
    }

    // The batch records of this command buffer's split draws (split_batch.h), one a prologue launch, until its commit
    const std::vector<SplitBatchRecord> &splitRecords() const
    {
        return splitRecords_;
    }

    // HW Test's bench: each prologue launch's frontier (its address, its bytes), until the next begin()
    std::vector<std::pair<uint64_t, uint32_t>> splitFrontiers() const
    {
        std::vector<std::pair<uint64_t, uint32_t>> out;
        for (const SplitLaunch &l : splits_)
            if (l.batchRecord < splitRecords_.size())
                out.emplace_back(splitRecords_[l.batchRecord].frontier, l.split->rec.frontierBytes);
        return out;
    }

    // hw_test_app's measurement of state segments: every state bound as the inline copy it was before them
    void inlineStates(bool inline_)
    {
        inlineStates_ = inline_;
    }

    const ProbeForms &probeForms() const
    {
        return forms_;
    }

    const ProbeTaken &probeTaken() const
    {
        return taken_;
    }

    // a multisampled attachment's resolve by the 2D engine (probe_ops.h); false: none for its format or grid
    bool probeResolve(const Texture &multisampled, const Texture &into);
#endif
    HeldSegment heldSegment() const
    {
        return heldSegment_;
    }

    void restoreHeldSegment(const HeldSegment &held)
    {
        heldSegment_ = held;
    }

    // Nothing of it is on the GPU any more: the rings get back what it took, the root table's shadow what it was. A carry
    // it resumed is lost (counted in zcull_carries_lost) and ends.
    void abandon();
    // abandon() of a range that is encoded again (its commit's admission waits for a resource): a carry it resumed stays
    // parked for that encode, its slots held for it
    void abandonForRetry();

    // A host import the submission reads or writes (a surface's, a no-copy buffer's), for the kernel's order with other
    // processes' GPU work on it (kernel.h exec)
    void use(const Import *i, bool write)
    {
        if (i)
            scratch_->surfaces.add(i->bo.handle, write);
    }

    // Actual GPU addresses resolve through this connection's binding table in the addressed job ABI.
    void useAddress(uint64_t va, uint64_t bytes, bool write);

    // An MTLHeap an encoder or residency set used (useHeap): named once per command buffer, its jobs name what it holds at their commit
    void useHeap(const HeapMembers &heap, bool write = false)
    {
        for (HeapUse &entry : heaps_)
            if (entry.heap == &heap) {
                entry.write |= write;
                return;
            }
        heaps_.push_back({&heap, write});
    }

    bool useMember(uint64_t va, uint64_t bytes, bool write, bool hostWritten);
    void useStorage(uint64_t va, uint64_t bytes, bool write, bool hostWritten, const ArenaStorage *arena);

    // `noted`: a write the command buffer's later reads must see (bufferWrites_); false where the GPU may write the
    // memory but no program of the draw does
    void use(const Buffer &buffer, bool write, bool noted = true)
    {
        if (__builtin_expect(!write && named_.alreadyRead(&buffer, buffer.va, buffer.length, buffer.import) &&
                                 (!buffer.span.storage || !buffer.span.storage->multiKindGen),
                             1)) {
            SWITCH_METAL_ENCODE_COUNT(Uses);
            return;
        }
        useBufferSlow(buffer, write, noted);
    }

    void use(const Texture &texture, bool write)
    {
        const auto range = texture.storageRange();
        if (__builtin_expect(!write, 1)) {
            if (__builtin_expect(named_.alreadyRead(&texture, texture.va, range.bytes, texture.import) &&
                                     (!range.arena || !range.arena->multiKindGen),
                                 1)) {
                SWITCH_METAL_ENCODE_COUNT(Uses);
                return;
            }
        } else if (__builtin_expect(named_.alreadyWritten(&texture, texture.va, range.bytes, texture.import) &&
                                        !texture.import && !texture.callerPages && !range.hostVisible &&
                                        (!range.arena || !range.arena->multiKindGen),
                                    1)) {
            if (!namingResources_) {
                texture.noteWrite();
                if (__builtin_expect(!scratch_->zcullPlanes.regions().empty(), 0))
                    scratch_->zcullPlanes.wrote(range.va ? range.va : texture.va, range.bytes ? range.bytes : 1);
                if (range.va || texture.va)
                    scratch_->textureWrites.note(range.va ? range.va : texture.va, range.bytes ? range.bytes : 1);
            }
            SWITCH_METAL_ENCODE_COUNT(Uses);
            return;
        }
        useTextureSlow(texture, write);
    }

    // The range encode naming a range's resources ahead of its commands (the whole range at once, or an encoder as an
    // encode ahead enters it): no write in command order, so no depth's stored zcull region goes stale by it. The
    // commands' own uses, a pass's attachments at its begin among them, mark the regions their writes reach.
    void namingResources(bool on)
    {
        namingResources_ = on;
    }

    // The depths' regions its passes stored so far (zcull_planes.h)
    const std::vector<ZcullStored> &zcullRegions() const
    {
        return scratch_->zcullPlanes.regions();
    }

    // At its commit, the regions bit i of `kept` names (zcullRegions()' order) are stored and parked for the range of the
    // Metal command buffer `to` that begins at `from` (nullptr: none); the rest are left unstored
    void carryZcull(const void *to, uint64_t from, uint32_t kept)
    {
        zcullTo_ = to;
        zcullFrom_ = from;
        zcullKept_ = kept;
    }

    // After begin(): the regions parked for the range of `cb` that begins at `from`, where no job was submitted since. The
    // carry stays parked until this job submits or is abandoned, so a retried encode of the range resumes it again.
    void resumeZcull(const void *cb, uint64_t from);

    uint32_t draws = 0, passes = 0, blits = 0, bands = 0;
    uint32_t stamp = 0;               // its GPU time's slot (stamps.h), for Device::gpuNanoseconds once it completed
    uint64_t serial = 0;              // its begin()'s, unique in the device's life
    std::vector<DrawTiming> timings;  // its measured draws, which its commit hands the device (Device::learnCompleted)
    bool loopsLaid = false;           // a predicated loop's copies: the GPU writes the push ring

private:
    friend class Device;
    friend struct DeviceHarness;
    std::vector<TegraGM20BAbiEventUse> sharedWaits_, sharedSignals_;
    std::vector<uint32_t> sharedReleases_;
    friend class RenderEncoder;
    friend class BlitEncoder;
    friend class ComputeEncoder;
    Device *dev_ = nullptr;
    Predication predication_;
    LoopCopies loops_;  // a unit's loops, laid across its compute encoders
    PushBatches segments_;
    BatchWork batchWork_;
    uint64_t batchLimit() const;
    std::unique_ptr<CommandBufferScratch> scratch_;
    uint64_t zcullChannelGen_ = 0;
    uint8_t zcullRegionCommitted_ = 0;
    uint32_t zcullSlotZFormatCommitted_[4] = {~0u, ~0u, ~0u, ~0u};
    std::vector<Texture *> backings_;  // memoryless backings it uses

    struct HeapUse {
        const HeapMembers *heap;
        bool write;
    };

    std::vector<HeapUse> heaps_;                        // useHeap's, each kept alive by the facade's command buffer
    void nameHeaps(std::unique_lock<gm20b::Mutex> &l);  // lock_ held
    uint64_t zcullOwner_ = 0;  // the slots' owner (zcull_slots.h): its begin()'s, or the job whose regions it resumed
    const void *zcullTo_ = nullptr;
    uint64_t zcullFrom_ = 0;
    uint32_t zcullKept_ = 0;
    bool zcullResumed_ = false;  // resumeZcull took the parked carry
    // A slot for the region of the depth at `zetaVa`, `bytes` long; 0: none
    uint64_t zcullSlot(uint64_t zetaVa, uint64_t bytes, int &slot);
    void settleZcull();
    void parkZcull();
    void endResumedCarry(bool retried);
    bool namingResources_ = false;
    std::vector<SetUse> memberUses_;
    uint32_t memberRemovals_ = 0;
    bool memberHostWritten_ = false;

    struct DirtyBuffer {
        const Buffer *buffer;
        uint64_t gen;
    };

    struct DirtyTexture {
        uint64_t id;
        uint64_t gen;
    };

    struct DirtyImport {
        const Import *import;
        uint64_t gen;
        uint32_t seed;
        bool updateSeed;
    };

    struct DirtyHeap {
        const HeapMembers *heap;
        uint64_t gen;
    };

    std::vector<DirtyBuffer> dirtyBuffers_;
    std::vector<DirtyTexture> dirtyTextures_;
    std::vector<DirtyImport> dirtyImports_;
    std::vector<DirtyHeap> dirtyHeaps_;
    bool arenaKindInvalidate_ = false;
    bool pendingKindSwitch_ = false;
    uint32_t kindSwitchGen_ = 0;
    uint32_t encodersOpened_ = 0;
    BlitEncoder *activeBlit_ = nullptr;
    bool inRender_ = false;
    bool passBufferWrites_ = false;
    bool prevBufferWrites_ = false;
    bool passShaderFlushed_ = false;
    bool pendingShaderFlush_ = false;
    bool computeReleased_ = false;
    bool tiledCacheDirty_ = false;
    uint64_t geometryRevision_ = 0;
    uint64_t entryChannelGen_ = 0;
    bool entryNeedsShaderData_ = true;
    bool entryNeedsTexData_ = true;
    uint64_t computeTicInvalidated_ = 0, computeTscInvalidated_ = 0, computeHeaderGen_ = 0;
    uint64_t computeTicBefore_ = 0, computeTscBefore_ = 0, computeHeaderGenBefore_ = 0;
    bool computeHeaderUpdated_ = false;
#if !SWITCH_METAL_DIAGNOSTICS
    BandRate *releaseRate_ = nullptr;
    uint64_t releaseUnits_ = 0;
    uint32_t releaseBands_ = 0;
    uint64_t releaseOtherKnownNs_ = 0;
    bool releaseAmbiguous_ = false;
#endif
    std::map<uint64_t, KindRanges> cbArenaKinds_;
    std::map<uint64_t, uint64_t> cbCrossSeen_;
    bool hasEncodedWork() const;
    void requestKindSwitch();

    bool takeKindSwitch()
    {
        const bool pending = pendingKindSwitch_;
        pendingKindSwitch_ = false;
        return pending;
    }

    void noteArenaKind(const ArenaStorage *arena)
    {
        if (__builtin_expect(!arena || !arena->multiKindGen, 1))
            return;
        noteArenaKindSlow(arena);
    }

    RenderEncoder *finishRenderBegin(RenderEncoder &e, bool hasStoredDontCare, bool hasStoredClear, bool hasNarrowable);

    class UseStampTracker {
    public:
        UseStampTracker()
        {
            clear();
        }

        void clear()
        {
            static std::atomic<uint64_t> next{1};
            epoch_ = next.fetch_add(1, std::memory_order_relaxed);
        }

        bool alreadyRead(const Buffer *buffer, uint64_t va, uint64_t bytes, const void *import) const
        {
            return buffer->useEpoch == epoch_ && (buffer->useAccess & 1u) != 0 && buffer->useVa == va &&
                   buffer->useBytes == bytes && buffer->useImport == import;
        }

        bool alreadyRead(const Texture *texture, uint64_t va, uint64_t bytes, const void *import) const
        {
            const UseStamp &s = texture->useStamp;
            return s.epoch == epoch_ && (s.access & 1u) != 0 && s.va == va && s.bytes == bytes && s.import == import;
        }

        bool alreadyWritten(const Texture *texture, uint64_t va, uint64_t bytes, const void *import) const
        {
            const UseStamp &s = texture->useStamp;
            return s.epoch == epoch_ && (s.access & 2u) != 0 && s.va == va && s.bytes == bytes && s.import == import;
        }

        bool named(const Buffer *buffer, uint64_t va, uint64_t bytes, const void *import, bool write) const
        {
            const uint8_t bit = write ? 2u : 1u;
            if (buffer->useEpoch == epoch_ && buffer->useVa == va && buffer->useBytes == bytes &&
                buffer->useImport == import) {
                if (buffer->useAccess & bit)
                    return true;
                buffer->useAccess |= bit;
                return false;
            }
            buffer->useEpoch = epoch_;
            buffer->useVa = va;
            buffer->useBytes = bytes;
            buffer->useImport = import;
            buffer->useAccess = bit;
            return false;
        }

        bool named(const Texture *texture, uint64_t va, uint64_t bytes, const void *import, bool write) const
        {
            const uint8_t bit = write ? 2u : 1u;
            const UseStamp &s = texture->useStamp;
            if (s.epoch == epoch_ && s.va == va && s.bytes == bytes && s.import == import) {
                if (s.access & bit)
                    return true;
                s.access |= bit;
                return false;
            }
            s.epoch = epoch_;
            s.va = va;
            s.bytes = bytes;
            s.import = import;
            s.access = bit;
            return false;
        }

    private:
        uint64_t epoch_ = 0;
    };

    void useBufferSlow(const Buffer &buffer, bool write, bool noted);
    void useTextureSlow(const Texture &texture, bool write);
    void noteArenaKindSlow(const ArenaStorage *arena);
    UseStampTracker named_;
    JobVisibility visibility_ = JobVisibility::Legacy;
    bool externalWrites_ = false;
    bool volatileWrites_ = false;
    bool volatileShaderInput_ = false;
    bool volatileTexInput_ = false;
    uint8_t zcullRegion_ = 0;  // 0: unknown, 1: off (0x3f), 2: active (0)
    // the Shared spans its front fills (Device::scrubInto); its closing job, the one that ends Volatile or External,
    // is the one they wait for
    std::vector<Scrub> scrubs_;
    EventPublication publication_;
    BarrierEngine lastEngine_ = BarrierEngine::None;  // the engine of the work encoded last (barrier_forms.h)

    // the forms a probe forced (probe_forms.h), else the rules'
    BarrierForms barrierForms() const
    {
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
        return forms_;
#else
        return {};
#endif
    }
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    bool forceWholePrograms_ = false, inlineStates_ = false;
    SplitProbe splitProbe_ = SplitProbe::Twin;
    bool splitForced_ = false;
    bool splitCapturing_ = false;  // the device's capture was armed at begin(): its draws may take a record
    std::vector<SplitCaptureRecord> splitCaptures_;

#if SWITCH_METAL_DIAGNOSTICS
    // the encode's per-draw and per-bind counts, kept plainly and added to the device's at the next begin(): an atomic
    // add per draw for each was a measurable share of a debug build's draw
    struct DrawCounts {
        uint64_t uploadBytes = 0, pushBytes = 0, segmentBinds = 0, segmentWords = 0, segmentSkips = 0,
                 segmentCopies = 0, blendKillBinds = 0, interlockDraws = 0, interlocked = 0, interlockedBlends = 0,
                 twinRule = 0, rasterOrderedDraws = 0, amplifiedDraws = 0, guestHoleWrites = 0, fetchBarriers = 0,
                 fetchBarriersElided = 0, storageBarriers = 0, fetchBarriersAnyColor = 0, fetchBarriersInterlocked = 0,
                 pricedStatic = 0, pricedLearned = 0, unpricedLarge = 0, clears = 0, clearsElided = 0,
                 clearsNarrowed = 0, clearPixelsLeft = 0, fusedPasses = 0, mixedCovering = 0, mixedStageOff = 0,
                 xrPairBinds = 0, zcullInvalidations = 0, nvnBoundsOpened = 0, bandedDraws = 0, bands = 0;
        uint64_t splitTwins = 0, splitWhole[size_t(SplitWhole::Count)] = {};
    } counts_;

    void foldCounts();
#endif
    ProbeForms forms_;
    ProbeTaken taken_;
    // passes it opened with PIXEL_SHADER_BARRIER, added to Stats::passPixelOpenings at its commit (an abandoned encode
    // ahead counts none)
    uint64_t pixelOpenings_ = 0;

    // its passes with a zcull region, those that loaded one, and those whose region an earlier job stored, likewise
    struct ZcullCounts {
        uint64_t passes = 0, loads = 0, carried = 0;
    } zcullCounts_;
#endif
#if SWITCH_METAL_DIAGNOSTICS
    TimedBuffer *drawTimes_ = nullptr;  // its slot in a frame-weights capture (draw_capture.h); null: none
#endif
    std::map<const Texture *, const Texture *> nativeReads_;
    std::map<const Texture *, const Texture *> nativeWrites_;
    std::vector<NativeSurface *> nativeSurfaces_;
    std::vector<const Import *> pitchImports_;
    GeometryBudget geometryBudget_;
    uint64_t pushStart_ = 0, uploadStart_ = 0;
    uint32_t rootPush_[32] = {};
    uint32_t tiledCacheSize_ = kTiledCacheDefaultSize;
    uint32_t restart_ = 0;           // SET_DA_PRIMITIVE_RESTART_INDEX as the GPU will hold it
    uint32_t rtLayer_ = ~0u;         // and SET_RT_LAYER (~0: not known)
    uint32_t alphaHeld_ = ~0u;       // and SET_ANTI_ALIAS_ALPHA_CONTROL (~0: not known)
    uint32_t sampleMaskHeld_ = ~0u;  // and SET_SAMPLE_MASK_X0_Y0..X1_Y1 (~0: not known)
    bool clampRangeHeld_ = false;
    bool dsDefaultOff_ = false;
    uint32_t clampRange_[2] = {};
    DepthStencilRegs ds_;  // and its depth/stencil registers
    RasterHeld rasterHeld_;
    const Pipeline *extrasLive_ = nullptr;  // and the state whose extras it holds (Pipeline::restore)
    HeldSegment heldSegment_;               // and the state segment its registers hold
    uint32_t segmentBinds_ = 0;             // its own (segmentBindBudget)
    bool drawn_ = false;  // a draw was encoded (NVK resets the restart index at a command buffer's first)
    // the prologue's INVALIDATE_SHADER_CACHES_NO_WFI data word, which commit gives the INSTRUCTION bit when programs were placed
    // in the heap since the last submission that invalidated the instruction cache
    uint32_t *shaderInvalidate_ = nullptr;
    uint32_t *samplerInvalidate_ = nullptr;
    uint32_t *headerInvalidate_ = nullptr;
    uint32_t *texDataInvalidate_ = nullptr;
    uint32_t prologueDwords_ = 0;
    // the split draws' prologues (RenderEncoder::launchSplit), launched in one compute segment after the submission prologue
    std::vector<SplitLaunch> splits_;
    std::vector<SplitBatchRecord> splitRecords_;
    void segment(uint32_t *from, uint32_t *to);
    // An encoder's words from `start` as segments of the unit's open loops (loop_copies.h), or plain ones
    LoopStream loopStream(Push &p, uint32_t *&start);
    void launchPrologues();
};

static_assert(sizeof(CommandBuffer) <= 4096, "CommandBuffer working set must fit within 4 KiB");

}  // namespace gm20b
