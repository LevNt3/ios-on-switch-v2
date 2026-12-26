// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#include "object_pool.h"
#include "parallel.h"
#include "compute.h"
#include "scheduled_wait.h"
#import "TegraGM20BMetalPipeline.h"
#import "TegraGM20BMetalCounters.h"
#include "counter_kernel.h"

// ---- the device's submission machinery ----

void gm20bChanged(SwitchMetalCommandBuffer *cb)
{
    cb->_changes.changed();
}

void gm20bSetCompileWaits(SwitchMetalCommandBuffer *cb, std::vector<std::function<bool()>> waits)
{
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        cb->_compileWaits = std::move(waits);
    }
    cb->_compileWaitGen.fetch_add(1, std::memory_order_acq_rel);
    cb->_submitOwner.clearIf(gRM->submitThread.load(std::memory_order_relaxed));
    gm20bChanged(cb);
}

void gm20bClearCompileWaits(SwitchMetalCommandBuffer *cb)
{
    std::vector<std::function<bool()>> cleared;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        cleared.swap(cb->_compileWaits);
    }
}

void gm20bNoteCompileWaitReady(SwitchMetalCommandBuffer *cb)
{
    cb->_compileWaitGen.fetch_add(1, std::memory_order_acq_rel);
    gm20bChanged(cb);
}

static std::vector<std::function<bool()>> copyCompileWaits(SwitchMetalCommandBuffer *cb)
{
    std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
    return cb->_compileWaits;
}

std::vector<MTLCommandBufferHandler>
gm20bTakeHandlers(SwitchMetalCommandBuffer *cb, std::vector<MTLCommandBufferHandler> &list, std::atomic<bool> &added)
{
    if (!added.load(std::memory_order_acquire))
        return {};
    std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
    std::vector<MTLCommandBufferHandler> taken;
    taken.swap(list);
    return taken;
}

// Decided where its scheduled handlers are sent, not where they run: one the GPU fails after its submission still
// presents (the kernel ends that present), one that failed before presents nothing (TegraGM20BMetalFinish.mm withholdPresents)
static bool presents(id<MTLCommandBuffer> cb)
{
    return ((SwitchMetalCommandBuffer *)cb)->_presents;
}

template <typename Done> static void waitFor(SwitchMetalCommandBuffer *cb, Done &&done)
{
    uint32_t triedCompileGen = 0;
    uint32_t failedOwner = 0;
    for (;;) {
        if (done())
            return;
        const uint32_t gen = cb->_compileWaitGen.load(std::memory_order_acquire);
        if (gen != 0 && gen != triedCompileGen) {
            bool retry = false;
            for (const auto &wait : copyCompileWaits(cb)) {
                if (done())
                    return;
                if (wait && wait()) {
                    retry = true;
                    break;
                }
            }
            if (!retry)
                triedCompileGen = gen;
            continue;
        }
        const uint32_t owner = cb->_submitOwner.owner();
        const uint32_t self = gm20b::OwnedWord::currentOwner();
        if (owner && owner != failedOwner && owner != self) {
            if (cb->_submitOwner.waitOnce(done))
                continue;
            if (cb->_submitOwner.owner() == owner)
                failedOwner = owner;
            continue;
        }
        cb->_changes.waitOnce([&] {
            const uint32_t curOwner = cb->_submitOwner.owner();
            const bool usableOwner = curOwner && curOwner != failedOwner && curOwner != self;
            return done() || usableOwner || cb->_compileWaitGen.load(std::memory_order_acquire) != triedCompileGen;
        });
    }
}

// On the thread that let go of the last reference, which may not be the one that completed it. The completion's last
// write is its turn's mark (completeBuffer: its recording given back before), and its reference went after it; read
// with acquire before anything here, so this dealloc and whoever takes the block from the pool next come after that
// write through the command buffer's own atomic, not only through libobjc's reference count
static void commandBufferDropped(void *object)
{
    SwitchMetalCommandBuffer *__unsafe_unretained b = (__bridge SwitchMetalCommandBuffer *)object;
    const bool completed = b->_turn.ran();
    if (SwitchMetalEncoder *__unsafe_unretained e = (SwitchMetalEncoder *)b->_active)
        e->_cb = nil;
    b->_active = nil;
    b->_recycledRenderEncoder = nil;
    b->_recycledComputeEncoder = nil;
    if (b->_uncommittedCounted.exchange(false, std::memory_order_acq_rel))
        gRM->uncommittedCBs.fetch_sub(1, std::memory_order_acq_rel);
    if (b->_queuedCounted.exchange(false, std::memory_order_acq_rel) && b->_queue)
        b->_queue->_queuedOnSubmit.fetch_sub(1, std::memory_order_release);
    if (!completed) {
        b->_submitOwners.clear();
        b->_deferredPresents.clear();
        b->_scheduledPresents.clear();
        b->_hasDeferredPresents.store(false, std::memory_order_relaxed);
        b->_hasScheduledPresents.store(false, std::memory_order_relaxed);
        b->_residencySets = nil;
        b->_residencySnapshots.clear();
        gm20bRecordingDone(b);
    }
}

// Command-buffer objects use the same instance pool as encoders (object_pool.h). Dealloc returns an unsubmitted
// recording before pooling its object. Sub-encoders (SwitchMetalSubRecorder) use NSObject allocation and return their recordings
// there too.
void gm20bPoolCommandBuffers()
{
    if (!gm20bPoolInstances([SwitchMetalCommandBuffer class], commandBufferDropped))
        os_log_error(gm20bLog(), "SwitchMetal: command buffers are not pooled");
}

@implementation SwitchMetalCommandBuffer

