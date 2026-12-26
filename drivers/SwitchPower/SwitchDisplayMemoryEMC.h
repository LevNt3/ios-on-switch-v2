// SPDX-License-Identifier: BSD-2-Clause-Patent

namespace switch_display_emc {
inline bool isNonRaisingUpdate(const switch_display_memory_head &old, const switch_display_memory_head &next)
{
    if (next.pixel_clock_hz != old.pixel_clock_hz || next.active_width != old.active_width ||
        next.active_height != old.active_height || next.total_width != old.total_width ||
        next.total_height != old.total_height || next.peak_bytes_per_second > old.peak_bytes_per_second)
        return false;
    if (next.bandwidth_envelope && !old.bandwidth_envelope)
        return false;
    for (unsigned i = 0; i != 3; ++i) {
        const auto &a = old.windows[i];
        const auto &b = next.windows[i];
        if (!b.active)
            continue;
        if (!a.active || b.peak_bytes_per_second > a.peak_bytes_per_second ||
            b.required_buffering_bytes > a.required_buffering_bytes ||
            b.latency_buffering_bytes < a.latency_buffering_bytes)
            return false;
    }
    return true;
}
}  // namespace switch_display_emc

// The display's bandwidth demand: the reservation or its first head's plan, and the second head's.
uint64_t SwitchEMC::floorBytes() const
{
    uint64_t bytes = __atomic_load_n(&gDisplayBytes, __ATOMIC_ACQUIRE);
    if (memoryState.owned[0])
        bytes = switch_display::memoryMax(bytes, memoryState.heads[0].peak_bytes_per_second);
    if (memoryState.owned[1])
        bytes = switch_display::add(bytes, memoryState.heads[1].peak_bytes_per_second);
    return bytes;
}

unsigned SwitchEMC::memoryFloor(unsigned first) const
{
    const unsigned bandwidth = switch_display::row(khz, count, floorBytes());
    if (first < bandwidth)
        first = bandwidth;
    return memoryState.floor(khz, count, first, khz[cur]);
}

bool SwitchEMC::programMemory(uint32_t before, uint32_t after, bool force)
{
    if (!memoryState.owned[0] && !memoryState.owned[1])
        return true;
    if (!force && !memoryDirty && memoryAppliedKhz == after)
        return true;
    if (!__atomic_load_n(&memoryQualified, __ATOMIC_ACQUIRE) || !memoryState.program(mcRegs, before, after))
        return false;
    memoryAppliedKhz = after;
    memoryDirty = false;
    __atomic_store_n(&memoryDirtyPublished, false, __ATOMIC_RELEASE);
    return true;
}

void SwitchEMC::publishMemorySnapshot()
{
    const uint32_t seq = __atomic_load_n(&memorySeq, __ATOMIC_RELAXED);
    __atomic_store_n(&memorySeq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    memoryCommitted = memoryState;
    __atomic_store_n(&curPublished, cur, __ATOMIC_RELAXED);
    __atomic_store_n(&memoryDirtyPublished, memoryDirty, __ATOMIC_RELAXED);
    __atomic_store_n(&memorySeq, seq + 2u, __ATOMIC_RELEASE);
    noteRate();
}

IOInterruptState SwitchEMC::lockMemoryPending()
{
    return IOSimpleLockLockDisableInterrupt(memoryPendingLock);
}

void SwitchEMC::unlockMemoryPending(IOInterruptState state)
{
    IOSimpleLockUnlockEnableInterrupt(memoryPendingLock, state);
}

int SwitchEMC::applyMemoryLocked(const switch_display_memory_head &request)
{
    int error = __atomic_load_n(&memoryQualified, __ATOMIC_ACQUIRE) ? 0 : -95;
    if (request.head > 1)
        error = -22;
    if (!error && !memoryState.same(request)) {
        if (!fixed && !governing && !memoryState.owned[0] && !memoryState.owned[1]) {
            unsigned liveKhz = 0;
            if (!tegra_bpmp_emc_get(&liveKhz)) {
                const unsigned liveRow = reconcileRate(liveKhz);
                if (liveRow < count && liveRow != cur) {
                    cur = liveRow;
                    __atomic_store_n(&curPublished, cur, __ATOMIC_RELEASE);
                    noteRate();
                    programGpuMc(khz[cur]);
                }
            }
        }
        const auto old = memoryState;
        auto next = old;
        next.heads[request.head] = request;
        next.owned[request.head] = true;
        uint64_t bytes =
            next.owned[0] ? next.heads[0].peak_bytes_per_second : __atomic_load_n(&gDisplayBytes, __ATOMIC_ACQUIRE);
        if (next.owned[1])
            bytes = switch_display::add(bytes, next.heads[1].peak_bytes_per_second);
        unsigned floor = switch_display::row(khz, count, bytes);
        while (floor < count) {
            switch_display::MemoryPlan plans[2];
            if (next.calculate(khz[floor], plans))
                break;
            ++floor;
        }
        if (floor >= count) {
            error = -28;
        } else if (floor > cur) {
            if (const SwitchEMCMove move = moveTo(floor, SWITCH_EMC_REASON_DISPLAY_MEMORY); !move)
                error = move.why == SwitchEMCMove::kAsleep ? kSwitchEMCAsleep : -28;
        }
        if (!error) {
            memoryState = next;
            memoryDirty = true;
            __atomic_store_n(&memoryDirtyPublished, true, __ATOMIC_RELEASE);
            if (!programMemory(khz[cur], khz[cur], true)) {
                memoryState = old;
                memoryDirty = true;
                __atomic_store_n(&memoryDirtyPublished, true, __ATOMIC_RELEASE);
                (void)programMemory(khz[cur], khz[cur], true);
                error = -28;
            } else {
                publishMemorySnapshot();
                if (!request.head)
                    __atomic_store_n(&gDisplayBytes, request.peak_bytes_per_second, __ATOMIC_RELEASE);
                if (governing)
                    program();
            }
        }
    }
    return error;
}

void SwitchEMC::drainPendingMemory(unsigned skipHead)
{
    if (!__atomic_load_n(&memoryPendingMask, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&memorySignalQueued, __ATOMIC_ACQUIRE))
        return;
    switch_display_memory_head queued[2] = {};
    uint32_t mask = 0;
    const IOInterruptState state = lockMemoryPending();
    mask = memoryPendingMask;
    __atomic_store_n(&memorySignalQueued, false, __ATOMIC_RELEASE);
    if (skipHead < 2) {
        mask &= ~(1u << skipHead);
        __atomic_store_n(&memoryPendingMask, 0u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&memoryPendingMask, 0u, __ATOMIC_RELEASE);
    }
    for (unsigned head = 0; head != 2; ++head) {
        if (mask & (1u << head))
            queued[head] = memoryPendingHeads[head];
    }
    unlockMemoryPending(state);
    for (unsigned head = 0; head != 2; ++head) {
        if (mask & (1u << head))
            (void)applyMemoryLocked(queued[head]);
    }
}

IOReturn SwitchEMC::memoryAction(OSObject *owner, void *argument, void *result, void *, void *)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    const auto &request = *static_cast<const switch_display_memory_head *>(argument);
    self->drainPendingMemory(request.head);
    *static_cast<int *>(result) = self->applyMemoryLocked(request);
    return kIOReturnSuccess;
}

