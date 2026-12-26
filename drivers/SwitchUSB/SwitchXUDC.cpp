// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchXUDC (SwitchXUDC.h): lifecycle, registration, the bus, port ownership and system sleep.
#include "SwitchXUDC.h"
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSData.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "../TegraSMMU/TegraSMMU.h"
#include "SwitchUSB.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

extern "C" {
OSReturn switch_kernel_classes(void (*initialize)());
void switchxudc_static_init(void) __asm__("__GLOBAL__sub_I_SwitchXUDC.cpp");
}

OSDefineMetaClassAndStructors(SwitchXUDC, IOUSBDeviceController) SwitchXUDC *SwitchXUDC::running;

namespace {
bool gHostVbus;  // switchxudc_set_vbus
IOLock *gRunningLock;

IOLock *runningLock()
{
    IOLock *lock = switch_lazy_lock(gRunningLock);
    if (__builtin_expect(!lock, 0))
        panic("SwitchUSB: no memory for SwitchXUDC running lock");
    return lock;
}
}  // namespace

SwitchXUDC *SwitchXUDC::retainRunning()
{
    IOLock *lock = runningLock();
    IOLockLock(lock);
    SwitchXUDC *controller = running;
    if (controller)
        controller->retain();
    IOLockUnlock(lock);
    return controller;
}

void SwitchXUDC::setRunning(SwitchXUDC *controller)
{
    IOLock *lock = runningLock();
    IOLockLock(lock);
    running = controller;
    IOLockUnlock(lock);
}

void SwitchXUDC::clearRunning(SwitchXUDC *controller)
{
    IOLock *lock = runningLock();
    IOLockLock(lock);
    if (running == controller)
        running = nullptr;
    IOLockUnlock(lock);
}

// Everything that can fail without side effects on the family happens here, before start().
bool SwitchXUDC::begin(IOService *provider, char *why, size_t whySize)
{
    stage = Stage::Idle;
    __atomic_store_n(&speed, kSpeedNone, __ATOMIC_RELEASE);
    if (!hw.map()) {
        snprintf(why, whySize, "MMIO map failed");
        return false;
    }
    loop = IOWorkLoop::workLoop();
    idleHoldCall = thread_call_allocate_with_options(&SwitchXUDC::applyIdleHold, this, THREAD_CALL_PRIORITY_KERNEL,
                                                     THREAD_CALL_OPTIONS_ONCE);
    statsBegin();
    scratchRuns = IONew(Run, kMaxRuns);
    scratchPieces = IONew(Piece, kMaxPieces);
    scratchIova = IONew(Run, kMaxRuns);
    if (!loop || !scratchRuns || !scratchPieces || !scratchIova || !ep0Buffer.allocate(kEp0Bytes) ||
        !serialBuf[0].allocate(kSerialBytes) || !serialBuf[1].allocate(kSerialBytes)) {
        snprintf(why, whySize, "out of memory");
        return false;
    }
    // The bounce pool, taken at start-up while a contiguous run below 4 GiB is easy to find (as SwitchUSB's host pool).
    // Without it every packet that cannot go direct takes the serial path.
    if (pool.allocate(kPoolBytes)) {
        poolFree = kPoolPages;
    } else {
        IOLog("SwitchUSB: no %u KiB bounce pool below 4 GiB: requests that need one go one TRB at a time\n",
              kPoolBytes / 1024);
    }
    smmuBegin();
    return hw.powerOn(why, whySize);
}

