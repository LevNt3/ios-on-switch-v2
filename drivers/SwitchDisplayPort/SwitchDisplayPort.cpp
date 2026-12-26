// SPDX-License-Identifier: GPL-2.0-only
// AUX transactions, hotplug and scanout run from hardware interrupts; protocol deadlines and hardware steps use
// one-shot timers and async I2C completions.
#include "SwitchDisplayPort.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <mach/mach_time.h>

#include "../ArmGIC/SwitchInterrupts.h"
#include "SwitchDisplayPortService.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#include "../../kits/SwitchLock/SwitchRetainedService.h"

OSDefineMetaClassAndStructors(SwitchDisplayPort, IOService);

extern "C" void switch_displayport_audio_sink(const uint8_t *, unsigned, bool);
extern "C" bool switch_displayport_audio_eld(const uint8_t *, unsigned);
extern "C" OSReturn switch_kernel_classes(void (*initialize)());
extern "C" void switch_external_screen_static_init(void) __asm__("__GLOBAL__sub_I_SwitchExternalScreen.cpp");

namespace {
constexpr uint32_t kAuxLostMs = 50;  // DPAUX1 times out a silent sink itself within a millisecond
constexpr uint32_t kModeTimeoutMs = 2500;
constexpr uint32_t kSleepWaitMs = 500;
constexpr uint32_t kStopWaitMs = 300;

SwitchDisplayPort *gService = nullptr;
IOSimpleLock *gServiceLock = nullptr;
IOLock *gStartLock = nullptr;
bool gScreenClassRegistered = false;
thread_call_t gApply = nullptr;

struct alignas(8) Attachment {
    uint32_t serial;
    uint16_t lanes;
    bool flipped, dock;
};

static_assert(sizeof(Attachment) == sizeof(uint64_t));
uint32_t gSerial = 0;
Attachment gPublished = {};
bool gShuttingDown = false, gSuspended = false, gApplyStarting = false;

IOSimpleLock *ensureServiceLock()
{
    return switch_lazy_simple_lock(gServiceLock);
}

IOLock *ensureStartLock()
{
    return switch_lazy_lock(gStartLock);
}

SwitchDisplayPort *retainService()
{
    return switch_retained_service_retain<SwitchDisplayPort, __ATOMIC_SEQ_CST>(gServiceLock, gService);
}

void clearService(SwitchDisplayPort *self)
{
    switch_retained_service_clear<SwitchDisplayPort, __ATOMIC_SEQ_CST>(gServiceLock, gService, self);
}

// Sequentially consistent with gService: suspend sets gSuspended then looks for the service, a first attach publishes
// the service then looks at gSuspended, so one of them always sees the other and DPAUX1 never stays up into SC7.
bool stopped()
{
    return __atomic_load_n(&gShuttingDown, __ATOMIC_SEQ_CST) || __atomic_load_n(&gSuspended, __ATOMIC_SEQ_CST);
}

unsigned publishedLanes()
{
    Attachment state = {};
    __atomic_load(&gPublished, &state, __ATOMIC_ACQUIRE);
    return state.lanes;
}

// Dekker SEQ_CST with cancelApply(): switch_displayport_start() invokes IOPM (PMinit/registerPowerDriver), so
// suspend/shutdown running on IOPM must not thread_call_cancel_wait(gApply) while gApplyStarting is set, and
// applyAltMode() rechecks stopped() after setting gApplyStarting before entering switch_displayport_start().
void applyAltMode(thread_call_param_t, thread_call_param_t)
{
    if (stopped())
        return;
    if (__atomic_load_n(&gService, __ATOMIC_SEQ_CST) == nullptr) {
        __atomic_store_n(&gApplyStarting, true, __ATOMIC_SEQ_CST);
        const bool started = !stopped() && switch_displayport_start() == 0;
        __atomic_store_n(&gApplyStarting, false, __ATOMIC_SEQ_CST);
        if (!started || stopped())
            return;
    }
    SwitchDisplayPort *service = retainService();
    if (!service)
        return;
    if (IOWorkLoop *wl = service->getWorkLoop()) {
        wl->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                if (stopped())
                    return kIOReturnSuccess;
                Attachment state = {};
                __atomic_load(&gPublished, &state, __ATOMIC_ACQUIRE);
                static_cast<SwitchDisplayPort *>(owner)->setAltLanes(state.lanes, state.flipped, state.dock,
                                                                     state.serial);
                return kIOReturnSuccess;
            },
            service);
    }
    service->release();
}

void cancelApply()
{
    thread_call_t apply = __atomic_load_n(&gApply, __ATOMIC_ACQUIRE);
    if (!apply)
        return;
    if (!thread_call_cancel(apply) && !__atomic_load_n(&gApplyStarting, __ATOMIC_SEQ_CST))
        (void)thread_call_cancel_wait(apply);
}

