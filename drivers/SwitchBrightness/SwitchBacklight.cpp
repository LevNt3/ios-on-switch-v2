// SPDX-License-Identifier: BSD-2-Clause-Patent
// The built-in display's backlight for iPadOS 17.7 CoreBrightness, and the display's power, driving the Switch OLED panel
// through TegraPanel (DCS commands; there is no PWM backlight). Boot-args in SwitchBrightness.h.
//
// What CoreBrightness expects (21H461; addresses in its dyld cache image and the kernelcache):
//   * -[BLControl findBacklight] / -[CBDisplayContaineriOS findBacklight] look up a registered service with
//     backlight-control = true; handleDisplayArrival: makes the built-in display module (CBDisplayModuleiOS) only if that
//     service conforms to "AppleARMBacklight" (IOObjectConformsTo, i.e. metaCast by class name). An IOHIDDevice gets the
//     external-display module instead.
//   * The module reads IODisplayParameters.brightness {min, max, value} (32-bit integers) and fails without it. Apple's
//     AppleARMBacklight publishes brightness 0..65536 (value 32768 at start), rawBrightness 0..2047, BrightnessMicroAmps
//     and BrightnessMilliNits. thermalmonitord reads brightness and BrightnessMilliNits {value, max} from the backlight
//     ("Failed to find nit params" without the latter).
//   * DisplayCreateWithID also reads backlight-calibration-parameters, the panel's luminance range in nits (16.16 fixed
//     point; publishCalibration below).
//   * DisplayCreateWithID returns no display in five places: no CF object, no IOObjectRetain of the service, no
//     IODisplayParameters, no backlight-marketing-table while new-backlight-architecture is set, no properties
//     dictionary. IODisplayParameters and backlight-marketing-table are published before backlight-control.
//
// SwitchBacklight is a plain IOService whose metaclass names the original AppleARMBacklight metaclass as its superclass
// (bound in original-bindings.S). Display power transitions run off this work loop on powerCall (THREAD_CALL_OPTIONS_ONCE),
// brightness commits run asynchronously through tegra_panel_set_brightness_async(), and IORegistry parameter publication
// is coalesced to kPublishIntervalNS so this work loop never stalls on 67-500 ms hardware waits or churns OSObjects.
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include "TegraPanel.h"
#include "SwitchBacklightMath.h"
#include "SwitchBrightness.h"
#include "../SwitchSuspend/SwitchWake.h"
#include "../TegraGM20B/TegraGM20BSleep.h"
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#include "../../kits/SwitchLock/SwitchRetainedService.h"
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "../../kits/SwitchTime/SwitchTime.h"

// The original AppleARMBacklight::gMetaClass (original-bindings.S), declared with a concrete type so that its address is
// a constant initializer. Nothing here constructs or calls it.
// NOLINTNEXTLINE(misc-use-internal-linkage): in an anonymous namespace it would make gOriginalAppleARMBacklightMeta internal
class OriginalBacklightMetaClass : public OSMetaClass {
public:
    OSObject *alloc() const override;
};

extern const OriginalBacklightMetaClass gOriginalAppleARMBacklightMeta __asm__("__ZN17AppleARMBacklight10gMetaClassE");

extern "C" __attribute__((weak)) bool native_legacy_display_set_scanout(bool)
{
    return false;
}

extern "C" __attribute__((weak)) void switch_touch_display_power(bool)
{}

extern "C" __attribute__((weak)) void switch_motion_display_power(bool)
{}

extern "C" __attribute__((weak)) void switch_suspend_release_wake_hold(void)
{}

extern "C" __attribute__((weak)) void switch_suspend_display_on(void)
{}

extern "C" __attribute__((weak)) void switch_wlan_display_power(bool)
{}

extern "C" __attribute__((weak)) void switch_joycon_display_power(bool)
{}

extern "C" __attribute__((weak)) void switch_emc_display_power(bool)
{}

namespace {
using namespace switch_backlight;
static_assert(kPanelMax == TEGRA_PANEL_BRIGHTNESS_MAX, "SwitchBacklightMath.h's panel range");
constexpr uint64_t kLongestFadeNS = 10000000000ULL;
constexpr uint64_t kSendIntervalNS = 50000000ULL;      // three frames at 60 Hz between panel commands
constexpr uint64_t kPublishIntervalNS = 250000000ULL;  // cap IORegistry OSObject churn to 4 Hz during ramps
#if DEVELOPMENT || DEBUG
constexpr uint32_t kQuietMS = 1000;
#endif

bool gDisplayOn = true;
#if DEVELOPMENT || DEBUG
bool gSawNits = false, gSawNitsCap = false, gSawDisplay = false;
#endif

OSDictionary *range(const OSNumber *min, const OSNumber *max, uint32_t value)
{
    OSDictionary *dict = OSDictionary::withCapacity(3);
    const OSNumber *currentNum = OSNumber::withNumber(value, 32);
    if (dict && min && max && currentNum) {
        dict->setObject("min", min);
        dict->setObject("max", max);
        dict->setObject("value", currentNum);
    } else {
        OSSafeReleaseNULL(dict);
    }
    OSSafeReleaseNULL(currentNum);
    return dict;
}

OSDictionary *calibration()
{
    const struct {
        const char *key;
        uint32_t value;
    } entries[] = {
        {"current-for-max-backlight", kNitsMax},
        {"current-for-mid-backlight", kNitsMid},
        {"hardware-max-current-limit", kNitsMax},
        {"lMaxProduct", kNitsMax},
        {"lMidProduct", kNitsMid},
        {"lMinProduct", kNitsMin},
        {"lMaxPanel", kNitsMax},
        {"lMidPanel", kNitsMid},
        {"lMinPanel", kNitsMin},
    };

    OSDictionary *dict = OSDictionary::withCapacity(sizeof(entries) / sizeof(entries[0]));
    for (const auto &entry : entries) {
        const OSNumber *number = OSNumber::withNumber(entry.value, 32);
        if (!dict || !number || !dict->setObject(entry.key, number)) {
            OSSafeReleaseNULL(number);
            OSSafeReleaseNULL(dict);
            return nullptr;
        }
        number->release();
    }
    return dict;
}

[[maybe_unused]] uint64_t msBetween(uint64_t from, uint64_t to)
{
    return switch_abs_to_ms(to - from);
}

[[maybe_unused]] uint64_t msSince(uint64_t start)
{
    return switch_ms_since(start);
}
}  // namespace

