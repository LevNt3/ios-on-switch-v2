// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated high-priority async present worker and 2-slot pipelined handoff off IOMFB's IOWorkLoop gate.
// Included in NativeLegacyDisplay class body after SwitchCompletionFlipDisplay.h.

struct AsyncPresentMeta {
    uint64_t generation = 0;
    int slotIndex = -1;
    const OriginalLegacySwapRequest *request = nullptr;
    OSObject *surface = nullptr;
    IOMemoryDescriptor *memory = nullptr;
    uint64_t stride = 0;
    uint64_t allocation = 0;
    uint64_t kickAt = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool directAllowed = false;
    bool gpuCopyAllowed = false;
    bool gpuBypass = false;
};

struct AsyncPresentWork : AsyncPresentMeta {
    enum Kind : uint8_t {
        kPrepare = 0,
        kOffer,
    } kind = kPrepare;

    TegraScanoutCopy copy = {};
    switch_gpu_backing_token tokens[kPlaneDependencies] = {};
    int entry = kNoBuffer;
    bool isDirect = false;
};

struct AsyncPresentResult : AsyncPresentMeta {
    enum Kind : uint8_t {
        kPrepared = 0,
        kOfferFailed,
    } kind = kPrepared;

    addr64_t firstPa = 0;
    int blockLog2 = -1;
    bool compressed = false;
    bool cdeAdmitted = false;
    bool asScanned = false;
    int directEntry = kNoBuffer;
    int snapError = 0;
    bool directVisible = false;
    bool slotWatchReady = false;
    int offerStatus = 0;
    int offerEntry = kNoBuffer;
    bool offerIsDirect = false;
    uint64_t offerSequence = 0;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    switch_gpu_scanout_look look = {};
#endif
};

struct AsyncPresentState {
    switch_display::AsyncPresentPipeline<const OriginalLegacySwapRequest *> pipeline;
    switch_display::SpscQueue<AsyncPresentWork, 8> toWorker;
    switch_display::SpscQueue<AsyncPresentResult, 8> fromWorker;
    AsyncPresentResult preparedResult = {};
    bool hasPreparedResult = false;
    bool stopping = false;
    uint64_t activeGeneration = 1;
    uint32_t directSlotPinnedMask = 0;
    switch_display::DirectSlotOwner slotOwner;
    static_assert(switch_display::DirectSlotOwner::kMostOut + 1 <= decltype(fromWorker)::kCapacity,
                  "every prepare out and the one failed offer must fit in the result queue");
    IOWorkLoop *workerLoop = nullptr;
    IOInterruptEventSource *workerSource = nullptr;
    IOInterruptEventSource *gateDoneSource = nullptr;

    void init()
    {
        bzero(this, sizeof(*this));
        pipeline.reset();
        toWorker.reset();
        fromWorker.reset();
        preparedResult = {};
        activeGeneration = pipeline.generation();
        slotOwner.reset();
    }
};

AsyncPresentState *asyncPresent = nullptr;

bool asyncPresentReady() const
{
    return asyncPresent && asyncPresent->workerLoop && asyncPresent->workerSource && asyncPresent->gateDoneSource &&
           !__atomic_load_n(&asyncPresent->stopping, __ATOMIC_ACQUIRE);
}

bool asyncPresentInFlight() const
{
    return asyncPresent && asyncPresent->pipeline.hasInFlight();
}

void clearAsyncInFlight()
{
    if (asyncPresent)
        asyncPresent->pipeline.markInFlightLatched();
}

bool asyncPresentBusy() const
{
    return asyncPresent && (asyncPresent->pipeline.busy() || asyncPresent->hasPreparedResult);
}

bool directSlotPinned(unsigned k) const
{
    if (asyncPresent && asyncPresent->workerLoop)
        return (__atomic_load_n(&asyncPresent->directSlotPinnedMask, __ATOMIC_ACQUIRE) & (1u << k)) != 0u;
    const int entry = kSlot0 + static_cast<int>(k);
    return ring.busy(entry) || gpuDirect == entry || gpuPresentedEntry == entry;
}