thread_call_t ensureApplyCall()
{
    thread_call_t call = __atomic_load_n(&gApply, __ATOMIC_ACQUIRE);
    if (call)
        return call;
    // ONCE: alt-mode changes and resume both enter it; switch_displayport_start serializes creation under gStartLock.
    thread_call_t created =
        thread_call_allocate_with_options(applyAltMode, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
    if (!created)
        return nullptr;
    if (__atomic_compare_exchange_n(&gApply, &call, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return created;
    thread_call_free(created);
    return call;
}
}  // namespace

extern "C" int switch_displayport_start(void)
{
    if (__atomic_load_n(&gService, __ATOMIC_SEQ_CST))
        return 0;
    IOSimpleLock *serviceLock = ensureServiceLock();
    IOLock *startLock = ensureStartLock();
    if (!serviceLock || !startLock)
        return -1;
    IOLockLock(startLock);
    if (__atomic_load_n(&gService, __ATOMIC_SEQ_CST)) {
        IOLockUnlock(startLock);
        return 0;
    }
    auto *service = OSTypeAlloc(SwitchDisplayPort);
    const bool attached = service != nullptr && service->init() && service->attach(IOService::getResourceService());
    if (!attached || !service->begin()) {
        if (attached)
            service->detach(IOService::getResourceService());
        OSSafeReleaseNULL(service);
        IOLockUnlock(startLock);
        return -1;
    }
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(serviceLock);
    __atomic_store_n(&gService, service, __ATOMIC_SEQ_CST);
    IOSimpleLockUnlockEnableInterrupt(serviceLock, state);
    IOLockUnlock(startLock);
    return 0;
}

extern "C" __attribute__((weak)) void switch_thermal_dock_changed(void)
{}

extern "C" bool switch_displayport_connected(void)
{
    return publishedLanes() != 0 && !__atomic_load_n(&gSuspended, __ATOMIC_ACQUIRE);
}

extern "C" void switch_displayport_alt_mode(unsigned lanes, bool flipped, bool dock)
{
    if (__atomic_load_n(&gShuttingDown, __ATOMIC_ACQUIRE))
        return;
    thread_call_t apply = ensureApplyCall();
    if (!apply)
        return;
    // A detach and reattach can coalesce before the display loop runs, including two identical assignments.
    Attachment state{__atomic_add_fetch(&gSerial, 1u, __ATOMIC_RELAXED), static_cast<uint16_t>(lanes), flipped, dock};
    Attachment before = {};
    __atomic_exchange(&gPublished, &state, &before, __ATOMIC_ACQ_REL);
    if ((before.lanes != 0) != (lanes != 0))
        switch_thermal_dock_changed();
    if (!stopped())
        thread_call_enter(apply);
}

void SwitchDisplayPort::disableAndRemoveSources()
{
    if (callbackLock) {
        IOLockLock(callbackLock);
        __atomic_store_n(&hwKickActive, false, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&hwKickActive, false, __ATOMIC_RELEASE);
    }
    if (cecTimer) {
        cecTimer->cancelTimeout();
        if (loop)
            loop->removeEventSource(cecTimer);
        OSSafeReleaseNULL(cecTimer);
    }
    if (stepTimer) {
        stepTimer->cancelTimeout();
        if (loop)
            loop->removeEventSource(stepTimer);
        OSSafeReleaseNULL(stepTimer);
    }
    if (auxTimer) {
        auxTimer->cancelTimeout();
        if (loop)
            loop->removeEventSource(auxTimer);
        OSSafeReleaseNULL(auxTimer);
    }
    if (hwKick) {
        hwKick->disable();
        if (loop)
            loop->removeEventSource(hwKick);
        OSSafeReleaseNULL(hwKick);
    }
    if (dcSource) {
        dcSource->disable();
        if (loop)
            loop->removeEventSource(dcSource);
        OSSafeReleaseNULL(dcSource);
    }
    if (auxSource) {
        auxSource->disable();
        if (loop)
            loop->removeEventSource(auxSource);
        OSSafeReleaseNULL(auxSource);
    }
}

void SwitchDisplayPort::releaseResources()
{
    disableAndRemoveSources();
    OSSafeReleaseNULL(screen);
    OSSafeReleaseNULL(loop);
    if (dcLock) {
        IOSimpleLockFree(dcLock);
        dcLock = nullptr;
    }
    if (modeWaitLock) {
        IOLockFree(modeWaitLock);
        modeWaitLock = nullptr;
    }
    if (waitLock) {
        IOLockFree(waitLock);
        waitLock = nullptr;
    }
    if (callbackLock) {
        IOLockFree(callbackLock);
        callbackLock = nullptr;
    }
}

void SwitchDisplayPort::stop(IOService *provider)
{
    clearService(this);
    __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchDisplayPort *>(owner);
                self->pendingAlt = {};
                self->sleeping = true;
                self->wantedMode = -1;
                self->beginPowerOff();
                if (self->screen) {
                    self->screen->quiesceFence();
                    self->screen->detach();
                    self->screen->clearTransport();
                }
                return kIOReturnSuccess;
            },
            this);
        waitForOff(kStopWaitMs);
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                static_cast<SwitchDisplayPort *>(owner)->forcePowerOff();
                return kIOReturnSuccess;
            },
            this);
    }
    dcb.shutdownAsync();
    disableAndRemoveSources();
    IOService::stop(provider);
}

