// SPDX-License-Identifier: BSD-2-Clause-Patent
// The IOWatchdog that lets watchdogd run. launchd starts watchdogd when an IOWatchdog registers (its LaunchEvents match
// IOProviderClass IOWatchdog), and watchdogd os_crash()es without one. watchdogd is what notices a hung SpringBoard or
// backboardd: it pings their oswatchdog endpoints every 10 s; one that has not answered for 60 s gets a stackshot
// (stacks-*.ips) and is killed, and the third time it ends in a "userspace watchdog timeout" panic, whose panic stackshot
// SwitchPanicSave.c keeps.
// watchdogd's two hard requirements on us, each an os_crash() (SIGTRAP) when unmet, and its launchd job is _PanicOnCrash:
//   - its open of this service. Its sandbox names the original classes only: r7p4's watchdogd got "Protobox:
//     watchdogd(50) deny(1) iokit-open-service NativeSwitchWatchdog", IOServiceOpen failed, it crashed, and its
//     relaunch's crash panicked. NativeSandboxGrantProcess (IOUserClient.cpp) grants watchdogd the open instead.
//   - an IOService with IOPMUPrimary = 1 (the PMU, where it records the boot stage and the foreground app):
//     NativeSwitchPMU below, published with the watchdog.
// Should watchdogd still crash, kern_exit.c takes no panic for it and calls switch_watchdogd_crashed(): userspace
// monitoring is turned off here, so its relaunch reads "disabled" and exits 0, and launchd leaves it down. One line in the
// kernel log; only a hang a running watchdogd reports panics.
// enable/disable/pet drive no hardware: the SoC's WDT0 is SwitchPanicSave.c's reset, and in debug kernels WDT4 is the
// freeze heartbeat's (<switch/heartbeat.h>), armed when watchdogd first connects. The kernel's half of the userspace
// watchdog, the original check that panics when watchdogd stops checking in, runs from one one-shot timer at the check-in
// deadline instead of AppleARMWatchdogTimer's periodic interrupt. Check-ins happen in the original user client, which has
// no hook, but they only move the deadline later (except the first, from start +600 s to now +90 s: covered by never
// arming more than 90 s out), so the timer fires at the deadline it saw and re-arms for the one it finds then: about one
// wake a minute while watchdogd checks in. Nothing is armed before watchdogd connects (a boot where launchd never starts
// it keeps running), after it crashed, or between system sleep and wake, where the deadline is paused like the SoC
// watchdog in SC7.
// thermalmonitord (CLTM) is one of watchdogd's monitored services: its health check passes only while every
// temperature sensor of the J120AP thermal model answers (drivers/SwitchPower/SwitchSensors.cpp, CONTRACT.md); an
// unhealthy thermalmonitord is killed at 60 and 120 s and ends in a "userspace watchdog timeout" panic at ~199 s (r7t,
// r7u, before the sensors existed). watchdogd's first open starts an async sensor verdict worker (at most
// kSensorWaitMS, woken as sensors come up and as thermalmonitord first reads each one) without blocking
// newUserClient(): kernel deadline monitoring stays off until switch_sensors_wait_ready() reports ready, and if it
// times out userspace monitoring is turned off for the boot with one line naming what is missing.
// A late object (static initializer staged): NativeSwitchWatchdogPublish.cpp registers both classes.
#include "OriginalIOWatchdog.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include "../SwitchPower/SwitchPower.h"
#if DEVELOPMENT || DEBUG
#include <IOKit/IOFilterInterruptEventSource.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "../../kernel/switch/include/switch/heartbeat.h"
#endif

class NativeSwitchWatchdog;
static NativeSwitchWatchdog *gWatchdog;