void publishDirectSlotPins()
{
    if (!asyncPresent)
        return;
    uint32_t mask = 0;
    const auto pin = [&](int entry) {
        if (entry >= kSlot0 && entry < kSlot0 + static_cast<int>(kSlots))
            mask |= 1u << static_cast<unsigned>(entry - kSlot0);
    };
    pin(ring.front);
    pin(ring.pending);
    pin(ring.superseded);
    pin(ring.held);
    pin(ring.drawing);
    pin(gpuDirect);
    pin(gpuPresentedEntry);
    if (const auto *s = asyncPresent->pipeline.preparingSlot())
        pin(s->directEntry);
    if (const auto *s = asyncPresent->pipeline.inFlightSlot())
        pin(s->directEntry);
    if (asyncPresent->hasPreparedResult)
        pin(asyncPresent->preparedResult.directEntry);
    __atomic_store_n(&asyncPresent->directSlotPinnedMask, mask, __ATOMIC_RELEASE);
}

static void releaseAsyncResultRefs(AsyncPresentResult &res)
{
    OSSafeReleaseNULL(res.surface);
    OSSafeReleaseNULL(res.memory);
    res = {};
}

struct ScopedAsyncResultRefs {
    AsyncPresentResult &res;

    ~ScopedAsyncResultRefs()
    {
        releaseAsyncResultRefs(res);
    }
};

void startPresentWorker()
{
    if (!primary || !hwRotate || !doubleBuffer)
        return;
    IOWorkLoop *gateLoop = getWorkLoop();
    if (!gateLoop)
        return;
    asyncPresent = IOMallocType(AsyncPresentState);
    if (!asyncPresent)
        panic("SwitchDisplay: cannot allocate async present state");
    asyncPresent->init();
    asyncPresent->workerLoop = IOWorkLoop::workLoop();
    if (asyncPresent->workerLoop) {
        if (thread_t workerThread = asyncPresent->workerLoop->getThread()) {
            thread_set_thread_name(workerThread, "SwitchDisplayPresent");
            thread_precedence_policy_data_t policy = {.importance = 4};
            (void)thread_policy_set(workerThread, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                                    THREAD_PRECEDENCE_POLICY_COUNT);
        }
    }
    asyncPresent->workerSource =
        asyncPresent->workerLoop
            ? IOInterruptEventSource::interruptEventSource(this, &NativeLegacyDisplay::presentWorkFired)
            : nullptr;
    asyncPresent->gateDoneSource =
        IOInterruptEventSource::interruptEventSource(this, &NativeLegacyDisplay::presentDoneFired);
    if (!asyncPresent->workerLoop || !asyncPresent->workerSource || !asyncPresent->gateDoneSource ||
        asyncPresent->workerLoop->addEventSource(asyncPresent->workerSource) != kIOReturnSuccess ||
        gateLoop->addEventSource(asyncPresent->gateDoneSource) != kIOReturnSuccess)
        panic("SwitchDisplay: cannot start async present worker");
}

void drainStaleResults()
{
    AsyncPresentResult stale = {};
    AsyncPresentResult failed[4] = {};
    unsigned failedCount = 0;
    bool released = false;
    while (asyncPresent->fromWorker.pop(stale)) {
        if (stale.kind == AsyncPresentResult::kPrepared) {
            if (asyncPresent->slotOwner.drained())
                released = true;
            releaseAsyncResultRefs(stale);
        } else if (stale.kind == AsyncPresentResult::kOfferFailed && failedCount < 4) {
            failed[failedCount++] = stale;
        }
    }
    publishDirectSlotPins();
    if (released)
        releaseIdleDirectReadsWorker();
    if (!__atomic_load_n(&asyncPresent->stopping, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < failedCount; ++i)
            handleAsyncOfferFailed(failed[i]);
    }
}

void cancelAsyncPreparing()
{
    if (!asyncPresent)
        return;
    const auto *slot = asyncPresent->pipeline.preparingSlot();
    const bool hadPlaneChange = slot && slot->hasPlaneChange;
    const uint64_t nextGen = asyncPresent->pipeline.cancelPreparing();
    __atomic_store_n(&asyncPresent->activeGeneration, nextGen, __ATOMIC_RELEASE);
    if (hadPlaneChange && !asyncPresent->pipeline.hasInFlight())
        planeNextSet = false;
    if (asyncPresent->hasPreparedResult) {
        releaseAsyncResultRefs(asyncPresent->preparedResult);
        asyncPresent->hasPreparedResult = false;
    }
    drainStaleResults();
}

// Worker never acquires IOMFB's gate, so draining workerLoop is deadlock-free from either gated or ungated callers.
void drainPresentWorker()
{
    if (!asyncPresent)
        return;
    cancelAsyncPreparing();
    if (asyncPresent->workerLoop)
        switch_run_on_workloop(asyncPresent->workerLoop, this, [this] {
            presentWorkerRun();
        });
    drainStaleResults();
}