extern "C" bool switch_display_power_enabled(void)
{
    return !switch_boot_flag("switch-no-sleep");
}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchBacklight : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchBacklight) IOWorkLoop *loop = nullptr;
    IOTimerEventSource *work = nullptr;
    IOTimerEventSource *publishTimer = nullptr;
    IOInterruptEventSource *kickSource = nullptr;
#if DEVELOPMENT || DEBUG
    IOTimerEventSource *quiet = nullptr;
#endif
    IOTimerEventSource *guardTimer = nullptr;
    IOLock *callbackLock = nullptr;
    thread_call_t powerCall = nullptr;

    // Cross-thread request handoff (lock-free atomics, single consumer on this work loop).
    uint64_t requestSlot = 0;
    bool wantOn = true;
    bool suspended = false;
    bool shuttingDown = false;
    bool stopping = false;
    uint32_t pendingWakeSource = 0;
#if DEVELOPMENT || DEBUG
    unsigned nitsRequests = 0, brightnessRequests = 0;
#endif

    // Async brightness commit handoff (written off-loop by brightnessDone, consumed on loop).
    bool brightnessInFlight = false;
    bool brightnessCompleted = false;
    int brightnessResult = 0;
    unsigned brightnessSentRaw = ~0u;
    uint32_t brightnessNextCurrent = 0;

    // Async display power handoff (powerWorker never takes loop->runAction, so suspend/shutdown/stop can cancel_wait).
    bool powerInFlight = false;
    bool powerCompleted = false;
    bool powerTargetOn = true;
    uint32_t powerWakeLevel = kMax / 2;
    bool powerResultOn = true;
    unsigned powerResultRaw = ~0u;
    bool powerResultClearTarget = false;

    // Work loop state.
    switch_wake_guard guard = {};
    uint64_t guardTimeout = 0;
    uint32_t current = 0, from = 0, target = 0;
    uint32_t publishedCurrent = ~0u;
    uint32_t lit = kMax / 2;
    uint64_t rampStart = 0, rampLength = 0;
    uint64_t lastSend = 0, sendInterval = 0;
    uint64_t lastPublish = 0, publishInterval = 0;
    OSNumber *numZero = nullptr, *numMax = nullptr, *numPanelMax = nullptr, *numMilliNitsMax = nullptr;
#if DEVELOPMENT || DEBUG
    unsigned settleNits = 0, settleBrightness = 0;
#endif
    unsigned sentRaw = ~0u;
    bool panelOn = true, scanoutStopped = false, reportedFailure = false;

    static void workFired(OSObject *owner, IOTimerEventSource *sender);
    static void publishFired(OSObject *owner, IOTimerEventSource *sender);
    static void kickFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void guardFired(OSObject *owner, IOTimerEventSource *sender);
    static void powerWorker(thread_call_param_t arg, thread_call_param_t);
    static void brightnessDone(void *ctx, int result);

    void kick();
    void cancelTimers();
    void drainPowerWorker();
    void consumeCompletions();
    void consumeRequests(bool on);
    void startRamp(uint32_t value, uint64_t fadeNS);
    void finishBrightnessStep(bool sent);
    void stepBrightness();
    void step();
    void powerOff();
    void powerOn();
    void publishParameters(bool force = false);
    void publishWhitePointType();
    void disableAndRemoveSources();
#if DEVELOPMENT || DEBUG
    static void quietFired(OSObject *owner, IOTimerEventSource *sender);
#endif

public:
    bool sleepEnabled = false;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
    void requestPower(bool on);
    void expectWake(unsigned source);
    void suspend();
    void resume();
    bool shutdown();
};