bool SwitchXUDC::start(IOService *provider)
{
    // The family builds its command gate, pool and timers on getWorkLoop().
    if (!IOUSBDeviceController::start(provider))
        return false;
    OSData *capability = OSData::withBytes(kSuperSpeedCapability, sizeof(kSuperSpeedCapability));
    const bool described = capability && deviceCapabilities() && deviceCapabilities()->setObject(capability);
    OSSafeReleaseNULL(capability);
    if (!described) {
        IOLog("SwitchUSB: no memory for the SuperSpeed device capability descriptor\n");
        IOUSBDeviceController::stop(provider);
        return false;
    }
    attachInterrupt();  // sleeps until the GIC is up; panics if the interrupt cannot be had
    busReturn = IOTimerEventSource::timerEventSource(this, &SwitchXUDC::busReturned);
    if (!busReturn || loop->addEventSource(busReturn) != kIOReturnSuccess) {
        IOLog("SwitchUSB: no timer for re-enumeration: forceReEnumeration stays off the bus\n");
        OSSafeReleaseNULL(busReturn);
    }
    settleTimer = IOTimerEventSource::timerEventSource(this, &SwitchXUDC::settleTimerFired);
    if (!settleTimer || loop->addEventSource(settleTimer) != kIOReturnSuccess) {
        if (settleTimer && settleTimer->getWorkLoop() == loop)
            loop->removeEventSource(settleTimer);
        OSSafeReleaseNULL(settleTimer);
    }
    readyForHost();  // control request, USB device description defaults, registerService()
    return true;
}

void SwitchXUDC::stop(IOService *provider)
{
    clearRunning(this);
    __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) {
                auto *self = static_cast<SwitchXUDC *>(owner);
                if (self->interrupt)
                    self->interrupt->disable();
                if (self->busReturn)
                    (void)self->endReturn();
                self->setBus(false);
                self->abortSettles();
                return kIOReturnSuccess;
            },
            this);
        if (busReturn && busReturn->getWorkLoop() == loop)
            loop->removeEventSource(busReturn);
        if (settleTimer && settleTimer->getWorkLoop() == loop)
            loop->removeEventSource(settleTimer);
        if (interrupt && interrupt->getWorkLoop() == loop)
            loop->removeEventSource(interrupt);
    } else {
        if (interrupt)
            interrupt->disable();
        if (busReturn)
            (void)endReturn();
        setBus(false);
        abortSettles();
    }
    if (idleHoldCall)
        thread_call_cancel_wait(idleHoldCall);
    if (idleHold) {
        if (IOPMrootDomain *root = getPMRootDomain())
            root->releasePMAssertion(idleHold);
        idleHold = 0;
    }
    IOUSBDeviceController::stop(provider);
}

void SwitchXUDC::free()
{
    clearRunning(this);
    __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
    if (idleHoldCall) {
        thread_call_cancel_wait(idleHoldCall);
        thread_call_free(idleHoldCall);
        idleHoldCall = nullptr;
    }
    if (idleHold) {
        if (IOPMrootDomain *root = getPMRootDomain())
            root->releasePMAssertion(idleHold);
        idleHold = 0;
    }
    if (loop) {
        if (busReturn && busReturn->getWorkLoop() == loop)
            loop->removeEventSource(busReturn);
        if (settleTimer && settleTimer->getWorkLoop() == loop)
            loop->removeEventSource(settleTimer);
        if (interrupt && interrupt->getWorkLoop() == loop)
            loop->removeEventSource(interrupt);
    }
    OSSafeReleaseNULL(interrupt);
    OSSafeReleaseNULL(busReturn);
    OSSafeReleaseNULL(settleTimer);
    for (Endpoint &ep : endpoints) {
        if (ep.queue)
            IODelete(ep.queue, Request, kQueueDepth);
        if (ep.tds)
            IODelete(ep.tds, Tds, 1);
        if (ep.iso)
            IODelete(ep.iso, IsocTds, 1);
        ep.queue = nullptr;
        ep.tds = nullptr;
        ep.iso = nullptr;
    }
    if (scratchRuns) {
        IODelete(scratchRuns, Run, kMaxRuns);
        scratchRuns = nullptr;
    }
    if (scratchPieces) {
        IODelete(scratchPieces, Piece, kMaxPieces);
        scratchPieces = nullptr;
    }
    if (scratchIova) {
        IODelete(scratchIova, Run, kMaxRuns);
        scratchIova = nullptr;
    }
    serialBuf[0].release();
    serialBuf[1].release();
    ep0Buffer.release();
    pool.release();
    hw.release();
    smmu.destroy();
    OSSafeReleaseNULL(loop);
    IOUSBDeviceController::free();
}