void stopPresentWorker()
{
    if (!asyncPresent)
        return;
    __atomic_store_n(&asyncPresent->stopping, true, __ATOMIC_RELEASE);
    if (IOWorkLoop *gateLoop = getWorkLoop())
        switch_run_on_workloop(gateLoop, this, [this] {
            cancelAsyncPreparing();
        });
    if (asyncPresent->workerLoop && asyncPresent->workerSource)
        asyncPresent->workerLoop->removeEventSource(asyncPresent->workerSource);
    AsyncPresentWork dropped = {};
    while (asyncPresent->toWorker.pop(dropped)) {
        if (dropped.kind == AsyncPresentWork::kPrepare) {
            OSSafeReleaseNULL(dropped.surface);
            OSSafeReleaseNULL(dropped.memory);
        } else if (dropped.kind == AsyncPresentWork::kOffer) {
            OSSafeReleaseNULL(dropped.memory);
        }
    }
    asyncPresent->slotOwner.reset();
    AsyncPresentResult stale = {};
    while (asyncPresent->fromWorker.pop(stale)) {
        if (stale.kind == AsyncPresentResult::kPrepared)
            releaseAsyncResultRefs(stale);
    }
    if (IOWorkLoop *gateLoop = getWorkLoop(); gateLoop && asyncPresent->gateDoneSource)
        gateLoop->removeEventSource(asyncPresent->gateDoneSource);
    OSSafeReleaseNULL(asyncPresent->workerSource);
    OSSafeReleaseNULL(asyncPresent->workerLoop);
    OSSafeReleaseNULL(asyncPresent->gateDoneSource);
    IOFreeType(asyncPresent, AsyncPresentState);
    asyncPresent = nullptr;
}

static void presentWorkFired(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<NativeLegacyDisplay *>(owner)->presentWorkerRun();
}

static void presentDoneFired(OSObject *owner, IOInterruptEventSource *, int)
{
    NativeLegacyDisplay *self = static_cast<NativeLegacyDisplay *>(owner);
    self->notePass();
    self->drainPresentResults();
    self->kickSwapQueue();
}

void scheduleIdleDirectReadRelease()
{
    publishDirectSlotPins();
    if (!asyncPresent || asyncPresent->slotOwner.releaseNow())
        releaseIdleDirectReadsWorker();
}

// A prepare the gate posted earlier, and has not drained yet, still owns the direct slots.
bool directSlotsLent() const
{
    return asyncPresent && !asyncPresent->slotOwner.gateOwns();
}

void presentWorkerRun()
{
    if (!asyncPresent)
        return;
    AsyncPresentWork work = {};
    while (asyncPresent->toWorker.pop(work)) {
        if (work.kind == AsyncPresentWork::kOffer) {
            if (__atomic_load_n(&asyncPresent->stopping, __ATOMIC_ACQUIRE)) {
                OSSafeReleaseNULL(work.memory);
                continue;
            }
            work.copy.dependencies = work.copy.dependencyCount ? work.tokens : nullptr;
            const int offered = tegra_gm20b_scanout_copy(&work.copy);
            OSSafeReleaseNULL(work.memory);
            if (offered) {
                AsyncPresentResult res = {};
                res.kind = AsyncPresentResult::kOfferFailed;
                res.generation = work.generation;
                res.slotIndex = work.slotIndex;
                res.request = work.request;
                res.offerStatus = offered;
                res.offerEntry = work.entry;
                res.offerIsDirect = work.isDirect;
                res.offerSequence = work.copy.sequence;
                res.kickAt = work.kickAt;
                asyncPresent->fromWorker.push(res);
                if (asyncPresent->gateDoneSource)
                    asyncPresent->gateDoneSource->interruptOccurred(nullptr, nullptr, 0);
            }
            continue;
        }
        if (__atomic_load_n(&asyncPresent->stopping, __ATOMIC_ACQUIRE)) {
            OSSafeReleaseNULL(work.surface);
            OSSafeReleaseNULL(work.memory);
            continue;
        }
        AsyncPresentResult res = {};
        res.kind = AsyncPresentResult::kPrepared;
        static_cast<AsyncPresentMeta &>(res) = static_cast<const AsyncPresentMeta &>(work);
        res.directEntry = kNoBuffer;
        res.blockLog2 = -1;
        if (__atomic_load_n(&asyncPresent->activeGeneration, __ATOMIC_ACQUIRE) == work.generation) {
            res.firstPa = directFirstPa(work.memory);
            surfaceInfoPa(res.firstPa, nullptr, res.blockLog2, res.compressed);
            const bool tiled = res.blockLog2 >= 0;
            res.compressed = tiled && res.compressed;
            res.asScanned = !tiled || res.blockLog2 == static_cast<int>(kScanBlockLog2);
            res.cdeAdmitted = !res.compressed || (res.asScanned && surfaceCdeAdmittedPa(res.firstPa, work.width, work.height));
            if (work.directAllowed && res.asScanned && res.cdeAdmitted) {
                int snapError = 0;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
                res.directEntry = directSlotFor(work.surface, work.memory, work.stride, work.allocation, tiled,
                                                &snapError, true, nullptr, &res.look);
#else
                res.directEntry =
                    directSlotFor(work.surface, work.memory, work.stride, work.allocation, tiled, &snapError);
#endif
                res.snapError = snapError;
                if (res.directEntry != kNoBuffer) {
                    const unsigned k = static_cast<unsigned>(res.directEntry - kSlot0);
                    res.blockLog2 = slots[k].tiled ? static_cast<int>(kScanBlockLog2) : -1;
                    res.cdeAdmitted = !slots[k].compressed || slots[k].cde.enabled();
                    res.directVisible = directSlotVisible(res.directEntry);
                    res.slotWatchReady =
                        directSlotCdeReady(res.directEntry) && scanoutHeld[k] && slots[k].used != scanoutHeldUse[k];
                }
            }
        }
        // The gate gets the slots back only by draining this result. Cannot fail: DirectSlotOwner::kMostOut.
        if (!asyncPresent->fromWorker.push(res))
            panic("SwitchDisplay: the present worker's result queue is full; the gate stopped draining it");
        if (asyncPresent->gateDoneSource)
            asyncPresent->gateDoneSource->interruptOccurred(nullptr, nullptr, 0);
    }
}

