// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#import "TegraGM20BMetalFresh.h"
#include "compute.h"
#include "compute_lookup.h"
#include "scheduled_wait.h"
#include "texel_rows.h"
#include "TegraGM20BJobABI.h"
#import "TegraGM20BMetalPipeline.h"
#if SWITCH_METAL_PROF
#include "encode_mallocs.h"
#include <optional>
#endif

extern void gm20bNoteRetirementWriters(const gm20b::RetirementWrites &writes, uint32_t seqno, uint64_t generation);

void wakeSubmit(void *queue, uint32_t dependencies)
{
    gRM->schedule.push({SwitchMetalScheduleChange::Wake, nil, queue, dependencies});
}

// Its place in its queue's order is where the worker takes its enqueue, or its commit where that hands over first: one
// thread's in its call order, and another's after it where the app ordered the calls (the hand-off keeps each push behind
// those that happened before it).
void enqueueBuffer(SwitchMetalCommandBuffer *cb)
{
    uint8_t none = 0;
    if (!cb->_enqueueState.compare_exchange_strong(none, 2, std::memory_order_acq_rel))
        return;
    cb->_queuedCounted.store(true, std::memory_order_release);
    cb->_queue->_queuedOnSubmit.fetch_add(1, std::memory_order_acq_rel);
    cb->_before = (__bridge_transfer SwitchMetalCommandBuffer *)cb->_queue->_last.exchange((__bridge_retained void *)cb,
                                                                                           std::memory_order_acq_rel);
    MTLCommandBufferStatus status = MTLCommandBufferStatusNotEnqueued;
    cb->_status.compare_exchange_strong(status, MTLCommandBufferStatusEnqueued, std::memory_order_acq_rel,
                                        std::memory_order_relaxed);
    gRM->schedule.push({SwitchMetalScheduleChange::Enqueue, cb}, false);  // nothing to submit until its commit
}

bool gm20bClaimCommitSlot(SwitchMetalCommandBuffer *cb)
{
    uint8_t none = 0;
    if (cb->_enqueueState.compare_exchange_strong(none, 1, std::memory_order_acq_rel)) {
        cb->_before = (__bridge_transfer SwitchMetalCommandBuffer *)cb->_queue->_last.exchange(
            (__bridge_retained void *)cb, std::memory_order_acq_rel);
        return false;
    }
    return none == 2;
}

static void appendImportHandle(const gm20b::Import *import, std::vector<uint64_t> &handles)
{
    if (import && import->id && import->bo.handle &&
        std::find(handles.begin(), handles.end(), import->bo.handle) == handles.end())
        handles.push_back(import->bo.handle);
}

static void appendSurfaceHandles(void *object, const SwitchMetalResourceFacts *facts, std::vector<uint64_t> &handles)
{
    const bool isBuffer =
        facts ? facts->kind == SwitchMetalResourceKind::Buffer : gm20bAsBuffer((__bridge id)object) != nil;
    if (isBuffer) {
        __unsafe_unretained SwitchMetalBuffer *buffer = (__bridge SwitchMetalBuffer *)object;
        appendImportHandle(buffer->_raw.import, handles);
        return;
    }
    const bool isTexture =
        facts ? facts->kind == SwitchMetalResourceKind::Texture : gm20bAsTexture((__bridge id)object) != nil;
    if (!isTexture)
        return;
    __unsafe_unretained SwitchMetalTexture *texture = (__bridge SwitchMetalTexture *)object;
    while (texture->_kind == SwitchMetalTextureView && texture->_parent)
        texture = texture->_parent;
    if (texture->_buffer)
        appendImportHandle(texture->_buffer->_raw.import, handles);
    if (texture->_raw.texelRows)
        appendImportHandle(texture->_raw.texelRows->import, handles);
    for (const gm20b::Texture *plane : {&texture->_raw, texture->_raw.luma, texture->_raw.chroma})
        if (plane)
            appendImportHandle(plane->import, handles);
}

static void appendResidencySurfaceHandles(SwitchMetalCommandBuffer *cb, std::vector<uint64_t> &handles)
{
    for (const auto &snapshot : cb->_residencySnapshots)
        for (const SwitchMetalResidencyEntry &entry : snapshot->hostVisible) {
            if (entry.kind == SwitchMetalResidencyEntry::Kind::Buffer) {
                SwitchMetalBuffer *buffer = (SwitchMetalBuffer *)entry.allocation;
                appendImportHandle(buffer->_raw.import, handles);
            } else if (entry.kind == SwitchMetalResidencyEntry::Kind::Texture && entry.write) {
                SwitchMetalTexture *texture = (SwitchMetalTexture *)entry.allocation;
                if (texture->_idNamed.load(std::memory_order_acquire) ||
                    texture->_viewIdNamed.load(std::memory_order_acquire))
                    appendSurfaceHandles((__bridge void *)texture, nullptr, handles);
            }
        }
}

// The imports of the IOSurfaces it writes. Only while the submit thread cannot take it: under the schedule lock, or on
// the submit thread.
static std::vector<uint64_t> writtenSurfaces(SwitchMetalCommandBuffer *cb)
{
    if (cb->_segs.empty() && !cb->_plan.empty())
        cb->_plan.prepareRange(0, cb->_plan.size());
    else
        for (const SwitchMetalSegment &range : cb->_segs)
            cb->_plan.prepareRange(range.from, range.to);
    std::vector<uint64_t> handles;
    cb->_plan.forEachWritten(0, cb->_plan.size(), [&](void *object) {
        appendSurfaceHandles(object, cb->_plan.factsOf(object, gm20bStampSlot((__bridge id)object)), handles);
    });
    if (!cb->_residencySnapshots.empty())
        appendResidencySurfaceHandles(cb, handles);
    return handles;
}

