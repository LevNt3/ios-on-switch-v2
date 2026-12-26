// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchHIDInject.h"

#if DEVELOPMENT || DEBUG
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <string.h>
#include "../SwitchJoyCon/SwitchJoyConTouch.h"
#include "../SwitchPower/SwitchPower.h"
#include "../SwitchSuspend/SwitchWakeSources.h"
#include "SwitchHID.h"
#include "SwitchHIDInjectABI.h"
#include "../../kits/SwitchTime/SwitchTime.h"

extern "C" __attribute__((weak)) bool switch_display_is_on(void)
{
    return true;
}

extern "C" __attribute__((weak)) void switch_joycon_note_touch_ms(uint64_t)
{}

extern "C" __attribute__((weak)) void switch_display_note_touch(void)
{}

extern "C" __attribute__((weak)) void switch_wake_event(unsigned)
{}

extern "C" __attribute__((weak)) void switch_motion_last_orientation(uint8_t *orientation, uint64_t *stamp)
{
    if (orientation)
        *orientation = 0;
    if (stamp)
        *stamp = 0;
}

#if SWITCH_RECORDER
extern "C" __attribute__((weak)) void switch_recorder_mark(void)
{}
#endif

namespace {
IOLock *gLock;
IOLock *gKeyboardCreateLock;
IOService *gTouchDevice;
IOService *gButtonsDevice;
IOService *gKeyboardDevice;
SwitchHIDInjectTouchTracker gTouchTracker;
SwitchHIDInjectKeyState gKeyState;
uint8_t gButtonsMask;
uint64_t gLastTouchStamp;
uint64_t gNextOwnerId;

IOLock *ensureLockSlot(IOLock **slot)
{
    IOLock *cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (cur)
        return cur;
    IOLock *fresh = IOLockAlloc();
    if (!fresh)
        return nullptr;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(slot, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}

IOLock *ensureLock()
{
    return ensureLockSlot(&gLock);
}

IOService *copyDevice(IOService *const *slot)
{
    IOLock *lock = ensureLock();
    if (!lock)
        return nullptr;
    IOLockLock(lock);
    IOService *dev = *slot;
    if (dev && !dev->isInactive()) {
        dev->retain();
    } else {
        dev = nullptr;
    }
    IOLockUnlock(lock);
    return dev;
}

// Keyboard HID device is created lazily on first key injection so normal dev boots do not hide the software keyboard.
IOService *acquireKeyboardDevice()
{
    IOService *existing = copyDevice(&gKeyboardDevice);
    if (existing)
        return existing;
    IOLock *createLock = ensureLockSlot(&gKeyboardCreateLock);
    IOLock *lock = ensureLock();
    if (!createLock || !lock)
        return nullptr;
    IOLockLock(createLock);
    IOService *dev = copyDevice(&gKeyboardDevice);
    if (!dev) {
        IOService *created = switch_hid_create(kSwitchHIDKeyboard);
        if (created) {
            IOLockLock(lock);
            __atomic_store_n(&gKeyboardDevice, created, __ATOMIC_RELEASE);
            dev = created;
            dev->retain();
            IOLockUnlock(lock);
            for (unsigned attempt = 0; attempt < 50 && !switch_hid_has_event_driver(dev); ++attempt)
                IOSleep(10);
        }
    }
    IOLockUnlock(createLock);
    return dev;
}

void retireKeyboardDevice()
{
    if (!__atomic_load_n(&gKeyboardDevice, __ATOMIC_ACQUIRE))
        return;
    IOLock *createLock = ensureLockSlot(&gKeyboardCreateLock);
    IOLock *lock = ensureLock();
    if (!createLock || !lock)
        return;
    IOLockLock(createLock);
    IOLockLock(lock);
    IOService *kbd = gKeyboardDevice;
    if (kbd && gKeyState.empty()) {
        __atomic_store_n(&gKeyboardDevice, static_cast<IOService *>(nullptr), __ATOMIC_RELEASE);
        kbd->retain();
    } else {
        kbd = nullptr;
    }
    IOLockUnlock(lock);
    if (kbd) {
        kbd->terminate();
        kbd->release();
    }
    IOLockUnlock(createLock);
}

void buildTouchReport(const SwitchHIDInjectTouchTracker &tracker, uint32_t changedMask, uint64_t stamp,
                      SwitchTouchReport &report)
{
    report = {};
    report.id = 1;
    uint8_t activeCount = 0;
    for (unsigned i = 0; i < kSwitchTouchSlots; ++i) {
        const bool down = tracker.slots[i].down;
        const bool active = down || ((changedMask & (1u << i)) != 0);
        report.slot[i].flags = static_cast<uint8_t>((active ? kSwitchTouchValid : 0u) |
                                                    (down ? (kSwitchTouchTip | kSwitchTouchInRange) : 0u));
        report.slot[i].contact = static_cast<uint8_t>(i);
        report.slot[i].x = tracker.slots[i].x;
        report.slot[i].y = tracker.slots[i].y;
        if (active)
            ++activeCount;
    }
    report.contactCount = activeCount;
    report.scanTime = static_cast<uint16_t>(switch_abs_to_us(stamp) / 100ULL);
}

IOReturn dispatchTouchLocked(IOLock *lock, uint32_t changedMask)
{
    IOService *dev = gTouchDevice;
    if (!dev || dev->isInactive()) {
        IOLockUnlock(lock);
        return kIOReturnNotReady;
    }
    dev->retain();
    uint64_t stamp = mach_absolute_time();
    if (stamp <= gLastTouchStamp)
        stamp = gLastTouchStamp + 1;
    gLastTouchStamp = stamp;
    SwitchTouchReport report = {};
    buildTouchReport(gTouchTracker, changedMask, stamp, report);
    const uint32_t edges = gTouchTracker.edgeMask(changedMask);
    const bool anyDown = gTouchTracker.anyDown();
    IOLockUnlock(lock);

    if (anyDown && switch_display_is_on()) {
        switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
        switch_display_note_touch();
    }
    switch_hid_set_edge_contacts(dev, edges);
    const IOReturn status = switch_hid_post_at(dev, &report, sizeof(report), stamp);
    if (report.contactCount)
        switch_joycon_note_touch_ms(switch_abs_to_ms(stamp));
    dev->release();
    if (anyDown)
        retireKeyboardDevice();
    return status;
}

IOReturn postButtons(IOService *dev, uint8_t mask)
{
    const SwitchButtonsReport report = {1, mask};
    return switch_hid_post(dev, &report, sizeof(report));
}

IOReturn postKeyboard(IOService *dev, const SwitchKeyboardReport &report)
{
    return switch_hid_post(dev, &report, sizeof(report));
}
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchHIDInjectClient : public IOUserClient {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchHIDInjectClient)

        uint64_t ownerId = 0;
    uint8_t heldButtons = 0;
    bool heldKeys = false;

    static IOReturn handleInfo(IOExternalMethodArguments *args)
    {
        if (!args || !args->structureOutput || args->structureOutputSize < sizeof(SwitchHIDInjectInfo))
            return kIOReturnBadArgument;
        uint8_t orientation = 0;
        uint64_t stamp = 0;
        switch_motion_last_orientation(&orientation, &stamp);
        SwitchHIDInjectInfo info = {};
        info.logicalWidth = SWITCH_HID_INJECT_LOGICAL_WIDTH;
        info.logicalHeight = SWITCH_HID_INJECT_LOGICAL_HEIGHT;
        info.reportWidth = kSwitchTouchReportWidth;
        info.reportHeight = kSwitchTouchReportHeight;
        info.portraitNative = SWITCH_PORTRAIT_NATIVE ? 1 : 0;
        info.displayOn = switch_display_is_on() ? 1 : 0;
        info.orientation = orientation;
#if SWITCH_RECORDER
        info.recorderEnabled = 1;
#else
        info.recorderEnabled = 0;
#endif
        memcpy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        return kIOReturnSuccess;
    }

    IOReturn handleTouchFrame(const IOExternalMethodArguments *args) const
    {
        if (!args || !args->structureInput || args->structureInputSize != sizeof(SwitchHIDInjectTouchFrame))
            return kIOReturnBadArgument;
        SwitchHIDInjectTouchFrame req = {};
        memcpy(&req, args->structureInput, sizeof(req));
        IOLock *lock = ensureLock();
        if (!lock)
            return kIOReturnNoMemory;
        IOLockLock(lock);
        uint32_t changed = 0;
        if (!gTouchTracker.applyFrame(req, SWITCH_PORTRAIT_NATIVE != 0, ownerId, &changed)) {
            IOLockUnlock(lock);
            return kIOReturnBadArgument;
        }
        return dispatchTouchLocked(lock, changed);
    }

    IOReturn handleTouchContact(const IOExternalMethodArguments *args) const
    {
        if (!args || !args->structureInput || args->structureInputSize != sizeof(SwitchHIDInjectTouchContactReq))
            return kIOReturnBadArgument;
        SwitchHIDInjectTouchContactReq req = {};
        memcpy(&req, args->structureInput, sizeof(req));
        IOLock *lock = ensureLock();
        if (!lock)
            return kIOReturnNoMemory;
        IOLockLock(lock);
        uint32_t changed = 0;
        if (!gTouchTracker.applyContact(req, SWITCH_PORTRAIT_NATIVE != 0, ownerId, &changed)) {
            IOLockUnlock(lock);
            return kIOReturnBadArgument;
        }
        return dispatchTouchLocked(lock, changed);
    }

    IOReturn handleButton(const IOExternalMethodArguments *args)
    {
        if (!args || !args->structureInput || args->structureInputSize != sizeof(SwitchHIDInjectButtonReq))
            return kIOReturnBadArgument;
        SwitchHIDInjectButtonReq req = {};
        memcpy(&req, args->structureInput, sizeof(req));
        if (req.action < kSwitchHidActionDown || req.action > kSwitchHidActionClick)
            return kIOReturnBadArgument;

        if (req.button == kSwitchHidButtonCapture) {
#if SWITCH_RECORDER
            if (req.action != kSwitchHidActionUp)
                switch_recorder_mark();
            return kIOReturnSuccess;
#else
            return kIOReturnUnsupported;
#endif
        }

        const uint8_t bit = switch_hid_inject_button_bit(req.button);
        if (!bit)
            return kIOReturnBadArgument;
        IOService *dev = copyDevice(&gButtonsDevice);
        if (!dev)
            return kIOReturnNotReady;
        IOLock *lock = ensureLock();
        if (!lock) {
            dev->release();
            return kIOReturnNoMemory;
        }

        IOReturn status = kIOReturnSuccess;
        const bool persistent = (req.flags & kSwitchHidFramePersistent) != 0;
        if (req.action == kSwitchHidActionDown || req.action == kSwitchHidActionClick) {
            IOLockLock(lock);
            gButtonsMask = static_cast<uint8_t>(gButtonsMask | bit);
            if (req.action == kSwitchHidActionDown && !persistent)
                heldButtons = static_cast<uint8_t>(heldButtons | bit);
            const uint8_t mask = gButtonsMask;
            IOLockUnlock(lock);
            status = postButtons(dev, mask);
            if (req.button == kSwitchHidButtonPower) {
                switch_wake_event(SWITCH_WAKE_POWER_KEY);
            } else if (req.button == kSwitchHidButtonHome) {
                switch_wake_event(SWITCH_WAKE_BT_HOME);
            }
        }
        if (status == kIOReturnSuccess && req.action == kSwitchHidActionClick) {
            const uint32_t holdMs = switch_hid_inject_clamp_hold_ms(req.holdMs, SWITCH_HID_INJECT_DEFAULT_HOLD_MS);
            IOSleep(holdMs);
        }
        if (status == kIOReturnSuccess && (req.action == kSwitchHidActionUp || req.action == kSwitchHidActionClick)) {
            IOLockLock(lock);
            gButtonsMask = static_cast<uint8_t>(gButtonsMask & static_cast<uint8_t>(~bit));
            heldButtons = static_cast<uint8_t>(heldButtons & static_cast<uint8_t>(~bit));
            const uint8_t mask = gButtonsMask;
            IOLockUnlock(lock);
            status = postButtons(dev, mask);
        }
        dev->release();
        return status;
    }

    IOReturn handleKey(const IOExternalMethodArguments *args)
    {
        if (!args || !args->structureInput || args->structureInputSize != sizeof(SwitchHIDInjectKeyReq))
            return kIOReturnBadArgument;
        SwitchHIDInjectKeyReq req = {};
        memcpy(&req, args->structureInput, sizeof(req));
        if (req.action < kSwitchHidActionDown || req.action > kSwitchHidActionClick)
            return kIOReturnBadArgument;
        if (req.usage == 0 && req.modifiers == 0 && req.action != kSwitchHidActionUp)
            return kIOReturnBadArgument;

        IOService *dev = acquireKeyboardDevice();
        if (!dev)
            return kIOReturnNotReady;
        IOLock *lock = ensureLock();
        if (!lock) {
            dev->release();
            return kIOReturnNoMemory;
        }

        IOReturn status = kIOReturnSuccess;
        const bool persistent = (req.flags & kSwitchHidFramePersistent) != 0;
        if (req.action == kSwitchHidActionDown || req.action == kSwitchHidActionClick) {
            IOLockLock(lock);
            const bool ok = gKeyState.apply(req.usage, req.modifiers, true);
            const SwitchKeyboardReport report = gKeyState.report();
            if (ok && req.action == kSwitchHidActionDown && !persistent)
                heldKeys = true;
            IOLockUnlock(lock);
            if (!ok) {
                dev->release();
                return kIOReturnNoResources;
            }
            status = postKeyboard(dev, report);
        }
        if (status == kIOReturnSuccess && req.action == kSwitchHidActionClick) {
            const uint32_t holdMs = switch_hid_inject_clamp_hold_ms(req.holdMs, SWITCH_HID_INJECT_DEFAULT_KEY_MS);
            IOSleep(holdMs);
        }
        if (status == kIOReturnSuccess && (req.action == kSwitchHidActionUp || req.action == kSwitchHidActionClick)) {
            IOLockLock(lock);
            if (req.usage == 0 && req.modifiers == 0) {
                gKeyState.clear();
            } else {
                gKeyState.apply(req.usage, req.modifiers, false);
            }
            const SwitchKeyboardReport report = gKeyState.report();
            if (gKeyState.empty())
                heldKeys = false;
            IOLockUnlock(lock);
            status = postKeyboard(dev, report);
        }
        dev->release();
        return status;
    }

    void releaseHeldState()
    {
        IOLock *lock = ensureLock();
        if (!lock)
            return;

        IOLockLock(lock);
        const uint32_t changed = gTouchTracker.releaseOwner(ownerId);
        if (changed != 0) {
            (void)dispatchTouchLocked(lock, changed);
        } else {
            IOLockUnlock(lock);
        }

        if (heldButtons != 0) {
            IOService *btnDev = copyDevice(&gButtonsDevice);
            IOLockLock(lock);
            gButtonsMask = static_cast<uint8_t>(gButtonsMask & static_cast<uint8_t>(~heldButtons));
            heldButtons = 0;
            const uint8_t mask = gButtonsMask;
            IOLockUnlock(lock);
            if (btnDev) {
                (void)postButtons(btnDev, mask);
                btnDev->release();
            }
        }

        if (heldKeys) {
            IOService *kbdDev = copyDevice(&gKeyboardDevice);
            IOLockLock(lock);
            gKeyState.clear();
            heldKeys = false;
            const SwitchKeyboardReport report = gKeyState.report();
            IOLockUnlock(lock);
            if (kbdDev) {
                (void)postKeyboard(kbdDev, report);
                kbdDev->release();
            }
        }
        retireKeyboardDevice();
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override
    {
        if (!IOUserClient::initWithTask(task, security, type))
            return false;
        ownerId = __atomic_add_fetch(&gNextOwnerId, 1ULL, __ATOMIC_RELAXED);
        return true;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *,
                            void *) override
    {
        if (isInactive())
            return kIOReturnOffline;
        switch (selector) {
        case kSwitchHidInjectSelectorInfo:
            return handleInfo(args);
        case kSwitchHidInjectSelectorTouchFrame:
            return handleTouchFrame(args);
        case kSwitchHidInjectSelectorTouchContact:
            return handleTouchContact(args);
        case kSwitchHidInjectSelectorButton:
            return handleButton(args);
        case kSwitchHidInjectSelectorKey:
            return handleKey(args);
        default:
            return kIOReturnUnsupported;
        }
    }

    IOReturn clientClose() override
    {
        releaseHeldState();
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(SwitchHIDInjectClient, IOUserClient)

    void switch_hid_inject_register_device(SwitchHIDKind kind, IOService *device)
{
    IOLock *lock = ensureLock();
    if (!lock)
        return;
    IOLockLock(lock);
    if (kind == kSwitchHIDTouch) {
        gTouchDevice = device;
    } else if (kind == kSwitchHIDButtons) {
        gButtonsDevice = device;
    } else if (kind == kSwitchHIDKeyboard) {
        __atomic_store_n(&gKeyboardDevice, device, __ATOMIC_RELEASE);
    }
    IOLockUnlock(lock);
}

void switch_hid_inject_unregister_device(const IOService *device)
{
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock || !device)
        return;
    IOLockLock(lock);
    if (gTouchDevice == device)
        gTouchDevice = nullptr;
    if (gButtonsDevice == device)
        gButtonsDevice = nullptr;
    if (gKeyboardDevice == device)
        __atomic_store_n(&gKeyboardDevice, static_cast<IOService *>(nullptr), __ATOMIC_RELEASE);
    IOLockUnlock(lock);
}

IOReturn switch_hid_inject_open(IOService *device, task_t task, void *security, uint32_t type, IOUserClient **handler)
{
    if (!device || !handler)
        return kIOReturnBadArgument;
    if (device->isInactive())
        return kIOReturnOffline;
    if (IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    SwitchHIDInjectClient *client = OSTypeAlloc(SwitchHIDInjectClient);
    if (!client || !client->initWithTask(task, security, type) || !client->attach(device)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    if (!client->start(device)) {
        client->detach(device);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}
#endif