void SwitchDisplayPort::free()
{
    clearService(this);
    dcb.shutdownAsync();
    releaseResources();
    IOService::free();
}

void SwitchDisplayPort::setDcbClocked(bool clocked)
{
    if (dcLock) {
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(dcLock);
        __atomic_store_n(&dcbClocked, clocked, __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(dcLock, state);
    } else {
        __atomic_store_n(&dcbClocked, clocked, __ATOMIC_RELEASE);
    }
}

void SwitchDisplayPort::setOffState(bool off)
{
    if (!waitLock)
        return;
    IOLockLock(waitLock);
    sleepOff = off;
    if (off)
        IOLockWakeup(waitLock, &sleepWaitEvent, false);
    IOLockUnlock(waitLock);
}

void SwitchDisplayPort::waitForOff(uint32_t timeoutMs)
{
    if (!waitLock)
        return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    IOLockLock(waitLock);
    while (!sleepOff) {
        if (IOLockSleepDeadline(waitLock, &sleepWaitEvent, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
    IOLockUnlock(waitLock);
}

void SwitchDisplayPort::publishModeWait(uint64_t generation, bool inProgress, bool succeeded, int wanted)
{
    if (!modeWaitLock)
        return;
    IOLockLock(modeWaitLock);
    modeWait = {generation, inProgress, succeeded, wanted};
    if (!inProgress)
        IOLockWakeup(modeWaitLock, &trainingEvent, false);
    IOLockUnlock(modeWaitLock);
}

void SwitchDisplayPort::wakeModeWaiters(bool abort)
{
    if (abort)
        ++modeGeneration;
    const bool ok = !abort && stage == Stage::Running;
    publishModeWait(modeGeneration, false, ok, wantedMode);
}

bool SwitchDisplayPort::begin()
{
    if (!gScreenClassRegistered) {
        if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily") != KERN_SUCCESS)
            return false;
        if (switch_kernel_classes(switch_external_screen_static_init) != kOSReturnSuccess)
            return false;
        gScreenClassRegistered = true;
    }
    screen = OSTypeAlloc(SwitchExternalScreen);
    if (!screen || !screen->init()) {
        OSSafeReleaseNULL(screen);
        return false;
    }
    loop = screen->getWorkLoop();
    if (!loop) {
        OSSafeReleaseNULL(screen);
        return false;
    }
    loop->retain();
    dcLock = IOSimpleLockAlloc();
    modeWaitLock = IOLockAlloc();
    waitLock = IOLockAlloc();
    callbackLock = IOLockAlloc();
    IOService *auxNub = switch_interrupt_nub(TEGRA_DPAUX1_INTID, false);
    IOService *dcNub = switch_interrupt_nub(TEGRA_DISPLAY_B_INTID, false);
    auxSource = auxNub ? IOInterruptEventSource::interruptEventSource(this, &auxInterrupt, auxNub, 0) : nullptr;
    dcSource = dcNub ? IOFilterInterruptEventSource::filterInterruptEventSource(this, &dcInterrupt, &dcFilter, dcNub, 0)
                     : nullptr;
    hwKick = IOInterruptEventSource::interruptEventSource(this, &hwKickFired);
    auxTimer = IOTimerEventSource::timerEventSource(this, &auxTimerFired);
    stepTimer = IOTimerEventSource::timerEventSource(this, &stepTimerFired);
    cecTimer = IOTimerEventSource::timerEventSource(this, &cecTimerFired);
    if (dcLock == nullptr || modeWaitLock == nullptr || waitLock == nullptr || callbackLock == nullptr ||
        auxSource == nullptr || dcSource == nullptr || hwKick == nullptr || auxTimer == nullptr ||
        stepTimer == nullptr || cecTimer == nullptr || loop->addEventSource(auxSource) != kIOReturnSuccess ||
        loop->addEventSource(dcSource) != kIOReturnSuccess || loop->addEventSource(hwKick) != kIOReturnSuccess ||
        loop->addEventSource(auxTimer) != kIOReturnSuccess || loop->addEventSource(stepTimer) != kIOReturnSuccess ||
        loop->addEventSource(cecTimer) != kIOReturnSuccess) {
        panic("SwitchDisplayPort: cannot attach the DPAUX1 (INTID %u) or display controller B (INTID %u) interrupt",
              TEGRA_DPAUX1_INTID, TEGRA_DISPLAY_B_INTID);
    }
    if (!screen->begin(this, loop)) {
        releaseResources();
        return false;
    }
    __atomic_store_n(&hwKickActive, true, __ATOMIC_RELEASE);
    setName("SwitchDisplayPort");
    registerService();
    return true;
}

void SwitchDisplayPort::activateAltLanes(unsigned lanes, bool plugFlipped, bool dock, uint32_t attachment)
{
    activeAttachment = attachment;
    altLanes = lanes;
    flipped = plugFlipped;
    nintendoDock = dock;
    if (sleeping || stopping)
        return;
    startAuxPowerUp();
}

void SwitchDisplayPort::setAltLanes(unsigned lanes, bool plugFlipped, bool dock, uint32_t attachment)
{
    if (stopping)
        return;
    if (!pendingAlt.valid && lanes == altLanes && plugFlipped == flipped && attachment == activeAttachment)
        return;
    if (pendingAlt.valid && lanes == pendingAlt.lanes && plugFlipped == pendingAlt.flipped && dock == pendingAlt.dock &&
        attachment == pendingAlt.attachment)
        return;
    const bool replaced = altLanes != 0 && attachment != activeAttachment;
    activeAttachment = attachment;
    if (lanes == 0 || replaced) {
        IOLog("SwitchDisplayPort: DisplayPort alternate mode ended\n");
        // Alternate-mode exit can remove AUX before this notification, so a remote CEC disable is no longer reliable.
        screen->detach();
        wantedMode = -1;
        altLanes = 0;
        pendingAlt = lanes != 0 ? PendingAlt{true, lanes, plugFlipped, dock, attachment} : PendingAlt{};
        if (stage != Stage::Off || ldo8InFlight) {
            beginPowerOff();
            return;
        }
        if (lanes == 0)
            return;
        pendingAlt = {};
        activateAltLanes(lanes, plugFlipped, dock, attachment);
        return;
    }
    if (stage == Stage::Off && !ldo8InFlight) {
        activateAltLanes(lanes, plugFlipped, dock, attachment);
        return;
    }
    pendingAlt = {true, lanes, plugFlipped, dock, attachment};
    if (stage == Stage::ReleasingCec)
        return;
    if (stage != Stage::PoweringAux && stage != Stage::TearingDown && (cec.enabled || cec.phase != SWITCH_DP_CEC_OFF)) {
        beginCecRelease();
        return;
    }
    beginPowerOff();
}

bool SwitchDisplayPort::startLdo8Write(uint8_t value)
{
    ldo8Value = value;
    ldo8InFlight = true;
    retain();
    const int err = tegra_i2c_write_async(TegraSor1::kPmicBus, &ldo8Req, TegraSor1::kPmicAddr, TegraSor1::kLdo8Reg,
                                          &ldo8Value, 1, &ldo8Complete, this);
    if (err != TEGRA_I2C_OK) {
        ldo8InFlight = false;
        release();
        return false;
    }
    return true;
}

void SwitchDisplayPort::ldo8Complete(void *ctx, int status)
{
    auto *self = static_cast<SwitchDisplayPort *>(ctx);
    if (self->callbackLock) {
        IOLockLock(self->callbackLock);
        __atomic_store_n(&self->ldo8Status, status, __ATOMIC_RELEASE);
        __atomic_store_n(&self->ldo8Completed, true, __ATOMIC_RELEASE);
        if (__atomic_load_n(&self->hwKickActive, __ATOMIC_ACQUIRE) && self->hwKick)
            self->hwKick->interruptOccurred(nullptr, nullptr, 0);
        IOLockUnlock(self->callbackLock);
    }
    self->release();
}

void SwitchDisplayPort::hwKickFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    if (!__atomic_exchange_n(&self->ldo8Completed, false, __ATOMIC_ACQ_REL))
        return;
    self->ldo8InFlight = false;
    self->handleLdo8Done(__atomic_load_n(&self->ldo8Status, __ATOMIC_ACQUIRE));
}

void SwitchDisplayPort::auxInterrupt(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    const uint32_t cause = self->aux.takeInterrupt();
    const bool completed = (cause & SWITCH_DPAUX_INTR_AUX_DONE) != 0 && self->auxPending;
    const bool unplug = (cause & SWITCH_DPAUX_INTR_UNPLUG_EVENT) != 0;
    if (unplug) {
        self->auxDiscard = self->auxPending;
        self->unplugged();
    }
    if (completed) {
        self->auxTimer->cancelTimeout();
        self->auxPending = false;
        self->auxDone();
    }
    if ((cause & SWITCH_DPAUX_INTR_PLUG_EVENT) != 0 && (!unplug || self->aux.hpdHigh()))
        self->plugged();
    if ((cause & SWITCH_DPAUX_INTR_IRQ_EVENT) != 0)
        self->irqHpd();
}

// Primary interrupt context: hold dcLock while checking dcbClocked and clearing DC_CMD_INT_STATUS so teardown never
// gates DISP2 mid-read, then publish (time, continuous) via dcFeSeq seqlock and wake the work loop on FRAME_END.
bool SwitchDisplayPort::dcFilter(OSObject *owner, IOFilterInterruptEventSource *source)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    IOSimpleLock *lock = self->dcLock;
    if (!lock)
        return false;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    const bool clocked = __atomic_load_n(&self->dcbClocked, __ATOMIC_ACQUIRE);
    const uint32_t cause = clocked ? self->dcb.takeInterrupt() : 0u;
    IOSimpleLockUnlockEnableInterrupt(lock, state);
    if ((cause & (1u << 1)) == 0u)
        return false;
    const uint32_t seq = __atomic_load_n(&self->dcFeSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&self->dcFeSeq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&self->dcFeTime, mach_absolute_time(), __ATOMIC_RELAXED);
    __atomic_store_n(&self->dcFeContinuous, mach_continuous_time(), __ATOMIC_RELAXED);
    __atomic_store_n(&self->dcFeSeq, seq + 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&self->dcFeTaken, __atomic_load_n(&self->dcFeTaken, __ATOMIC_RELAXED) + 1u, __ATOMIC_RELEASE);
    source->signalInterrupt();
    return false;
}

void SwitchDisplayPort::dcInterrupt(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    const uint32_t taken = __atomic_load_n(&self->dcFeTaken, __ATOMIC_ACQUIRE);
    if (taken == self->dcFeHandled)
        return;
    self->dcFeHandled = taken;
    if (!self->dcbUp)
        return;
    uint64_t stamp = 0;
    uint64_t continuous = 0;
    for (;;) {
        const uint32_t s1 = __atomic_load_n(&self->dcFeSeq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u)
            continue;
        stamp = __atomic_load_n(&self->dcFeTime, __ATOMIC_RELAXED);
        continuous = __atomic_load_n(&self->dcFeContinuous, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&self->dcFeSeq, __ATOMIC_RELAXED) == s1)
            break;
    }
    (void)self->screen->frameEnd(stamp, continuous);
}

void SwitchDisplayPort::auxStart(const struct switch_dp_aux_request &transaction, Next then)
{
    request = transaction;
    next = then;
    attempt = 0;
    auxIssue();
}

void SwitchDisplayPort::auxNative(enum switch_dp_aux_op op, uint32_t address, const uint8_t *bytes, uint8_t size,
                                  Next then)
{
    struct switch_dp_aux_request native = switch_dp_aux_make(op, address, size);
    for (uint8_t i = 0; bytes != nullptr && i < size; ++i)
        native.data[i] = bytes[i];
    auxStart(native, then);
}

void SwitchDisplayPort::auxIssue()
{
    auxRetrying = false;
    auxPending = true;
    aux.start(request);
    switch_check_after_ms(auxTimer, kAuxLostMs);
}

void SwitchDisplayPort::auxDone()
{
    const enum switch_dp_aux_result result = aux.finish(request);
    const bool allowCec = next == Next::Cec && (stage == Stage::ReleasingCec || !sleeping);
    if (auxDiscard || (sleeping && !allowCec) ||
        ((stage == Stage::ReleasingCec || stage == Stage::TearingDown) && next != Next::Cec)) {
        auxDiscard = false;
        scheduleAux();
        return;
    }
    if (result == SWITCH_DP_AUX_ACK) {
        dispatch();
        scheduleAux();
        return;
    }
    const uint32_t retryUs = switch_dp_aux_retry_us(result, attempt++);
    if (retryUs != 0) {
        auxRetrying = true;
        auxTimer->setTimeoutUS(retryUs);
        return;
    }
    if (next == Next::Cec) {
        cecComplete(false);
        scheduleAux();
        return;
    }
    static const char *const names[] = {"ack", "NACK", "defer", "I2C NACK", "I2C defer", "timeout", "error", "short"};
    char why[96] = "";
    snprintf(why, sizeof(why), "AUX %s at %#x after %u tries (AUXSTAT %#x)", names[result], request.address, attempt,
             aux.auxstat());
    fail("the sink", why);
}

void SwitchDisplayPort::auxTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    if (self->auxRetrying) {
        self->auxIssue();
        return;
    }
    if (!self->auxPending)
        return;
    char gic[192] = "";
    switch_interrupt_describe(TEGRA_DPAUX1_INTID, gic, sizeof(gic));
    const uint32_t auxstat = self->aux.auxstat();
    IOLog("SwitchDisplayPort: DPAUX1 interrupt lost: no AUX_DONE %u ms after a transaction "
          "(AUXCTL %#x, AUXSTAT %#x); %s\n",
          kAuxLostMs, switch_dp_auxctl(&self->request), auxstat, gic);
    self->auxPending = false;
    self->auxDiscard = false;
    self->aux.resetAux();
    if (self->next == Next::Cec) {
        self->cecComplete(false);
        self->scheduleAux();
        return;
    }
    char why[96] = "";
    snprintf(why, sizeof(why), "AUX_DONE timeout after %u ms (AUXSTAT %#x)", kAuxLostMs, auxstat);
    self->fail("DPAUX1", why);
}