// Before its waitUntilScheduled may return held (scheduled_wait.h): its writes of IOSurfaces are promised, so a
// present or another process's job that uses one waits for its job on the GPU, as for a scheduled command buffer on
// Apple's GPU. Its last raw range's last job keeps the promises; one made once that range had gone is given back.
static void promiseWrites(SwitchMetalCommandBuffer *cb, const std::vector<uint64_t> &handles)
{
    if (handles.empty())
        return;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        if (cb->_promised.load(std::memory_order_relaxed) || cb->_promisesTaken)
            return;
        cb->_promised.store(true, std::memory_order_release);
    }
    std::vector<uint32_t> made;
    for (size_t at = 0; at < handles.size() && made.size() < TegraGM20BMaxJobPromises; at += TegraGM20BMaxPromiseUses) {
        const std::vector<uint64_t> part(handles.begin() + ptrdiff_t(at),
                                         handles.begin() +
                                             ptrdiff_t(std::min(handles.size(), at + TegraGM20BMaxPromiseUses)));
        uint32_t id = 0;
        if (gRM->raw->promise(part, id))
            made.push_back(id);
        else
            once(
                @"the kernel took no writer promise for surfaces of a command buffer held on a shared event: a present "
                @"may show them before it is submitted");
    }
    bool late;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        late = cb->_promisesTaken;
        if (!late)
            cb->_promises = made;
    }
    if (late)
        for (uint32_t id : made)
            gRM->raw->cancelPromise(id);
}

// finish(): what its last raw range did not carry to the kernel, after all its work completed. One that failed before its
// last range was submitted never makes the IOSurface writes it was to make, and is settled where its failure is decided,
// before its queue goes on to a command buffer that may write the same surfaces: its promises are withdrawn, or with
// none its writes themselves, so a present of one of those surfaces is refused instead of showing the frame before.
// _promised marks it settled: a promise already holds presents off, and unpromised writes set it once withdrawn.
void cancelPromises(SwitchMetalCommandBuffer *cb)
{
    const bool hasError = cb->_segError.set();
    const bool unsubmittedError = hasError && !cb->_submittedAll.load(std::memory_order_acquire);
    if (!unsubmittedError && !cb->_promised.load(std::memory_order_acquire))
        return;
    std::vector<uint32_t> left;
    bool promised;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        promised = cb->_promised.load(std::memory_order_relaxed);
        cb->_promisesTaken = true;
        left.swap(cb->_promises);
    }
    int refusal = KERN_SUCCESS;
    for (uint32_t id : left)
        if (const int kr = gRM->raw->cancelPromise(id, hasError))
            refusal = kr;
    if (unsubmittedError && !promised) {
        const std::vector<uint64_t> written = writtenSurfaces(cb);
        const int kr = written.empty() ? KERN_SUCCESS : gRM->raw->withdrawWrites(written);
        if (kr != KERN_SUCCESS)
            refusal = kr;
        cb->_promised.store(true, std::memory_order_release);
    }
    if (hasError && refusal != KERN_SUCCESS)
        os_log_error(
            gm20bLog(),
            "SwitchMetal: the kernel refused to withdraw the IOSurface writes of a failed command buffer (0x%x): a "
            "present of one may show the frame before",
            unsigned(refusal));
}

// Method 34 Arm: the kernel holds the bound on its unkept writer promises too, since Metal's bound is its kernel's and
// fires whatever this process is doing, suspended or stopped; a reader of the surfaces then goes on at `due` without
// waiting for this worker to run. `fails`: the command buffer fails at `due` (an untimed wait's own bound), so the
// kernel refuses a later keep. On the worker: it arms before it keeps, on one thread.
static void armBound(SwitchMetalCommandBuffer *cb, gm20b::EventDeadline::Time due, bool fails = false)
{
    uint32_t mask = 0;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        for (uint32_t id : cb->_promises)
            mask |= 1u << id;
    }
    if (!mask || due == gm20b::EventDeadline::Time{})
        return;
    const int64_t left =
        std::chrono::duration_cast<std::chrono::nanoseconds>(due - gm20b::EventDeadline::now()).count();
    if (const int kr = gRM->raw->armPromises(mask, uint64_t(std::max<int64_t>(left, 0)), fails))
        once([NSString
            stringWithFormat:@"the kernel took no bound for the writer promises of a command buffer held on a "
                             @"shared event (0x%x): a reader of its surfaces waits for this process to run",
                             kr]);
}

// The head held at a wait on a shared event: its own bound (`fails`: an untimed wait's, where it fails), and one a bound
// later for every command buffer held behind it, which this worker runs once the head fails or goes on (on Apple's GPU
// a held buffer behind another fails 5 s after it)
static gm20b::EventDeadline::Time holdBound(SwitchMetalCommandBuffer *cb, bool &fails)
{
    const Cmd c = cb->_plan.legacy(cb->_segs[cb->_segNext].from);
    const gm20b::EventDeadline wait(cb->_eventStart, uint32_t(c.a));
    fails = !c.a;
    cb->_queue->_heldBound = wait.holderBound() + gm20b::EventDeadline::kHeldBound;
    return wait.holderBound();
}

static bool renderPassReachesGpu(const SwitchMetalPass &pass)
{
    for (const SwitchMetalPass::Color &a : pass.color)
        if (a.texture && (a.load == MTLLoadActionClear || a.store != MTLStoreActionDontCare || a.resolve))
            return true;
    for (const SwitchMetalPass::Zeta &z : pass.zeta)
        if (z.texture && (z.load == MTLLoadActionClear || z.store != MTLStoreActionDontCare || z.resolve))
            return true;
    return pass.depthResolve != nil || pass.stencilResolve != nil;
}

static bool canFastPathEmpty(SwitchMetalCommandBuffer *cb)
{
    if (cb->_enqueueState.load(std::memory_order_acquire) == 2 || cb->_segError.set() || cb->_handedOnce ||
        cb->_predicates.recorded() || !cb->_counterMarks.empty())
        return false;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (!cb->_probeOps.empty())
        return false;
#endif
    const SwitchMetalCommandPlan &plan = cb->_plan;
    if (plan.recordingError() != SwitchMetalPlanError::None)
        return false;
    for (size_t at = 0; at < plan.size();) {
        const Op beginOp = plan.operation(at).op;
        if (!SwitchMetalCommandPlan::isEncoderBegin(beginOp))
            return false;
        const size_t end = plan.encoderEnd(at);
        if (end < at + 2 || end > plan.size() || plan.operation(end - 1).op != OpEnd)
            return false;
        if (beginOp == OpRender && renderPassReachesGpu(cb->_passes[plan.legacy(at).x]))
            return false;
        for (size_t i = at + 1; i + 1 < end; ++i) {
            const Op op = plan.operation(i).op;
            const bool noOp = op == OpUpdateFence || op == OpWaitFence || (beginOp == OpRender && op == OpBarrier) ||
                              (beginOp == OpCompute && op == OpKernelBarrier);
            if (!noOp)
                return false;
        }
        at = end;
    }
    return true;
}