// Interrupt (work loop context: the family's gate is held).
void SwitchXUDC::attachInterrupt()
{
    IOService *nub = switch_interrupt_nub(kXudcIntid, false);
    interrupt = IOFilterInterruptEventSource::filterInterruptEventSource(this, &SwitchXUDC::interruptOccurred,
                                                                         &SwitchXUDC::interruptFilter, nub, 0);
    if (!interrupt || loop->addEventSource(interrupt) != kIOReturnSuccess) {
        panic("SwitchUSB: cannot attach the XUDC interrupt (INTID %u)", kXudcIntid);
    }
    interrupt->enable();
}

// Called from maxCapabilityForDomainState on the IOPM thread without the work loop gate.
bool SwitchXUDC::cableAttached() const
{
    return __atomic_load_n(&gHostVbus, __ATOMIC_ACQUIRE) && !__atomic_load_n(&hostOwnsPort, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&asleep, __ATOMIC_ACQUIRE) && !__atomic_load_n(&lostToSleep, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
}

// On 24B119 IOUSBDeviceController owns a 5-state IOPM power plane where kPowerStateOn (4) sets kIOPMPreventIdleSleep
// and drives handleUSBCableConnect/Disconnect; 21H461 has no power plane and expects direct cable callbacks.
void SwitchXUDC::syncCableState()
{
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        return;
    const bool attached = cableAttached();
#if XNU_12377_121_6
    constexpr unsigned long kPowerStateOff = 0;
    constexpr unsigned long kPowerStateOn = 4;
    if (changePowerStateTo(attached ? kPowerStateOn : kPowerStateOff) != kIOReturnSuccess)
        return;
    if (!controlRequest())
        return;
    if (attached && !wantBus && getPowerState() == kPowerStateOn) {
        (void)handleUSBCableConnect();
    } else if (!attached && wantBus && getPowerState() == kPowerStateOff) {
        (void)handleUSBCableDisconnect();
    }
#else
    if (!controlRequest())
        return;
    if (attached && !wantBus) {
        (void)handleUSBCableConnect();
    } else if (!attached && wantBus) {
        (void)handleUSBCableDisconnect();
    }
#endif
}

void SwitchXUDC::goOnBus(bool on)
{
    (void)endReturn();
    wantBus = on;
    if (__atomic_load_n(&hostOwnsPort, __ATOMIC_ACQUIRE))
        return;
    setBus(on);
}

IOReturn SwitchXUDC::portOwner(bool host)
{
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return kIOReturnAborted;
    if (host == __atomic_load_n(&hostOwnsPort, __ATOMIC_ACQUIRE))
        return kIOReturnSuccess;
    if (host) {
        (void)endReturn();
        __atomic_store_n(&hostOwnsPort, true, __ATOMIC_RELEASE);
        setBus(false);
        syncCableState();
    } else {
        __atomic_store_n(&hostOwnsPort, false, __ATOMIC_RELEASE);
        syncCableState();
        if (wantBus && !onBus && cableAttached())
            setBus(true);
    }
    return kIOReturnSuccess;
}

extern "C" void switchxudc_set_vbus(bool present)
{
    __atomic_store_n(&gHostVbus, present, __ATOMIC_RELEASE);
    SwitchXUDC *controller = SwitchXUDC::retainRunning();
    if (controller) {
        controller->getWorkLoop()->runAction(
            [](OSObject *owner, void *, void *, void *, void *) {
                static_cast<SwitchXUDC *>(owner)->vbusChanged();
                return kIOReturnSuccess;
            },
            controller);
        controller->release();
    }
}

void SwitchXUDC::vbusChanged()
{
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        return;
    const bool attached = cableAttached();
    if (!__atomic_load_n(&hostOwnsPort, __ATOMIC_ACQUIRE) && !returning)
        setBus(wantBus && attached);
    if (onBus)
        hw.setVbus(attached);
    syncCableState();
}

extern "C" void switchxudc_set_host_owns_port(bool host)
{
    SwitchXUDC *controller = SwitchXUDC::retainRunning();
    if (controller) {
        controller->getWorkLoop()->runAction(
            [](OSObject *owner, void *host, void *, void *, void *) {
                return static_cast<SwitchXUDC *>(owner)->portOwner(host != nullptr);
            },
            controller, host ? controller : nullptr);
        controller->release();
    }
}

// SC7 resets the controller, its partitions, PLLU/UTMIPLL and the pad block, and with them the event ring and every
// context: off the bus first, as a cable pull (the family gets every request back), with the interrupt off; after it
// the whole powerOn again. Its event ring starts empty, so nothing a cancel left can come
// back and every fence lifts at once.
IOReturn SwitchXUDC::systemSleep(bool entering)
{
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return kIOReturnAborted;
    if (entering) {
        if (__atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
            return kIOReturnSuccess;
        __atomic_store_n(&asleep, true, __ATOMIC_RELEASE);
        const bool returned = endReturn();
        wantBus = wantBus || onBus || returned;
        if (!__atomic_load_n(&hostOwnsPort, __ATOMIC_ACQUIRE))
            setBus(false);
        setHostPresent(false);
        abortSettles();
        if (interrupt)
            interrupt->disable();
        if (idleHoldCall)
            thread_call_cancel_wait(idleHoldCall);
        if (idleHold) {
            if (IOPMrootDomain *root = getPMRootDomain())
                root->releasePMAssertion(idleHold);
            idleHold = 0;
        }
        return kIOReturnSuccess;
    }
    if (!__atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        return kIOReturnSuccess;
    __atomic_store_n(&asleep, false, __ATOMIC_RELEASE);
    char why[160] = "";
    if (!hw.powerOn(why, sizeof(why))) {
        __atomic_store_n(&lostToSleep, true, __ATOMIC_RELEASE);
        IOLog("SwitchUSB: device mode off after sleep: %s\n", why);
        syncCableState();
        return kIOReturnSuccess;
    }
    for (uint32_t dci = 2; dci < kMaxDci; ++dci) {
        if (endpoints[dci].tds)
            endpoints[dci].tds->liftFence();
        if (endpoints[dci].iso)
            endpoints[dci].iso->liftFence();
    }
    if (interrupt)
        interrupt->enable();
    if (!__atomic_load_n(&hostOwnsPort, __ATOMIC_ACQUIRE) && wantBus && cableAttached())
        setBus(true);
    syncCableState();
    return kIOReturnSuccess;
}

void switchxudc_sleep(bool entering)
{
    SwitchXUDC *controller = SwitchXUDC::retainRunning();
    if (controller) {
        controller->getWorkLoop()->runAction(
            [](OSObject *owner, void *entering, void *, void *, void *) {
                return static_cast<SwitchXUDC *>(owner)->systemSleep(entering != nullptr);
            },
            controller, entering ? controller : nullptr);
        controller->release();
    }
}

void SwitchXUDC::dropAllAfterDisconnect()
{
    ep0CancelNow(kIOReturnAborted);
    for (uint32_t dci = 2; dci < kMaxDci; ++dci) {
        Endpoint &ep = endpoints[dci];
        if (!ep.queue)
            continue;
        if (ep.cancelling) {
            if (ep.cancelIsoch)
                completeIsocCancelSlice(dci);
            else
                completeCancelSlice(dci);
        }
        if (ep.count || (ep.tds && ep.tds->busy()) || (ep.iso && ep.iso->busy())) {
            ep.cancelling = true;
            ep.cancelIsoch = ep.isoch;
            ep.cancelHead = ep.head;
            ep.cancelCount = ep.count;
            ep.cancelStatus = kIOReturnAborted;
            ep.head = ep.count = 0;
            if (ep.cancelIsoch)
                completeIsocCancelSlice(dci);
            else
                completeCancelSlice(dci);
        }
    }
}

void SwitchXUDC::emergencyDisconnect(const char *reason)
{
    IOLog("SwitchUSB: XUDC %s: halting controller before releasing DMA memory\n", reason);
    onBus = false;
    abortSettles();
    hw.disconnect();
    __atomic_store_n(&speed, kSpeedNone, __ATOMIC_RELEASE);
    suspended = false;
    setHostPresent(false);
    dropAllAfterDisconnect();
}

void SwitchXUDC::setBus(bool on)
{
    if (on == onBus)
        return;
    if (on && !cableAttached())
        return;
    if (on) {
        abortSettles();
        ep0CancelNow(kIOReturnAborted);
        hw.initEndpoint(0, EP_CONTROL, 64, 0);
        if (hw.startReloadEndpoint(0, dciSettles[0]) == SettleStatus::Pending) {
            recomputeSettlingMask();
            armSettleTimer();
        }
        hw.connect();
        hw.setVbus(__atomic_load_n(&gHostVbus, __ATOMIC_ACQUIRE));
        onBus = true;
        if (!reportedOnBus) {
            reportedOnBus = true;
            IOLog("SwitchUSB: functions registered, pull-up on (waiting for a host)\n");
        }
        return;
    }
    onBus = false;
    abortSettles();
    hw.disconnect();
    dropAllAfterDisconnect();
    __atomic_store_n(&speed, kSpeedNone, __ATOMIC_RELEASE);
    suspended = false;
    setHostPresent(false);
}

// An iPad's powerd holds PreventUserIdleSystemSleep while its port's IOPortTransportStateUSB shows a device-role data
// connection (Active, DataRole 1) on AC power. Nothing here publishes that object (IOPortFamily's port controller
// makes it, and its init is not ours to call), so the attached host holds the kernel's idle-sleep assertion instead:
// the same effect on IOPMrootDomain, and a host always powers VBUS. Demand sleep is untouched.
// The assertion changes on a thread call: hostPresent changes in the event drain, on the work loop, where the root
// domain's assertion lock and PM queue are not to be waited on.
void SwitchXUDC::setHostPresent(bool present)
{
    hostPresent = present;
    if (__atomic_exchange_n(&idleWanted, present, __ATOMIC_ACQ_REL) == present)
        return;
    if (idleHoldCall && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) && !__atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        thread_call_enter(idleHoldCall);
}

void SwitchXUDC::applyIdleHold(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<SwitchXUDC *>(owner);
    IOPMrootDomain *root = getPMRootDomain();
    if (!root)
        return;
    for (;;) {
        const bool want = __atomic_load_n(&self->idleWanted, __ATOMIC_ACQUIRE) &&
                          !__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) &&
                          !__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE);
        if (want == (self->idleHold != 0))
            return;
        if (want) {
            self->idleHold = root->createPMAssertion(kIOPMDriverAssertionPreventSystemIdleSleepBit,
                                                     kIOPMDriverAssertionLevelOn, self, "SwitchUSB host attached");
            if (!self->idleHold)
                return;
        } else {
            root->releasePMAssertion(self->idleHold);
            self->idleHold = 0;
        }
    }
}

// AppleUSBXDCI::softDisconnect clears DCTL.RUN_STOP and nothing more: the family puts us back with goOnBus(true).
void SwitchXUDC::softDisconnect(uint32_t)
{
    goOnBus(false);
}

// The family's own off-and-on (userland GoOffAndOnBus). 100 ms off so the host sees the detach, timed on the work loop
// so nothing else waits for it: on again when busReturn fires, unless the family, the host role or sleep decided
// otherwise first.
void SwitchXUDC::forceReEnumeration()
{
    if (hostOwnsPort)
        return;
    setBus(false);
    if (busReturn) {
        returning = true;
        busReturn->setTimeoutMS(100);
    }
}

// Whether forceReEnumeration's off time was running; it is not any more.
bool SwitchXUDC::endReturn()
{
    if (!returning)
        return false;
    returning = false;
    busReturn->cancelTimeout();
    return true;
}

void SwitchXUDC::busReturned(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchXUDC *>(owner);
    if (self->returning)
        self->goOnBus(true);
}

void SwitchXUDC::armSettleTimer()
{
    if (settlingDcis && settleTimer && !settleTimerArmed && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) && !asleep) {
        settleTimerArmed = true;
        settleTimer->setTimeoutUS(kSettlePollUs);
    }
}