void SwitchDisplayPort::stepTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    switch (self->stage) {
    case Stage::PoweringAux:
        self->advanceAuxPowerUp();
        break;
    case Stage::StartingLink:
        self->advanceStartLink();
        break;
    case Stage::Training:
        self->auxNative(SWITCH_DP_AUX_NATIVE_READ, SWITCH_DPCD_LANE0_1_STATUS, nullptr, self->train.tps3 ? 11 : 6,
                        Next::TrainingStatus);
        break;
    case Stage::Attaching:
        self->advanceAttach();
        break;
    case Stage::TearingDown:
        self->advanceTeardown();
        break;
    case Stage::Off:
    case Stage::Waiting:
    case Stage::Probing:
    case Stage::Ready:
    case Stage::Running:
    case Stage::ReleasingCec:
        break;
    }
}

void SwitchDisplayPort::fail(const char *what, const char *why)
{
    IOLog("SwitchDisplayPort: %s: %s\n", what, why);
    if (stage == Stage::Off || stage == Stage::PoweringAux) {
        beginPowerOff();
        return;
    }
    const bool probed = stage == Stage::StartingLink || stage == Stage::Training || stage == Stage::Attaching ||
                        stage == Stage::Running;
    teardownModeFailed = probed;
    wakeModeWaiters(true);
    beginTeardown(probed ? AfterTeardown::Ready : AfterTeardown::Waiting);
}