static thread_local uint32_t tSubmitGuardDepth = 0;

static void acquireSubmitDeviceOwner(GM20BState &r)
{
    for (;;) {
        uint32_t cur = r.deviceOwner.load(std::memory_order_acquire);
        if (cur == 1u)
            return;
        if (cur == 0u &&
            r.deviceOwner.compare_exchange_strong(cur, 1u, std::memory_order_acq_rel, std::memory_order_acquire))
            return;
        r.deviceOwnerChanges.waitOnce([&] {
            return r.deviceOwner.load(std::memory_order_acquire) != 2u;
        });
    }
}

static void releaseSubmitDeviceOwner(GM20BState &r)
{
    if (gm20bPipelineOpen())
        return;
    uint32_t expected = 1u;
    if (r.deviceOwner.compare_exchange_strong(expected, 0u, std::memory_order_acq_rel, std::memory_order_relaxed))
        r.deviceOwnerChanges.changed();
}

struct SubmitDeviceGuard {
    GM20BState &r;

    explicit SubmitDeviceGuard(GM20BState &state) : r(state)
    {
        if (tSubmitGuardDepth++ == 0)
            acquireSubmitDeviceOwner(r);
    }

    ~SubmitDeviceGuard()
    {
        if (--tSubmitGuardDepth == 0)
            releaseSubmitDeviceOwner(r);
    }
};

static bool tryAcquireDirectDeviceOwner(GM20BState &r)
{
    uint32_t idle = 0u;
    return r.deviceOwner.compare_exchange_strong(idle, 2u, std::memory_order_acq_rel, std::memory_order_acquire);
}

static void releaseDirectDeviceOwner(GM20BState &r)
{
    r.deviceOwner.store(0u, std::memory_order_release);
    r.deviceOwnerChanges.changed();
}

static void releaseDirectActive(GM20BState &r, SwitchMetalQueue *queue)
{
    queue->_directActive.store(false, std::memory_order_seq_cst);
    if (queue->_queuedOnSubmit.load(std::memory_order_seq_cst) != 0 && r.progress.progressed())
        wakeSubmit((__bridge void *)queue, SwitchMetalRawProgress);
}

static bool tryCommitDirect(SwitchMetalCommandBuffer *cb)
{
    GM20BState &r = *gRM;
    if (cb->_directIneligible || cb->_handedOnce || cb->_segError.set() || cb->_predicates.recorded() ||
        !cb->_counterMarks.empty() || !cb->_eventWaits.empty() || !cb->_computeJobs.empty() ||
        !cb->_residencySnapshots.empty() || cb->_sampledShadows || cb->_standIns || cb->_borderSamplers ||
        cb->_enqueueState.load(std::memory_order_acquire) != 1 ||
        cb->_pipelineVeto.load(std::memory_order_acquire) != 0 ||
        cb->_plan.recordingError() != SwitchMetalPlanError::None || cb->_plan.empty() || !cb->_plan.events().empty() ||
        r.uncommittedCBs.load(std::memory_order_acquire) != 0 ||
        cb->_queue->_queuedOnSubmit.load(std::memory_order_acquire) != 0 ||
        (cb->_before &&
         (!cb->_before->_submittedAll.load(std::memory_order_acquire) || !cb->_before->_scheduledTurn.ran())) ||
        r.raw->role() == gm20b::Device::Role::RenderServer || !r.raw->canCommitDirect() || r.raw->purgedArenas() ||
        r.raw->privateMoveDue())
        return false;
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (!cb->_probeOps.empty() || cb->_forceWholePrograms.load(std::memory_order_relaxed) ||
        cb->_inlineStates.load(std::memory_order_relaxed))
        return false;
#endif
    bool expectedDirect = false;
    if (!cb->_queue->_directActive.compare_exchange_strong(expectedDirect, true, std::memory_order_acq_rel))
        return false;
    if (cb->_queue->_queuedOnSubmit.load(std::memory_order_acquire) != 0 ||
        (cb->_before &&
         (!cb->_before->_submittedAll.load(std::memory_order_acquire) || !cb->_before->_scheduledTurn.ran()))) {
        releaseDirectActive(r, cb->_queue);
        return false;
    }
    if (!tryAcquireDirectDeviceOwner(r)) {
        releaseDirectActive(r, cb->_queue);
        return false;
    }
    [cb closeEncoder];
    r.committed.fetch_add(1, std::memory_order_acq_rel);
    if (r.raw->purgedArenas() || !r.raw->canCommitDirect() || gm20bCommandBufferNamesFresh(cb)) {
        r.committed.fetch_sub(1, std::memory_order_release);
        releaseDirectDeviceOwner(r);
        releaseDirectActive(r, cb->_queue);
        return false;
    }
    if (cb->_retired == cb->_retirements.size())
        cb->_retirements.emplace_back();
    gm20b::RetirementWrites &writes = cb->_retirements[cb->_retired];
    gm20b::CpuCompletion cpu;
    uint32_t encoderCount = 0;
    const char *why = nullptr;
    const SwitchMetalDirectResult res = encodeDirectRender(cb, writes, cpu, encoderCount, &why);
    if (res == SwitchMetalDirectResult::Fallback) {
        r.committed.fetch_sub(1, std::memory_order_release);
        releaseDirectDeviceOwner(r);
        releaseDirectActive(r, cb->_queue);
        return false;
    }
    if (res == SwitchMetalDirectResult::Failed) {
        cancelPromises(cb);
        releaseDirectDeviceOwner(r);
        releaseDirectActive(r, cb->_queue);
        NSError *error = nil;
        {
            std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
            error = cb->_segError;
        }
        finish(cb, error);
        return true;
    }
    ++cb->_retired;
    cb->_submittedAll.store(true, std::memory_order_release);
    if (__builtin_expect(gm20bCAPassCapture(), 0))
        gm20bCAPassFresh(gm20bFreshWaiting(), 0);
    gm20bNoteRetirementWriters(writes, cb->_seqno, cb->_channelGeneration);
    retireDirectRange(cb, &writes, std::move(cpu));
    releaseDirectDeviceOwner(r);
    scheduled(cb, false);
    releaseDirectActive(r, cb->_queue);
    finish(cb, nil);
    return true;
}