class NativeSwitchWatchdog : public IOWatchdog {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(NativeSwitchWatchdog) IOWorkLoop *loop_ = nullptr;
    IOTimerEventSource *timer_ = nullptr;
    IONotifier *power_ = nullptr;
    IOLock *setupLock_ = nullptr;  // serializes ungated power_/nub setup against stop(); never taken inside loop_
    thread_call_t verdictCall_ = nullptr;
    uint64_t recheck_ = 0, overdue_ = 0, leeway_ = 0;  // 90 s, 1 s, 1 s in mach_absolute_time units
    bool timerAdded_ = false;
    bool stopping_ = false;    // atomic + setupLock_
    bool powerTried_ = false;  // setupLock_
    // Gate-owned (loop_):
    bool connected_ = false;  // watchdogd opened the user client: the deadline is checked once verdict is ready
    bool off_ = false;        // watchdogd crashed or sensors failed: userspace monitoring off for this boot
    bool asleep_ = false;     // between the system sleep and wake messages: nothing armed
    bool stopped_ = false;    // stop() ran: no timer, verdict or sleep callbacks act after this
    uint8_t verdictState_ = kVerdictPending;
    uint64_t pausedDeadline_ = 0;  // the deadline at sleep and the time it had left, 0: none paused
    uint64_t pausedLeft_ = 0;
    static constexpr uint8_t kVerdictPending = 0;
    static constexpr uint8_t kVerdictInProgress = 1;
    static constexpr uint8_t kVerdictReady = 2;
    static constexpr uint8_t kVerdictFailed = 3;
    static constexpr unsigned kSensorWaitMS = 180000;

    void arm();
    uint64_t snapshot(bool *monitoring);
    void clearGlobal();
    void detachEventSources();
    void cleanupResources();
    static void expired(OSObject *owner, IOTimerEventSource *timer);
    static void verdictWorker(thread_call_param_t owner, thread_call_param_t);
    static IOReturn connectedGated(OSObject *owner, void *, void *, void *, void *);
    static IOReturn crashedGated(OSObject *owner, void *pid, void *signal, void *, void *);
    static IOReturn verdictReadyGated(OSObject *owner, void *, void *, void *, void *);
    static IOReturn thermalOffGated(OSObject *owner, void *why, void *, void *, void *);
    static IOReturn sleepGated(OSObject *owner, void *, void *, void *, void *);
    static IOReturn wakeGated(OSObject *owner, void *, void *, void *, void *);
    static IOReturn stopGated(OSObject *owner, void *, void *, void *, void *);
    static IOReturn powerMessage(void *target, void *refCon, UInt32 type, IOService *provider, void *argument,
                                 vm_size_t size);
#if DEVELOPMENT || DEBUG
    IOService *heartbeatNub_ = nullptr;
    bool heartbeatNubTried_ = false;
    IOFilterInterruptEventSource *heartbeat_ = nullptr;
    bool heartbeatAdded_ = false;
    bool heartbeatTried_ = false;  // gate-owned
    const char *armHeartbeat();
    static bool heartbeatFilter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void heartbeatAction(OSObject *owner, IOInterruptEventSource *source, int count);
#endif

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    void registerService(IOOptionBits options = 0) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;

    void enableWatchdog() override
    {}

    void disableWatchdog() override
    {}

    void petWatchdog() override
    {}

    void daemonCrashed(int pid, int signal);
};