- (void)retain:(__unsafe_unretained id)object
{
    if (!object)
        return;
    uint32_t slot = 0;
    if (__unsafe_unretained SwitchMetalObject *stamped = gm20bAsStampedObject(object)) {
        slot = gm20bEnsureStampSlot(stamped);
        if (!_ownerEpoch)
            _ownerEpoch = 1;
        if (slot >= _ownerStamps.size())
            _ownerStamps.resize(size_t(slot) + 64u, 0u);
        if (_ownerStamps[slot] == _ownerEpoch)
            return;
        _ownerStamps[slot] = _ownerEpoch;
    } else if (!_ownerKeys.insert((__bridge void *)object, true).second) {
        return;
    }
    _owners.push_back(object);
    SwitchMetalResourceFacts facts;
    if (__unsafe_unretained SwitchMetalTexture *texture = gm20bAsTexture(object)) {
        facts.kind = SwitchMetalResourceKind::Texture;
        facts.roles = uint8_t(texture->_raw.converted() ? SwitchMetalResourceFacts::Converted : 0);
        __unsafe_unretained SwitchMetalTexture *root = texture->_levelsOwner ?: texture;
        facts.surfaceWrites = root->_surfaceWrites;
        facts.cpuBuffer = (__bridge void *)root->_buffer;
        if (root->_surface || root->_raw.import || root->_raw.luma || root->_raw.texelRows ||
            (root->_buffer && root->_buffer->_raw.import))
            _hasImportedResource = true;
    } else if (__unsafe_unretained SwitchMetalBuffer *buffer = gm20bAsBuffer(object)) {
        facts.kind = SwitchMetalResourceKind::Buffer;
        facts.cpuBuffer = (__bridge void *)object;
        if (buffer->_raw.import)
            _hasImportedResource = true;
    } else if (gm20bAsSampler(object))
        facts.kind = SwitchMetalResourceKind::Sampler;
    else if (gm20bAsHeap(object))
        facts.kind = SwitchMetalResourceKind::Heap;
    _plan.registerResource((__bridge void *)object, facts, slot);
}

void gm20bRetainTextureSlow(__unsafe_unretained SwitchMetalCommandBuffer *cb,
                            __unsafe_unretained SwitchMetalTexture *texture)
{
    const uint32_t slot = gm20bEnsureStampSlot(texture);
    if (!cb->_ownerEpoch)
        cb->_ownerEpoch = 1;
    if (slot >= cb->_ownerStamps.size())
        cb->_ownerStamps.resize(size_t(slot) + 64u, 0u);
    if (cb->_ownerStamps[slot] == cb->_ownerEpoch)
        return;
    cb->_ownerStamps[slot] = cb->_ownerEpoch;
    cb->_owners.push_back(texture);
    SwitchMetalResourceFacts facts;
    facts.kind = SwitchMetalResourceKind::Texture;
    facts.roles = uint8_t(texture->_raw.converted() ? SwitchMetalResourceFacts::Converted : 0);
    __unsafe_unretained SwitchMetalTexture *root = texture->_levelsOwner ?: texture;
    facts.surfaceWrites = root->_surfaceWrites;
    facts.cpuBuffer = (__bridge void *)root->_buffer;
    if (root->_surface || root->_raw.import || root->_raw.luma || root->_raw.texelRows ||
        (root->_buffer && root->_buffer->_raw.import))
        cb->_hasImportedResource = true;
    cb->_plan.registerResource((__bridge void *)texture, facts, slot);
}

// A binding's state variant still being made (OpPipeline's obj2): an encode ahead would draw its draws with no state, as
// RenderEncoder::draw drops a draw without one; the commit's submission waits for it (TegraGM20BMetalSchedule.mm variantReadiness)
static bool bindsPendingVariant(const Cmd &binding)
{
    const auto *variant = static_cast<const gm20b::Variant<gm20b::Pipeline> *>(binding.obj2);
    return variant && variant->state() == gm20b::Variant<gm20b::Pipeline>::State::Pending;
}

// The raw state a draw of this raster state runs
static const gm20b::Pipeline *recordedPipeline(const gm20b::RasterState &raster)
{
    if (const gm20b::Pipeline *native = static_cast<const gm20b::Pipeline *>(raster.nativePipeline))
        return native;
    __unsafe_unretained SwitchMetalPipeline *pipeline = gm20bAsPipeline((__bridge id)raster.pipeline);
    return pipeline ? pipeline->_raw : nullptr;
}

template <typename Emit>
static void emitDrawBindingUses(const SwitchMetalCommandPlan &plan, const gm20b::Pipeline *native, bool hasBuffers,
                                Emit &&emit)
{
    const auto slotOf = [](void *ptr) -> uint32_t {
        return ((__bridge SwitchMetalObject *)ptr)->_stampSlot.load(std::memory_order_relaxed);
    };
    if (__builtin_expect(native->useMasksExact, 1)) {
        if (hasBuffers) {
            for (uint32_t st = 0; st < 2; ++st) {
                uint32_t mask = native->useBufRead[st];
                if (!mask)
                    continue;
                const auto &bufs = plan.buffers[st].current();
                const uint32_t wmask = native->useBufWrite[st];
                for (; mask; mask &= mask - 1) {
                    const uint32_t slot = uint32_t(__builtin_ctz(mask));
                    const auto &binding = bufs[slot];
                    if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
                        emit(binding.object,
                             uint8_t(gm20b::ResourceUse::Read | ((wmask >> slot & 1u) ? gm20b::ResourceUse::Write : 0)),
                             slotOf(binding.object));
                }
            }
        }
        for (uint32_t st = 0; st < 2; ++st) {
            if (native->useTexLo[st]) {
                const auto &texTable = plan.textures[st].current();
                uint32_t mask =
                    native->useTexLo[st] & gm20b::SlotMaskWords<gm20b::TextureSnapshots::Mask>::word(texTable.set, 0);
                for (; mask; mask &= mask - 1) {
                    const uint32_t slot = uint32_t(__builtin_ctz(mask));
                    if (void *tex = texTable.objects[slot])
                        emit(tex, uint8_t(gm20b::ResourceUse::Read | gm20b::ResourceUse::Sample), slotOf(tex));
                }
            }
            if (native->useSamp[st]) {
                const auto &sampTable = plan.samplers[st].current();
                uint16_t mask = uint16_t(native->useSamp[st] & sampTable.set);
                for (; mask; mask &= uint16_t(mask - 1)) {
                    const uint32_t slot = uint32_t(__builtin_ctz(mask));
                    if (void *samp = sampTable.objects[slot])
                        emit(samp, gm20b::ResourceUse::Read, slotOf(samp));
                }
            }
        }
        return;
    }
    const auto &record = *native->rec;
    const gm20b::SetEntries &entries = native->entries;
    for (uint32_t i = 0; i < entries.size(); ++i) {
        const auto &entry = entries[i];
        if (entry.kind == gm20b::EntryUbo) {
            if (hasBuffers && entry.stage >= 1 && entry.stage <= 2 && entry.slot < 31) {
                const auto &binding = plan.buffers[entry.stage - 1].current()[entry.slot];
                if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
                    emit(binding.object,
                         uint8_t(gm20b::ResourceUse::Read |
                                 (gm20b::bufferStorage(entry) ? gm20b::ResourceUse::Write : 0)),
                         slotOf(binding.object));
            }
            continue;
        }
        if ((entry.kind == gm20b::EntryTexture || entry.kind == gm20b::EntryTexture3d) &&
            entry.slot < gm20b::kStageTextures) {
            const uint32_t at = gm20b::handleStage(entry);
            if (void *tex = plan.textures[at].current().objects[entry.slot]) {
                const bool written =
                    entry.stage == 2 && entry.slot < gm20b::kWrittenSlots && (native->writtenSlots >> entry.slot & 1);
                emit(tex,
                     uint8_t(gm20b::ResourceUse::Read | gm20b::ResourceUse::Sample |
                             (written ? gm20b::ResourceUse::Write : 0)),
                     slotOf(tex));
            }
        }
        if ((entry.kind == gm20b::EntryTexture || entry.kind == gm20b::EntryTexture3d ||
             entry.kind == gm20b::EntrySamplerOnly) &&
            entry.samplerKind == gm20b::SamplerSlot && entry.sampler < gm20b::kStageSamplers) {
            const uint32_t at = gm20b::handleStage(entry);
            if (void *samp = plan.samplers[at].current().objects[entry.sampler])
                emit(samp, gm20b::ResourceUse::Read, slotOf(samp));
        }
    }
    if (hasBuffers) {
        if (record.vertexSlot < 31 && record.vertexStride) {
            const auto &binding = plan.buffers[0].current()[record.vertexSlot];
            if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
                emit(binding.object, gm20b::ResourceUse::Read, slotOf(binding.object));
        }
        // the buffer slots a stage reaches through its root table, which may be written there too
        for (uint32_t stage = 0; stage < 2; ++stage)
            for (uint32_t slots = record.rootSlots[stage]; slots; slots &= slots - 1) {
                const auto &binding = plan.buffers[stage].current()[__builtin_ctz(slots)];
                if (binding.source == gm20b::BufferBinding::Source::Buffer && binding.object)
                    emit(binding.object,
                         uint8_t(gm20b::ResourceUse::Read |
                                 (native->writesMemory[stage] ? gm20b::ResourceUse::Write : 0)),
                         slotOf(binding.object));
            }
    }
}