void drainPresentResults()
{
    if (!asyncPresent)
        return;
    AsyncPresentResult res = {};
    bool released = false;
    while (asyncPresent->fromWorker.pop(res)) {
        if (res.kind == AsyncPresentResult::kOfferFailed) {
            handleAsyncOfferFailed(res);
            continue;
        }
        if (asyncPresent->slotOwner.drained())
            released = true;
        if (!asyncPresent->pipeline.markPrepared(res.slotIndex, res.generation, res.directEntry,
                                                 res.directEntry != kNoBuffer)) {
            releaseAsyncResultRefs(res);
            continue;
        }
        if (asyncPresent->hasPreparedResult)
            releaseAsyncResultRefs(asyncPresent->preparedResult);
        asyncPresent->preparedResult = res;
        asyncPresent->hasPreparedResult = true;
        publishDirectSlotPins();
    }
    if (released) {
        publishDirectSlotPins();
        releaseIdleDirectReadsWorker();
    }
}

void untakeOffer(const OriginalLegacySwapRequest *request)
{
    if (!request)
        return;
    const uint64_t seq = seqOf(request);
    untake(request);
    frameInfo->pending.cancel(seq);
    frameInfo->tickets.untake(request, seq);
}

void handleAsyncOfferFailed(const AsyncPresentResult &res)
{
    const OriginalLegacySwapRequest *request = res.request;
    if (!gpuScanout || gpuRequest != request)
        return;
    withdrawCompletionFlip();
    cancelGpuDeadline();
    gpuScanout = false;
    gpuRequest = nullptr;
    gpuDirect = kNoBuffer;
    OSSafeReleaseNULL(gpuSource);
    if (!res.offerIsDirect)
        ring.release();
    const bool alreadyRetired = gpuRetired;
    gpuRetired = false;
    asyncPresent->pipeline.markInFlightFailed();
    publishDirectSlotPins();
    scheduleIdleDirectReadRelease();
    const int offered = res.offerStatus;
    if (sourceUnshown(offered, request, res.offerIsDirect ? "direct" : "GPU copy")) {
        planeNextSet = false;
        native_legacy_transfer_observed(kIOReturnAborted, request, 0);
        retireSwapUnshown(request, res.offerIsDirect ? res.offerEntry : kNoBuffer);
        return;
    }
    if (!alreadyRetired) {
        untakeOffer(request);
        cancelAsyncPreparing();
    }
    if (offered == kIOReturnCannotLock) {
        (void)deferSource(request, planeShownUi);
        return;
    }
    if (offered == kIOReturnBusy && tegra_gm20b_scanout_outstanding(nullptr)) {
        (void)deferSource(request, planeShownUi, true);
        return;
    }
    if (offered == TEGRA_SCANOUT_CDE_RETRY) {
        if (!alreadyRetired)
            rekick = true;
        return;
    }
    if (stats)
        ++stGpuDeclined;
    if (!alreadyRetired) {
        gpuBypass = !res.offerIsDirect;
        rekick = true;
    }
}