// OSDefineMetaClassAndStructors(SwitchBacklight, IOService), except that the metaclass's superclass is the original
// AppleARMBacklight metaclass (see above). The C++ base class stays IOService.
SwitchBacklight::MetaClass SwitchBacklight::gMetaClass;
const OSMetaClass *const SwitchBacklight::metaClass = &SwitchBacklight::gMetaClass;
// NOLINTNEXTLINE(cppcoreguidelines-interfaces-global-init): only its address, a link-time constant
const OSMetaClass *const SwitchBacklight::superClass = &gOriginalAppleARMBacklightMeta;

SwitchBacklight::SwitchBacklight(const OSMetaClass *meta) : IOService(meta)
{}

SwitchBacklight::~SwitchBacklight() = default;

const OSMetaClass *SwitchBacklight::getMetaClass() const
{
    return &gMetaClass;
}

OSMetaClassConstructorInit(SwitchBacklight, IOService, ) OSDefineDefaultStructors(SwitchBacklight, IOService)

    namespace
{
    SwitchBacklight *gBacklight = nullptr;
    IOSimpleLock *gBacklightLock = nullptr;
    IOLock *gBacklightStartLock = nullptr;

    IOSimpleLock *ensureBacklightLock()
    {
        return switch_lazy_simple_lock(gBacklightLock);
    }

    IOLock *ensureBacklightStartLock()
    {
        return switch_lazy_lock(gBacklightStartLock);
    }

    SwitchBacklight *retainBacklight()
    {
        return switch_retained_service_retain<SwitchBacklight, __ATOMIC_ACQUIRE>(gBacklightLock, gBacklight);
    }

    void clearBacklight(SwitchBacklight * self)
    {
        switch_retained_service_clear<SwitchBacklight, __ATOMIC_RELEASE>(gBacklightLock, gBacklight, self);
    }
}  // namespace

void SwitchBacklight::kick()
{
    if (!callbackLock)
        return;
    IOLockLock(callbackLock);
    if (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) && kickSource)
        kickSource->interruptOccurred(nullptr, nullptr, 0);
    IOLockUnlock(callbackLock);
}

void SwitchBacklight::cancelTimers()
{
    if (work)
        work->cancelTimeout();
    if (publishTimer)
        publishTimer->cancelTimeout();
#if DEVELOPMENT || DEBUG
    if (quiet)
        quiet->cancelTimeout();
#endif
    if (guardTimer)
        guardTimer->cancelTimeout();
}

void SwitchBacklight::drainPowerWorker()
{
    if (powerCall && thread_call_cancel_wait(powerCall))
        release();
}

void SwitchBacklight::publishParameters(bool force)
{
    if (current == publishedCurrent)
        return;
    const uint64_t now = mach_absolute_time();
    if (!force && lastPublish != 0 && publishInterval != 0 && now - lastPublish < publishInterval) {
        if (publishTimer)
            publishTimer->wakeAtTime(lastPublish + publishInterval);
        return;
    }
    if (publishTimer)
        publishTimer->cancelTimeout();
    lastPublish = now;
    OSDictionary *parameters = OSDictionary::withCapacity(3);
    const OSDictionary *brightness = range(numZero, numMax, current);
    const unsigned rawLevel = toRaw(current);
    const OSDictionary *raw = range(numZero, numPanelMax, rawLevel);
    const OSDictionary *milliNits = range(numZero, numMilliNitsMax, rawToMilliNits(rawLevel));
    if (parameters && brightness && raw && milliNits) {
        parameters->setObject("brightness", brightness);
        parameters->setObject("rawBrightness", raw);
        parameters->setObject("BrightnessMilliNits", milliNits);
        setProperty("IODisplayParameters", parameters);
        publishedCurrent = current;
    }
    setProperty("brightness-nits", rawToNits(rawLevel), 32);
    OSSafeReleaseNULL(milliNits);
    OSSafeReleaseNULL(raw);
    OSSafeReleaseNULL(brightness);
    OSSafeReleaseNULL(parameters);
}

void SwitchBacklight::brightnessDone(void *ctx, int result)
{
    auto *self = static_cast<SwitchBacklight *>(ctx);
    __atomic_store_n(&self->brightnessResult, result, __ATOMIC_RELEASE);
    __atomic_store_n(&self->brightnessCompleted, true, __ATOMIC_RELEASE);
    self->kick();
    self->release();
}

void SwitchBacklight::startRamp(uint32_t value, uint64_t fadeNS)
{
    from = current;
    target = value > kMax ? kMax : value;
    if (target)
        lit = target;
    rampStart = mach_absolute_time();
    rampLength = switch_abs_from_ns(fadeNS > kLongestFadeNS ? kLongestFadeNS : fadeNS);
}

// Runs off SwitchBacklight::loop on powerCall. The DC still scans out here; it is stopped only once the panel is asleep.
void SwitchBacklight::powerOff()
{
    const uint64_t start = mach_absolute_time();
    switch_als_set_active(false);
    const uint64_t als = mach_absolute_time();
    switch_touch_display_power(false);
    switch_motion_display_power(false);
    const uint64_t touch = mach_absolute_time();
    const int err = tegra_panel_power_off();
    if (err)
        IOLog("SwitchBacklight: panel off failed (%d): the display is not running\n", err);
    const uint64_t panel = mach_absolute_time();
    scanoutStopped = native_legacy_display_set_scanout(false);
    tegra_gm20b_display_power(false);
    switch_emc_display_power(false);
    switch_joycon_display_power(false);
    switch_wlan_display_power(false);
    powerResultOn = false;
    powerResultRaw = ~0u;
    powerResultClearTarget = false;
    switch_power_journal(
        "SwitchBacklight: display off in %llu ms (als %llu, touch %llu, panel %llu %s, scanout %llu %s)",
        msSince(start), msBetween(start, als), msBetween(als, touch), msBetween(touch, panel),
        err ? "not running" : "asleep", msSince(panel), scanoutStopped ? "stopped" : "still running");
    switch_power_journal_flush(false);
}