static void resolveDrawUses(__unsafe_unretained SwitchMetalCommandBuffer *cb, const gm20b::Pipeline *native,
                            bool captures, bool hasBuffers = true, bool hasResources = true, uint32_t indexSlot = 0)
{
    auto &plan = cb->_plan;
    const uint32_t index = plan.ownDraw(plan.size() - 1).state;
    const auto &state = plan.renderStates.own(index);
    if (state.usesFinal)
        return;
    if (!captures)
        native = recordedPipeline(plan.raster.own(state.raster));
    if (!native || !native->rec)
        return;
    if (plan.inRenderEncoder()) {
        plan.resolveRenderDrawUses(
            index,
            [&](auto add) {
                if (hasResources)
                    emitDrawBindingUses(plan, native, hasBuffers, add);
            },
            indexSlot);
        return;
    }
    plan.resolveRenderUses(index, native, [&](std::vector<gm20b::ResourceUse> &bound) {
        if (!hasResources)
            return;
        emitDrawBindingUses(plan, native, hasBuffers, [&](void *object, uint8_t access, uint32_t slot) {
            bound.push_back({object, access, slot});
        });
    });
}

static void appendPassUses(std::vector<gm20b::ResourceUse> &uses, const SwitchMetalPass &facts)
{
    for (uint8_t mask = facts.colorMask; mask; mask &= uint8_t(mask - 1)) {
        const SwitchMetalPass::Color &a = facts.color[__builtin_ctz(mask)];
        uses.push_back(
            {(__bridge void *)a.texture,
             uint8_t(gm20b::ResourceUse::Write | (a.load == MTLLoadActionLoad ? gm20b::ResourceUse::Read : 0)),
             gm20bStampSlot(a.texture)});
        if (a.resolve)
            uses.push_back({(__bridge void *)a.resolve, gm20b::ResourceUse::Write, gm20bStampSlot(a.resolve)});
    }
    if (facts.depth)
        uses.push_back({(__bridge void *)facts.depth,
                        uint8_t(gm20b::ResourceUse::Write |
                                (facts.depthLoad == MTLLoadActionLoad || facts.stencilLoad == MTLLoadActionLoad
                                     ? gm20b::ResourceUse::Read
                                     : 0)),
                        gm20bStampSlot(facts.depth)});
    if (id stencil = facts.zeta[1].texture; stencil && stencil != facts.depth)
        uses.push_back({(__bridge void *)stencil,
                        uint8_t(gm20b::ResourceUse::Write |
                                (facts.stencilLoad == MTLLoadActionLoad ? gm20b::ResourceUse::Read : 0)),
                        gm20bStampSlot(stencil)});
    if (facts.depthResolve)
        uses.push_back(
            {(__bridge void *)facts.depthResolve, gm20b::ResourceUse::Write, gm20bStampSlot(facts.depthResolve)});
    if (facts.stencilResolve)
        uses.push_back(
            {(__bridge void *)facts.stencilResolve, gm20b::ResourceUse::Write, gm20bStampSlot(facts.stencilResolve)});
}

void gm20bRecordDraw(__unsafe_unretained SwitchMetalCommandBuffer *cb, uint8_t primitive, uint32_t start,
                     uint32_t count, uint32_t instances, uint32_t base, const gm20b::Pipeline *native,
                     bool hasResources, bool hasBuffers)
{
    if (!cb->_encOpen)
        cb->_directIneligible = true;
    const bool captures = cb->_plan.capturesRender();
    const bool resolves = captures && native && native->rec;
    if (!hasResources && resolves) {
        cb->_plan.recordDraw(primitive, start, count, instances, base, true, true);
        return;
    }
    cb->_plan.recordDraw(primitive, start, count, instances, base, resolves, false);
    resolveDrawUses(cb, native, captures, hasBuffers);
}