bool queueAsyncPrepare(const OriginalLegacySwapRequest *request, OSObject *surface, IOMemoryDescriptor *memory,
                       uint64_t stride, uint64_t allocation, uint32_t width, uint32_t height, bool directAllowed,
                       bool gpuCopyAllowed, bool bypass, uint64_t kickAt, bool hasPlaneChange)
{
    if (!asyncPresentReady() || !asyncPresent->pipeline.canQueuePrepare() || !asyncPresent->slotOwner.canPost())
        return false;
    const int slotIndex = asyncPresent->pipeline.queuePrepare(request, kickAt, hasPlaneChange);
    if (slotIndex == switch_display::AsyncPresentPipeline<const OriginalLegacySwapRequest *>::kNone)
        return false;
    AsyncPresentWork work = {};
    work.kind = AsyncPresentWork::kPrepare;
    work.generation = asyncPresent->pipeline.generation();
    work.slotIndex = slotIndex;
    work.request = request;
    work.surface = surface;
    work.memory = memory;
    work.stride = stride;
    work.allocation = allocation;
    work.kickAt = kickAt;
    work.width = width;
    work.height = height;
    work.directAllowed = directAllowed;
    work.gpuCopyAllowed = gpuCopyAllowed;
    work.gpuBypass = bypass;
    publishDirectSlotPins();
    surface->retain();
    memory->retain();
    asyncPresent->slotOwner.posted();
    if (!asyncPresent->toWorker.push(work)) {
        asyncPresent->slotOwner.unposted();
        surface->release();
        memory->release();
        asyncPresent->pipeline.releasePreparing();
        return false;
    }
    asyncPresent->workerSource->interruptOccurred(nullptr, nullptr, 0);
    return true;
}

bool warmDirectSlot(OSObject *surface, IOMemoryDescriptor *memory, uint64_t stride, uint64_t allocation,
                    unsigned &slotIndex) const
{
    const uint32_t pages = static_cast<uint32_t>((allocation + 4095) / 4096);
    for (unsigned k = 0; k < kSlots; ++k) {
        const DirectSlot &s = slots[k];
        if (s.memory == memory && s.surface == surface && s.stride == stride && s.pages == pages && s.firstPa != 0 &&
            scanoutHeld[k] != nullptr && !directSlotPinned(k)) {
            slotIndex = k;
            return true;
        }
    }
    return false;
}

bool pinnedDirectSlot(OSObject *surface, IOMemoryDescriptor *memory) const
{
    for (unsigned k = 0; k < kSlots; ++k) {
        if (slots[k].memory == memory && slots[k].surface == surface && directSlotPinned(k))
            return true;
    }
    return false;
}

// Serves already-mapped direct slots inline on the gate (zero SMMU map/unmap, zero worker hops) while leaving cold
// SMMU mappings and GPU copies to SwitchDisplayPresent.
bool tryWarmDirectPresent(const OriginalLegacySwapRequest *request, OSObject *surface, IOMemoryDescriptor *memory,
                          uint64_t stride, uint64_t allocation, uint32_t width, uint32_t height, uint64_t kickAt,
                          bool &directAvailable)
{
    if (!asyncPresentReady() || asyncPresentBusy() || directSlotsLent())
        return false;
    unsigned k = 0;
    if (!warmDirectSlot(surface, memory, stride, allocation, k))
        return false;
    const addr64_t firstPa = slots[k].firstPa;
    int blockLog2 = -1;
    bool compressed = false;
    surfaceInfoPa(firstPa, slots[k].layout, blockLog2, compressed);
    const bool tiled = blockLog2 >= 0;
    if (tiled && blockLog2 != static_cast<int>(kScanBlockLog2))
        return false;
    if (tiled && compressed && !surfaceCdeAdmittedPa(firstPa, width, height))
        return false;
    bool mapNeeded = false;
    if (offerDirect(request, surface, memory, stride, allocation, width, height, tiled, kickAt, false, &mapNeeded)) {
        if (transferred)
            tryPipelineNextSwap();
        else if (!kickDeferred && latchRetire && firstUntaken())
            rekick = true;
        return true;
    }
    if (!mapNeeded)
        directAvailable = false;
    return false;
}

