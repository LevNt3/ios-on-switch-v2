// SPDX-License-Identifier: BSD-2-Clause-Patent
switch_display::Reservation displayBandwidth;
switch_display::AdmissionEnvelope planeAdmission;
switch_display::MemoryEnvelope displayMemory;

#if defined(KERNEL) || defined(SWITCH_DISPLAY_ASYNC_EMC)
struct DisplayMemoryAsync {
    IOSimpleLock *lock;
    thread_call_t call;
    switch_display_memory_head desired;
    switch_display_memory_head committed;
    switch_display_memory_head refused;
    bool desiredValid;
    bool committedValid;
    bool refusedValid;
    bool scheduled;
    bool stopping;
    bool suspending;
    int lastError;
};

static inline DisplayMemoryAsync displayMemoryAsync = {};

static bool displayMemoryHeadSame(const switch_display_memory_head &a, const switch_display_memory_head &b)
{
    return switch_display::MemoryEnvelope::same(a, b);
}

static bool displayMemoryHeadCovers(const switch_display_memory_head &held, const switch_display_memory_head &need)
{
    if (held.head != need.head || held.pixel_clock_hz != need.pixel_clock_hz ||
        held.active_width != need.active_width || held.active_height != need.active_height ||
        held.total_width != need.total_width || held.total_height != need.total_height ||
        held.peak_bytes_per_second < need.peak_bytes_per_second)
        return false;
    for (unsigned i = 0; i != 3; ++i) {
        const auto &h = held.windows[i], &n = need.windows[i];
        if (!n.active)
            continue;
        if (!h.active || h.peak_bytes_per_second < n.peak_bytes_per_second ||
            h.required_buffering_bytes < n.required_buffering_bytes ||
            h.latency_buffering_bytes < n.latency_buffering_bytes)
            return false;
    }
    return true;
}