void SwitchDisplayPort::beginPowerOff()
{
    if (stage == Stage::Off) {
        setOffState(!ldo8InFlight);
        if (!ldo8InFlight && pendingAlt.valid && !sleeping && !stopping) {
            const PendingAlt nextAlt = pendingAlt;
            pendingAlt = {};
            activateAltLanes(nextAlt.lanes, nextAlt.flipped, nextAlt.dock, nextAlt.attachment);
        }
        return;
    }
    if (stage == Stage::ReleasingCec)
        cecReset();
    beginTeardown(AfterTeardown::PowerOff);
}

void SwitchDisplayPort::forcePowerOff()
{
    if (cecTimer)
        cecTimer->cancelTimeout();
    if (stepTimer)
        stepTimer->cancelTimeout();
    if (auxTimer)
        auxTimer->cancelTimeout();
    auxPending = auxRetrying = auxDiscard = false;
    probePending = modePending = trainNextPending = irqPending = false;
    cecReset();
    if (sorUp) {
        sor.audioEnable(false);
        sor.audioPresence(nullptr, 0, false);
    }
    switch_displayport_audio_sink(nullptr, 0, false);
    const bool needDcb = dcbUp || teardownWasDcbUp;
    const bool needSor = sorUp || teardownWasSorUp;
    if (dcbUp) {
        if (dcSource)
            dcSource->disable();
        dcb.maskInterrupts();
        setDcbClocked(false);
        __atomic_store_n(&dcbUp, false, __ATOMIC_RELEASE);
        dcb.windowsOff();
    }
    if (needSor)
        sor.detachHead();
    if (needDcb) {
        dcb.enableSor(false);
        dcb.powerDown();
    }
    dcb.shutdownAsync();
    sor.powerDownHardware();
    sorUp = false;
    teardownWasDcbUp = teardownWasSorUp = false;
    sor.disableLdo8();
    ldo8On = false;
    if (screen) {
        screen->linkDown();
        screen->quiesceFence();
    }
    if (auxPowered && auxSource)
        auxSource->disable();
    aux.powerDown();
    auxPowered = false;
    stage = Stage::Off;
    auxPowerStep = AuxPowerStep::Idle;
    linkStartStep = LinkStartStep::Idle;
    attachPhase = AttachPhase::Idle;
    teardownStep = TeardownStep::Idle;
    afterTeardown = AfterTeardown::None;
    wakeModeWaiters(true);
    setOffState(true);
}