void SwitchXUDC::recomputeSettlingMask()
{
    uint32_t mask = 0;
    for (uint32_t d = 0; d < kMaxDci; ++d) {
        if (dciSettles[d].active())
            mask |= dciSettles[d].busyMask;
    }
    settlingDcis = mask;
}

void SwitchXUDC::abortSettles()
{
    if (settleTimer && settleTimerArmed) {
        settleTimer->cancelTimeout();
        settleTimerArmed = false;
    }
    for (uint32_t d = 0; d < kMaxDci; ++d) {
        dciSettles[d].reset();
        endpoints[d].pendingOp = PendingEpOp::None;
    }
    settlingDcis = 0;
    hasPendingSetup = false;
    ep0PendingHalt = Ep0PendingHalt::None;
}

void SwitchXUDC::finishEp0Settle(SettleOp op)
{
    if (op == SettleOp::DropQueued && (stage == Stage::DataOut || stage == Stage::StatusOut))
        stage = Stage::Idle;
    if (ep0PendingHalt != Ep0PendingHalt::None) {
        const bool halt = ep0PendingHalt == Ep0PendingHalt::Halt;
        ep0PendingHalt = Ep0PendingHalt::None;
        if (hw.startSetHalt(0, halt, dciSettles[0]) == SettleStatus::Pending) {
            recomputeSettlingMask();
            armSettleTimer();
            return;
        }
    }
    if (hasPendingSetup) {
        uint8_t packet[8];
        memcpy(packet, pendingSetup, sizeof(packet));
        const uint16_t seq = pendingSequence;
        hasPendingSetup = false;
        deliverSetup(packet, seq, op == SettleOp::DropQueued);
        return;
    }
    ep0Kick();
}