static bool scheduleAppEarly(SwitchMetalCommandBuffer *cb, bool atCommit);
static void promiseDeferredSurfaceWrites(SwitchMetalCommandBuffer *cb);

void commitBuffer(SwitchMetalCommandBuffer *cb)
{
    gm20b::followers().committing();
    GM20BState &r = *gRM;
    if (canFastPathEmpty(cb)) {
        [cb closeEncoder];
        r.committed.fetch_add(1, std::memory_order_relaxed);
        gm20bFinishEmpty(cb);
        return;
    }
    if (tryCommitDirect(cb))
        return;
    if (!cb->_queuedCounted.exchange(true, std::memory_order_acq_rel))
        cb->_queue->_queuedOnSubmit.fetch_add(1, std::memory_order_acq_rel);
    planSegments(cb);
    r.committed.fetch_add(1, std::memory_order_acq_rel);
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    if (waitsForEvent(cb)) {
        std::lock_guard<gm20b::UnfairMutex> h(gHoldersLock);
        gHolders.insert(cb);
        cb->_inHolders.store(true, std::memory_order_release);
    }
#endif
    armEventWaits(cb);
    const bool nonCompositor = r.raw->role() != gm20b::Device::Role::RenderServer;
    const bool scheduledEarly = nonCompositor && scheduleAppEarly(cb, true);
    if (!scheduledEarly && nonCompositor)
        promiseDeferredSurfaceWrites(cb);
    SWITCH_METAL_DIAGNOSTIC(r.stats.deferred++);
    if (!scheduledEarly)
        if (const uint32_t submitter = r.submitThread.load(std::memory_order_acquire))
            cb->_submitOwner.setOwner(submitter);
    r.schedule.push({SwitchMetalScheduleChange::Commit, cb});
}

static thread_local bool tSubmitWorker = false;

bool gm20bOnSubmitWorker()
{
    return tSubmitWorker;
}

// The worker's, between its submissions: a move begins and commits the device's one command buffer on its own, so an
// encode ahead holding it goes back first
static void runMove(const std::function<void()> &work, bool yieldAll)
{
    SubmitDeviceGuard guard(*gRM);
    if (yieldAll)
        gm20bPipelineYield(nil, SIZE_MAX, false);
    work();
}

static void runMoveSynchronously(const std::function<void()> &work, bool yieldAll)
{
    if (tSubmitWorker) {
        runMove(work, yieldAll);
        return;
    }

    struct MoveSync {
        gm20b::OwnedWord owned;
        gm20b::ChangeWord fallback;
        std::atomic<bool> finished{false};
    };

    auto sync = std::make_shared<MoveSync>();
    const uint32_t submitter = gRM->submitThread.load(std::memory_order_acquire);
    if (submitter)
        sync->owned.setOwner(submitter);
    const std::function<void()> wrapped = [&work, sync, submitter] {
        work();
        sync->finished.store(true, std::memory_order_release);
        if (submitter)
            sync->owned.clear();
        sync->fallback.changed();
    };
    SwitchMetalMove move{&wrapped, nullptr, yieldAll};
    SwitchMetalScheduleChange change;
    change.kind = SwitchMetalScheduleChange::Move;
    change.move = &move;
    gRM->schedule.push(std::move(change));
    if (submitter)
        sync->owned.waitWhileOwned([&] {
            return sync->finished.load(std::memory_order_acquire);
        });
    if (!sync->finished.load(std::memory_order_acquire))
        sync->fallback.waitFor([&] {
            return sync->finished.load(std::memory_order_acquire);
        });
}

void gm20bRunOnSubmitWorker(const std::function<void()> &work)
{
    runMoveSynchronously(work, true);
}

void gm20bReleaseAhead(bool yieldOpen)
{
    const std::function<void()> work = [yieldOpen] {
        @autoreleasepool {
            gm20bPipelineOrphans(yieldOpen);
        }
    };
    runMoveSynchronously(work, false);
}

constexpr uint32_t kMaxEarlyPromisesPerSurface = 3;

struct EarlyPromisedState {
    gm20b::UnfairMutex lock;
    std::unordered_map<uint64_t, uint32_t> handleCounts;
    std::unordered_map<void *, std::vector<uint64_t>> byCb;
    std::atomic<uint32_t> activeCount{0};
};

static EarlyPromisedState &earlyPromised()
{
    static auto *state = new EarlyPromisedState;
    return *state;
}

static bool exceedsEarlyPromiseCapLocked(const EarlyPromisedState &state, const std::vector<uint64_t> &handles)
{
    if (state.handleCounts.empty())
        return false;
    for (uint64_t h : handles) {
        const auto it = state.handleCounts.find(h);
        if (it != state.handleCounts.end() && it->second >= kMaxEarlyPromisesPerSurface)
            return true;
    }
    return false;
}

static void recordEarlyPromisedLocked(EarlyPromisedState &state, void *cbKey, const std::vector<uint64_t> &handles)
{
    auto &entry = state.byCb[cbKey];
    entry = handles;
    for (uint64_t h : entry)
        ++state.handleCounts[h];
    state.activeCount.fetch_add(1, std::memory_order_release);
}

static void releaseEarlyPromised(SwitchMetalCommandBuffer *cb)
{
    if (!cb->_earlyPromised.exchange(false, std::memory_order_acq_rel))
        return;
    EarlyPromisedState &state = earlyPromised();
    std::lock_guard<gm20b::UnfairMutex> l(state.lock);
    auto it = state.byCb.find((__bridge void *)cb);
    if (it == state.byCb.end())
        return;
    for (uint64_t h : it->second) {
        auto hit = state.handleCounts.find(h);
        if (hit != state.handleCounts.end() && --hit->second == 0)
            state.handleCounts.erase(hit);
    }
    state.byCb.erase(it);
    state.activeCount.fetch_sub(1, std::memory_order_release);
}