OSDefineMetaClassAndStructors(NativeSwitchWatchdog, IOWatchdog)

    void NativeSwitchWatchdog::clearGlobal()
{
    // NOLINTNEXTLINE(misc-const-correctness): atomic CAS expects a non-const pointer matching gWatchdog
    NativeSwitchWatchdog *expected = this;
    __atomic_compare_exchange_n(&gWatchdog, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

void NativeSwitchWatchdog::detachEventSources()
{
    if (timer_) {
        timer_->cancelTimeout();
        if (timerAdded_ && loop_) {
            loop_->removeEventSource(timer_);
            timerAdded_ = false;
        }
        OSSafeReleaseNULL(timer_);
    }
#if DEVELOPMENT || DEBUG
    if (heartbeat_) {
        heartbeat_->disable();
        if (heartbeatAdded_ && loop_) {
            loop_->removeEventSource(heartbeat_);
            heartbeatAdded_ = false;
        }
        OSSafeReleaseNULL(heartbeat_);
    }
#endif
}

void NativeSwitchWatchdog::cleanupResources()
{
    if (power_) {
        power_->remove();
        power_ = nullptr;
    }
    if (verdictCall_) {
        thread_call_cancel_wait(verdictCall_);
        thread_call_free(verdictCall_);
        verdictCall_ = nullptr;
    }
    detachEventSources();
    OSSafeReleaseNULL(loop_);
    if (setupLock_) {
        IOLockFree(setupLock_);
        setupLock_ = nullptr;
    }
}

void NativeSwitchWatchdog::registerService(IOOptionBits options)
{
    // Userspace monitoring only: no IOKit quiesce watch. Must be cleared and gWatchdog published before the service
    // becomes visible to launchd/watchdogd.
    setIOKitMonitoring(false);
    setProperty("IOKitQuiesceWatchdogEnabled", false);
    __atomic_store_n(&gWatchdog, this, __ATOMIC_RELEASE);
    IOWatchdog::registerService(options);
}

bool NativeSwitchWatchdog::start(IOService *provider)
{
    clock_interval_to_absolutetime_interval(90, kSecondScale, &recheck_);
    clock_interval_to_absolutetime_interval(1, kSecondScale, &overdue_);
    leeway_ = overdue_;
    loop_ = IOWorkLoop::workLoop();
    timer_ = IOTimerEventSource::timerEventSource(this, &NativeSwitchWatchdog::expired);
    setupLock_ = IOLockAlloc();
    verdictCall_ = thread_call_allocate_with_options(&NativeSwitchWatchdog::verdictWorker, this,
                                                     THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (!loop_ || !timer_ || !setupLock_ || !verdictCall_ || loop_->addEventSource(timer_) != kIOReturnSuccess) {
        cleanupResources();
        return false;
    }
    timerAdded_ = true;
    // Before it registers: watchdogd's sandbox would refuse its open of a class it does not name.
    setProperty("NativeSandboxGrantProcess", "watchdogd");
    // Registers the service (via our registerService override) and arms the first check-in deadline.
    if (!switch_original_watchdog_start(this, provider, nullptr, 0)) {
        clearGlobal();
        cleanupResources();
        return false;
    }
    setIOKitMonitoring(false);
    setProperty("IOKitQuiesceWatchdogEnabled", false);
    __atomic_store_n(&gWatchdog, this, __ATOMIC_RELEASE);
    return true;
}

void NativeSwitchWatchdog::stop(IOService *provider)
{
    clearGlobal();
    if (setupLock_) {
        IOLockLock(setupLock_);
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        IOLockUnlock(setupLock_);
    } else {
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
    }
    if (loop_)
        loop_->runAction(&NativeSwitchWatchdog::stopGated, this);
    IONotifier *power = nullptr;
    if (setupLock_) {
        IOLockLock(setupLock_);
        power = power_;
        power_ = nullptr;
        IOLockUnlock(setupLock_);
    } else {
        power = power_;
        power_ = nullptr;
    }
    if (power)
        power->remove();
    if (verdictCall_) {
        thread_call_cancel_wait(verdictCall_);
        thread_call_free(verdictCall_);
        verdictCall_ = nullptr;
    }
    detachEventSources();
    IOWatchdog::stop(provider);
}

void NativeSwitchWatchdog::free()
{
    clearGlobal();
    __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
    cleanupResources();
    IOWatchdog::free();
}

// The original user client (entitlement-checked). watchdogd's first connection kicks off the async sensor verdict
// without blocking newUserClient(); kernel deadline checks stay off until the verdict passes.
IOReturn NativeSwitchWatchdog::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                             IOUserClient **handler)
{
    if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    const IOReturn opened = IOWatchdog::newUserClient(owningTask, securityID, type, properties, handler);
    if (opened != kIOReturnSuccess)
        return opened;
    // Register PM interest and resolve the interrupt nub outside loop_ to avoid IOPMrootDomain <-> loop_ ABBA deadlock
    // and sleeping on IOKit matching under the workloop gate.
    bool stopping = true;
    if (setupLock_) {
        IOLockLock(setupLock_);
        stopping = __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE);
        if (!stopping && !powerTried_) {
            powerTried_ = true;
            if (getPMRootDomain())
                power_ = registerPrioritySleepWakeInterest(&NativeSwitchWatchdog::powerMessage, this);
        }
#if DEVELOPMENT || DEBUG
        if (!stopping && !heartbeatNubTried_) {
            heartbeatNubTried_ = true;
            heartbeatNub_ = switch_interrupt_nub(SWITCH_HEARTBEAT_INTID, false);
        }
#endif
        IOLockUnlock(setupLock_);
    }
    if (!stopping && loop_)
        loop_->runAction(&NativeSwitchWatchdog::connectedGated, this);
    return opened;
}

// The monitoring flag and the deadline, as the original reads them.
uint64_t NativeSwitchWatchdog::snapshot(bool *monitoring)
{
    IOSimpleLock *lock = checkinLock();
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    *monitoring = userspaceMonitoring();
    const uint64_t deadline = checkinDeadline();
    IOSimpleLockUnlockEnableInterrupt(lock, state);
    return deadline;
}

// Gated. The one timer, at the earliest time the original check can act.
void NativeSwitchWatchdog::arm()
{
    if (!timer_)
        return;
    if (stopped_ || !connected_ || off_ || asleep_ || verdictState_ != kVerdictReady) {
        timer_->cancelTimeout();
        return;
    }
    bool monitoring = false;
    const uint64_t deadline = snapshot(&monitoring);
    const uint64_t now = mach_absolute_time();
    if (monitoring && deadline > now) {
        timer_->wakeAtTime(kIOTimeOptionsWithLeeway, deadline - now < recheck_ ? deadline : now + recheck_, leeway_);
    } else if (monitoring && IOPMRootDomainGetWillShutdown()) {
        // Past due during shutdown: the check's own later limits (91/600 s since the last check-in, 121 s after vfs
        // shutdown) need it re-run every second, as the SoC watchdog's interrupt does. Until the power-off.
        timer_->wakeAtTime(now + overdue_);
    } else {
        // Turned off by watchdogd (system sleep): its re-enable sets now +90 s without a call into us. Or past due and
        // no panic: defanged (debugger, single user). Looked at again when a check-in could have come.
        timer_->wakeAtTime(kIOTimeOptionsWithLeeway, now + recheck_, leeway_);
    }
}

void NativeSwitchWatchdog::expired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_ || self->off_ || self->asleep_ || self->verdictState_ != kVerdictReady)
        return;
    switch_original_watchdog_check(self);  // panics if the deadline passed, else returns
    self->arm();
}