// Read-only lookahead for swap N+1 while swap N is in flight: pipelines UI-only direct scanout preparation without
// touching planeLayers[] or planeTarget until swap N+1 becomes the active head.
void tryPipelineNextSwap()
{
    if (!latchRetire || !asyncPresentReady() || !asyncPresent->pipeline.canQueuePrepare() ||
        asyncPresent->hasPreparedResult || !directScanChosen() || gpuBypass || landscapeRunHoldsCopy() || hwSuspended ||
        scanoutStopped || landscapeHoldsKicks() || landscapeOn() || planeNextSet || planeOnScreen() || probe.active() ||
        probeRequest || planeProbe.active() || columnScanBusy() || windowProbeHolds() || host1xFlipBusy())
        return;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    if (consoleHolds())
        return;
#endif
    const OriginalLegacySwapRequest *request = firstUntaken();
    if (!request || !isValidated(request) || asyncPresent->pipeline.ownsRequest(request))
        return;
    if (presentNotDue(request, true))
        return;
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(request);
    const uint32_t updated = native_planes::wordAt(bytes, swapUpdated);
    OSObject *effective[native_planes::kLayers];
    memcpy(effective, bytes + swapEffectiveSurfaces, sizeof(effective));
    uint32_t width = 0, height = 0;
    getDisplayDimensions(&width, &height);
    bool present[native_planes::kLayers] = {};
    native_planes::Layer layers[native_planes::kLayers];
    for (unsigned i = 0; i < native_planes::kLayers; ++i) {
        OSObject *e = effective[i] && switch_is_iosurface(effective[i]) ? effective[i] : nullptr;
        if (updated & (1u << i)) {
            present[i] = e != nullptr;
            if (e) {
                if (const native_planes::Layer *cached = validatedLayerOf(request, i, e))
                    layers[i] = *cached;
                else
                    layers[i] = planeLayerOf(bytes, i, e);
            }
        } else if (e == planeLayers[i].surface) {
            present[i] = e != nullptr;
            layers[i] = planeLayers[i].layer;
        } else {
            return;
        }
    }
    const native_planes::Roles roles = native_planes::rolesOf(present, layers, width, height);
    if (roles.ui < 0 || roles.plane >= 0 || roles.second >= 0)
        return;
    OSObject *surface = effective[roles.ui];
    const native_planes::Surface &s = layers[roles.ui].surface;
    if (!surface || !switch_is_iosurface(surface) || !directCandidateSurface(s, surface))
        return;
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    const uint64_t sourceStride = s.stride[0] == 0xffffffffu ? native_legacy_surface_stride(surface) : s.stride[0];
    const uint64_t allocation = s.allocation;
    if (!memory || !switch_is_memory_descriptor(memory) ||
        !native_legacy_surface_bounds(width, height, sourceStride, allocation, memory->getLength()) ||
        s.width < width || s.height < height || !nativeBgra(s.format, s.planes))
        return;
    if (!directSlotsLent()) {
        unsigned warmSlot = 0;
        if (warmDirectSlot(surface, memory, sourceStride, allocation, warmSlot) || pinnedDirectSlot(surface, memory))
            return;
    }
    (void)queueAsyncPrepare(request, surface, memory, sourceStride, allocation, width, height, true, gpuCopy, false,
                            mach_absolute_time(), false);
}

bool enqueueAsyncOffer(const TegraScanoutCopy &copy, const switch_gpu_backing_token *planeTokens,
                       const OriginalLegacySwapRequest *request, IOMemoryDescriptor *memory, int entry, bool isDirect,
                       uint64_t kickAt)
{
    if (!asyncPresentReady())
        return false;
    const int slotIndex = asyncPresent->pipeline.promotePreparedToInFlight();
    if (slotIndex == switch_display::AsyncPresentPipeline<const OriginalLegacySwapRequest *>::kNone)
        return false;
    AsyncPresentWork work = {};
    work.kind = AsyncPresentWork::kOffer;
    work.generation = asyncPresent->pipeline.generation();
    work.slotIndex = slotIndex;
    work.request = request;
    work.memory = memory;
    work.kickAt = kickAt;
    work.copy = copy;
    work.entry = entry;
    work.isDirect = isDirect;
    if (copy.dependencyCount && planeTokens)
        memcpy(work.tokens, planeTokens, copy.dependencyCount * sizeof(work.tokens[0]));
    work.copy.dependencies = nullptr;
    memory->retain();
    if (!asyncPresent->toWorker.push(work)) {
        memory->release();
        asyncPresent->pipeline.markInFlightFailed();
        return false;
    }
    publishDirectSlotPins();
    asyncPresent->workerSource->interruptOccurred(nullptr, nullptr, 0);
    return true;
}