void SwitchDisplayPort::plugged()
{
    if (stage != Stage::Waiting)
        return;
    cecReleasePending = cecRestartPending = nintendoDock;
    probePending = true;
    scheduleAux();
}

void SwitchDisplayPort::unplugged()
{
    if (stage == Stage::Off || stage == Stage::PoweringAux)
        return;
    IOLog("SwitchDisplayPort: the sink went away (HPD low)\n");
    screen->detach();
    wantedMode = -1;
    if (stage == Stage::ReleasingCec) {
        finishCecRelease(false);
        return;
    }
    if (stage == Stage::TearingDown && afterTeardown == AfterTeardown::PowerOff)
        return;
    probePending = modePending = trainNextPending = irqPending = false;
    cec.physical = SWITCH_DP_CEC_INVALID_PHYSICAL;
    cecReleasePending = true;
    cecRestartPending = false;
    wakeModeWaiters(true);
    beginTeardown(AfterTeardown::Waiting);
}

void SwitchDisplayPort::irqHpd()
{
    if (stage == Stage::Running ||
        (cec.enabled && stage != Stage::Off && stage != Stage::ReleasingCec && stage != Stage::TearingDown)) {
        irqPending = true;
        scheduleAux();
    }
}

bool SwitchDisplayPort::isLinkBusy() const
{
    return stage == Stage::StartingLink || stage == Stage::Training || stage == Stage::Attaching ||
           stage == Stage::Running || stage == Stage::TearingDown;
}

bool SwitchDisplayPort::canSelectMode() const
{
    if (stage == Stage::Ready)
        return true;
    if (stage == Stage::TearingDown)
        return afterTeardown != AfterTeardown::PowerOff && afterTeardown != AfterTeardown::Waiting;
    return isLinkBusy();
}