void NativeSwitchWatchdog::verdictWorker(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) || !self->loop_)
        return;
    char why[256] = "";
    if (switch_sensors_wait_ready(kSensorWaitMS, why, sizeof(why))) {
        self->loop_->runAction(&NativeSwitchWatchdog::verdictReadyGated, self);
    } else {
        self->loop_->runAction(&NativeSwitchWatchdog::thermalOffGated, self, why);
    }
}

IOReturn NativeSwitchWatchdog::connectedGated(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_)
        return kIOReturnSuccess;
#if DEVELOPMENT || DEBUG
    if (self->off_ && !self->connected_ && !self->heartbeatTried_)
        IOLog("SwitchWatchdog: watchdogd connected; userspace watchdog off for this boot; %s\n", self->armHeartbeat());
#endif
    if (self->connected_ || self->off_)
        return kIOReturnSuccess;  // off: the relaunch reads "disabled" and exits
    self->connected_ = true;
    if (self->verdictState_ == kVerdictPending && self->verdictCall_) {
        self->verdictState_ = kVerdictInProgress;
        thread_call_enter(self->verdictCall_);
    }
#if DEVELOPMENT || DEBUG
    IOLog("SwitchWatchdog: watchdogd connected; userspace watchdog armed%s; %s\n",
          self->power_ ? "" : " (no sleep notifications)", self->armHeartbeat());
#else
    IOLog("SwitchWatchdog: watchdogd connected; userspace watchdog armed%s\n",
          self->power_ ? "" : " (no sleep notifications)");
#endif
    self->arm();
    return kIOReturnSuccess;
}

#if DEVELOPMENT || DEBUG
// COP_WD is WDT4's alone, enabled only once the heartbeat is armed. The filter clears it or panics.
const char *NativeSwitchWatchdog::armHeartbeat()
{
    heartbeatTried_ = true;
    IOService *nub = heartbeatNub_;
    if (nub) {
        heartbeat_ = IOFilterInterruptEventSource::filterInterruptEventSource(
            this, &NativeSwitchWatchdog::heartbeatAction, &NativeSwitchWatchdog::heartbeatFilter, nub, 0);
    }
    if (!heartbeat_ || loop_->addEventSource(heartbeat_) != kIOReturnSuccess) {
        OSSafeReleaseNULL(heartbeat_);
        return "heartbeat not armed: no COP_WD interrupt";
    }
    heartbeatAdded_ = true;
    bool armed = false;
    const char *line = switch_heartbeat_arm(&armed);
    // NOLINTBEGIN(readability-braces-around-statements): switch_heartbeat_test.cpp matches these four lines verbatim
    if (armed)
        heartbeat_->enable();
    else
        loop_->removeEventSource(heartbeat_);
    // NOLINTEND(readability-braces-around-statements)
    if (!armed) {
        heartbeatAdded_ = false;
        OSSafeReleaseNULL(heartbeat_);
    }
    return line;
}