bool submitPreparedOffer(AsyncPresentResult &res, int entry, bool isDirect, uint32_t flags, uint32_t sourceBlockLog2)
{
    TegraScanoutCopy copy;
    initScanoutCopy(copy, res.memory, res.stride, res.allocation, res.width, res.height, isDirect ? kNoBuffer : entry);
    copy.flags = flags;
    copy.sourceBlockHeightLog2 = sourceBlockLog2;
    copy.alsoWritten = planeNextAlsoWritten();
    switch_gpu_backing_token planeTokens[kPlaneDependencies] = {};
    planeNextDependencies(copy, planeTokens);
    const bool armed = armCompletionFlip(entry);
    gpuSequence = copy.sequence;
    gpuSource = res.memory;
    res.memory = nullptr;
    gpuOfferedAt = mach_absolute_time();
    if (!isDirect)
        ring.claim(entry);
    gpuScanout = true;
    armGpuDeadline();
    if (!isDirect)
        native_legacy_swap_stage(1);
    gpuRequest = res.request;
    gpuLength = static_cast<uint64_t>(res.width) * res.height * 4;
    if (isDirect)
        gpuDirect = entry;
    readbackOffer();
    noteTaken(res.request, res.kickAt);
    if (isDirect) {
        if (stats)
            ++stDirect;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        noteDirectShown(entry, res.request);
#endif
    } else if (!latchRetire && retireSwap(res.request, true)) {
        gpuRetired = true;
        native_legacy_early_retires = native_legacy_early_retires + 1;
    }
    if (!enqueueAsyncOffer(copy, planeTokens, res.request, gpuSource, entry, isDirect, res.kickAt)) {
        if (armed)
            withdrawCompletionFlip();
        cancelGpuDeadline();
        if (!isDirect)
            ring.release();
        gpuScanout = false;
        gpuRequest = nullptr;
        if (isDirect)
            gpuDirect = kNoBuffer;
        OSSafeReleaseNULL(gpuSource);
        if (isDirect || !gpuRetired)
            untakeOffer(res.request);
        if (!isDirect)
            gpuRetired = false;
        asyncPresent->pipeline.releasePreparing();
        publishDirectSlotPins();
        return false;
    }
    tryPipelineNextSwap();
    return true;
}

