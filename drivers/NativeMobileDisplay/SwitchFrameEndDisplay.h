// SPDX-License-Identifier: BSD-2-Clause-Patent
// DC A's frame end between its primary filter and the gate: INT_MASK's FRAME_END routing, the filter, and what it hands
// the frame-end action: per-cause counts only the filter writes, which the action compares with the counts it handled.
// Included in the class body (and in the host harness). Its words are static, as the completion flip's: the instance
// is at the 16 KiB a kalloc_type class may have, and only the primary display runs the frame end.

// FRAME_END's INT_MASK bit as last written while the scanout is live: set under intMaskLock by whoever unmasks it (the
// masked->unmasked edge, any context), cleared only by the gate (the idle mask, a stopped or suspended scanout, the
// stop). The gate reading it set knows FRAME_END stays unmasked until the gate itself masks it, so the kick takes no lock.
struct DcIntMaskState {
    bool intMaskLive;
    bool hwClocked;
    bool hwSuspended;
    bool scanoutStopped;
    uint32_t intMask;
};

static constexpr uint32_t kVPulse3Int = 1u << 4;
static inline DcIntMaskState intMaskState = {};
static inline bool frameEndUnmasked = false;
static inline bool vpulse3Armed = false;
static inline uint64_t fePeriodMeasured = 0;
static inline switch_timed_present::PeriodEstimator fePeriodEstimator = {};
static inline uint32_t intMaskTakes = 0;  // debug kernels: intMaskLock's takes (counted under it), for the stats line
static inline uint32_t vblankSeq = 0;     // seqlock (odd while vblankFilter writes vblankTime/vblankContinuous)
static inline uint32_t feDropGen = 0, feSeenDropGen = 0;

static uint32_t vpulse3Mask()
{
    return __atomic_load_n(&vpulse3Armed, __ATOMIC_ACQUIRE) ? kVPulse3Int : 0u;
}

void noteIntMaskLock()
{
    if (stats)
        __atomic_store_n(&intMaskTakes, __atomic_load_n(&intMaskTakes, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELAXED);
}

void syncIntMaskStateLocked()
{
    __atomic_store_n(&hwSuspended, intMaskState.hwSuspended, __ATOMIC_RELEASE);
    __atomic_store_n(&scanoutStopped, intMaskState.scanoutStopped, __ATOMIC_RELEASE);
    intMaskLive = intMaskState.intMaskLive;
    const bool unmasked = (intMaskState.intMask & kFrameEndInt) != 0u && intMaskState.intMaskLive &&
                          intMaskState.hwClocked && !intMaskState.hwSuspended && !intMaskState.scanoutStopped;
    __atomic_store_n(&frameEndUnmasked, unmasked, __ATOMIC_RELEASE);
}

void noteFrameEndMask(uint32_t mask)
{
    intMaskState.intMask = mask;
    syncIntMaskStateLocked();
}

void intMaskStart(uint32_t mask)
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    intMaskState.intMaskLive = true;
    intMaskState.hwClocked = true;
    intMaskState.hwSuspended = false;
    intMaskState.scanoutStopped = false;
    syncIntMaskStateLocked();
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
    __atomic_store_n(&gPanicRestore.hwSuspended, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanicRestore.hwClocked, true, __ATOMIC_RELEASE);
    writeIntMask(~0u, mask);
}

void setIntMaskScanoutStopped(bool stopped)
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    intMaskState.scanoutStopped = stopped;
    syncIntMaskStateLocked();
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
}

// Under the gate.
void writeIntMask(uint32_t clear, uint32_t set)
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    noteIntMaskLock();
    uint32_t mask = (intMaskState.intMask & ~clear) | set;
    if (intMaskState.hwClocked && !intMaskState.hwSuspended) {
        mask = (dc[kDcIntMask] & ~clear) | set;
        dc[kDcIntMask] = mask;
    }
    noteFrameEndMask(mask);
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
}