// Runs off SwitchBacklight::loop on powerCall. TegraPanel's first step waits for a frame end of the restarted DC.
void SwitchBacklight::powerOn()
{
    const uint64_t start = mach_absolute_time();
    switch_emc_display_power(true);
    tegra_gm20b_display_power(true);
    switch_touch_display_power(true);
    switch_wlan_display_power(true);
    switch_joycon_display_power(true);
    const uint64_t touch = mach_absolute_time();
    if (scanoutStopped && !native_legacy_display_set_scanout(true)) {
        panic("SwitchBacklight: the display did not restart DC A's scanout for wake");
    }
    scanoutStopped = false;
    switch_als_set_active(true);
    const uint64_t scanout = mach_absolute_time();
    const int level = static_cast<int>(toRaw(powerWakeLevel));
    const int err = tegra_panel_power_on(level);
    if (err)
        IOLog("SwitchBacklight: panel on failed (%d): the display is not running\n", err);
    const uint64_t panel = mach_absolute_time();
    powerResultOn = true;
    powerResultRaw = err || level < 0 ? ~0u : static_cast<unsigned>(level);
    powerResultClearTarget = level >= 0;
    __atomic_store_n(&gDisplayOn, true, __ATOMIC_RELEASE);
    switch_suspend_release_wake_hold();
    switch_suspend_display_on();
    switch_motion_display_power(true);
    switch_power_journal("SwitchBacklight: display on in %llu ms (touch %llu, scanout and als %llu, panel %llu %s; "
                         "level %d)",
                         msSince(start), msBetween(start, touch), msBetween(touch, scanout), msBetween(scanout, panel),
                         err ? "not running" : "awake", level);
}

void SwitchBacklight::powerWorker(thread_call_param_t arg, thread_call_param_t)
{
    auto *self = static_cast<SwitchBacklight *>(arg);
    if (!__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&self->suspended, __ATOMIC_ACQUIRE)) {
        if (self->powerTargetOn)
            self->powerOn();
        else
            self->powerOff();
        __atomic_store_n(&self->powerCompleted, true, __ATOMIC_RELEASE);
        self->kick();
    }
    self->release();
}

void SwitchBacklight::consumeCompletions()
{
    if (__atomic_exchange_n(&powerCompleted, false, __ATOMIC_ACQ_REL)) {
        powerInFlight = false;
        panelOn = powerResultOn;
        sentRaw = powerResultRaw;
        if (powerResultClearTarget && target == 0)
            target = current = lit;
        __atomic_store_n(&gDisplayOn, panelOn, __ATOMIC_RELEASE);
        publishParameters(true);
    }
    if (__atomic_exchange_n(&brightnessCompleted, false, __ATOMIC_ACQ_REL)) {
        brightnessInFlight = false;
        const int err = __atomic_load_n(&brightnessResult, __ATOMIC_ACQUIRE);
        if (err != 0) {
            if (!reportedFailure)
                IOLog("SwitchBacklight: panel brightness %u failed (%d)\n", brightnessSentRaw, err);
            reportedFailure = true;
            current = target;
        } else {
            reportedFailure = false;
            sentRaw = brightnessSentRaw;
            current = brightnessNextCurrent;
        }
        finishBrightnessStep(true);
    }
}