IOReturn SwitchDisplayPort::selectMode(int index, bool enable)
{
    if (!loop || !modeWaitLock)
        return kIOReturnNotReady;

    struct Request {
        int index;
        bool enable;
        bool wait;
        uint64_t myGen;
    } req = {index, enable, false, 0};

    const IOReturn prepared = loop->runAction(
        [](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchDisplayPort *>(owner);
            auto &r = *static_cast<Request *>(argument);
            if (self->stopping)
                return kIOReturnNotReady;
            if (!r.enable) {
                self->modePending = false;
                self->trainNextPending = false;
                self->wakeModeWaiters(true);
                if (self->isLinkBusy())
                    self->beginTeardown(AfterTeardown::Ready);
                self->scheduleAux();
                return kIOReturnSuccess;
            }
            if (self->sleeping || r.index < 0 || static_cast<unsigned>(r.index) >= self->modes.count ||
                !self->canSelectMode())
                return kIOReturnNotReady;
            if (self->stage == Stage::Running && self->wantedMode == r.index && !self->modePending)
                return kIOReturnSuccess;
            ++self->modeGeneration;
            r.myGen = self->modeGeneration;
            self->wantedMode = r.index;
            self->teardownModeFailed = false;
            self->publishModeWait(r.myGen, true, false, r.index);
            if (self->stage == Stage::Ready) {
                self->modePending = true;
                self->scheduleAux();
            } else {
                self->beginTeardown(AfterTeardown::Retrain);
            }
            r.wait = true;
            return kIOReturnSuccess;
        },
        this, &req);
    if (prepared != kIOReturnSuccess || !req.wait)
        return prepared;

    uint64_t deadline = 0;
    clock_interval_to_deadline(kModeTimeoutMs, kMillisecondScale, &deadline);
    IOLockLock(modeWaitLock);
    while (modeWait.generation == req.myGen && modeWait.inProgress) {
        const int wait = IOLockSleepDeadline(modeWaitLock, &trainingEvent, deadline, THREAD_ABORTSAFE);
        if (wait == THREAD_TIMED_OUT || wait == THREAD_INTERRUPTED || wait == THREAD_RESTART) {
            IOLockUnlock(modeWaitLock);
            loop->runAction(
                [](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
                    auto *self = static_cast<SwitchDisplayPort *>(owner);
                    const uint64_t myGen = *static_cast<const uint64_t *>(argument);
                    if (self->modeGeneration == myGen && (self->modePending || self->trainNextPending ||
                                                          (self->isLinkBusy() && self->stage != Stage::Running))) {
                        self->modePending = false;
                        self->trainNextPending = false;
                        self->teardownModeFailed = true;
                        self->wakeModeWaiters(true);
                        self->beginTeardown(AfterTeardown::Ready);
                    }
                    return kIOReturnSuccess;
                },
                this, &req.myGen);
            return wait == THREAD_TIMED_OUT ? kIOReturnNotReady : kIOReturnAborted;
        }
    }
    const bool ok = modeWait.generation == req.myGen && modeWait.succeeded && modeWait.wantedMode == index;
    const bool superseded = modeWait.generation != req.myGen;
    IOLockUnlock(modeWaitLock);
    if (ok)
        return kIOReturnSuccess;
    return superseded ? kIOReturnAborted : kIOReturnNotReady;
}

bool SwitchDisplayPort::gpuComplete(void *display, int status)
{
    if (display != screen)
        return false;
    screen->gpuComplete(status);
    return true;
}

extern "C" bool switch_displayport_gpu_complete(void *display, int status)
{
    SwitchDisplayPort *service = retainService();
    if (!service)
        return false;
    const bool handled = service->gpuComplete(display, status);
    service->release();
    return handled;
}

bool SwitchDisplayPort::beginSleep(bool entering)
{
    if (entering == sleeping)
        return entering && (stage != Stage::Off || ldo8InFlight);
    sleeping = entering;
    if (entering) {
        pendingAlt = {};
        probePending = modePending = trainNextPending = irqPending = false;
        screen->quiesceFence();
        screen->detach();
        wantedMode = -1;
        if (stage != Stage::Off) {
            if (stage != Stage::PoweringAux && stage != Stage::TearingDown &&
                (cec.enabled || cec.phase != SWITCH_DP_CEC_OFF))
                beginCecRelease();
            else
                beginPowerOff();
        }
        return stage != Stage::Off || ldo8InFlight;
    }
    Attachment state = {};
    __atomic_load(&gPublished, &state, __ATOMIC_ACQUIRE);
    altLanes = 0;
    if (state.lanes)
        setAltLanes(state.lanes, state.flipped, state.dock, state.serial);
    return false;
}

namespace {
void setSleeping(bool entering)
{
    SwitchDisplayPort *service = retainService();
    if (!service)
        return;

    struct SleepArg {
        bool entering;
        bool needWait;
    } arg = {entering, false};

    if (IOWorkLoop *wl = service->getWorkLoop()) {
        wl->runAction(
            [](OSObject *owner, void *ctx, void *, void *, void *) -> IOReturn {
                auto *a = static_cast<SleepArg *>(ctx);
                if (!a->entering && __atomic_load_n(&gShuttingDown, __ATOMIC_SEQ_CST))
                    return kIOReturnSuccess;
                a->needWait = static_cast<SwitchDisplayPort *>(owner)->beginSleep(a->entering);
                return kIOReturnSuccess;
            },
            service, &arg);
        if (arg.entering) {
            if (arg.needWait)
                service->waitForOff(kSleepWaitMs);
            wl->runAction(
                [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                    auto *self = static_cast<SwitchDisplayPort *>(owner);
                    if (self->isSleeping())
                        self->forcePowerOff();
                    return kIOReturnSuccess;
                },
                service);
        }
    }
    service->release();
}
}  // namespace