// Any context (non-sleeping): a stopped or powered-down scanout gives no frame end; setScanout unmasks it at restart.
// INT_ENABLE keeps FRAME_END latching while masked, so a stale latched bit is cleared before unmasking.
void unmaskFrameEnd()
{
    bool woke = false;
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    noteIntMaskLock();
    if (intMaskState.intMaskLive && intMaskState.hwClocked && !intMaskState.hwSuspended &&
        !intMaskState.scanoutStopped) {
        const uint32_t want = kFrameEndInt | vpulse3Mask();
        const uint32_t cur = dc[kDcIntMask];
        if ((cur & want) != want) {
            dc[kDcIntStatus] = want & ~cur;
            const uint32_t mask = cur | want;
            dc[kDcIntMask] = mask;
            intMaskState.intMask = mask;
            woke = !(cur & kFrameEndInt);
        }
        __atomic_store_n(&frameEndUnmasked, true, __ATOMIC_RELEASE);
    }
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
    if (woke)
        noteFrameEndWake();
}

// The kick's first step (under the gate): every display job starts there and some wait for a frame end.
void kickUnmaskFrameEnd()
{
    if (!__atomic_load_n(&frameEndUnmasked, __ATOMIC_RELAXED))
        unmaskFrameEnd();
}

// Under the gate, at a frame end with nothing waiting for the next: masked unless a hold is out. A holder increments
// gFrameEndHolds before it takes this lock, so a hold this reads as absent unmasks again after it.
void maskIdleFrameEnd()
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    noteIntMaskLock();
    if (!__atomic_load_n(&gFrameEndHolds, __ATOMIC_ACQUIRE)) {
        const uint32_t clear = kFrameEndInt | vpulse3Mask();
        if (intMaskState.intMaskLive && intMaskState.hwClocked && !intMaskState.hwSuspended) {
            const uint32_t mask = dc[kDcIntMask] & ~clear;
            dc[kDcIntMask] = mask;
            intMaskState.intMask = mask;
        } else {
            intMaskState.intMask &= ~clear;
        }
        __atomic_store_n(&frameEndUnmasked, false, __ATOMIC_RELEASE);
    }
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
}

// SC7 suspend, before DC A clocks gate: prevent any foreign-context INT_MASK or panic-restore MMIO while unclocked.
void suspendIntMask()
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    intMaskState.intMaskLive = false;
    intMaskState.hwClocked = false;
    intMaskState.hwSuspended = true;
    intMaskState.scanoutStopped = true;
    intMaskState.intMask = 0;
    syncIntMaskStateLocked();
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
    __atomic_store_n(&gPanicRestore.hwSuspended, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanicRestore.hwClocked, false, __ATOMIC_RELEASE);
#if defined(__aarch64__)
    __asm__ volatile("dmb ish" ::: "memory");
#endif
}

// SC7 resume, after DC A is clocked and configured, before enabling vblankSource.
void resumeIntMask(uint32_t mask)
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    intMaskState.hwClocked = true;
    intMaskState.hwSuspended = false;
    intMaskState.intMaskLive = true;
    intMaskState.scanoutStopped = true;
    syncIntMaskStateLocked();
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
    __atomic_store_n(&gPanicRestore.hwSuspended, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanicRestore.hwClocked, true, __ATOMIC_RELEASE);
    writeIntMask(~0u, mask);
}

// Under the gate, with the lock, as the stop takes INT_MASK from the display.
void intMaskDead()
{
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(intMaskLock);
    intMaskState.intMaskLive = false;
    intMaskState.hwClocked = false;
    intMaskState.intMask = 0;
    syncIntMaskStateLocked();
    IOSimpleLockUnlockEnableInterrupt(intMaskLock, irq);
    __atomic_store_n(&gPanicRestore.hwClocked, false, __ATOMIC_RELEASE);
}

void readVblankTimes(uint64_t &absTime, uint64_t &contTime) const
{
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        const uint32_t s1 = __atomic_load_n(&vblankSeq, __ATOMIC_ACQUIRE);
        if (s1 & 1u)
            continue;
        const uint64_t t = __atomic_load_n(&vblankTime, __ATOMIC_RELAXED);
        const uint64_t c = __atomic_load_n(&vblankContinuous, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&vblankSeq, __ATOMIC_RELAXED) == s1) {
            absTime = t;
            contTime = c;
            return;
        }
    }
    absTime = __atomic_load_n(&vblankTime, __ATOMIC_RELAXED);
    contTime = __atomic_load_n(&vblankContinuous, __ATOMIC_RELAXED);
}