static void fallbackScheduledPresentsToDeferred(SwitchMetalCommandBuffer *cb)
{
    if (!cb->_hasScheduledPresents.load(std::memory_order_acquire))
        return;
    std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
    if (cb->_scheduledPresents.empty())
        return;
    cb->_deferredPresents.insert(cb->_deferredPresents.end(), std::make_move_iterator(cb->_scheduledPresents.begin()),
                                 std::make_move_iterator(cb->_scheduledPresents.end()));
    cb->_scheduledPresents.clear();
    cb->_hasScheduledPresents.store(false, std::memory_order_release);
    cb->_hasDeferredPresents.store(true, std::memory_order_release);
}

static void markQueueScheduled(SwitchMetalCommandBuffer *cb)
{
    if (!cb->_countedUnscheduled)
        return;
    cb->_countedUnscheduled = false;
    if (cb->_queue->_unscheduled)
        --cb->_queue->_unscheduled;
}

static void earlyWrittenSurfaces(SwitchMetalCommandBuffer *cb, std::vector<uint64_t> &handles)
{
    handles.clear();
    if (!cb->_hasImportedResource && cb->_residencySnapshots.empty())
        return;
    if (cb->_hasImportedResource) {
        const SwitchMetalCommandPlan &plan = cb->_plan;
        plan.forEachOperationUseSlot(0, plan.size(), [&](void *object, uint8_t access, uint32_t slot) {
            if (access & gm20b::ResourceUse::Write)
                appendSurfaceHandles(object, plan.factsOf(object, slot ? slot : gm20bStampSlot((__bridge id)object)),
                                     handles);
        });
    }
    if (!cb->_residencySnapshots.empty())
        appendResidencySurfaceHandles(cb, handles);
}

// A refusal the kernel answered once per process: an early schedule it refuses leaves Core Animation waiting for the
// submit worker's encode every frame
static void noteEarlyRefused(int kr, size_t surfaces)
{
    if (gRM->raw->role() != gm20b::Device::Role::RenderServer)
        return;
    static std::atomic<bool> told{false};
    if (!told.exchange(true, std::memory_order_relaxed))
        os_log_error(
            gm20bLog(),
            "SwitchMetal: the kernel refused the render server's early writer promise for %zu surfaces (0x%x): "
            "its frames wait for their encode",
            surfaces, kr);
}

static bool promiseWritesEarly(SwitchMetalCommandBuffer *cb, const std::vector<uint64_t> &handles)
{
    if (handles.empty())
        return true;
    if (handles.size() > size_t(TegraGM20BMaxJobPromises) * TegraGM20BMaxPromiseUses) {
        noteEarlyRefused(kIOReturnNoSpace, handles.size());
        return false;
    }
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        if (cb->_promised.load(std::memory_order_relaxed) || cb->_promisesTaken)
            return false;
    }
    std::vector<uint32_t> made;
    for (size_t at = 0; at < handles.size(); at += TegraGM20BMaxPromiseUses) {
        const std::vector<uint64_t> part(handles.begin() + ptrdiff_t(at),
                                         handles.begin() +
                                             ptrdiff_t(std::min(handles.size(), at + TegraGM20BMaxPromiseUses)));
        uint32_t id = 0;
        int kr = KERN_SUCCESS;
        if (!gRM->raw->promise(part, id, &kr)) {
            for (uint32_t prior : made)
                gRM->raw->cancelPromise(prior, false);
            noteEarlyRefused(kr, handles.size());
            return false;
        }
        made.push_back(id);
    }
    bool late = false;
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        late = cb->_promisesTaken || cb->_promised.load(std::memory_order_relaxed);
        if (!late) {
            cb->_promises = std::move(made);
            cb->_promised.store(true, std::memory_order_release);
        }
    }
    if (late) {
        for (uint32_t id : made)
            gRM->raw->cancelPromise(id, false);
        return false;
    }
    return true;
}

static bool reserveEarlyPromised(SwitchMetalCommandBuffer *cb, const std::vector<uint64_t> &handles)
{
    if (handles.empty())
        return true;
    EarlyPromisedState &epState = earlyPromised();
    std::lock_guard<gm20b::UnfairMutex> ep(epState.lock);
    if (exceedsEarlyPromiseCapLocked(epState, handles))
        return false;
    recordEarlyPromisedLocked(epState, (__bridge void *)cb, handles);
    cb->_earlyPromised.store(true, std::memory_order_release);
    return true;
}

// An app's command buffer is scheduled once its dependencies (shared events) are met and its queue's earlier command
// buffer is scheduled, before its encode and its kernel submission: SubmitJob waits in the kernel for room on the app's
// channel while the GPU is behind (gpu_exec.c tgm_chan_wait_ready), and Metal's waitUntilScheduled does not wait on GPU
// progress (25 Nov: Maps' main thread hung 603 ms in endFrame's waitUntilScheduled behind the worker's room wait). An
// app's drawable is presented at its completion (deferPresent), so no present reads a surface before the kernel knows
// its writes. The render server keeps tryEarlySchedule's promise path. At the commit (the committing thread, before the
// worker is handed the command buffer) it needs its queue's earlier one scheduled; at its queue head (the worker) that
// holds by the queue's order.
static bool scheduleAppEarly(SwitchMetalCommandBuffer *cb, bool atCommit)
{
    if (cb->_scheduledSent.load(std::memory_order_acquire) || cb->_held.load(std::memory_order_acquire) ||
        cb->_segError.set() || cb->_segs.empty() || cb->_predicates.recorded())
        return false;
    for (const SwitchMetalSegment &seg : cb->_segs)
        if (seg.event || seg.held)
            return false;
    // a pipeline still being made keeps it: its waitUntilScheduled lends the compile its priority (CompileWait)
    if (cb->_pipelineVeto.load(std::memory_order_acquire) & VetoVariant)
        return false;
    for (const auto &kernels : cb->_computeJobs)
        if (kernels->state() != gm20b::ComputeKernelSet<gm20b::ComputeState>::State::Ready)
            return false;
    const bool ordered = atCommit || cb->_enqueueState.load(std::memory_order_acquire) == 1;
    if (ordered && cb->_before && !cb->_before->_scheduledTurn.ran())
        return false;
    // Non-presenting IOSurface writers wait for kernel submission before waitUntilScheduled returns so an immediate
    // IOSurfaceLock sees the write. Scheduled-time IOSurface drawables defer promise creation from the committing
    // thread until gm20b.submit reaches queueHead only when the queue or worker is backed up.
    const bool hasScheduledPresents = cb->_hasScheduledPresents.load(std::memory_order_acquire);
    if (atCommit && hasScheduledPresents &&
        (cb->_queue->_queuedOnSubmit.load(std::memory_order_acquire) > 1 ||
         gRM->waitingCommitted.load(std::memory_order_relaxed) != 0))
        return false;
    if (hasScheduledPresents || !cb->_presents.load(std::memory_order_acquire)) {
        static thread_local std::vector<uint64_t> handles;
        earlyWrittenSurfaces(cb, handles);
        if (!handles.empty()) {
            if (!hasScheduledPresents)
                return false;
            if (!reserveEarlyPromised(cb, handles))
                return false;
            if (!promiseWritesEarly(cb, handles)) {
                releaseEarlyPromised(cb);
                return false;
            }
        }
    }
    SWITCH_METAL_STAT(
        gm20b::frameCpuCounts().early[size_t(gm20b::EarlyOutcome::Made)].fetch_add(1, std::memory_order_relaxed));
    scheduled(cb, atCommit && hasScheduledPresents);
    if (!atCommit)
        markQueueScheduled(cb);
    return true;
}