void gm20bRecordDrawIndexed(__unsafe_unretained SwitchMetalCommandBuffer *cb, uint8_t primitive, uint32_t count,
                            uint8_t indexType, void *indices, uint64_t indexOffset, uint32_t instances,
                            int32_t baseVertex, uint32_t baseInstance, const gm20b::Pipeline *native, bool hasResources,
                            bool hasBuffers, uint32_t indexSlot)
{
    if (!cb->_encOpen)
        cb->_directIneligible = true;
    const bool captures = cb->_plan.capturesRender();
    const bool resolves = captures && native && native->rec;
    cb->_plan.recordDrawIndexed(primitive, count, indexType, indices, indexOffset, instances, baseVertex, baseInstance,
                                resolves);
    resolveDrawUses(cb, native, captures, hasBuffers, hasResources, indexSlot);
}

void gm20bBeginKeptRender(__unsafe_unretained SwitchMetalCommandBuffer *cb, uint32_t passAt)
{
    cb->_predicates.otherWork();
    cb->_plan.recordRenderBegin(nullptr, passAt);
    cb->_recordedPass = passAt;
    const SwitchMetalPass &facts = cb->_passes.own(passAt);
    if (__builtin_expect(facts.colorMask == 1u && !facts.color[0].resolve && !facts.depth && !facts.zeta[1].texture &&
                             !facts.depthResolve && !facts.stencilResolve,
                         1)) {
        const SwitchMetalPass::Color &a = facts.color[0];
        __unsafe_unretained SwitchMetalTexture *tex = (SwitchMetalTexture *)a.texture;
        cb->_plan.stampSingleRenderPassUse(
            cb->_plan.size() - 1, (__bridge void *)a.texture,
            uint8_t(gm20b::ResourceUse::Write | (a.load == MTLLoadActionLoad ? gm20b::ResourceUse::Read : 0)),
            tex->_stampSlot.load(std::memory_order_relaxed));
        return;
    }
    gm20b::ResourceUse uses[20];
    size_t count = 0;
    for (uint8_t mask = facts.colorMask; mask; mask &= uint8_t(mask - 1)) {
        const SwitchMetalPass::Color &a = facts.color[__builtin_ctz(mask)];
        uses[count++] = {
            (__bridge void *)a.texture,
            uint8_t(gm20b::ResourceUse::Write | (a.load == MTLLoadActionLoad ? gm20b::ResourceUse::Read : 0)),
            gm20bStampSlot(a.texture)};
        if (a.resolve)
            uses[count++] = {(__bridge void *)a.resolve, gm20b::ResourceUse::Write, gm20bStampSlot(a.resolve)};
    }
    if (facts.depth)
        uses[count++] = {(__bridge void *)facts.depth,
                         uint8_t(gm20b::ResourceUse::Write |
                                 (facts.depthLoad == MTLLoadActionLoad || facts.stencilLoad == MTLLoadActionLoad
                                      ? gm20b::ResourceUse::Read
                                      : 0)),
                         gm20bStampSlot(facts.depth)};
    if (id stencil = facts.zeta[1].texture; stencil && stencil != facts.depth)
        uses[count++] = {(__bridge void *)stencil,
                         uint8_t(gm20b::ResourceUse::Write |
                                 (facts.stencilLoad == MTLLoadActionLoad ? gm20b::ResourceUse::Read : 0)),
                         gm20bStampSlot(stencil)};
    if (facts.depthResolve)
        uses[count++] = {(__bridge void *)facts.depthResolve, gm20b::ResourceUse::Write,
                         gm20bStampSlot(facts.depthResolve)};
    if (facts.stencilResolve)
        uses[count++] = {(__bridge void *)facts.stencilResolve, gm20b::ResourceUse::Write,
                         gm20bStampSlot(facts.stencilResolve)};
    if (count)
        cb->_plan.stampNewRenderPassUses(cb->_plan.size() - 1, uses, count);
}

void gm20bEndEncoder(__unsafe_unretained SwitchMetalCommandBuffer *cb)
{
    cb->_plan.recordEnd();
    if (cb->_encOpen) {
        if (gm20bAheadReads(cb))
            gm20bPrepareEncoder(cb, cb->_encAt, cb->_plan.size());
        cb->_encOpen = false;
        gm20bPublishEncoder(cb);
    }
}

- (void)record:(const Cmd &)cmd
{
    if (_commandLog) {
        SwitchMetalSubCommand s{cmd, {}};
        if (const size_t words = gm20b::extraWords(cmd))
            s.extra.assign(_extra.ownData() + cmd.x, _extra.ownData() + cmd.x + words);
        _commandLog->push_back(s);
    }
    if (cmd.op == OpPipeline && bindsPendingVariant(cmd)) {
        _directIneligible = true;
        gm20bPipelineStop(self, VetoVariant);
    }
    // A record anywhere in a compute unit can withhold the dispatches recorded before it, in this encoder and in the
    // unit's earlier ones (gm20bComputeUnitWithheld), which the worker may already have encoded: the whole command
    // buffer is encoded at its commit, from the whole tape
    if (cmd.op == OpPredicate)
        gm20bPipelineVeto(self, VetoOps);
    if (!_directIneligible &&
        ((!_encOpen && cmd.op != OpRender) ||
         (cmd.op != OpDraw && cmd.op != OpDrawIndexed && cmd.op != OpRender && cmd.op != OpEnd &&
          cmd.op != OpPipeline && cmd.op != OpScissor && cmd.op != OpViewport && cmd.op != OpCull &&
          cmd.op != OpWinding && cmd.op != OpFillMode && cmd.op != OpBlendColor && cmd.op != OpStencilRef &&
          cmd.op != OpDepthBias && cmd.op != OpDepthClip && cmd.op != OpDepthStencil && cmd.op != OpBuffer &&
          cmd.op != OpBufferOffset && cmd.op != OpBytes && cmd.op != OpTexture && cmd.op != OpSampler &&
          cmd.op != OpAmplification)))
        _directIneligible = true;
    if (cmd.op == OpCompute)
        _predicates.computeEncoder(cmd.a);
    else if (cmd.op == OpRender || cmd.op == OpBlit || cmd.op == OpSignalEvent || cmd.op == OpWaitEvent)
        _predicates.otherWork();
    const bool draws = isPlanDraw(cmd.op), captures = draws && _plan.capturesRender();
    const gm20b::Pipeline *native = captures ? recordedPipeline(_plan.raster.current()) : nullptr;
    if (_plan.record(cmd, _extra.ownData(), _extra.size(),
                     (native && native->rec) || (cmd.op == OpDispatch && cmd.obj2))) {
        std::vector<gm20b::ResourceUse> &uses = _plan.recordUses();
        if (draws) {
            resolveDrawUses(self, native, captures);
        } else if (cmd.op == OpDispatch && cmd.obj2) {
            admitComputeDispatch(self, _plan.size() - 1,
                                 static_cast<const gm20b::ComputeKernelSet<gm20b::ComputeState> *>(cmd.obj2), nullptr);
        } else if (cmd.op == OpRender) {
            _recordedPass = uint32_t(cmd.x);
            appendPassUses(uses, _passes.own(cmd.x));
        } else if (cmd.op == OpVisibility && cmd.obj) {
            uses.push_back({cmd.obj, gm20b::ResourceUse::Write, gm20bStampSlot((__bridge id)cmd.obj)});
        } else if (cmd.op == OpPredicate && cmd.obj) {
            uses.push_back({cmd.obj, gm20b::ResourceUse::Read, gm20bStampSlot((__bridge id)cmd.obj)});
        }
        if (!uses.empty()) {
            if (cmd.op == OpRender)
                _plan.stampRenderPassUses(_plan.size() - 1, uses);
            else
                _plan.addUses(_plan.size() - 1, uses);
        }
        if (cmd.op == OpEnd && _encOpen) {
            if (gm20bAheadReads(self))
                gm20bPrepareEncoder(self, _encAt, _plan.size());
            [self closeEncoder];
            gm20bPublishEncoder(self);
        }
    }
    const size_t consumed = gm20b::extraWords(cmd);
    if (consumed && cmd.x + consumed == _extra.size())
        _extra.resize(cmd.x);
}