int SwitchEMC::reserveMemory(const switch_display_memory_head &request)
{
    if (request.head > 1)
        return -22;
    if (!__atomic_load_n(&memoryQualified, __ATOMIC_ACQUIRE))
        return -95;
    const uint32_t headBit = 1u << request.head;
    const uint32_t pendingMask = __atomic_load_n(&memoryPendingMask, __ATOMIC_ACQUIRE);
    switch_display::MemoryState snap;
    unsigned curRow = 0;
    bool dirtySnap = true;
    bool snapValid = false;
    const uint32_t seq0 = __atomic_load_n(&memorySeq, __ATOMIC_ACQUIRE);
    if ((seq0 & 1u) == 0) {
        snap = memoryCommitted;
        curRow = __atomic_load_n(&curPublished, __ATOMIC_RELAXED);
        dirtySnap = __atomic_load_n(&memoryDirtyPublished, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        snapValid = (__atomic_load_n(&memorySeq, __ATOMIC_RELAXED) == seq0);
    }
    if (snapValid && !(pendingMask & headBit) && snap.same(request))
        return 0;
    if (snapValid && !(pendingMask & headBit) && !fixed && !dirtySnap && snap.owned[request.head] && curRow < count &&
        switch_display_emc::isNonRaisingUpdate(snap.heads[request.head], request)) {
        auto next = snap;
        next.heads[request.head] = request;
        next.owned[request.head] = true;
        uint64_t bytes =
            next.owned[0] ? next.heads[0].peak_bytes_per_second : __atomic_load_n(&gDisplayBytes, __ATOMIC_ACQUIRE);
        if (next.owned[1])
            bytes = switch_display::add(bytes, next.heads[1].peak_bytes_per_second);
        unsigned floor = switch_display::row(khz, count, bytes);
        while (floor < count) {
            switch_display::MemoryPlan plans[2];
            if (next.calculate(khz[floor], plans))
                break;
            ++floor;
        }
        switch_display::MemoryPlan curPlans[2];
        if (floor <= curRow && next.calculate(khz[curRow], curPlans)) {
            const IOInterruptState state = lockMemoryPending();
            memoryPendingHeads[request.head] = request;
            __atomic_store_n(&memoryPendingMask, memoryPendingMask | headBit, __ATOMIC_RELEASE);
            const bool kick = !memorySignalQueued;
            __atomic_store_n(&memorySignalQueued, true, __ATOMIC_RELEASE);
            if (kick)
                signalMemory();
            unlockMemoryPending(state);
            return 0;
        }
    }
    int error = 0;
    loop->runAction(memoryAction, this, const_cast<switch_display_memory_head *>(&request), &error);
    return error;
}

// A rate change left the held plan uncovered at `runningKhz` (0: not known): that programming fails, one line. The heads
// stay as the display holds them and admission stays on; the plan is programmed again at the next rate that carries it
// (MemoryState::transition plans a move away from an uncovered rate by where it goes) or at the next request.
void SwitchEMC::uncoveredDisplayMemory(uint32_t runningKhz, const char *why)
{
    os_log_error(OS_LOG_DEFAULT,
                 "SwitchEMC: display memory plan (heads %s, %llu MB/s) does not cover %u kHz: %s; programmed at the "
                 "next rate or request that carries it",
                 memoryState.owned[0] && memoryState.owned[1] ? "0 and 1"
                 : memoryState.owned[1]                       ? "1"
                                                              : "0",
                 static_cast<unsigned long long>(floorBytes() / 1000000), runningKhz, why);
    memoryDirty = true;
    __atomic_store_n(&memoryDirtyPublished, true, __ATOMIC_RELEASE);
}

extern "C" int switch_emc_display_memory_reserve(const switch_display_memory_head *request)
{
    if (!request)
        return -22;
    SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE);
    return emc ? emc->reserveMemory(*request) : -19;
}

extern "C" int switch_emc_display_memory_ready(void)
{
    const SwitchEMC *emc = __atomic_load_n(&gEMC, __ATOMIC_ACQUIRE);
    return emc && emc->displayMemoryReady();
}