// Non-presenting IOSurface writes that fell off tryCommitDirect must be visible to the kernel before commit returns, so
// an immediate cross-engine reader (VIC, NVDEC, IOSurfaceLock) orders behind the deferred job without early scheduling
// waitUntilScheduled.
static void promiseDeferredSurfaceWrites(SwitchMetalCommandBuffer *cb)
{
    if (cb->_presents.load(std::memory_order_acquire) || cb->_segError.set() || cb->_segs.empty() ||
        cb->_promised.load(std::memory_order_acquire) || waitsForEvent(cb))
        return;
    static thread_local std::vector<uint64_t> handles;
    earlyWrittenSurfaces(cb, handles);
    if (handles.empty())
        return;
    if (!reserveEarlyPromised(cb, handles))
        return;
    if (!promiseWritesEarly(cb, handles))
        releaseEarlyPromised(cb);
}

static bool tryEarlySchedule(GM20BState &r, SwitchMetalCommandBuffer *cb, bool queueHead, bool workerBusy,
                             bool readyChecked)
{
    if (r.raw->role() != gm20b::Device::Role::RenderServer)
        return queueHead && scheduleAppEarly(cb, false);
#if SWITCH_METAL_STATS
    // a commit's try is followed by its queue head's: the head's is the one counted
    const auto refused = [queueHead](gm20b::EarlyOutcome why) {
        if (queueHead)
            gm20b::frameCpuCounts().early[size_t(why)].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
#else
    const auto refused = [](auto) {
        return false;
    };
#endif
    using O = gm20b::EarlyOutcome;
    if (cb->_scheduledSent.load(std::memory_order_acquire) || cb->_held.load(std::memory_order_acquire) ||
        cb->_segError.set() || cb->_segNext >= cb->_segs.size() || cb->_predicates.recorded())
        return refused(O::Shape);
    const bool allChecked = readyChecked && cb->_segs.size() == 1;
    const bool variantPending = (cb->_pipelineVeto.load(std::memory_order_acquire) & VetoVariant) != 0;
    bool computePending = false;
    if (!allChecked)
        for (const auto &kernels : cb->_computeJobs)
            if (kernels->state() != gm20b::ComputeKernelSet<gm20b::ComputeState>::State::Ready) {
                computePending = true;
                break;
            }
    if (!allChecked && (computePending || variantPending))
        return refused(O::Pending);
    for (const SwitchMetalSegment &seg : cb->_segs)
        if (seg.event || seg.held)
            return refused(O::Shape);
    const uint8_t enqueueState = cb->_enqueueState.load(std::memory_order_acquire);
    if (!queueHead && (cb->_queue->_unscheduled != 1 || enqueueState == 2))
        return false;
    if (enqueueState == 1 && cb->_before && !cb->_before->_scheduledTurn.ran())
        return refused(O::Order);
    uint32_t remaining = 0;
    bool multiRange = false;
    gm20bPipelineEarlyWork(cb, gm20b::kEarlySchedulePasses, remaining, multiRange);
    if (!gm20b::earlySchedule(true, workerBusy, remaining, multiRange))
        return refused(O::Small);
    static thread_local std::vector<uint64_t> handles;
    earlyWrittenSurfaces(cb, handles);
    if (!reserveEarlyPromised(cb, handles))
        return refused(O::Busy);
    if (!promiseWritesEarly(cb, handles)) {
        releaseEarlyPromised(cb);
        return refused(O::Kernel);
    }
    SWITCH_METAL_STAT(gm20b::frameCpuCounts().early[size_t(O::Made)].fetch_add(1, std::memory_order_relaxed));
    scheduled(cb);
    markQueueScheduled(cb);
    return true;
}

// A change another thread handed the worker, on the worker
static void applyChange(GM20BState &r, const SwitchMetalScheduleChange &change)
{
    SwitchMetalCommandBuffer *cb = change.buffer;
    if (change.kind == SwitchMetalScheduleChange::Encoded) {
        gm20bPipelineHanded(cb);
        return;
    }
    if (change.kind == SwitchMetalScheduleChange::Move) {
        dispatch_semaphore_t done = change.move->done;
        const bool yieldAll = change.move->yieldAll;
        const std::function<void()> work = *change.move->work;
        runMove(work, yieldAll);
        if (done)
            dispatch_semaphore_signal(done);
        return;
    }
    // a commit on one thread can hand over before the enqueue another thread made of the same command buffer
    if (change.kind != SwitchMetalScheduleChange::Wake && !cb->_reserved) {
        cb->_reservation = r.waiting.reserve((__bridge void *)cb->_queue, cb);
        cb->_reserved = true;
        cb->_countedUnscheduled = true;
        ++cb->_queue->_unscheduled;
    }
    switch (change.kind) {
    case SwitchMetalScheduleChange::Enqueue:
        break;
    case SwitchMetalScheduleChange::Commit: {
        bool held = false;
        r.waiting.commit((__bridge void *)cb->_queue, cb, cb->_reservation, &held);
        if (held) {
            gm20bPipelineCommit(cb);
            promiseWrites(cb, writtenSurfaces(cb));
            cb->_held.store(true, std::memory_order_release);
            armBound(cb, cb->_queue->_heldBound);
            cb->_submitOwner.clearIf(r.submitThread.load(std::memory_order_relaxed));
            gm20bChanged(cb);
        } else {
            gm20bFoldReachedWaits(cb);
            gm20bPipelineCommit(cb);
            const bool workerBusy = r.waiting.committed() > 1 || r.waiting.parked() != 0;
            tryEarlySchedule(r, cb, false, workerBusy, false);
        }
        break;
    }
    case SwitchMetalScheduleChange::Wake:
        if (change.queue)
            r.waiting.wake(change.queue);
        r.waiting.wakeDependencies(change.dependencies);
        break;
    case SwitchMetalScheduleChange::Encoded:
    case SwitchMetalScheduleChange::Move:
        break;
    }
}

static void applyChanges(GM20BState &r)
{
    while (SwitchMetalScheduleChange *change = r.schedule.peek()) {
        applyChange(r, *change);
        r.schedule.pop();
    }
}

// A native variant this queue head waits for, made on the raw compiler's two bounded workers: refused, its command buffer
// fails. No deadline.
// Work the driver cannot run: its command buffer fails, as Metal's does for a pipeline it could not compile, never handed
// to another device.
static NSError *refusedAtReadiness(const char *why)
{
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain
                               code:MTLCommandBufferErrorInternal
                           userInfo:@{NSLocalizedDescriptionKey : [NSString stringWithFormat:@"%s", why ?: ""]}];
}