- (void)recordBinding:(const Cmd &)cmd
{
    if (_commandLog)
        _commandLog->push_back({cmd, {}});
    _plan.bind(cmd, _extra.ownData());
}

// The encoder recorded last is done: an OpEnd recorded after this publishes nothing
- (void)closeEncoder
{
    _encOpen = false;
}

- (NSMutableDictionary *)userDictionary
{
    std::lock_guard<gm20b::UnfairMutex> l(_lock);
    if (!_userDictionary)
        _userDictionary = [NSMutableDictionary dictionary];
    return _userDictionary;
}

- (uint64_t)globalTraceObjectID
{
    std::lock_guard<gm20b::UnfairMutex> l(_lock);
    if (!_traceId)
        _traceId = nextTraceId();
    return _traceId;
}

// Every allocation is mapped in the one GPU VM and stays resident; what the set's host-visible allocations ask of the
// command buffer's jobs is gm20bNameResidencySets'
- (void)useResidencySet:(id)set
{
    gm20bUseResidencySet(self, set);
}

// (QuartzCore 27, per command buffer: the kernel charges GPU time to the task that submits it, this one)
- (void)setResponsibleTaskIDs:(const uint32_t *)taskIDs count:(uint32_t)count
{
    (void)taskIDs;
    (void)count;
}

- (void)useResidencySets:(const __unsafe_unretained id *)sets count:(NSUInteger)count
{
    for (NSUInteger k = 0; k < count; k++)
        gm20bUseResidencySet(self, sets[k]);
}

- (MTLCommandBufferStatus)status
{
    return _status.load(std::memory_order_acquire);
}

- (NSError *)error
{
    return _error;
}

- (id<MTLCommandQueue>)commandQueue
{
    return (id<MTLCommandQueue>)_queue;
}

- (BOOL)retainedReferences
{
    return YES;
}

- (MTLCommandBufferErrorOption)errorOptions
{
    return MTLCommandBufferErrorOptionNone;
}

- (id<MTLLogContainer>)logs
{
    return nil;
}

- (CFTimeInterval)GPUStartTime
{
    return _gpuStart.load(std::memory_order_acquire);
}

- (CFTimeInterval)GPUEndTime
{
    return _gpuEnd.load(std::memory_order_acquire);
}

- (CFTimeInterval)kernelStartTime
{
    return _kernelStart.load(std::memory_order_acquire);
}

- (CFTimeInterval)kernelEndTime
{
    return _kernelEnd.load(std::memory_order_acquire);
}

// SPI Core Animation calls on every command buffer: content protection does not exist on this device (no protected surfaces,
// no secure display), so the options are kept for the getter and change nothing
- (uint64_t)protectionOptions
{
    return _protection;
}

- (void)setProtectionOptions:(uint64_t)options
{
    _protection = options;
}

- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id __unsafe_unretained *)groups count:(NSUInteger)count
{
    (void)tag;
    (void)groups;
    (void)count;  // no cache hints on this GPU
}

- (void)encodeCacheHintFinalize:(uint64_t)tag
                 resourceGroups:(const id __unsafe_unretained *)groups
                          count:(NSUInteger)count
{
    (void)tag;
    (void)groups;
    (void)count;
}

- (void)pushDebugGroup:(NSString *)s
{
    (void)s;
}

- (void)popDebugGroup
{}