bool NativeSwitchWatchdog::heartbeatFilter(OSObject *, IOFilterInterruptEventSource *)
{
    switch_heartbeat_interrupt();
    return false;
}

void NativeSwitchWatchdog::heartbeatAction(OSObject *, IOInterruptEventSource *, int)
{}
#endif

// watchdogd crashed (kern_exit.c, which took no panic for it): userspace monitoring off, as watchdogd's own disable
// (method 3) leaves it, so the original check stays quiet and watchdogd's relaunch, asking whether monitoring is enabled
// (method 0), exits 0 instead of reconnecting. Off for the rest of the boot.
IOReturn NativeSwitchWatchdog::crashedGated(OSObject *owner, void *pid, void *signal, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_ || self->off_)
        return kIOReturnSuccess;
    const int sig = static_cast<int>(reinterpret_cast<intptr_t>(signal));
    if (IOPMRootDomainGetWillShutdown() && (sig == 15 || sig == 9))
        return kIOReturnSuccess;
    self->off_ = true;
    IOSimpleLock *lock = self->checkinLock();
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    self->setUserspaceMonitoring(false);
    self->setCheckinDeadline(0);
    IOSimpleLockUnlockEnableInterrupt(lock, state);
    if (self->timer_)
        self->timer_->cancelTimeout();
    IOLog("SwitchWatchdog: watchdogd[%d] crashed (signal %d): no panic for it; userspace watchdog off for this boot\n",
          static_cast<int>(reinterpret_cast<intptr_t>(pid)), sig);
    return kIOReturnSuccess;
}

IOReturn NativeSwitchWatchdog::verdictReadyGated(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_)
        return kIOReturnSuccess;
    self->verdictState_ = kVerdictReady;
    self->arm();
    return kIOReturnSuccess;
}

// thermalmonitord cannot report healthy this boot (a sensor it checks does not answer): userspace monitoring off, as
// after a watchdogd crash, so watchdogd reads "disabled" and exits 0 and an unhealthy thermalmonitord never ends in a
// watchdog panic. One line with what is missing.
IOReturn NativeSwitchWatchdog::thermalOffGated(OSObject *owner, void *why, void *, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_)
        return kIOReturnSuccess;
    self->verdictState_ = kVerdictFailed;
    if (self->off_)
        return kIOReturnSuccess;
    self->off_ = true;
    IOSimpleLock *lock = self->checkinLock();
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    self->setUserspaceMonitoring(false);
    self->setCheckinDeadline(0);
    IOSimpleLockUnlockEnableInterrupt(lock, state);
    if (self->timer_)
        self->timer_->cancelTimeout();
    IOLog("SwitchWatchdog: userspace watchdog off for this boot: thermalmonitord's sensors do not all answer (%s)\n",
          static_cast<const char *>(why));
    return kIOReturnSuccess;
}

void NativeSwitchWatchdog::daemonCrashed(int pid, int signal)
{
    if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) || !loop_)
        return;
    loop_->runAction(&NativeSwitchWatchdog::crashedGated, this, reinterpret_cast<void *>(static_cast<intptr_t>(pid)),
                     reinterpret_cast<void *>(static_cast<intptr_t>(signal)));
}

// Like the SoC watchdog in SC7: the deadline keeps the time it had left (mach_absolute_time may or may not count sleep).
IOReturn NativeSwitchWatchdog::sleepGated(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_ || self->asleep_)
        return kIOReturnSuccess;
    self->asleep_ = true;
    if (self->timer_)
        self->timer_->cancelTimeout();
    bool monitoring = false;
    const uint64_t deadline = self->snapshot(&monitoring);
    const uint64_t now = mach_absolute_time();
    self->pausedDeadline_ = monitoring && deadline > now ? deadline : 0;
    self->pausedLeft_ = self->pausedDeadline_ ? deadline - now : 0;
    return kIOReturnSuccess;
}