void SwitchXUDC::finishDciSettle(uint32_t dci, SettleOp op, SettleStatus status)
{
    if (dci == 0) {
        if (op == SettleOp::DropQueued && status == SettleStatus::TimedOut) {
            emergencyDisconnect("EP0 dropQueued failed to quiesce");
            return;
        }
        finishEp0Settle(op);
        return;
    }
    switch (op) {
    case SettleOp::DropQueued:
        if (status == SettleStatus::TimedOut) {
            emergencyDisconnect("data endpoint dropQueued failed to quiesce");
            return;
        }
        if (endpoints[dci].cancelIsoch)
            completeIsocCancelSlice(dci);
        else
            completeCancelSlice(dci);
        break;
    case SettleOp::SetHalt:
    case SettleOp::HaltAfterBabble:
        drainSoon();
        runPendingOp(dci);
        break;
    case SettleOp::ResetSequence:
        if (endpoints[dci].pendingOp != PendingEpOp::None)
            runPendingOp(dci);
        else
            kick(dci);
        break;
    case SettleOp::Disable:
        stopIfNoActiveEndpoints();
        runPendingOp(dci);
        break;
    case SettleOp::Enable:
        if (status == SettleStatus::TimedOut) {
            endpoints[dci].active = false;
            cancelUnqueued(dci, kIOReturnTimeout);
        } else if (endpoints[dci].pendingOp != PendingEpOp::None) {
            runPendingOp(dci);
        } else if (endpoints[dci].active) {
            kick(dci);
        }
        drainSoon();
        break;
    case SettleOp::Reload:
    case SettleOp::ResetEp0:
    case SettleOp::None:
        break;
    }
}