// Before its commit a command buffer's handler lists are its recording thread's alone (Metal takes handlers before the
// commit), published to the submit worker by the commit's hand-off with no lock; one added after the commit takes the lock
// its consumer takes them under
- (void)addScheduledHandler:(MTLCommandBufferHandler)block
{
    if (!block)
        return;
    if (!_committed.load(std::memory_order_relaxed)) {
        _scheduledHandlers.push_back([block copy]);
        _hasScheduledHandlers.store(true, std::memory_order_relaxed);
        return;
    }
    _hasScheduledHandlers.store(true);
    {
        std::lock_guard<gm20b::UnfairMutex> l(_lock);
        // once scheduled() took the handlers, one added is run behind them (was: until they ran, it joined a list no one read
        // again, and a presentDrawable added then never presented)
        if (!_scheduledSent) {
            _scheduledHandlers.push_back([block copy]);
        } else {
            _pendingScheduled.fetch_add(1, std::memory_order_acq_rel);
            _handlersQueued = true;
            MTLCommandBufferHandler copy = [block copy];
            _queue->_handlerExec.enqueue([self, copy] {
                @autoreleasepool {
                    copy((id<MTLCommandBuffer>)self);
                    self->_pendingScheduled.fetch_sub(1, std::memory_order_release);
                }
            });
        }
    }
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block
{
    if (!block)
        return;
    if (!_committed.load(std::memory_order_relaxed)) {
        _completedHandlers.push_back([block copy]);
        _hasCompletedHandlers.store(true, std::memory_order_relaxed);
        return;
    }
    bool now;
    _hasCompletedHandlers.store(true);
    {
        std::lock_guard<gm20b::UnfairMutex> l(_lock);
        now = _completedSent;  // as addScheduledHandler: once finish() took the handlers
        if (!now)
            _completedHandlers.push_back([block copy]);
    }
    if (now)
        block((id<MTLCommandBuffer>)self);
}

static void deferPresent(SwitchMetalCommandBuffer *cb, id<MTLDrawable> drawable, SwitchMetalDeferredPresent::Kind kind,
                         CFTimeInterval value)
{
    if (!drawable)
        return;
    if (!cb->_committed.load(std::memory_order_relaxed)) {
        cb->_presents.store(true, std::memory_order_relaxed);
        cb->_deferredPresents.push_back({drawable, kind, value});
        cb->_hasDeferredPresents.store(true, std::memory_order_relaxed);
        return;
    }
    cb->_hasDeferredPresents.store(true, std::memory_order_seq_cst);
    bool completed = false;
    bool failed = false;
    bool wake = false;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        completed = cb->_completedSent.load(std::memory_order_seq_cst);
        if (!completed) {
            cb->_presents.store(true, std::memory_order_release);
            cb->_deferredPresents.push_back({drawable, kind, value});
            if (!cb->_latePresent) {
                cb->_latePresent = true;
                gRM->completionWaiters.fetch_add(1, std::memory_order_seq_cst);
                wake = true;
            }
        } else {
            failed = cb->_error != nil;
        }
    }
    if (wake)
        gRM->inflight.wake();
    else if (completed && !failed) {
        SwitchMetalDeferredPresent p{drawable, kind, value};
        if (dispatch_queue_t q = cb->_queue->_completionQueue) {
            dispatch_async(q, ^{
                gm20bRunDeferredPresent(p);
            });
        } else {
            cb->_queue->_completionExec.enqueue([p] {
                gm20bRunDeferredPresent(p);
            });
        }
    }
}

static uint64_t drawableSurfaceHandle(id<MTLDrawable> drawable)
{
    if (!drawable || ![drawable respondsToSelector:@selector(texture)])
        return 0;
    SwitchMetalTexture *tex = gm20bAsTexture([(id)drawable texture]);
    if (!tex)
        return 0;
    while (tex->_kind == SwitchMetalTextureView && tex->_parent)
        tex = tex->_parent;
    if (tex->_levelsOwner && tex->_levelsOwner != tex)
        tex = tex->_levelsOwner;
    if (!tex->_surface)
        return 0;
    if (tex->_raw.import && tex->_raw.import->id && tex->_raw.import->bo.handle)
        return tex->_raw.import->bo.handle;
    if (tex->_raw.luma && tex->_raw.luma->import && tex->_raw.luma->import->id && tex->_raw.luma->import->bo.handle)
        return tex->_raw.luma->import->bo.handle;
    return 0;
}

static void presentDrawableWithKind(SwitchMetalCommandBuffer *cb, id<MTLDrawable> drawable,
                                    SwitchMetalDeferredPresent::Kind kind, CFTimeInterval value)
{
    if (!drawable)
        return;
    if (gRM->raw->role() == gm20b::Device::Role::RenderServer) {
        cb->_presents.store(true, std::memory_order_relaxed);
        if (!cb->_committed.load(std::memory_order_relaxed)) {
            cb->_scheduledPresents.push_back({drawable, kind, value});
            cb->_hasScheduledPresents.store(true, std::memory_order_relaxed);
            return;
        }
        [cb addScheduledHandler:^(id<MTLCommandBuffer> c) {
            if (presents(c))
                gm20bRunDeferredPresent({drawable, kind, value});
        }];
        return;
    }
    if (!cb->_committed.load(std::memory_order_relaxed) && drawableSurfaceHandle(drawable) != 0) {
        cb->_presents.store(true, std::memory_order_relaxed);
        cb->_scheduledPresents.push_back({drawable, kind, value});
        cb->_hasScheduledPresents.store(true, std::memory_order_relaxed);
        return;
    }
    deferPresent(cb, drawable, kind, value);
}

- (void)presentDrawable:(id<MTLDrawable>)drawable
{
    presentDrawableWithKind(self, drawable, SwitchMetalDeferredPresent::Kind::Immediate, 0);
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)t
{
    presentDrawableWithKind(self, drawable, SwitchMetalDeferredPresent::Kind::AtTime, t);
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)d
{
    presentDrawableWithKind(self, drawable, SwitchMetalDeferredPresent::Kind::AfterMinimumDuration, d);
}

- (void)enqueue
{
#if SWITCH_METAL_STATS
    gm20bNoteEnqueue(self);
#endif
    enqueueBuffer(self);
}

- (void)commit
{
    if (_committed.exchange(true, std::memory_order_acq_rel))
        return;
    if (_uncommittedCounted.exchange(false, std::memory_order_acq_rel))
        gRM->uncommittedCBs.fetch_sub(1, std::memory_order_acq_rel);
    gm20bClaimCommitSlot(self);
    _kernelStart.store(hostSeconds(), std::memory_order_relaxed);
    _status.store(MTLCommandBufferStatusCommitted, std::memory_order_release);
#if SWITCH_METAL_DIAGNOSTICS
    _committedTicks = mach_absolute_time();
#endif
#if SWITCH_FRAME_TIMELINE
    static thread_local switch_frame::Since since;
    const gm20b::Device::Stats &k = gRM->raw->stats;
    switch_frame::committed(_frame, since,
                            {gSurfaceTextures.load(std::memory_order_relaxed),
                             k.importsMade.load(std::memory_order_relaxed),
                             k.importHits.load(std::memory_order_relaxed)},
                            __builtin_frame_address(0));
#endif
    if (_active)
        [(SwitchMetalEncoder *)_active endEncoding];
    _recycledRenderEncoder = nil;
    _recycledComputeEncoder = nil;
    gm20bSnapshotResidencySets(self);
    [(SwitchMetalDevice *)_device gm20bCommit:self];
#if SWITCH_FRAME_TIMELINE
    _frame.mark(switch_frame::Back);
#endif
}

- (BOOL)commitAndWaitUntilSubmitted
{
    [self commit];
    [self waitUntilScheduled];
    return YES;
}