void SwitchBacklight::finishBrightnessStep(bool sent)
{
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || __atomic_load_n(&suspended, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return;
    if (current != target) {
        const uint64_t deadline =
            nextRampDeadline(mach_absolute_time(), rampStart, rampLength, lastSend, sendInterval, sent);
        if (deadline)
            work->wakeAtTime(deadline);
        else
            kick();
        return;
    }
    if (!__atomic_load_n(&requestSlot, __ATOMIC_RELAXED))
        publishParameters();
#if DEVELOPMENT || DEBUG
    if (settleNits || settleBrightness)
        quiet->setTimeoutMS(kQuietMS);
#endif
}

void SwitchBacklight::consumeRequests(bool on)
{
    if (on) {
        switch_wake_guard_display_on(&guard);
        guardTimer->cancelTimeout();
    } else if (__atomic_load_n(&pendingWakeSource, __ATOMIC_RELAXED)) {
        const uint32_t pending = __atomic_exchange_n(&pendingWakeSource, 0u, __ATOMIC_ACQ_REL);
        if (pending && switch_wake_guard_arm(&guard, pending - 1, mach_absolute_time(), guardTimeout, panelOn || on)) {
            guardTimer->setTimeoutMS(SWITCH_WAKE_GUARD_MS);
            tegra_gm20b_display_expected();
        }
    }
    uint64_t req = 0;
    if (__atomic_load_n(&requestSlot, __ATOMIC_RELAXED))
        req = __atomic_exchange_n(&requestSlot, 0ULL, __ATOMIC_ACQ_REL);
#if DEVELOPMENT || DEBUG
    if (__atomic_load_n(&nitsRequests, __ATOMIC_RELAXED))
        settleNits += __atomic_exchange_n(&nitsRequests, 0u, __ATOMIC_RELAXED);
    if (__atomic_load_n(&brightnessRequests, __ATOMIC_RELAXED))
        settleBrightness += __atomic_exchange_n(&brightnessRequests, 0u, __ATOMIC_RELAXED);
#endif
    if (req)
        startRamp(unpackRequestValue(req), unpackRequestFadeNS(req));
}

void SwitchBacklight::stepBrightness()
{
    if (brightnessInFlight)
        return;
    uint32_t next = target;
    const uint64_t elapsed = mach_absolute_time() - rampStart;
    if (rampLength && elapsed < rampLength) {
        next = static_cast<uint32_t>(static_cast<int64_t>(from) +
                                     (static_cast<int64_t>(target) - static_cast<int64_t>(from)) *
                                         static_cast<int64_t>(elapsed) / static_cast<int64_t>(rampLength));
    }
    const unsigned raw = toRaw(next);
    if (raw == sentRaw) {
        current = next;
        finishBrightnessStep(false);
        return;
    }
    const uint64_t now = mach_absolute_time();
    if (lastSend && now - lastSend < sendInterval) {
        work->wakeAtTime(lastSend + sendInterval);
        return;
    }
    lastSend = now;
    brightnessSentRaw = raw;
    brightnessNextCurrent = next;
    brightnessInFlight = true;
    retain();
    const int err = tegra_panel_set_brightness_async(raw, &SwitchBacklight::brightnessDone, this);
    if (err != 0) {
        brightnessInFlight = false;
        release();
        if (err == -16) {
            work->wakeAtTime(now + sendInterval);
            return;
        }
        if (!reportedFailure)
            IOLog("SwitchBacklight: panel brightness %u failed (%d)\n", raw, err);
        reportedFailure = true;
        current = target;
        finishBrightnessStep(false);
    }
}

void SwitchBacklight::step()
{
    consumeCompletions();
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || __atomic_load_n(&suspended, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return;
    const bool on = __atomic_load_n(&wantOn, __ATOMIC_ACQUIRE);
    consumeRequests(on);
    if (powerInFlight)
        return;
    if (on != panelOn) {
        powerTargetOn = on;
        powerWakeLevel = target ? target : lit;
        powerInFlight = true;
        retain();
        if (thread_call_enter(powerCall))
            release();
        return;
    }
    __atomic_store_n(&gDisplayOn, panelOn, __ATOMIC_RELEASE);
    if (!panelOn) {
        current = target;
        publishParameters(true);
        return;
    }
    stepBrightness();
}

#if DEVELOPMENT || DEBUG
void SwitchBacklight::quietFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchBacklight, owner);
    if (!self || (!self->settleNits && !self->settleBrightness))
        return;
    const unsigned raw = toRaw(self->current);
    const uint32_t nits = rawToNits(raw);
    os_log(OS_LOG_DEFAULT,
           "SwitchBacklight: panel %u (%u.%02u nits) after %u brightness-nits and %u brightness requests", raw,
           nits >> 16, ((nits & 0xffff) * 100) >> 16, self->settleNits, self->settleBrightness);
    self->settleNits = self->settleBrightness = 0;
}
#endif

void SwitchBacklight::workFired(OSObject *owner, IOTimerEventSource *)
{
    if (auto *self = OSDynamicCast(SwitchBacklight, owner))
        self->step();
}

void SwitchBacklight::publishFired(OSObject *owner, IOTimerEventSource *)
{
    if (auto *self = OSDynamicCast(SwitchBacklight, owner))
        self->publishParameters(true);
}

void SwitchBacklight::kickFired(OSObject *owner, IOInterruptEventSource *, int)
{
    if (auto *self = OSDynamicCast(SwitchBacklight, owner))
        self->step();
}

void SwitchBacklight::guardFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(SwitchBacklight, owner);
    if (!self || __atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&self->suspended, __ATOMIC_ACQUIRE) || __atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE))
        return;
    const bool on = __atomic_load_n(&self->wantOn, __ATOMIC_ACQUIRE);
    const unsigned source = self->guard.source;
    const int verdict = switch_wake_guard_check(&self->guard, mach_absolute_time(), self->panelOn, on);
    if (verdict < 0) {
        sender->setTimeoutMS(50);
        return;
    }
    if (verdict == 0)
        return;
    __atomic_store_n(&self->wantOn, true, __ATOMIC_RELEASE);
    switch_power_event("SwitchBacklight: %s with the panel off and no display-on request from the render server in "
                       "%u ms: the kernel lights the panel (SpringBoard or backboardd not answering?)",
                       switch_wake_source_name(source), SWITCH_WAKE_GUARD_MS);
    switch_wake_stackshot(switch_wake_source_name(source));
    self->step();
}

IOReturn SwitchBacklight::setProperties(OSObject *properties)
{
    const OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict)
        return kIOReturnBadArgument;