static int variantReadiness(SwitchMetalCommandBuffer *cb, const SwitchMetalSegment &range, const char **why,
                            std::vector<std::function<bool()>> &compileWaits)
{
    using Variant = gm20b::Variant<gm20b::Pipeline>;
    bool pending = false;
    for (void *object : cb->_plan.renderVariants(range.from, range.to)) {
        auto *variant = static_cast<Variant *>(object);
        std::function<void()> observer;
        const bool firstSeen = cb->_variantObserved.insert(object).second;
        if (firstSeen) {
            void *queue = (__bridge void *)cb->_queue;
            observer = [queue] {
                wakeSubmit(queue);
            };
        }
        const auto state = variant->observe(std::move(observer));
        if (state == Variant::State::Failed)
            return -2;
        if (state == Variant::State::Refused) {
            *why = "a render state variant the shader compiler refused";
            return -1;
        }
        if (state == Variant::State::Pending) {
            pending = true;
            if (firstSeen) {
                __weak SwitchMetalCommandBuffer *weakCb = cb;
                variant->observeWait([weakCb] {
                    if (SwitchMetalCommandBuffer *strong = weakCb)
                        gm20bNoteCompileWaitReady(strong);
                });
            }
            if (auto keep = variant->weak_from_this().lock())
                compileWaits.push_back([keep = std::move(keep)] {
                    return keep->waitPending();
                });
        }
    }
    return pending ? 0 : 1;
}

// What a head eventReadiness found blocked waits for: its own earlier work, a value a submitted command buffer promised, or a
// shared event value nothing reached yet
static gm20b::HeadWait eventWait(SwitchMetalCommandBuffer *cb)
{
    {
        std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
        if (cb->_finishState.pending() || cb->_resourceReady)
            return gm20b::HeadWait::signal;
    }
    if (cb->_segNext >= cb->_segs.size() || !cb->_segs[cb->_segNext].event)
        return gm20b::HeadWait::signal;
    const Cmd c = cb->_plan.legacy(cb->_segs[cb->_segNext].from);
    if (c.op != OpWaitEvent)
        return gm20b::HeadWait::signal;
    return promisedEvent(c.obj, c.c) ? gm20b::HeadWait::promised : gm20b::HeadWait::event;
}

// The command buffers a hold took promise their writes, and those behind the held head get their bound; `head`, the held
// queue's head, has its own, which the submit loop arms
static void markHeld(std::vector<SwitchMetalCommandBuffer *> &buffers, bool held, SwitchMetalCommandBuffer *head = nil)
{
    for (SwitchMetalCommandBuffer *cb : buffers) {
        if (held)
            promiseWrites(cb, writtenSurfaces(cb));
        cb->_held.store(held, std::memory_order_release);
        if (held && cb != head)
            armBound(cb, cb->_queue->_heldBound);
        if (held) {
            cb->_submitOwner.clearIf(gRM->submitThread.load(std::memory_order_relaxed));
            gm20bChanged(cb);
        }
    }
    buffers.clear();
}

// The submit thread has no more raw work in hand: the quiet ranges it left in flight wait for their own interrupt. Only
// this thread stores the promise (retireRawRange).
static void closePromise()
{
    if (!gRM->submitPromised.load(std::memory_order_relaxed))
        return;
    gRM->submitPromised.store(false, std::memory_order_release);
    gRM->inflight.wake();
}

#if SWITCH_METAL_PROF
struct WorkerMallocsScope {
    gm20b::EncodeProfile profile;
    std::optional<gm20b::EncodeMallocs> guard;
    gm20b::EncodeTotals &totals;

    explicit WorkerMallocsScope(gm20b::EncodeTotals &t) : guard(std::in_place, profile), totals(t)
    {}

    ~WorkerMallocsScope()
    {
        guard.reset();
        if (const uint64_t m = profile.counts[size_t(gm20b::EncodeCount::Mallocs)])
            totals.counts[size_t(gm20b::EncodeCount::Mallocs)].fetch_add(m, std::memory_order_relaxed);
        if (const uint64_t f = profile.counts[size_t(gm20b::EncodeCount::Frees)])
            totals.counts[size_t(gm20b::EncodeCount::Frees)].fetch_add(f, std::memory_order_relaxed);
    }
};
#endif