- (void)waitUntilScheduled
{
    // A failed one returns once finish() withdrew the writes it will never make (TegraGM20BMetalSchedule.mm cancelPromises), so
    // a present its caller makes next of a surface it was to write is refused, never shown with the frame before
    auto returns = [&] {
        return gm20b::scheduledWaitReturns(_scheduledDone.load(std::memory_order_acquire),
                                           _segError.set() && _promised.load(std::memory_order_acquire));
    };
    if (_committed.load(std::memory_order_acquire) && !returns()) {
#if SWITCH_FRAME_TIMELINE
        const switch_frame::WaitScope frameWait(_frame);
#endif
#if SWITCH_METAL_STATS
        const BlockedWait blocked(gRM->stats.scheduledWaits, gRM->stats.scheduledWaitUs);
        const uint64_t from = nowUs();
#endif
        waitFor(self, returns);
#if SWITCH_METAL_STATS
        gm20bNoteScheduledWait(self, from, nowUs());
#endif
    }
#if SWITCH_METAL_STATS
    uint64_t none = 0;
    if (_held.load(std::memory_order_acquire) && !_scheduledDone.load(std::memory_order_acquire) &&
        _heldReturnUs.compare_exchange_strong(none, nowUs(), std::memory_order_acq_rel, std::memory_order_relaxed))
        gRM->stats.heldReturns++;
#endif
}