// Primary interrupt context. The action is scheduled with signalInterrupt() and the filter returns false: returning
// true on this level line makes IOFilterInterruptEventSource::disableInterruptOccurred mask it until the work loop has
// run the action, and TegraPanel's DSI steps and the console tape need every frame end however long the gate is held.
// The filter clears the DC's status and reads it back first, which is what signalInterrupt() requires.
template <class Self> static bool vblankFilter(OSObject *owner, IOFilterInterruptEventSource *source)
{
    Self self = static_cast<Self>(owner);
    const uint32_t status = self->dc[kDcIntStatus] & (kVblankInt | kFrameEndInt | vpulse3Mask());
    if (!status)
        return false;
    self->dc[kDcIntStatus] = status;
    (void)self->dc[kDcIntStatus];  // read back: the line is low before ArmCpu's EOI
    if (gPanicRestore.panicking)
        return false;  // window A is the panic's (restorePitchOnPanic): no flip, no DSI command
    if (status & kVblankInt) {
        const uint32_t seq = __atomic_load_n(&vblankSeq, __ATOMIC_RELAXED);
        __atomic_store_n(&vblankSeq, seq + 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&self->vblankTime, mach_absolute_time(), __ATOMIC_RELAXED);
        __atomic_store_n(&self->vblankContinuous, mach_continuous_time(), __ATOMIC_RELAXED);
        __atomic_store_n(&vblankSeq, seq + 2u, __ATOMIC_RELEASE);
    }
    if (status & kFrameEndInt) {
        // The frame end's time (the present stamp, which phases Core Animation's frame clock through frame info) is read
        // before the panel's DSI step and the colour unit's table writes: their length varies from frame to frame. Debug
        // kernels also time the DC A period.
        const uint64_t now = mach_absolute_time();
        const uint32_t dropGen = __atomic_load_n(&feDropGen, __ATOMIC_ACQUIRE);
        const uint64_t last = (dropGen != feSeenDropGen) ? 0ULL : self->feLast;
        feSeenDropGen = dropGen;
        __atomic_store_n(&self->feStamp, now, __ATOMIC_RELEASE);
        self->feLast = now;
        if (fePeriodEstimator.observe(now, last, self->vsyncInterval))
            __atomic_store_n(&fePeriodMeasured, fePeriodEstimator.measured, __ATOMIC_RELEASE);
        if (self->stats) {
            // Only consecutive frame ends (a stopped scanout or SC7 in between is no period).
            if (last && now > last && (!self->vsyncInterval || now - last < 2 * self->vsyncInterval)) {
                const uint64_t period = now - last;
                bump(self->fePeriodSum, period);
                bump(self->fePeriodN, 1u);
                if (period < __atomic_load_n(&self->fePeriodMin, __ATOMIC_RELAXED))
                    __atomic_store_n(&self->fePeriodMin, period, __ATOMIC_RELAXED);
                if (period > __atomic_load_n(&self->fePeriodMax, __ATOMIC_RELAXED))
                    __atomic_store_n(&self->fePeriodMax, period, __ATOMIC_RELAXED);
            }
            // Core Animation's render thread wakes on a timer of its own phased to this stamp, often before the action
            // runs: the frame timeline's stand-in vsync starts here, or that wake is charged to the frame before.
            if (!__atomic_load_n(&self->vsyncArmed, __ATOMIC_RELAXED))
                self->noteTimelineVsync(now, self->refreshTicks());
        }
        if (__atomic_load_n(&self->scanoutQuiescing, __ATOMIC_ACQUIRE)) {
            bump(self->scanoutStopFrames, 1ULL);
            thread_wakeup(reinterpret_cast<event_t>(&self->scanoutStopFrames));
        }
        // The panel's DSI command steps, timed from the frame end as hekate does (the line is already low; the last step
        // takes ~620 us). A console waiting to scroll (waitTapeFrame) wakes at every frame end while it draws on the tape.
        tegra_panel_frame_end_filter();
        self->color->frameEndFilter();
        if (__atomic_load_n(&self->tapeAttached, __ATOMIC_ACQUIRE)) {
            bump(self->tapeFrames, 1ULL);
            thread_wakeup((event_t)&self->tapeFrames);
        }
    }
    // Last, with release: the action that reads a count sees the stamps and times stored before it.
    if (status & kVblankInt)
        bump(self->vblankTaken, 1u);
    if (status & kFrameEndInt)
        bump(self->feTaken, 1u);
    if (status & kVPulse3Int)
        bump(self->vpulse3Taken, 1u);
    source->signalInterrupt();
    return false;
}