#if DEVELOPMENT || DEBUG
    if (const OSNumber *nvram = OSDynamicCast(OSNumber, dict->getObject("DisplayBrightnessNitsNVRAM"))) {
        if (!__atomic_load_n(&gSawDisplay, __ATOMIC_RELAXED) &&
            !__atomic_exchange_n(&gSawDisplay, true, __ATOMIC_RELAXED)) {
            IOLog("SwitchBacklight: CoreBrightness made its display (new backlight architecture, NVRAM %u nits): "
                  "libEDR's server starts next\n",
                  nvram->unsigned32BitValue() >> 16);
        }
    }
#endif
    if (OSNumber *cap = OSDynamicCast(OSNumber, dict->getObject("brightness-nits-cap"))) {
        setProperty("brightness-nits-cap", cap);
#if DEVELOPMENT || DEBUG
        if (!__atomic_load_n(&gSawNitsCap, __ATOMIC_RELAXED) &&
            !__atomic_exchange_n(&gSawNitsCap, true, __ATOMIC_RELAXED)) {
            IOLog("SwitchBacklight: first brightness-nits-cap %u nits (recorded only)\n",
                  cap->unsigned32BitValue() >> 16);
        }
#endif
    }
    const OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"));
    const OSNumber *brightness = OSDynamicCast(OSNumber, dict->getObject("brightness"));
    if (!nits && !brightness)
        return kIOReturnSuccess;
    uint32_t value = 0;
    uint64_t fadeNS = 0;
    if (nits) {
        const int32_t requested = static_cast<int32_t>(nits->unsigned32BitValue());
        value = nitsToBrightness(requested);
#if DEVELOPMENT || DEBUG
        if (!__atomic_load_n(&gSawNits, __ATOMIC_RELAXED) && !__atomic_exchange_n(&gSawNits, true, __ATOMIC_RELAXED)) {
            // NOLINTBEGIN(bugprone-signed-bitwise): signed 16.16 nits, as CoreBrightness sends them
            IOLog("SwitchBacklight: CoreBrightness sets brightness-nits (first %d.%02d nits, panel %u)\n",
                  requested >> 16, (((requested & 0xffff) * 100) >> 16), toRaw(value));
            // NOLINTEND(bugprone-signed-bitwise)
        }
#endif
    } else {
        const OSNumber *fade = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"));
        value = brightness->unsigned32BitValue();
        fadeNS = fade ? fade->unsigned64BitValue() * 1000000000ULL / 65536 : 0;
    }
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return kIOReturnSuccess;
#if DEVELOPMENT || DEBUG
    __atomic_fetch_add(nits ? &nitsRequests : &brightnessRequests, 1u, __ATOMIC_RELAXED);
#endif
    __atomic_store_n(&requestSlot, packRequest(value, fadeNS), __ATOMIC_RELEASE);
    if (!__atomic_load_n(&suspended, __ATOMIC_ACQUIRE))
        kick();
    return kIOReturnSuccess;
}

void SwitchBacklight::requestPower(bool on)
{
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return;
    if (!on)
        __atomic_store_n(&gDisplayOn, false, __ATOMIC_RELEASE);
    if (on)
        __atomic_store_n(&pendingWakeSource, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&wantOn, on, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&suspended, __ATOMIC_ACQUIRE))
        kick();
}

void SwitchBacklight::expectWake(unsigned source)
{
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
        return;
    if (__atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE) || __atomic_load_n(&wantOn, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&pendingWakeSource, source + 1, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&suspended, __ATOMIC_ACQUIRE))
        kick();
}

void SwitchBacklight::suspend()
{
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchBacklight *>(owner);
                __atomic_store_n(&self->suspended, true, __ATOMIC_RELEASE);
                self->cancelTimers();
                return kIOReturnSuccess;
            },
            this);
    } else {
        __atomic_store_n(&suspended, true, __ATOMIC_RELEASE);
    }
    drainPowerWorker();
    if (!loop)
        return;
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBacklight *>(owner);
            self->consumeCompletions();
            self->powerInFlight = false;
            self->cancelTimers();
            return kIOReturnSuccess;
        },
        this);
}

void SwitchBacklight::resume()
{
    if (!loop) {
        if (!__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
            __atomic_store_n(&suspended, false, __ATOMIC_RELEASE);
        return;
    }
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBacklight *>(owner);
            if (__atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE))
                return kIOReturnSuccess;
            __atomic_store_n(&self->suspended, false, __ATOMIC_RELEASE);
            if (self->guard.armed && self->guardTimer)
                self->guardTimer->setTimeoutMS(SWITCH_WAKE_GUARD_MS);
            const bool pending = __atomic_load_n(&self->requestSlot, __ATOMIC_ACQUIRE) != 0 ||
                                 __atomic_load_n(&self->pendingWakeSource, __ATOMIC_ACQUIRE) != 0 ||
                                 __atomic_load_n(&self->wantOn, __ATOMIC_ACQUIRE) != self->panelOn ||
                                 self->current != self->target;
            if (pending)
                self->kick();
            return kIOReturnSuccess;
        },
        this);
}