- (void)waitUntilCompleted
{
    if (!_committed.load(std::memory_order_acquire) || _completedDone.load(std::memory_order_acquire))
        return;
#if SWITCH_METAL_STATS
    const BlockedWait blocked(gRM->stats.completedWaits, gRM->stats.completedWaitUs);
#endif
    // a range of it in flight may have ended quiet: the completion thread waits for the newest one
    gRM->completionWaiters.fetch_add(1, std::memory_order_seq_cst);
    gRM->inflight.wake();
    waitFor(self, [&] {
        return _completedDone.load(std::memory_order_acquire);
    });
    gRM->completionWaiters.fetch_sub(1, std::memory_order_relaxed);
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
- (NSNumber *)switchMetalWholePrograms
{
    std::lock_guard<gm20b::UnfairMutex> lock(_lock);
    if (_committed.load(std::memory_order_relaxed))
        return @NO;
    gm20bPipelineVeto(self, VetoProbes);
    _forceWholePrograms = true;
    return @YES;
}

// hw_test_app's gpu.path.state_segments: this command buffer binds every state as an inline copy (command_buffer.h
// inlineStates)
- (NSNumber *)switchMetalInlineStates
{
    std::lock_guard<gm20b::UnfairMutex> lock(_lock);
    if (_committed.load(std::memory_order_relaxed))
        return @NO;
    gm20bPipelineVeto(self, VetoProbes);
    _inlineStates = true;
    return @YES;
}

// hw_test_app's clock of GPUStartTime/GPUEndTime, final once the command buffer completed: "ns" (its submission's GPU
// stamps) or "host" (the host's window from submission to completion, which stands in where no stamp was read)
- (NSString *)switchGpuClock
{
    if (!_completedSent.load(std::memory_order_acquire))
        return @"pending";
    return _gpuStamped ? @"ns" : @"host";
}

// hw_test_app's attribution, final once the command buffer completed (its completed handlers may ask): "gm20b", or for
// one that completed with an error "error:<predicate>", the predicate its failure named, "error:none" where it named
// none (the failed.* key switchMetalCounters counted it under). With no lock: what it reads is set before the completed
// mark this acquires.
- (NSString *)switchMetalPath
{
    if (!_completedSent.load(std::memory_order_acquire))
        return @"pending";
    if (!_error)
        return @"gm20b";
    return [NSString stringWithFormat:@"error:%s", failedName(SwitchMetalPred(_failedBy))];
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
// Host tests' wait for the submit worker, before its commit: returns once the worker encoded ahead everything it
// published so far up to where it stopped, or gave it back (answering the reasons given back, 0 where none), once it
// was handed the command buffer. A publish too small to hand it over again (TegraGM20BMetalPipeline.mm kHandOff) and a
// recorded veto wake no worker asleep, so the wait wakes it: the semaphore keeps the wake for a worker about to sleep.
- (NSNumber *)switchMetalWaitAhead
{
    const auto done = [&] {
        size_t until = size_t(_published.load(std::memory_order_acquire) >> 32);
        if (const size_t stop = _aheadStop.load(std::memory_order_acquire))
            until = std::min(until, stop);
        if (const size_t halt = _aheadHalt.load(std::memory_order_acquire))
            until = std::min(until, halt);
        return _pipelineDeclined.load(std::memory_order_acquire) || _aheadAt.load(std::memory_order_acquire) >= until;
    };
    gm20bFlushAhead(self);
    gRM->schedule.wake();
    waitFor(self, done);
    return @(_pipelineDeclined.load(std::memory_order_acquire) ? _pipelineGivenBack : 0u);
}
#endif

// hw_test_app's gpu.path.commit_latency, final once it completed: of its raw ranges' encoders, those the worker encoded
// ahead of its commit; the encodes ahead of it the worker gave back and why (given_back), the reasons the recording gave
// (veto, both SwitchMetalPipelineVeto); and, while its stamps' slot still holds them (kStampSlots command buffers on), the time
// from its commit to its submission's start on the GPU (its start stamp's PTIMER on the CPU's clock through the
// kernel's anchors)
- (NSDictionary<NSString *, NSNumber *> *)switchMetalPipelined
{
    if (!_completedSent.load(std::memory_order_acquire))
        return nil;
    NSMutableDictionary *out = [@{
        @"encoders" : @(_pipelineEncoders),
        @"pipelined" : @(_pipelinedEncoders),
        @"abandons" : @(_pipelineAbandons),
        @"veto" : @(_pipelineVeto.load(std::memory_order_relaxed)),
        @"stopped" : @(_aheadStopped.load(std::memory_order_relaxed)),
        @"given_back" : @(_pipelineGivenBack),
    } mutableCopy];
#if SWITCH_METAL_DIAGNOSTICS
    uint64_t units = 0;
    const TegraGM20BAbiClockAnchors anchors = gm20bClockAnchorsNow();
    if (gRM->raw->gpuStartUnits(_firstStamp, units))
        if (const gm20b::counters::Anchor a = gm20b::counters::anchorOf(anchors, units); a.valid) {
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            const double committedNs = double(_committedTicks) * tb.numer / tb.denom;
            out[@"commit_to_gpu_start_us"] = @((double(gm20b::counters::nanoseconds(a, units)) - committedNs) / 1000.0);
        }
#endif
    return out;
}

// facadecost's held-chunk check: the GPU addresses of its setBytes chunks, read while its job is held in flight (they go
// back at its completion)
- (NSArray<NSNumber *> *)switchMetalBytesChunks
{
    NSMutableArray<NSNumber *> *vas = [NSMutableArray array];
    for (const gm20b::Buffer &k : _bytes.chunks)
        [vas addObject:@(k.va)];
    return vas;
}

// job_words.h's: the lengths the recording filled those chunks to before taking the next
- (NSArray<NSNumber *> *)switchMetalBytesChunkLengths
{
    NSMutableArray<NSNumber *> *lengths = [NSMutableArray array];
    for (const gm20b::Buffer &k : _bytes.chunks)
        [lengths addObject:@(k.length)];
    return lengths;
}
#endif

- (id)forwardingTargetForSelector:(SEL)selector
{
    (void)selector;
    return nil;
}

// Every MTLCommandBuffer selector is a method of the command buffer: one that reaches here is no Metal selector, answered zero
// with an error line
- (void)forwardInvocation:(NSInvocation *)inv
{
    SWITCH_REFUSE_DETAIL("gm20b", "call.cbinvocation", uintptr_t(inv.selector),
                         "-[MTLCommandBuffer %s]: no method of this device's command buffer: answered zero",
                         sel_getName(inv.selector));
    answerZero(self, inv);
}

@end

static gm20b::UnfairMutex gBackdropMemoQueuesLock;
static std::vector<__unsafe_unretained SwitchMetalQueue *> gBackdropMemoQueues;

static void backdropMemoQueueAdd(__unsafe_unretained SwitchMetalQueue *q)
{
    std::lock_guard<gm20b::UnfairMutex> lock(gBackdropMemoQueuesLock);
    gBackdropMemoQueues.push_back(q);
}

static void backdropMemoQueueRemove(__unsafe_unretained SwitchMetalQueue *q)
{
    std::lock_guard<gm20b::UnfairMutex> lock(gBackdropMemoQueuesLock);
    auto it = std::find(gBackdropMemoQueues.begin(), gBackdropMemoQueues.end(), q);
    if (it != gBackdropMemoQueues.end())
        gBackdropMemoQueues.erase(it);
}

void gm20bBackdropMemoInvalidateTexture(uint64_t textureId)
{
    if (!textureId)
        return;
    std::lock_guard<gm20b::UnfairMutex> lock(gBackdropMemoQueuesLock);
    for (__unsafe_unretained SwitchMetalQueue *q : gBackdropMemoQueues)
        q->_backdropMemo.invalidateTexture(textureId);
}

void gm20bBackdropMemoInvalidateVa(uint64_t va)
{
    if (!va)
        return;
    std::lock_guard<gm20b::UnfairMutex> lock(gBackdropMemoQueuesLock);
    for (__unsafe_unretained SwitchMetalQueue *q : gBackdropMemoQueues)
        q->_backdropMemo.invalidateVa(va);
}

@implementation SwitchMetalQueue

// nil where its handler thread cannot be made, as Metal's newCommandQueue answers nil where it makes no queue
- (instancetype)init
{
    if ((self = [super init])) {
        int err = 0;
        if (!_handlerExec.start(err, "com.brunostjohn.switch.gm20b.handlers")) {
            os_log_error(gm20bLog(), "SwitchMetal: %{public}s: no command queue made: its handler thread: %{public}s",
                         getprogname(), strerror(err));
            return nil;
        }
        if (!_completionExec.start(err, "com.brunostjohn.switch.gm20b.completed")) {
            _handlerExec.stop();
            os_log_error(gm20bLog(),
                         "SwitchMetal: %{public}s: no command queue made: its completion thread: %{public}s",
                         getprogname(), strerror(err));
            return nil;
        }
        queuePriorityAdd(self);
        backdropMemoQueueAdd(self);
    }
    return self;
}

- (void)dealloc
{
    backdropMemoQueueRemove(self);
    _backdropMemo.invalidateAll();
    for (uint32_t i = 0; i < gm20b::kBackdropMemoSlots; ++i)
        _backdropMemoCopies[i] = nil;
    _handlerExec.stop();
    _completionExec.stop();
    queuePriorityRemove(self);
}

- (id<MTLCommandBuffer>)commandBuffer
{
    SWITCH_API(ApiObject);
    SwitchMetalCommandBuffer *b =
        (__bridge_transfer SwitchMetalCommandBuffer *)gm20bPoolNew(gSwitchMetalCommandBufferClass);
    b->_device = _device;
    b->_queue = self;
    b->_status.store(MTLCommandBufferStatusNotEnqueued, std::memory_order_relaxed);
    b->_uncommittedCounted.store(true, std::memory_order_release);
    gRM->uncommittedCBs.fetch_add(1, std::memory_order_relaxed);
    gm20bTakeRecording(b);
#if SWITCH_FRAME_TIMELINE
    switch_frame::made(b->_frame);
#endif
    return (id<MTLCommandBuffer>)b;
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences
{
    return [self commandBuffer];  // retained anyway: lifetimes hang on it (gpu.h)
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d
{
    (void)d;
    return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary
{}

// Every command buffer of the queue uses these sets (gm20bSnapshotResidencySets, gm20bNameResidencySets)
- (void)addResidencySet:(id)set
{
    gm20bQueueAddResidencySet(self, set);
}

- (void)addResidencySets:(const __unsafe_unretained id *)sets count:(NSUInteger)count
{
    for (NSUInteger k = 0; k < count; k++)
        gm20bQueueAddResidencySet(self, sets[k]);
}

- (void)removeResidencySet:(id)set
{
    gm20bQueueRemoveResidencySet(self, set);
}

- (void)removeResidencySets:(const __unsafe_unretained id *)sets count:(NSUInteger)count
{
    for (NSUInteger k = 0; k < count; k++)
        gm20bQueueRemoveResidencySet(self, sets[k]);
}

- (void)setCompletionQueue:(dispatch_queue_t)queue
{
    _completionQueue = queue;
}

- (dispatch_queue_t)completionQueue
{
    return _completionQueue;
}

@end