// The filter's own counts: one INTID's handler never runs on two cores at once (the GIC holds it active until its EOI),
// so it is their one writer and a load of its own last value and a store count them, with no exclusive-monitor loop.
template <typename Count, typename By> static void bump(Count &count, By by)
{
    __atomic_store_n(&count, static_cast<Count>(__atomic_load_n(&count, __ATOMIC_RELAXED) + by), __ATOMIC_RELEASE);
}

// What the filter took per cause, and what the gate has handled of it (the gate's own words, read by the console).
static inline uint32_t feTaken = 0, vblankTaken = 0, vpulse3Taken = 0;
static inline uint32_t feHandled = 0, vblankHandled = 0, vpulse3Handled = 0;

static uint32_t newSince(const uint32_t &taken, uint32_t &handled, uint32_t &folded)
{
    const uint32_t now = __atomic_load_n(&taken, __ATOMIC_ACQUIRE);
    const uint32_t seen = __atomic_load_n(&handled, __ATOMIC_RELAXED);
    folded = now - seen > 1u ? now - seen - 1u : 0u;
    __atomic_store_n(&handled, now, __ATOMIC_RELAXED);
    return now - seen;
}

// The frame-end action's first step: what the filter took since the last action. Two of one cause before the action ran
// are one status bit, as they were OR-ed before; the stats count the fold.
uint32_t takeFrameEndStatus()
{
    uint32_t folded = 0, status = 0;
    if (const uint32_t vblanks = newSince(vblankTaken, vblankHandled, folded)) {
        status |= kVblankInt;
        if (stats && vsyncArmed) {
            stVblanks += vblanks;
            stVsyncFolded += folded;
        }
    }
    if (newSince(feTaken, feHandled, folded)) {
        status |= kFrameEndInt;
        if (stats)
            stFeFolded += folded;
    }
    if (newSince(vpulse3Taken, vpulse3Handled, folded))
        status |= kVPulse3Int;
    return status;
}

// Any context: a cause the filter took that the gate has not handled yet.
bool frameEndPending(uint32_t bits) const
{
    const auto pending = [](const uint32_t &taken, const uint32_t &handled) {
        return __atomic_load_n(&taken, __ATOMIC_ACQUIRE) != __atomic_load_n(&handled, __ATOMIC_RELAXED);
    };
    return ((bits & kFrameEndInt) && pending(feTaken, feHandled)) ||
           ((bits & kVblankInt) && pending(vblankTaken, vblankHandled)) ||
           ((bits & kVPulse3Int) && pending(vpulse3Taken, vpulse3Handled));
}

// Under the gate: what the filter took of these causes so far is stale (latched while masked, or before a stop).
void dropFrameEndStatus(uint32_t bits)
{
    uint32_t folded = 0;
    if (bits & kFrameEndInt) {
        __atomic_store_n(&feStamp, 0, __ATOMIC_RELEASE);
        __atomic_fetch_add(&feDropGen, 1u, __ATOMIC_RELEASE);
        (void)newSince(feTaken, feHandled, folded);
    }
    if (bits & kVblankInt)
        (void)newSince(vblankTaken, vblankHandled, folded);
    if (bits & kVPulse3Int)
        (void)newSince(vpulse3Taken, vpulse3Handled, folded);
}