bool SwitchBacklight::shutdown()
{
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchBacklight *>(owner);
                __atomic_store_n(&self->shuttingDown, true, __ATOMIC_RELEASE);
                __atomic_store_n(&self->requestSlot, 0ULL, __ATOMIC_RELEASE);
                __atomic_store_n(&self->pendingWakeSource, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&self->wantOn, false, __ATOMIC_RELEASE);
                __atomic_store_n(&gDisplayOn, false, __ATOMIC_RELEASE);
                switch_wake_guard_display_on(&self->guard);
                self->cancelTimers();
                return kIOReturnSuccess;
            },
            this);
    } else {
        __atomic_store_n(&shuttingDown, true, __ATOMIC_RELEASE);
        __atomic_store_n(&requestSlot, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&pendingWakeSource, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&wantOn, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gDisplayOn, false, __ATOMIC_RELEASE);
    }
    drainPowerWorker();
    bool alreadyDark = false;
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *out, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchBacklight *>(owner);
                self->consumeCompletions();
                self->powerInFlight = false;
                __atomic_store_n(&gDisplayOn, false, __ATOMIC_RELEASE);
                self->cancelTimers();
                *static_cast<bool *>(out) = !self->panelOn;
                return kIOReturnSuccess;
            },
            this, &alreadyDark);
    }
    return alreadyDark;
}

void SwitchBacklight::publishWhitePointType()
{
    const IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    uint32_t type = 0;
    if (chosen && switch_dt_value(chosen, "switch-whitepoint-type", &type))
        setProperty("default-whitepoint-type", &type, sizeof(type));
    OSSafeReleaseNULL(chosen);
}

void SwitchBacklight::disableAndRemoveSources()
{
    if (callbackLock) {
        IOLockLock(callbackLock);
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
    }
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                static_cast<SwitchBacklight *>(owner)->cancelTimers();
                return kIOReturnSuccess;
            },
            this);
    }
    drainPowerWorker();
    if (work) {
        work->cancelTimeout();
        if (loop)
            loop->removeEventSource(work);
        OSSafeReleaseNULL(work);
    }
    if (publishTimer) {
        publishTimer->cancelTimeout();
        if (loop)
            loop->removeEventSource(publishTimer);
        OSSafeReleaseNULL(publishTimer);
    }
    if (kickSource) {
        kickSource->disable();
        if (loop)
            loop->removeEventSource(kickSource);
        OSSafeReleaseNULL(kickSource);
    }
#if DEVELOPMENT || DEBUG
    if (quiet) {
        quiet->cancelTimeout();
        if (loop)
            loop->removeEventSource(quiet);
        OSSafeReleaseNULL(quiet);
    }
#endif
    if (guardTimer) {
        guardTimer->cancelTimeout();
        if (loop)
            loop->removeEventSource(guardTimer);
        OSSafeReleaseNULL(guardTimer);
    }
}

bool SwitchBacklight::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    sendInterval = switch_abs_from_ns(kSendIntervalNS);
    publishInterval = switch_abs_from_ns(kPublishIntervalNS);
    sleepEnabled = switch_display_power_enabled();
    guardTimeout = switch_abs_from_ms(SWITCH_WAKE_GUARD_MS);
    callbackLock = IOLockAlloc();
    powerCall =
        thread_call_allocate_with_options(powerWorker, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    loop = IOWorkLoop::workLoop();
    work = loop ? IOTimerEventSource::timerEventSource(this, &SwitchBacklight::workFired) : nullptr;
    publishTimer = loop ? IOTimerEventSource::timerEventSource(this, &SwitchBacklight::publishFired) : nullptr;
    kickSource = loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchBacklight::kickFired) : nullptr;
#if DEVELOPMENT || DEBUG
    quiet = loop ? IOTimerEventSource::timerEventSource(this, &SwitchBacklight::quietFired) : nullptr;