void submitLoop()
{
    GM20BState &r = *gRM;
    tSubmitWorker = true;
    const uint32_t selfPort = gm20b::OwnedWord::currentOwner();
    r.submitThread.store(selfPort, std::memory_order_release);
    std::vector<SwitchMetalCommandBuffer *> marked;
    for (;;) {
        @autoreleasepool {
            gm20b::SubmitQueue<void *, SwitchMetalCommandBuffer *>::Ticket ticket;
            bool followed = false;
            for (;;) {
                applyChanges(r);
                r.waiting.expire(gm20b::EventDeadline::now());
                r.waitingCommitted.store(uint32_t(r.waiting.committed()), std::memory_order_relaxed);
                ticket = r.waiting.next();
                if (ticket) {
                    followed = r.waiting.ready() || r.waiting.behind(ticket);
                    break;
                }
                closePromise();
                // nothing to submit: what the command buffer being recorded has published, encoded ahead of its commit
                {
                    SubmitDeviceGuard guard(r);
                    gm20bMoveWanting();
#if SWITCH_METAL_PROF
                    WorkerMallocsScope mallocs(r.raw->stats.encode);
#endif
                    if (gm20bPipelineStep())
                        continue;
                }
                r.progress.idle(r.waiting.parked() != 0);
                const auto due = r.waiting.deadline();
                dispatch_time_t until = DISPATCH_TIME_FOREVER;
                if (due != gm20b::EventDeadline::Time::max()) {
                    const auto left = due - gm20b::EventDeadline::now();
                    until = dispatch_time(
                        DISPATCH_TIME_NOW,
                        std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(left).count()));
                }
                r.submitAsleep.store(true, std::memory_order_seq_cst);
                if (gm20bPipelinePublished()) {
                    r.submitAsleep.store(false, std::memory_order_relaxed);
                    continue;
                }
                r.schedule.sleep(until);
                r.submitAsleep.store(false, std::memory_order_relaxed);
            }
            const uint64_t judged = r.progress.visit();
            SwitchMetalCommandBuffer *cb = ticket.value;
            gm20bClearCompileWaits(cb);
            if (!cb->_scheduledSent.load(std::memory_order_acquire) && !cb->_held.load(std::memory_order_acquire) &&
                !cb->_submitOwner.hasOwner()) {
                cb->_submitOwner.setOwner(selfPort);
                gm20bChanged(cb);
            }
            SWITCH_METAL_STAT(gm20bNoteTaken(cb));
            auto deadline = gm20b::EventDeadline::Time::max();
            uint32_t dependencies = 0;
            bool blocked = false;
            gm20b::HeadWait wait = gm20b::HeadWait::signal;
            std::vector<std::function<bool()>> compileWaits;
            const auto failed = [cb]() -> NSError * {
                if (!cb->_segError.set())
                    return nil;
                std::lock_guard<gm20b::UnfairMutex> l(cb->_lock);
                return cb->_segError;
            };
            NSError *error = failed();
            if (!error) {
                gm20bFoldReachedWaits(cb);
                blocked = eventReadiness(cb, deadline) == gm20b::EventReadiness::blocked;
                if (blocked)
                    wait = eventWait(cb);
                error = failed();
            }
            if (!error && !blocked && cb->_queue->_directActive.load(std::memory_order_acquire)) {
                blocked = true;
                dependencies = SwitchMetalRawProgress;
            }
            if (!error && !blocked && cb->_segNext < cb->_segs.size()) {
                {
#if SWITCH_METAL_PROF
                    WorkerMallocsScope mallocs(r.raw->stats.encode);
#endif
                    gm20bPipelineSplit(cb);
                    SwitchMetalSegment &range = cb->_segs[cb->_segNext];
                    cb->_plan.prepareRange(range.from, range.to);
                }
                SwitchMetalSegment &range = cb->_segs[cb->_segNext];
                // the completion's _loopContinue is written before its range's completed() releases the count
                const bool loopRetiring = range.held && cb->_finishState.pending() != 0;
                if (loopRetiring) {
                    blocked = true;
                    dependencies = SwitchMetalRawProgress;
                } else if (!range.event) {
                    const char *why = "";
                    int ready = variantReadiness(cb, range, &why, compileWaits);
                    if (ready > 0)
                        ready = computeReadiness(cb, range, &why, compileWaits);
                    if (ready == -2) {
                        error = [NSError
                            errorWithDomain:MTLCommandBufferErrorDomain
                                       code:MTLCommandBufferErrorInternal
                                   userInfo:@{NSLocalizedDescriptionKey : @"A render pipeline could not be compiled"}];
                    } else if (ready < 0) {
                        error = refusedAtReadiness(why);
                    } else if (!ready) {
                        blocked = true;
                        wait = gm20b::HeadWait::compile;
                    }
                }
            }
            if (blocked) {
                if (!r.progress.mayPark(judged)) {  // a completion came since it was judged
                    r.waiting.yield(ticket);
                    continue;
                }
                r.waiting.park(ticket, dependencies, deadline);
                if (wait == gm20b::HeadWait::compile) {
                    if (r.raw->role() != gm20b::Device::Role::RenderServer)
                        fallbackScheduledPresentsToDeferred(cb);
                    gm20bSetCompileWaits(cb, std::move(compileWaits));
                } else
                    cb->_submitOwner.clearIf(selfPort);
                SWITCH_METAL_STAT(gm20bNoteParked(cb, unsigned(wait)));
                if (!gm20b::holds(wait)) {
                    markHeld(marked, true);
                    continue;
                }
                r.waiting.hold(ticket.key, marked);
                bool fails = false;
                const auto bound = holdBound(cb, fails);
                markHeld(marked, true, cb);
                if (cb->_boundArmed != cb->_eventArmed) {
                    cb->_boundArmed = cb->_eventArmed;
                    armBound(cb, bound, fails);
                }
                continue;
            }
            bool submitted = true;
            if (error) {
                {
                    SubmitDeviceGuard guard(r);
                    gm20bPipelineFailed(cb);
                }
                finish(cb, error);
            } else {
                if (!cb->_segNext)
                    tryEarlySchedule(r, cb, true, followed, true);
                if (!cb->_segNext && r.raw->purgedArenas())
                    restoreArenas(cb);
                SubmitDeviceGuard guard(r);
                submitted = submitRangeExclusive(cb, followed);
            }
            r.waiting.release(ticket.key, marked);
            if (submitted) {
                cb->_submitOwner.clearIf(selfPort);
                if (cb->_queuedCounted.exchange(false, std::memory_order_acq_rel))
                    cb->_queue->_queuedOnSubmit.fetch_sub(1, std::memory_order_release);
                r.waiting.retire(ticket);
                r.waitingCommitted.store(uint32_t(r.waiting.committed()), std::memory_order_relaxed);
                markQueueScheduled(cb);
                releaseEarlyPromised(cb);
            } else
                r.waiting.yield(ticket);
            markHeld(marked, false);
        }
    }
}