extern "C" void switch_displayport_suspend(void)
{
    if (!__atomic_exchange_n(&gSuspended, true, __ATOMIC_SEQ_CST) && publishedLanes())
        switch_thermal_dock_changed();
    cancelApply();
    setSleeping(true);
}

// The apply call also brings a service that sleep entry never put to sleep, or that never started, to the lanes.
extern "C" void switch_displayport_resume(void)
{
    const bool wasSuspended = __atomic_exchange_n(&gSuspended, false, __ATOMIC_SEQ_CST);
    setSleeping(false);
    if (!publishedLanes())
        return;
    if (wasSuspended)
        switch_thermal_dock_changed();
    if (thread_call_t apply = __atomic_load_n(&gApply, __ATOMIC_ACQUIRE))
        thread_call_enter(apply);
}

extern "C" void switch_displayport_shutdown(void)
{
    __atomic_store_n(&gShuttingDown, true, __ATOMIC_SEQ_CST);
    cancelApply();
    setSleeping(true);
}

bool SwitchDisplayPort::audioFormat(uint32_t rate, uint32_t channels, uint32_t bits)
{
    return !stopping && stage == Stage::Running && sor.audioFormat(rate, channels, bits);
}

void SwitchDisplayPort::audioEnable(bool enable)
{
    if (!stopping && stage == Stage::Running)
        sor.audioEnable(enable);
}

void SwitchDisplayPort::audioPresence(const uint8_t *eld, uint32_t bytes, bool present)
{
    if (!stopping && stage == Stage::Running)
        sor.audioPresence(eld, bytes, present);
}

extern "C" bool switch_displayport_audio_format(uint32_t rate, uint32_t channels, uint32_t bits)
{
    SwitchDisplayPort *service = retainService();
    if (!service)
        return false;
    const uint32_t format[] = {rate, channels, bits};
    IOWorkLoop *wl = service->getWorkLoop();
    const bool ok =
        wl != nullptr && wl->runAction(
                             [](OSObject *owner, void *value, void *, void *, void *) -> IOReturn {
                                 const auto *fmt = static_cast<const uint32_t *>(value);
                                 return static_cast<SwitchDisplayPort *>(owner)->audioFormat(fmt[0], fmt[1], fmt[2])
                                            ? kIOReturnSuccess
                                            : kIOReturnUnsupported;
                             },
                             service, const_cast<uint32_t *>(format)) == kIOReturnSuccess;
    service->release();
    return ok;
}

extern "C" void switch_displayport_audio_enable(bool enable)
{
    SwitchDisplayPort *service = retainService();
    if (!service)
        return;
    if (IOWorkLoop *wl = service->getWorkLoop()) {
        wl->runAction(
            [](OSObject *owner, void *enabled, void *, void *, void *) -> IOReturn {
                static_cast<SwitchDisplayPort *>(owner)->audioEnable(enabled != nullptr);
                return kIOReturnSuccess;
            },
            service, enable ? service : nullptr);
    }
    service->release();
}

extern "C" void switch_displayport_audio_presence(const uint8_t *eld, uint32_t bytes, bool present)
{
    SwitchDisplayPort *service = retainService();
    if (!service)
        return;
    if (IOWorkLoop *wl = service->getWorkLoop()) {
        wl->runAction(
            [](OSObject *owner, void *eldArg, void *bytesArg, void *presentArg, void *) -> IOReturn {
                static_cast<SwitchDisplayPort *>(owner)->audioPresence(
                    static_cast<const uint8_t *>(eldArg), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(bytesArg)),
                    presentArg != nullptr);
                return kIOReturnSuccess;
            },
            service, const_cast<uint8_t *>(eld), reinterpret_cast<void *>(static_cast<uintptr_t>(bytes)),
            present ? service : nullptr);
    }
    service->release();
}

bool SwitchDisplayPort::audioPreparePresence()
{
    return !stopping && stage == Stage::Running && !sleeping && switch_displayport_audio_eld(edid, validEdidBlocks);
}

extern "C" bool switch_displayport_audio_prepare_presence(void)
{
    SwitchDisplayPort *service = retainService();
    if (!service)
        return false;
    IOWorkLoop *wl = service->getWorkLoop();
    const bool ok = wl != nullptr && wl->runAction(
                                         [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                                             return static_cast<SwitchDisplayPort *>(owner)->audioPreparePresence()
                                                        ? kIOReturnSuccess
                                                        : kIOReturnNotReady;
                                         },
                                         service) == kIOReturnSuccess;
    service->release();
    return ok;
}