#endif
    guardTimer = loop ? IOTimerEventSource::timerEventSource(this, &SwitchBacklight::guardFired) : nullptr;
    numZero = OSNumber::withNumber(0ULL, 32);
    numMax = OSNumber::withNumber(kMax, 32);
    numPanelMax = OSNumber::withNumber(TEGRA_PANEL_BRIGHTNESS_MAX, 32);
    numMilliNitsMax = OSNumber::withNumber(kMilliNitsMax, 32);
    if (!callbackLock || !powerCall || !work || !publishTimer || !kickSource || !guardTimer || !numZero || !numMax ||
        !numPanelMax || !numMilliNitsMax || loop->addEventSource(work) != kIOReturnSuccess ||
        loop->addEventSource(publishTimer) != kIOReturnSuccess ||
        loop->addEventSource(kickSource) != kIOReturnSuccess || loop->addEventSource(guardTimer) != kIOReturnSuccess
#if DEVELOPMENT || DEBUG
        || !quiet || loop->addEventSource(quiet) != kIOReturnSuccess
#endif
    ) {
        IOLog("SwitchBacklight: work loop setup failed\n");
        disableAndRemoveSources();
        return false;
    }
    kickSource->enable();
    const int boot = tegra_panel_boot_brightness();
    current = target = boot >= 0 ? toBrightness(static_cast<unsigned>(boot)) : kMax / 2;
    if (current)
        lit = current;
    setName("backlight");
    publishParameters();
    publishWhitePointType();
    uint32_t ignore = 1;
    setProperty("ignore-IOMFB", &ignore, sizeof(ignore));
    if (OSDictionary *parameters = calibration()) {
        setProperty("backlight-calibration-parameters", parameters);
        parameters->release();
    } else {
        IOLog("SwitchBacklight: no memory for backlight-calibration-parameters: auto-brightness stays at 0..1 nits\n");
    }
    OSData *table = OSData::withBytes(kMarketingTable, sizeof(kMarketingTable));
    const bool marketing = (table != nullptr) && setProperty("backlight-marketing-table", table);
    OSSafeReleaseNULL(table);
    if (marketing) {
        setProperty("new-backlight-architecture", kOSBooleanTrue);
    } else {
        IOLog("SwitchBacklight: no memory for backlight-marketing-table: legacy backlight architecture (faded "
              "auto-brightness steps do not reach the panel)\n");
    }
    if (OSDynamicCast(OSDictionary, getProperty("IODisplayParameters"))) {
        setProperty("backlight-control", kOSBooleanTrue);
    } else {
        IOLog("SwitchBacklight: no memory for IODisplayParameters: no backlight-control, CoreBrightness and Core "
              "Animation see no backlight (brightness stays as booted; display power still works)\n");
    }
    setProperty("NativeSandboxGrantProcess", "backboardd");
    registerService();
#if DEVELOPMENT || DEBUG
    IOLog("SwitchBacklight: started (display power %s)\n", sleepEnabled ? "on" : "off");
#endif
    return true;
}

void SwitchBacklight::stop(IOService *provider)
{
    clearBacklight(this);
    disableAndRemoveSources();
    IOService::stop(provider);
}

void SwitchBacklight::free()
{
    clearBacklight(this);
    disableAndRemoveSources();
    if (powerCall) {
        thread_call_free(powerCall);
        powerCall = nullptr;
    }
    OSSafeReleaseNULL(numZero);
    OSSafeReleaseNULL(numMax);
    OSSafeReleaseNULL(numPanelMax);
    OSSafeReleaseNULL(numMilliNitsMax);
    OSSafeReleaseNULL(loop);
    if (callbackLock) {
        IOLockFree(callbackLock);
        callbackLock = nullptr;
    }
    IOService::free();
}

extern "C" int switch_backlight_start(void)
{
    if (__atomic_load_n(&gBacklight, __ATOMIC_ACQUIRE))
        return 0;
    IOSimpleLock *backlightLock = ensureBacklightLock();
    IOLock *startLock = ensureBacklightStartLock();
    if (!backlightLock || !startLock)
        return -1;
    IOLockLock(startLock);
    if (__atomic_load_n(&gBacklight, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(startLock);
        return 0;
    }
    const OSSymbol *name = OSSymbol::withCStringNoCopy("AppleARMBacklight");
    const OSMetaClass *original = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (original != static_cast<const OSMetaClass *>(&gOriginalAppleARMBacklightMeta)) {
        IOLog("SwitchBacklight: AppleARMBacklight is %p, binding %p (AppleARMPlatform not loaded?)\n", original,
              &gOriginalAppleARMBacklightMeta);
        IOLockUnlock(startLock);
        return -1;
    }
    IOService *resources = IOService::getResourceService();
    SwitchBacklight *candidate = OSTypeAlloc(SwitchBacklight);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources)) {
        IOLog("SwitchBacklight: attach failed\n");
        OSSafeReleaseNULL(candidate);
        IOLockUnlock(startLock);
        return -1;
    }
    if (!candidate->start(resources)) {
        candidate->detach(resources);
        candidate->release();
        IOLockUnlock(startLock);
        return -1;
    }
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(backlightLock);
    __atomic_store_n(&gBacklight, candidate, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(backlightLock, state);
    IOLockUnlock(startLock);
    return 0;
}

extern "C" bool switch_display_power_request(bool on)
{
    SwitchBacklight *backlight = retainBacklight();
    if (!backlight)
        return false;
    const bool enabled = backlight->sleepEnabled;
    if (enabled)
        backlight->requestPower(on);
    backlight->release();
    return enabled;
}

extern "C" bool switch_display_is_on(void)
{
    return __atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE);
}

extern "C" void switch_backlight_expect_wake(unsigned source)
{
    SwitchBacklight *backlight = retainBacklight();
    if (!backlight)
        return;
    if (backlight->sleepEnabled)
        backlight->expectWake(source);
    backlight->release();
}

extern "C" void switch_backlight_suspend(void)
{
    SwitchBacklight *backlight = retainBacklight();
    if (!backlight)
        return;
    backlight->suspend();
    backlight->release();
}

extern "C" void switch_backlight_resume(void)
{
    SwitchBacklight *backlight = retainBacklight();
    if (!backlight)
        return;
    backlight->resume();
    backlight->release();
}

extern "C" bool switch_backlight_shutdown(void)
{
    SwitchBacklight *backlight = retainBacklight();
    if (!backlight)
        return false;
    const bool dark = backlight->shutdown();
    backlight->release();
    return dark;
}