bool dispatchPreparedResult()
{
    if (!asyncPresent || !asyncPresent->hasPreparedResult || asyncPresent->pipeline.hasInFlight())
        return false;
    const auto *slot = asyncPresent->pipeline.preparingSlot();
    if (!slot || slot->stage != switch_display::AsyncPresentStage::Prepared) {
        releaseAsyncResultRefs(asyncPresent->preparedResult);
        asyncPresent->hasPreparedResult = false;
        return false;
    }
    const OriginalLegacySwapRequest *head = consoleReleasedFrame(latchRetire ? firstUntaken() : pendingSwapRequest());
    if (!head || head != asyncPresent->preparedResult.request || !isValidated(head)) {
        cancelAsyncPreparing();
        return false;
    }
    if (hwSuspended || landscapeHoldsKicks() || ((probe.active() || probeRequest) && !releaseProbeHold()) ||
        planeProbe.active() || columnScanBusy() || windowProbeHolds() || host1xFlipBusy()) {
        kickDeferred = true;
        return true;
    }
    const bool pipelined = !slot->hasPlaneChange;
    if (pipelined && asyncPresent->preparedResult.directAllowed && asyncPresent->preparedResult.asScanned &&
        asyncPresent->preparedResult.cdeAdmitted && asyncPresent->preparedResult.directEntry == kNoBuffer &&
        asyncPresent->preparedResult.snapError == 0) {
        cancelAsyncPreparing();
        return false;
    }
    const bool useDirect = asyncPresent->preparedResult.directAllowed && asyncPresent->preparedResult.asScanned &&
                           asyncPresent->preparedResult.cdeAdmitted &&
                           asyncPresent->preparedResult.directEntry != kNoBuffer;
    const bool noSurface = doubleBuffer && (useDirect ? ring.held != kNoBuffer || ring.superseded != kNoBuffer
                                                      : ring.target() == kNoBuffer);
    if (noSurface) {
        if (!kickDeferred) {
            flipWaits = flipWaits + 1;
            if (stats)
                deferredAt = mach_absolute_time();
        }
        deferHead(head, "every scan surface is held");
        return true;
    }
    if (pipelined) {
        if (presentNotDue(head))
            return true;
        PlaneDecision pd;
        planeDecide(head, pd);
        if (pd.waitSlot) {
            deferHead(head, pd.waitWhy, pd.waitCode);
            return true;
        }
        if (!pd.uiNew || pd.blank || pd.ui != asyncPresent->preparedResult.surface) {
            cancelAsyncPreparing();
            return false;
        }
        planeNextSet = pd.planeChange;
        planeNext = pd.set;
    }
    AsyncPresentResult res = asyncPresent->preparedResult;
    asyncPresent->preparedResult = {};
    asyncPresent->hasPreparedResult = false;
    ScopedAsyncResultRefs resGuard{res};
    planeShownUi = res.surface;
    scanReturnKick(res.request, res.memory);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    directLook = res.look;
#endif
    const uint64_t kickAt = res.kickAt;
    if (res.directAllowed && res.asScanned && res.cdeAdmitted) {
        if (res.directEntry == kNoBuffer) {
            if (sourceUnshown(res.snapError, res.request, "direct")) {
                asyncPresent->pipeline.releasePreparing();
                publishDirectSlotPins();
                noteTaken(res.request, kickAt);
                planeNextSet = false;
                native_legacy_transfer_observed(kIOReturnAborted, res.request, 0);
                retireSwapUnshown(res.request, kNoBuffer);
                return true;
            }
            if (res.snapError == -16 || res.snapError == SWITCH_GPU_BACKING_STALE) {
                asyncPresent->pipeline.releasePreparing();
                publishDirectSlotPins();
                (void)deferSource(res.request, planeShownUi);
                return true;
            }
        } else if (res.directEntry == ring.pending || res.directEntry == ring.superseded ||
                   res.directEntry == ring.held) {
            planeNextSet = false;
            asyncPresent->pipeline.releasePreparing();
            publishDirectSlotPins();
            deferHead(res.request, "direct slot is still pending");
            return true;
        } else {
            const bool directVisible = res.directVisible || directSlotVisible(res.directEntry);
            const bool frameVisible =
                directVisible && !planeNextAlsoWritten() && !(planeNextSet && planeFenced(planeNext));
            if (frameVisible &&
                presentDirectVisiblePrepared(res.request, res.directEntry, res.width, res.height, kickAt)) {
                asyncPresent->pipeline.completePreparedDirectVisible();
                publishDirectSlotPins();
                tegra_gm20b_scanout_presented(ticksNs(kickAt));
                rekick = true;
                return true;
            }
            const DirectSlot &directSlot = slots[res.directEntry - kSlot0];
            const bool tiled = res.blockLog2 >= 0;
            const uint32_t cdeFlag = directSlot.compressed ? kScanCdeMode : 0u;
            const uint32_t watch =
                (directSlotCdeReady(res.directEntry) &&
                 (res.slotWatchReady || (planeNextSet && !planeNextAlsoWritten() && directVisible)))
                    ? TEGRA_SCANOUT_COPY_PRODUCER_WATCH
                    : 0u;
            return submitPreparedOffer(res, res.directEntry, true,
                                       TEGRA_SCANOUT_COPY_FENCE_ONLY | watch | cdeFlag |
                                           (tiled ? TEGRA_SCANOUT_COPY_SOURCE_BLOCK : 0u),
                                       tiled ? kScanBlockLog2 : 0u);
        }
    }
    if (res.directAllowed && ring.target() == kNoBuffer) {
        asyncPresent->pipeline.releasePreparing();
        publishDirectSlotPins();
        deferHead(res.request, "no scan surface is free for the frame");
        return true;
    }
    if (res.gpuCopyAllowed && !res.gpuBypass && res.width == kNativeBlockWidth && res.height == kNativeBlockHeight &&
        doubleBuffer) {
        const int target = ring.target();
        if (target != kNoBuffer) {
            return submitPreparedOffer(res, target, false, res.blockLog2 >= 0 ? TEGRA_SCANOUT_COPY_SOURCE_BLOCK : 0,
                                       res.blockLog2 >= 0 ? static_cast<uint32_t>(res.blockLog2) : 0);
        }
    }
    asyncPresent->pipeline.releasePreparing();
    publishDirectSlotPins();
    return kickFallbackAfterPrepare(res);
}