void SwitchXUDC::settleTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchXUDC *>(owner);
    self->settleTimerArmed = false;
    if (__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) || self->asleep)
        return;
    for (uint32_t d = 0; d < kMaxDci; ++d) {
        if (!self->dciSettles[d].active())
            continue;
        const SettleOp op = self->dciSettles[d].op;
        const SettleStatus status = self->hw.advanceSettle(self->dciSettles[d], false);
        if (status != SettleStatus::Pending) {
            self->recomputeSettlingMask();
            self->finishDciSettle(d, op, status);
        }
    }
    self->recomputeSettlingMask();
    if (self->settlingDcis)
        self->armSettleTimer();
    else
        self->drainSoon();
}

// Registration: SwitchXUDC's metaclass needs the loaded original family, so its static initializer is staged
// (Drivers.cmake switch_late_object) and runs here.
namespace {
const OSMetaClass *lookupClass(const char *text)
{
    const OSSymbol *name = OSSymbol::withCString(text);
    const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    return meta;
}
}  // namespace

bool switchxudc_start(IOService *provider, char *why, size_t whySize)
{
    if (OSKext::loadKextWithIdentifier("com.apple.iokit.IOUSBDeviceFamily", false) != KERN_SUCCESS) {
        snprintf(why, whySize, "IOUSBDeviceFamily did not load (is it prelinked?)");
        return false;
    }
    if (OSKext::loadKextWithIdentifier("com.apple.driver.AppleUSBDeviceMux", false) != KERN_SUCCESS) {
        snprintf(why, whySize, "AppleUSBDeviceMux did not load (is it prelinked?)");
        return false;
    }
    const OSMetaClass *parent = lookupClass("IOUSBDeviceController");
    if (parent != &IOUSBDeviceController::gMetaClass || parent->getClassSize() != sizeof(IOUSBDeviceController)) {
        snprintf(why, whySize, "the loaded IOUSBDeviceController is not the " SWITCH_ABI_KIND " one");
        return false;
    }
    if (switch_kernel_classes(switchxudc_static_init) != KERN_SUCCESS ||
        lookupClass("SwitchXUDC") != &SwitchXUDC::gMetaClass || SwitchXUDC::gMetaClass.getSuperClass() != parent) {
        snprintf(why, whySize, "SwitchXUDC class registration failed");
        return false;
    }
    auto *controller = OSTypeAlloc(SwitchXUDC);
    if (!controller || !controller->init()) {
        OSSafeReleaseNULL(controller);
        snprintf(why, whySize, "out of memory");
        return false;
    }
    if (!controller->begin(provider, why, whySize)) {
        controller->release();
        return false;
    }
    if (!controller->attach(provider)) {
        controller->release();
        snprintf(why, whySize, "attach to %s failed", provider->getName());
        return false;
    }
    if (!controller->start(provider)) {
        controller->detach(provider);
        controller->release();
        snprintf(why, whySize, "IOUSBDeviceController::start failed");
        return false;
    }
    SwitchXUDC::setRunning(controller);
    controller->getWorkLoop()->runAction(
        [](OSObject *owner, void *, void *, void *, void *) {
            static_cast<SwitchXUDC *>(owner)->vbusChanged();
            return kIOReturnSuccess;
        },
        controller);
    controller->release();  // the registry holds it
    return true;
}