bool startDisplayMemoryWorker()
{
    if (displayMemoryAsync.lock && displayMemoryAsync.call)
        return true;
    using Self = decltype(this);
    if (!displayMemoryAsync.lock)
        displayMemoryAsync.lock = IOSimpleLockAlloc();
    if (displayMemoryAsync.lock && !displayMemoryAsync.call) {
        displayMemoryAsync.call = thread_call_allocate_with_options(
            [](thread_call_param_t owner, thread_call_param_t) {
                auto *self = static_cast<Self>(owner);
                self->displayMemoryWorkerRun();
                self->release();
            },
            this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    }
    if (displayMemoryAsync.lock) {
        IOSimpleLockLock(displayMemoryAsync.lock);
        displayMemoryAsync.stopping = false;
        displayMemoryAsync.suspending = false;
        IOSimpleLockUnlock(displayMemoryAsync.lock);
    }
    return displayMemoryAsync.lock != nullptr && displayMemoryAsync.call != nullptr;
}

void invalidateDisplayMemoryWorker()
{
    if (!displayMemoryAsync.lock)
        return;
    IOSimpleLockLock(displayMemoryAsync.lock);
    displayMemoryAsync.committedValid = false;
    displayMemoryAsync.refusedValid = false;
    displayMemoryAsync.desiredValid = false;
    IOSimpleLockUnlock(displayMemoryAsync.lock);
}

void quiesceDisplayMemoryWorkerForSuspend()
{
    if (!displayMemoryAsync.lock)
        return;
    IOSimpleLockLock(displayMemoryAsync.lock);
    displayMemoryAsync.suspending = true;
    displayMemoryAsync.desiredValid = false;
    IOSimpleLockUnlock(displayMemoryAsync.lock);
    if (displayMemoryAsync.call && thread_call_cancel_wait(displayMemoryAsync.call)) {
        IOSimpleLockLock(displayMemoryAsync.lock);
        displayMemoryAsync.scheduled = false;
        IOSimpleLockUnlock(displayMemoryAsync.lock);
        release();
    }
}

void resumeDisplayMemoryWorkerAfterResume()
{
    if (!displayMemoryAsync.lock)
        return;
    IOSimpleLockLock(displayMemoryAsync.lock);
    displayMemoryAsync.suspending = false;
    displayMemoryAsync.committedValid = false;
    displayMemoryAsync.refusedValid = false;
    IOSimpleLockUnlock(displayMemoryAsync.lock);
}

void stopDisplayMemoryWorker()
{
    if (displayMemoryAsync.lock) {
        IOSimpleLockLock(displayMemoryAsync.lock);
        displayMemoryAsync.stopping = true;
        displayMemoryAsync.desiredValid = false;
        IOSimpleLockUnlock(displayMemoryAsync.lock);
    }
    if (displayMemoryAsync.call) {
        if (thread_call_cancel_wait(displayMemoryAsync.call)) {
            if (displayMemoryAsync.lock) {
                IOSimpleLockLock(displayMemoryAsync.lock);
                displayMemoryAsync.scheduled = false;
                IOSimpleLockUnlock(displayMemoryAsync.lock);
            }
            release();
        }
        thread_call_free(displayMemoryAsync.call);
        displayMemoryAsync.call = nullptr;
    }
    if (displayMemoryAsync.lock) {
        IOSimpleLockFree(displayMemoryAsync.lock);
        displayMemoryAsync.lock = nullptr;
    }
    displayMemoryAsync = {};
}

// Off Display's workloop: applies desired EMC reservations and kicks the swap queue on commit.
void displayMemoryWorkerRun()
{
    for (;;) {
        switch_display_memory_head request = {};
        IOSimpleLockLock(displayMemoryAsync.lock);
        if (!displayMemoryAsync.desiredValid || displayMemoryAsync.stopping || displayMemoryAsync.suspending) {
            displayMemoryAsync.scheduled = false;
            IOSimpleLockUnlock(displayMemoryAsync.lock);
            return;
        }
        request = displayMemoryAsync.desired;
        displayMemoryAsync.desiredValid = false;
        IOSimpleLockUnlock(displayMemoryAsync.lock);

        const int error = (switch_emc_display_memory_reserve)(&request);

        bool again = false;
        bool notify = false;
        IOSimpleLockLock(displayMemoryAsync.lock);
        if (!error) {
            displayMemoryAsync.committed = request;
            displayMemoryAsync.committedValid = true;
            displayMemoryAsync.refusedValid = false;
            displayMemoryAsync.lastError = 0;
            notify = !displayMemoryAsync.stopping && !displayMemoryAsync.suspending;
        } else {
            displayMemoryAsync.refused = request;
            displayMemoryAsync.refusedValid = true;
            displayMemoryAsync.lastError = error;
        }
        again = displayMemoryAsync.desiredValid && !displayMemoryAsync.stopping && !displayMemoryAsync.suspending;
        if (!again)
            displayMemoryAsync.scheduled = false;
        IOSimpleLockUnlock(displayMemoryAsync.lock);

        if (notify) {
            using Self = decltype(this);
            if (auto *loop = getWorkLoop()) {
                loop->runAction(
                    [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                        auto *self = static_cast<Self>(owner);
                        if (self->kickDeferred) {
                            self->kickDeferred = false;
                            self->kickSwapQueue();
                        }
                        return kIOReturnSuccess;
                    },
                    this);
            }
        }
        if (!again)
            return;
    }
}

void enqueueDisplayMemoryLocked(const switch_display_memory_head &head, bool &schedule)
{
    displayMemoryAsync.desired = head;
    displayMemoryAsync.desiredValid = true;
    displayMemoryAsync.refusedValid = false;
    if (!displayMemoryAsync.scheduled) {
        displayMemoryAsync.scheduled = true;
        retain();
        schedule = true;
    }
}

int reserveDisplayMemory(const switch_display_memory_head *head)
{
    if (!head)
        return -22;
    if (!startDisplayMemoryWorker())
        return -12;
    const bool raising = head->bandwidth_envelope != 0u;
    bool schedule = false;
    int result = 0;
    IOSimpleLockLock(displayMemoryAsync.lock);
    if (displayMemoryAsync.stopping || displayMemoryAsync.suspending) {
        result = -16;
    } else if (raising) {
        if (displayMemoryAsync.committedValid && displayMemoryHeadCovers(displayMemoryAsync.committed, *head)) {
            result = 0;
        } else if (displayMemoryAsync.refusedValid && displayMemoryHeadSame(displayMemoryAsync.refused, *head)) {
            result = displayMemoryAsync.lastError ? displayMemoryAsync.lastError : -1;
        } else {
            enqueueDisplayMemoryLocked(*head, schedule);
            result = -11;
        }
    } else {
        if (!displayMemoryAsync.committedValid || !displayMemoryHeadSame(displayMemoryAsync.committed, *head))
            enqueueDisplayMemoryLocked(*head, schedule);
        result = 0;
    }
    IOSimpleLockUnlock(displayMemoryAsync.lock);
    if (schedule && thread_call_enter(displayMemoryAsync.call))
        release();
    return result;
}
bool displayMemoryAsyncNeedsRetry() const
{
    if (!displayMemoryAsync.lock)
        return false;
    IOSimpleLockLock(displayMemoryAsync.lock);
    const bool retry = !displayMemoryAsync.committedValid && displayMemoryAsync.refusedValid &&
                       !displayMemoryAsync.desiredValid && !displayMemoryAsync.scheduled &&
                       !displayMemoryAsync.stopping && !displayMemoryAsync.suspending;
    IOSimpleLockUnlock(displayMemoryAsync.lock);
    return retry;
}

int reserveDisplayMemorySync(const switch_display_memory_head *head)
{
    if (!head)
        return -22;
    if (!startDisplayMemoryWorker())
        return -12;
    IOSimpleLockLock(displayMemoryAsync.lock);
    const bool blocked = displayMemoryAsync.stopping || displayMemoryAsync.suspending;
    IOSimpleLockUnlock(displayMemoryAsync.lock);
    if (blocked)
        return -16;
    const int error = (switch_emc_display_memory_reserve)(head);
    IOSimpleLockLock(displayMemoryAsync.lock);
    if (!error) {
        displayMemoryAsync.committed = *head;
        displayMemoryAsync.committedValid = true;
        displayMemoryAsync.refusedValid = false;
        displayMemoryAsync.desiredValid = false;
        displayMemoryAsync.lastError = 0;
    } else {
        displayMemoryAsync.refused = *head;
        displayMemoryAsync.refusedValid = true;
        displayMemoryAsync.lastError = error;
    }
    IOSimpleLockUnlock(displayMemoryAsync.lock);
    return error;
}
#else
int reserveDisplayMemory(const switch_display_memory_head *head)
{
    return (switch_emc_display_memory_reserve)(head);
}

int reserveDisplayMemorySync(const switch_display_memory_head *head)
{
    return (switch_emc_display_memory_reserve)(head);
}
#endif

switch_display::Demand planeDemand(const native_planes::Image &image)
{
    switch_display::Demand demand = {image.position & 0xffff, image.position >> 16, image.size & 0xffff,
                                     image.size >> 16,
                                     uint64_t(displayMemory.pixelClock()) * native_planes::fetchBytesPerPixel(image)};
    const uint32_t sourceWidth = (image.prescaled & 0xffff) / native_planes::prescaledBytesPerPixel(image);
    demand.bytesPerSecond = switch_display::scaled(demand.bytesPerSecond, sourceWidth, demand.width);
    demand.bytesPerSecond = switch_display::scaled(demand.bytesPerSecond, image.prescaled >> 16, demand.height);
    return demand;
}

bool planeMemory(const native_planes::Image &image, switch_display_memory_window &out, bool conversion)
{
    out = {};
    if (!image.visible)
        return true;
    const auto demand = planeDemand(image);
    // Under SCAN_COLUMN PRESCALED_SIZE holds the source's height (H, bytes) and width (V): L4T's memory window takes
    // the source rectangle as it lies in memory (t21x/bandwidth.c calc_disp_params).
    const bool rotated = (image.options & switch_landscape::kScanColumn) != 0;
    const uint32_t lineSamples = (image.prescaled & 0xffff) / (image.yuv ? 1 : 4), lines = image.prescaled >> 16;
    if (!switch_display::memoryWindow(out, demand.bytesPerSecond, rotated ? lines : lineSamples,
                                      rotated ? lineSamples : lines, demand.width, demand.height, image.yuv,
                                      !image.surfaceKind, rotated))
        return false;
    if (conversion) {
        switch_display_memory_window rgb = {};
        const uint64_t bytes =
            image.yuv ? switch_display::add(demand.bytesPerSecond, demand.bytesPerSecond) : demand.bytesPerSecond;
        if (!switch_display::memoryWindow(rgb, bytes, demand.width, demand.height, demand.width, demand.height, false,
                                          true, false))
            return false;
        switch_display::mergeMemoryWindow(out, rgb);
    }
    return true;
}

static int bandwidthRecorded(uint64_t)
{
    return 0;
}

uint64_t planeBandwidth(const PlaneSet &p)
{
    uint32_t width = 0, height = 0;
    getDisplayDimensions(&width, &height);
    switch_display::Demand demand[3] = {{0, 0, width, height, uint64_t(displayMemory.pixelClock()) * 4}, {}, {}};
    for (unsigned window = 0; window != 2; ++window)
        if (p.window[window].on)
            demand[window + 1] = planeDemand(p.window[window].image);
    return switch_display::peak(demand, 3);
}

uint64_t planeAdmissionDemand(const native_planes::Image &image)
{
    const uint64_t bytes = planeDemand(image).bytesPerSecond;
    return image.yuv ? switch_display::add(bytes, bytes) : bytes;
}

// Window A's memory plan at scanout setup, first latch and SC7 resume, so the boot chain's latency allowance and PTSA
// do not stay until the first overlay. An overlay's own admission, arming or retirement owns the plan.
void applyUiMemoryPlan()
{
    if (!memoryAdmissionReady() || !planeWindowIdle())
        return;
    if (displayMemory.holding()) {
#if defined(KERNEL) || defined(SWITCH_DISPLAY_ASYNC_EMC)
        if (displayMemoryAsyncNeedsRetry()) {
            const switch_display_memory_head head = displayMemory.reservation();
            (void)reserveDisplayMemory(&head);
        }
#endif
        return;
    }
    int error = 0;
    if (displayMemory.applyUiAlone([this, &error](const switch_display_memory_head *head) {
            error = reserveDisplayMemory(head);
            return error;
        })) {
        IOLog("SwitchDisplay: memory plan for window A alone applied (%llu bytes/s)\n",
              static_cast<unsigned long long>(displayMemory.reservation().peak_bytes_per_second));
        return;
    }
    IOLog("SwitchDisplay: memory plan for window A alone refused (%d): its latency allowance and PTSA stay as the boot "
          "chain left them until an overlay's plan\n",
          error);
}

bool memoryAdmissionReady() const
{
    return displayMemory.ready() && switch_emc_display_memory_ready();
}

// Never refuses a swap (a refused swap comes back every frame): window A alone scans as the firmware set it up and needs
// no admission, and a detached layer whose admission fails here is dropped when its overlay set is armed (planeStage).
void admitPlaneBandwidth(const bool present[native_planes::kLayers], const native_planes::Layer *layers, uint32_t width,
                         uint32_t height)
{
    bool overlay = false;
    for (unsigned layer = 0; layer != native_planes::kLayers; ++layer)
        overlay = overlay || (present[layer] && !native_planes::isUi(layers[layer], width, height));
    if (overlay && memoryAdmissionReady())
        (void)validatePlaneBandwidth(present, layers, width, height);
}

bool validatePlaneBandwidth(const bool present[native_planes::kLayers], const native_planes::Layer *layers,
                            uint32_t width, uint32_t height)
{
    uint64_t updated[4] = {}, active[2] = {};
    switch_display_memory_window memoryUpdated[4] = {}, memoryActive[2] = {};
    for (unsigned layer = 0; layer != native_planes::kLayers; ++layer) {
        if (!present[layer])
            continue;
        native_planes::Image image;
        if (!native_planes::imageOf(layers[layer], width, height, image))
            return false;
        if (image.visible) {
            updated[layer] = planeAdmissionDemand(image);
            if (!planeMemory(image, memoryUpdated[layer], true))
                return false;
        }
    }
    const int states[] = {planeLatch.active, planeLatch.armed, planeLatch.superseded};
    for (int state : states) {
        if (state < 0)
            continue;
        const auto &set = planeSetOf(state);
        for (unsigned window = 0; window != 2; ++window)
            if (set.window[window].on) {
                switch_display_memory_window memory = {};
                if (!planeMemory(set.window[window].image, memory, true))
                    return false;
                switch_display::mergeMemoryWindow(memoryActive[window], memory);
                const uint64_t bytes = planeAdmissionDemand(set.window[window].image);
                if (bytes > active[window])
                    active[window] = bytes;
            }
    }
    // Updated masks omit inherited layers. Reserve any two accepted streams, including a later RGB conversion,
    // until the complete accepted queue retires; bank reassignment cannot introduce a new demand at arm time.
    return planeAdmission.admit(updated, active, uint64_t(displayMemory.pixelClock()) * 4, [&](uint64_t bytes) {
        return displayMemory.admit(memoryUpdated, memoryActive, bytes, [this](const switch_display_memory_head *head) {
            return reserveDisplayMemory(head);
        }) && displayBandwidth.raise(bytes, bandwidthRecorded);
    });
}

// The memory windows A, B and C need while `set` is scanned.
bool planeWindowsMemory(const PlaneSet &set, switch_display_memory_window memory[3])
{
    memory[0] = memory[1] = memory[2] = {};
    memory[switch_landscape::windowsOf(set.landscape).ui] = displayMemory.uiWindow();
    for (unsigned index = 0; index != 2; ++index)
        if (set.window[index].on && !planeMemory(set.window[index].image, memory[planeWindowOf(set, index)], false))
            return false;
    return true;
}

bool planeReserveBandwidth(const PlaneSet &p, bool sync = false)
{
    if (!p.on() && p.landscape == landscapeOn())
        return true;
    uint32_t width = 0, height = 0;
    getDisplayDimensions(&width, &height);
    const switch_display::Demand ui = {0, 0, width, height, uint64_t(displayMemory.pixelClock()) * 4};
    switch_display::Demand windows[2][4] = {};
    switch_display_memory_window memory[3] = {};
    unsigned count = 0;
    const int ids[] = {planeLatch.active, planeLatch.armed, planeLatch.superseded};
    const PlaneSet *states[] = {&p, &planeSetOf(ids[0]), &planeSetOf(ids[1]), &planeSetOf(ids[2])};
    for (const auto *state : states) {
        for (unsigned window = 0; window != 2; ++window)
            if (state->window[window].on)
                windows[window][count] = planeDemand(state->window[window].image);
        if (count == 0 || count == 1 || ids[count - 1] >= 0) {
            switch_display_memory_window candidate[3];
            if (!planeWindowsMemory(*state, candidate))
                return false;
            for (unsigned w = 0; w != 3; ++w)
                switch_display::mergeMemoryWindow(memory[w], candidate[w]);
        }
        ++count;
    }
    const uint64_t bytes = switch_display::transitionPeak(ui, windows[0], count, windows[1], count);
    return displayMemory.armWindows(memory, bytes, [this, sync](const switch_display_memory_head *head) {
        return sync ? reserveDisplayMemorySync(head) : reserveDisplayMemory(head);
    }) && displayBandwidth.raise(bytes, bandwidthRecorded);
}

void planeRetireBandwidth()
{
    if (planeRecovering || planeLatch.requested() || planeHeldSet || gpuScanout || firstUntaken())
        return;
    for (bool pending : entryPlaneSet)
        if (pending)
            return;
    planeRetireBandwidthTo();
}

// Down to what the latched windows B and C scan now.
void planeRetireBandwidthTo()
{
    const auto &active = planeSetOf(planeLatch.active);
    switch_display_memory_window memory[3] = {};
    if (!planeWindowsMemory(active, memory))
        return;
    const uint64_t bytes = planeBandwidth(active);
    if (displayMemory.retireWindows(memory, bytes,
                                    [this](const switch_display_memory_head *head) {
                                        return reserveDisplayMemory(head);
                                    }) &&
        displayBandwidth.retire(bytes, bandwidthRecorded))
        planeAdmission.clear();
}