IOReturn NativeSwitchWatchdog::wakeGated(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    if (self->stopped_ || !self->asleep_)
        return kIOReturnSuccess;
    self->asleep_ = false;
    if (self->pausedDeadline_) {
        // Unless watchdogd changed it meanwhile, the deadline resumes with the time it had left.
        IOSimpleLock *lock = self->checkinLock();
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
        if (self->userspaceMonitoring() && self->checkinDeadline() == self->pausedDeadline_)
            self->setCheckinDeadline(mach_absolute_time() + self->pausedLeft_);
        IOSimpleLockUnlockEnableInterrupt(lock, state);
        self->pausedDeadline_ = self->pausedLeft_ = 0;
    }
    self->arm();
    return kIOReturnSuccess;
}

IOReturn NativeSwitchWatchdog::stopGated(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(owner);
    self->stopped_ = true;
    if (self->timer_)
        self->timer_->cancelTimeout();
#if DEVELOPMENT || DEBUG
    if (self->heartbeat_)
        self->heartbeat_->disable();
#endif
    return kIOReturnSuccess;
}

IOReturn NativeSwitchWatchdog::powerMessage(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    auto *self = static_cast<NativeSwitchWatchdog *>(target);
    if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) || !self->loop_)
        return kIOReturnSuccess;
    if (type == kIOMessageSystemWillSleep) {
        self->loop_->runAction(&NativeSwitchWatchdog::sleepGated, self);
    } else if (type == kIOMessageSystemWillNotSleep || type == kIOMessageSystemWillPowerOn ||
               type == kIOMessageSystemHasPoweredOn) {
        self->loop_->runAction(&NativeSwitchWatchdog::wakeGated, self);
    }
    return kIOReturnSuccess;  // acknowledged
}

extern "C" IOService *switch_watchdog_allocate(void)
{
    return new NativeSwitchWatchdog;
}

// kern_exit.c: watchdogd ended other than by exit(0). A process context (proc_exit), so the gate may block.
extern "C" void switch_watchdogd_crashed(int pid, int signal)
{
    NativeSwitchWatchdog *watchdog = __atomic_load_n(&gWatchdog, __ATOMIC_ACQUIRE);
    if (watchdog) {
        watchdog->daemonCrashed(pid, signal);
    } else {
        IOLog("SwitchWatchdog: watchdogd[%d] crashed (signal %d) with no NativeSwitchWatchdog: no panic for it\n", pid,
              signal);
    }
}

// The primary PMU watchdogd requires (IOService with IOPropertyMatch {IOPMUPrimary: 1}, else os_crash()). The Switch's
// PMIC (MAX77620) keeps no boot stage across a reset, so this only holds what watchdogd writes: IOPMUBootStage and
// IOPMUBootAppName (the foreground app), readable with ioreg. Its name is not AppleDialogSPMIPMU, which bluetoothd looks
// for; DumpPanic finds it, reads no IOPMUBootError* fault data from it, then writes IOPMUBootErrorClear as it does on
// J120's PMU: with no fault record here there is nothing to clear, so the write is taken as done.
// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class NativeSwitchPMU : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
OSDeclareDefaultStructors(NativeSwitchPMU)

    public : bool start(IOService *provider) override;
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(NativeSwitchPMU, IOService)

    bool NativeSwitchPMU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    setProperty("IOPMUPrimary", 1ULL, 32);  // an OSNumber: watchdogd matches @1, which a boolean would not equal
    // Their property writes: the sandbox profiles name J120's PMU class, not this one.
    setProperty("NativeSandboxGrantProcess", "watchdogd,DumpPanic");
    registerService();
    return true;
}

IOReturn NativeSwitchPMU::setProperties(OSObject *properties)
{
    const OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict)
        return kIOReturnBadArgument;
    static const char *const keys[] = {"IOPMUBootStage", "IOPMUBootAppName"};
    unsigned taken = dict->getObject("IOPMUBootErrorClear") ? 1 : 0;
    for (const char *key : keys) {
        OSObject *value = dict->getObject(key);
        if (!value)
            continue;
        if (!OSDynamicCast(OSNumber, value) && !OSDynamicCast(OSString, value) && !OSDynamicCast(OSData, value))
            return kIOReturnBadArgument;
        setProperty(key, value);
        ++taken;
    }
    return taken == dict->getCount() ? kIOReturnSuccess : kIOReturnUnsupported;
}

extern "C" IOService *switch_pmu_allocate(void)
{
    return new NativeSwitchPMU;
}
