// SPDX-License-Identifier: BSD-2-Clause-Patent
// USB on the USB-C port: start-up and the role manager (see SwitchUSB.h).
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <os/log.h>
#include <string.h>
#include "../SwitchBattery/SwitchBattery.h"
#include "../TegraI2C/TegraI2C.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchCAR/SwitchUPHY.h"
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "SwitchPD.h"
#include "SwitchPDPolicy.h"
#include "SwitchUSB.h"
#include "SwitchUSBPort.h"
#include "UsbDmaMapper.h"
#include "XusbLanes.h"
#include "XusbSleepwalk.h"
#include "XusbSuperSpeed.h"

extern "C" __attribute__((used)) const unsigned long long switch_prelink_cut_null = 0;

namespace {
IOService *gDevicePort;
bool gHostPackaged;

// Data role manager: SwitchPD decides the power role (and owns VBUS); the PD listener records it, gRoleCall applies
// non-IOPM hardware transitions, and gIopmCall runs IOPM-calling work (switchxhci_start, switch_usb_port_follow) so
// holdRoleThread never deadlocks against IOPMrootDomain.
constexpr uint32_t kRoleHoldTimeoutMS = 1500;
IOLock *gLock;
thread_call_t gRoleCall;
thread_call_t gIopmCall;
bool gUsbThreadRunning;
bool gWantHost, gPlugged, gAttached;   // from the last PD state; attached: plugged, the partner's role settled
bool gDeviceVbus;                      // from the last PD state: a host's VBUS (switch_pd_usb_device_vbus)
bool gUsbPadsDpded;                    // SC7 sleep/wake path: USB2 pads and PMC_USB_AO detectors parked while unplugged
bool gPadLost;                         // SC7 took PADCTL's host role with it: the role thread puts it back
bool gHostUp, gHostBroken, gHostRole;  // what has been done
bool gHostTeardown;    // role thread: waiting for host devices and SwitchXHCI power state 0 before releasing pad 0
bool gHostPadClaimed;  // role thread: pad handed to xHCI while gIopmCall runs switchxhci_start
bool gHostStartPending, gHostStarting;
bool gPortFollowPending, gPortWantSsUp, gPortWantSsReset, gPortNotifyRole, gPortSsResetPrep, gPortNotifyWhenUnheld;
enum xusb_port_role gPortWantRole = XUSB_PORT_EMPTY;
bool gPortSsOutForReset;

enum : uint8_t {
    kRoleRunning = 0,
    kRoleHolding = 1,
    kRoleHeld = 2,
};

// Set under gLock, where applyRole looks before it runs; SC7 entry and halt then wait out a pass already running.
uint8_t gRoleState = kRoleRunning;
bool gSleeping, gShuttingDown, gApplyingRole;
// The dock (a PD source that swapped us to DFP) wants the host role too. The SuperSpeed pair follows DisplayPort's
// decision (switch_usb_set_alt_lanes, below gLock); the lane itself moves on the role thread, and is clamped on PCIe's
// thread while the UPHY PLL is recalibrated (uphyChanged).
bool gDockHost;
enum switch_usb3_lanes gLanes = SWITCH_USB3_LANES_FREE;
bool gSsInit;  // the lane's pad controller and lock (switch_usb_ss_init)
bool gSsUp;    // role thread: the lane as last reported

bool roleStopping()
{
    return __atomic_load_n(&gRoleState, __ATOMIC_ACQUIRE) != kRoleRunning ||
           __atomic_load_n(&gSleeping, __ATOMIC_ACQUIRE) || __atomic_load_n(&gShuttingDown, __ATOMIC_ACQUIRE);
}

void scheduleRole()
{
    thread_call_t call = __atomic_load_n(&gRoleCall, __ATOMIC_ACQUIRE);
    if (call && !roleStopping())
        thread_call_enter(call);
}

// avddio_usb (OLED DTB xudc@700d0000 / xusb@70090000) is MAX77620 LDO1 at 1.05 V, shared with PCIe (drivers/SwitchWLAN
// TegraPCIe rail(): same register, same value); normally on already. hvdd_usb (3.3 V) and avdd_pll_utmip (SD3, 1.8 V)
// are always on.
bool railOn(char *why, size_t whySize)
{
    constexpr uint8_t kPmic = 0x3C;
    constexpr uint8_t kLdo1Cfg = 0x25;
    constexpr uint8_t kModeNormal = 3u << 6;
    constexpr uint8_t kLdo1_1V05 = (1050000 - 800000) / 25000;
    uint8_t value = 0;
    int err = tegra_i2c_init(5);
    if (!err)
        err = tegra_i2c_read(5, kPmic, kLdo1Cfg, &value, 1);
    if (!err && !(value & kModeNormal)) {
        const uint8_t on = kModeNormal | kLdo1_1V05;
        err = tegra_i2c_write(5, kPmic, kLdo1Cfg, &on, 1);
        IOSleep(1);
    }
    if (err)
        snprintf(why, whySize, "PMIC LDO1 (avddio_usb) not readable: I2C5 error %d", err);
    return err == 0;
}

// SwitchPD's work loop: short. Our VBUS on a sink-only partner wants the host role; a partner attached with its role
// settled (not while SwitchPD still classifies it) or gone changes the port's transports. Nothing else (a bus suspend
// included) changes the role.
void pdChanged(void *, const SwitchPDState *state)
{
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    IOLockLock(lock);
    const bool sourcing = state->role == SWITCH_PD_ROLE_SOURCE;
    const bool usbHost = switch_pd_usb_host(sourcing, state->status1);
    const bool wantHost = gHostPackaged && usbHost;
    __atomic_store_n(&gDockHost, usbHost && !sourcing, __ATOMIC_RELEASE);
    const bool attached = state->plugged && state->settled;
    const bool deviceVbus = switch_pd_usb_device_vbus(sourcing, state->status1);
    const bool changed = wantHost != gWantHost || attached != gAttached || deviceVbus != gDeviceVbus;
    gWantHost = wantHost;
    gPlugged = state->plugged;
    gAttached = attached;
    gDeviceVbus = deviceVbus;
    IOLockUnlock(lock);
    if (changed)
        scheduleRole();
}

#if DEVELOPMENT || DEBUG
thread_call_t gReportCall;
uint32_t gRoleChanges;                // role changes applied (the report names the one it follows)
uint64_t gChangeAt;                   // mach_absolute_time of the last of them
constexpr uint32_t kReportMS = 1000;  // the role line: this long after a change, when the port has settled

// The role line, kReportMS after a role change (its own thread call, re-armed by every change: the last one wins):
// one os_log record with where the port stands, so a boot shows where host mode stops. The xHCI (USBCMD, USBSTS,
// every PORTSC) and the pad controller (port 0's capability, ID and VBUS overrides, pad power,
// charger detection, over-current maps); the PD controller (phase, STATUS1/2, switches, rails' GPIOs); the charger
// (REG01/05/08/09, battery current). Log only, never the boot console.
//
// The role is taken before the registers are read. A report whose change a later one has replaced is dropped (that
// one's report is due); one that a change overtakes while it reads says so, and every line says how long after its
// change it was read.
void reportRole(thread_call_param_t, thread_call_param_t change)
{
    const auto number = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(change));
    if (roleStopping() || __atomic_load_n(&gRoleChanges, __ATOMIC_ACQUIRE) != number)
        return;
    const char *role = __atomic_load_n(&gHostRole, __ATOMIC_ACQUIRE) ? "host" : "device";
    const uint64_t sinceNs = switch_ns_since(__atomic_load_n(&gChangeAt, __ATOMIC_ACQUIRE));
    char xhci[720];
    char lane[200];
    char pd[300];
    char charger[260];
    switchxhci_describe(xhci, sizeof(xhci));
    switch_usb_ss_describe(lane, sizeof(lane));
    (void)switch_pd_describe(pd, sizeof(pd));
    (void)switch_battery_describe_otg(charger, sizeof(charger));
    char age[80];
    snprintf(age, sizeof(age), "read %llu ms after the change%s", sinceNs / 1000000ULL,
             __atomic_load_n(&gRoleChanges, __ATOMIC_ACQUIRE) != number ? ", a later change came while it read" : "");
    // Under the 1 KiB os_log record (kprof keeps its lines under 900): one line, or two when it would not fit.
    if (strlen(xhci) + strlen(lane) + strlen(pd) + strlen(charger) + strlen(age) < 820) {
        os_log(OS_LOG_DEFAULT, "SwitchUSB: %s role +1 s (change %u): %s | %s | %s | %s | %s", role, number, xhci, lane,
               pd, charger, age);
    } else {
        os_log(OS_LOG_DEFAULT, "SwitchUSB: %s role +1 s (change %u, 1/2): %s", role, number, xhci);
        os_log(OS_LOG_DEFAULT, "SwitchUSB: %s role +1 s (change %u, 2/2): %s | %s | %s | %s", role, number, lane, pd,
               charger, age);
    }
}

void armReport()
{
    thread_call_t reportCall = __atomic_load_n(&gReportCall, __ATOMIC_ACQUIRE);
    if (!reportCall || roleStopping())
        return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(kReportMS, kMillisecondScale, &deadline);
    (void)thread_call_cancel_wait(reportCall);
    if (roleStopping())
        return;
    __atomic_store_n(&gChangeAt, mach_absolute_time(), __ATOMIC_RELEASE);
    const uint32_t number = __atomic_add_fetch(&gRoleChanges, 1, __ATOMIC_ACQ_REL);
    thread_call_enter1_delayed(reportCall, reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(number)),
                               deadline);
}
#else
void armReport()
{}
#endif

// Role thread: SS port 0's lane up for either data role whose pair DisplayPort leaves free, once PCIe has calibrated
// the UPHY PLL; down otherwise (XusbLanes.h). The lane's pads only: the port's USB 3 transport follows it.
void followLane(bool attached)
{
    IOLockLock(gLock);
    const enum switch_usb3_lanes lanes = gLanes;
    const bool device = attached && gDeviceVbus && gDevicePort;
    IOLockUnlock(gLock);
    const bool host = gHostRole && gHostUp;
    const bool up = gSsInit && switch_usb_ss_lane(xusb_ss_lane_wanted(host || device, lanes, switch_uphy_ready()));
    if (up == gSsUp)
        return;
    gSsUp = up;
    IOLog("SwitchUSB: SuperSpeed lane %s (pairs %s, %s role, UPHY PLL %s)\n", up ? "up" : "down",
          xusb_lanes_name(lanes), gHostRole ? "host" : "device", switch_uphy_ready() ? "calibrated" : "not calibrated");
    armReport();
}

enum xusb_port_role portRole(bool attached)
{
    if (gHostRole)
        return XUSB_PORT_HOST;
    return attached ? XUSB_PORT_DEVICE : XUSB_PORT_EMPTY;
}

void enqueuePortFollow(enum xusb_port_role role, bool ssUp, bool ssReset, bool notifyRole, bool ssResetPrep,
                       bool notifyWhenUnheld)
{
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    thread_call_t iopmCall = __atomic_load_n(&gIopmCall, __ATOMIC_ACQUIRE);
    if (!lock || !iopmCall || roleStopping())
        return;
    IOLockLock(lock);
    if (gRoleState != kRoleRunning || gSleeping || gShuttingDown) {
        IOLockUnlock(lock);
        return;
    }
    gPortWantRole = role;
    gPortWantSsUp = ssUp;
    gPortWantSsReset = ssReset;
    gPortNotifyRole = gPortNotifyRole || notifyRole;
    gPortSsResetPrep = ssResetPrep;
    gPortNotifyWhenUnheld = notifyWhenUnheld;
    gPortFollowPending = true;
    IOLockUnlock(lock);
    thread_call_enter(iopmCall);
}

// Runs IOPM-calling operations off gRoleCall so holdRoleThread never waits on IOPMrootDomain.
void applyIopmWork(thread_call_param_t, thread_call_param_t)
{
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    for (;;) {
        bool startHost = false;
        bool followPort = false;
        enum xusb_port_role role = XUSB_PORT_EMPTY;
        bool ssUp = false;
        bool ssReset = true;
        bool notifyRole = false;
        bool ssResetPrep = false;
        bool notifyWhenUnheld = false;

        IOLockLock(lock);
        if (gRoleState != kRoleRunning || gSleeping || gShuttingDown) {
            IOLockUnlock(lock);
            return;
        }
        if (gHostStartPending && !gHostStarting) {
            gHostStartPending = false;
            gHostStarting = true;
            startHost = true;
        } else if (gPortFollowPending) {
            gPortFollowPending = false;
            followPort = true;
            role = gPortWantRole;
            ssUp = gPortWantSsUp;
            ssReset = gPortWantSsReset;
            notifyRole = gPortNotifyRole;
            gPortNotifyRole = false;
            ssResetPrep = gPortSsResetPrep;
            gPortSsResetPrep = false;
            notifyWhenUnheld = gPortNotifyWhenUnheld;
            gPortNotifyWhenUnheld = false;
        }
        IOLockUnlock(lock);

        if (startHost) {
            char why[160] = "";
            if (!__atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE) && !switchxhci_start(why, sizeof(why))) {
                IOLog("SwitchUSB: host mode off: %s\n", why);
                __atomic_store_n(&gHostBroken, true, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&gHostUp, true, __ATOMIC_RELEASE);
            }
            IOLockLock(lock);
            gHostStarting = false;
            IOLockUnlock(lock);
            scheduleRole();
            continue;
        }
        if (followPort) {
            switch_usb_port_follow(role, ssUp, ssReset);
            if (ssResetPrep) {
                IOLockLock(lock);
                gPortSsOutForReset = true;
                IOLockUnlock(lock);
            }
            if (notifyRole || (notifyWhenUnheld && !switch_usb_port_holding_retired()))
                scheduleRole();
            continue;
        }
        return;
    }
}

void applyLanes(bool attached)
{
    followLane(attached);
    if (roleStopping())
        return;
    const enum xusb_port_role role = portRole(attached);
    bool superSpeedReset = true;
    if (role == XUSB_PORT_HOST) {
        if (switchxhci_superspeed_reset_owed()) {
            IOLockLock(gLock);
            const bool ssOut = gPortSsOutForReset;
            IOLockUnlock(gLock);
            if (!ssOut) {
                enqueuePortFollow(role, gSsUp, false, true, true, false);
                return;
            }
        }
        if (roleStopping())
            return;
        superSpeedReset = switchxhci_reset_superspeed();
        if (superSpeedReset) {
            IOLockLock(gLock);
            gPortSsOutForReset = false;
            IOLockUnlock(gLock);
        }
    } else {
        IOLockLock(gLock);
        gPortSsOutForReset = false;
        IOLockUnlock(gLock);
    }
    if (roleStopping())
        return;
    enqueuePortFollow(role, gSsUp, superSpeedReset, false, false, false);
}

// PCIe's thread (kits/SwitchCAR/SwitchUPHY.h): the lane is clamped before PCIe resets the UPHY; either way the role
// thread follows (the lane, and with it the port's USB 3 transport).
void uphyChanged(void *, bool ready)
{
    if (!ready)
        switch_usb_ss_clamp();
    scheduleRole();
}

void finishHostTeardown()
{
    if (!gHostTeardown || switch_usb_port_holding_retired() || !switchxhci_is_off())
        return;
    switch_usb_ss_clamp();
    gSsUp = false;
    switchxhci_set_host_role(false);
    switchxudc_set_host_owns_port(false);
    gHostTeardown = false;
    IOLog("SwitchUSB: device role\n");
    switch_usb_dma_session_end();
    armReport();
}

// Thread call (THREAD_CALL_OPTIONS_ONCE: never two at once). Keeps IOPM calls on gIopmCall so holdRoleThread can
// quiesce gRoleCall without blocking on IOPMrootDomain.
void applyRole(thread_call_param_t, thread_call_param_t)
{
    IOLockLock(gLock);
    if (gRoleState != kRoleRunning || gSleeping || gShuttingDown) {
        IOLockUnlock(gLock);
        return;
    }
    gApplyingRole = true;
    const bool wantHost = gWantHost;
    const bool attached = gAttached;
    const bool deviceVbus = gDeviceVbus;
    const bool padLost = gPadLost;
    gPadLost = false;
    IOLockUnlock(gLock);

    struct ApplyingGuard {
        ~ApplyingGuard()
        {
            IOLockLock(gLock);
            gApplyingRole = false;
            IOLockWakeup(gLock, &gApplyingRole, false);
            IOLockUnlock(gLock);
        }
    };

    const ApplyingGuard applyingGuard{};
    if (padLost && ((gHostRole && wantHost) || gHostTeardown))
        switchxhci_set_host_role(true);
    if (wantHost && !gHostRole && !__atomic_load_n(&gHostBroken, __ATOMIC_ACQUIRE)) {
        if (gHostTeardown) {
            gHostTeardown = false;
            switch_usb_ss_clamp();
            gSsUp = false;
        } else {
            if (roleStopping())
                return;
            if (!gHostPadClaimed) {
                switch_usb_dma_session_start();
                switch_usb_ss_clamp();
                gSsUp = false;
                switchxudc_set_vbus(false);
                switchxudc_set_host_owns_port(true);
                switchxhci_set_host_role(true);
                gHostPadClaimed = true;
            }
            if (!__atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE)) {
                thread_call_t iopmCall = __atomic_load_n(&gIopmCall, __ATOMIC_ACQUIRE);
                bool enterIopm = false;
                IOLockLock(gLock);
                if (!gHostStarting && !gHostStartPending && gRoleState == kRoleRunning && !gSleeping &&
                    !gShuttingDown) {
                    gHostStartPending = true;
                    enterIopm = iopmCall != nullptr;
                }
                IOLockUnlock(gLock);
                if (enterIopm)
                    thread_call_enter(iopmCall);
                return;
            }
            gHostPadClaimed = false;
        }
        __atomic_store_n(&gHostRole, true, __ATOMIC_RELEASE);  // the role report reads it
        switchxhci_superspeed_reset_due();
        IOLog("SwitchUSB: host role (%s)\n", __atomic_load_n(&gDockHost, __ATOMIC_ACQUIRE)
                                                 ? "a source that made us DFP, the dock or a powered hub"
                                                 : "a device on the port, VBUS on");
        armReport();
    } else if (!wantHost && gHostRole) {
        __atomic_store_n(&gHostRole, false, __ATOMIC_RELEASE);
        gHostTeardown = true;
        IOLockLock(gLock);
        gPortSsOutForReset = false;
        IOLockUnlock(gLock);
    }
    if (gHostPadClaimed) {
        IOLockLock(gLock);
        const bool startInFlight = gHostStarting || gHostStartPending;
        IOLockUnlock(gLock);
        if (startInFlight)
            return;
        gHostPadClaimed = false;
        if (__atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE)) {
            gHostTeardown = true;
        } else {
            switchxhci_set_host_role(false);
            switchxudc_set_vbus(false);
            switchxudc_set_host_owns_port(false);
            if (__atomic_load_n(&gHostBroken, __ATOMIC_ACQUIRE)) {
                (void)switch_pd_allow_source(false);  // SwitchPD takes VBUS off and keeps the port sink-only
                return;
            }
        }
    }
    if (roleStopping())
        return;
    if (gHostTeardown) {
        enqueuePortFollow(portRole(attached), false, true, false, false, true);
        finishHostTeardown();
        if (gHostTeardown)
            return;
    }
    if (roleStopping())
        return;
    applyLanes(attached);
    if (roleStopping())
        return;
    switchxudc_set_vbus(deviceVbus && !gHostRole);
}

void usbThread(void *, wait_result_t)
{
    struct UsbThreadGuard {
        ~UsbThreadGuard()
        {
            if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
                IOLockLock(lock);
                gUsbThreadRunning = false;
                IOLockWakeup(lock, &gUsbThreadRunning, false);
                IOLockUnlock(lock);
            }
        }
    };

    const UsbThreadGuard usbThreadGuard{};
    if (roleStopping())
        return;
    thread_call_t roleCall = __atomic_load_n(&gRoleCall, __ATOMIC_ACQUIRE);
    if (roleCall && gHostPackaged && !switch_usb_port_watch(roleCall))
        IOLog("SwitchUSB: host mode off: the USB-C port's IOPort cannot be watched\n");
    if (roleStopping())
        return;
    gSsInit = (roleCall != nullptr) && switch_usb_ss_init();
    if (gSsInit) {
        switch_uphy_listen(&uphyChanged, nullptr);
    } else if (roleCall && gHostPackaged) {
        IOLog("SwitchUSB: SuperSpeed off: no pad controller mapping or lock\n");
    }
    if (roleStopping())
        return;
    char why[160] = "";
    if (gDevicePort) {
        if (railOn(why, sizeof(why)) && switchxudc_start(gDevicePort, why, sizeof(why))) {
            const char *configuration = switch_dt_string(gDevicePort, "configuration-string");
            IOLog("SwitchUSB: device mode ready (XUDC at 0x700d0000, configuration %s)\n",
                  configuration ? configuration : "?");
        } else {
            IOLog("SwitchUSB: device mode off: %s\n", why);
        }
    }
    if (roleStopping())
        return;
    if (gHostPackaged && !gDevicePort && !railOn(why, sizeof(why))) {
        IOLog("SwitchUSB: host mode off: %s\n", why);
        __atomic_store_n(&gHostBroken, true, __ATOMIC_RELEASE);
    }
    if (gHostPackaged && !__atomic_load_n(&gHostBroken, __ATOMIC_ACQUIRE) && switch_usb_dma_reserve()) {
        IOLog("SwitchUSB: host mode off: no 8 MiB DMA bounce pool below 4 GiB\n");
        __atomic_store_n(&gHostBroken, true, __ATOMIC_RELEASE);
    }
    if (roleStopping())
        return;
    // The current state comes at once; the role thread call does the rest. Then a sink may attach.
    if (switch_pd_add_listener(&pdChanged, nullptr)) {
        if (gHostPackaged && !__atomic_load_n(&gHostBroken, __ATOMIC_ACQUIRE))
            IOLog("SwitchUSB: host mode off: no PD controller\n");
    } else if (!roleStopping() && gHostPackaged && !__atomic_load_n(&gHostBroken, __ATOMIC_ACQUIRE)) {
        (void)switch_pd_allow_source(true);
    }
}  // returning ends the thread (Call_continuation -> thread_terminate)

IOService *publishedNode(const char *path)
{
    // ArmDTPlatform publishes every /arm-io child as an IOPlatformDevice that takes the node's place in the device
    // tree plane, so the path names the nub itself.
    const IORegistryEntry *node = IORegistryEntry::fromPath(path, gIODTPlane);
    IOService *nub = OSDynamicCast(IOService, node);
    if (node && !nub) {
        IOLog("SwitchUSB: %s was not published\n", path);
        node->release();
    }
    return nub;
}
}  // namespace

void switch_usb_reconsider()
{
    scheduleRole();
}

extern "C" int switch_usb_start(void)
{
    static uint32_t started;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL))
        return 0;
    gDevicePort = publishedNode("/arm-io/usb-device");
    if (const IOService *host = publishedNode("/arm-io/usb-xhci")) {
        gHostPackaged = true;
        host->release();
    }
    if (!gDevicePort && !gHostPackaged)
        return 0;  // not packaged with USB
    IOLock *lock = IOLockAlloc();
    __atomic_store_n(&gLock, lock, __ATOMIC_RELEASE);
    thread_call_t roleCall = lock ? thread_call_allocate_with_options(&applyRole, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                                      THREAD_CALL_OPTIONS_ONCE)
                                  : nullptr;
    __atomic_store_n(&gRoleCall, roleCall, __ATOMIC_RELEASE);
    thread_call_t iopmCall =
        roleCall ? thread_call_allocate_with_options(&applyIopmWork, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                     THREAD_CALL_OPTIONS_ONCE)
                 : nullptr;
    __atomic_store_n(&gIopmCall, iopmCall, __ATOMIC_RELEASE);
#if DEVELOPMENT || DEBUG
    // Not THREAD_CALL_PRIORITY_LOW: its threads run at MAXPRI_THROTTLE, and a busy system (a device's dexts launching)
    // held a report back for seconds while the port moved on.
    thread_call_t reportCall = iopmCall ? thread_call_allocate_with_options(
                                              &reportRole, nullptr, THREAD_CALL_PRIORITY_USER, THREAD_CALL_OPTIONS_ONCE)
                                        : nullptr;
    __atomic_store_n(&gReportCall, reportCall, __ATOMIC_RELEASE);
#endif
    if (lock && iopmCall) {
        IOLockLock(lock);
        gUsbThreadRunning = true;
        IOLockUnlock(lock);
    }
    thread_t thread = THREAD_NULL;
    if (!roleCall || !iopmCall || kernel_thread_start(&usbThread, nullptr, &thread) != KERN_SUCCESS) {
        if (lock) {
            IOLockLock(lock);
            gUsbThreadRunning = false;
            IOLockUnlock(lock);
        }
        switch_pd_remove_listener(&pdChanged, nullptr);
        switch_uphy_listen(nullptr, nullptr);
        if (thread_call_t call = __atomic_exchange_n(&gRoleCall, nullptr, __ATOMIC_ACQ_REL)) {
            (void)thread_call_cancel_wait(call);
            thread_call_free(call);
        }
        if (thread_call_t call = __atomic_exchange_n(&gIopmCall, nullptr, __ATOMIC_ACQ_REL)) {
            (void)thread_call_cancel_wait(call);
            thread_call_free(call);
        }
#if DEVELOPMENT || DEBUG
        if (thread_call_t report = __atomic_exchange_n(&gReportCall, nullptr, __ATOMIC_ACQ_REL)) {
            (void)thread_call_cancel_wait(report);
            thread_call_free(report);
        }
#endif
        if (IOLock *heldLock = __atomic_exchange_n(&gLock, nullptr, __ATOMIC_ACQ_REL))
            IOLockFree(heldLock);
        OSSafeReleaseNULL(gDevicePort);
        gHostPackaged = false;
        gSsInit = false;
        IOLog("SwitchUSB: device mode off: no thread\n");
        return -1;
    }
    thread_deallocate(thread);
    return 0;
}

namespace {
void holdRoleThread(bool &stop)
{
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    thread_call_t roleCall = __atomic_load_n(&gRoleCall, __ATOMIC_ACQUIRE);
    if (!lock || !roleCall)
        return;
    thread_call_t iopmCall = __atomic_load_n(&gIopmCall, __ATOMIC_ACQUIRE);
    uint64_t deadline = 0;
    clock_interval_to_deadline(kRoleHoldTimeoutMS, kMillisecondScale, &deadline);
    IOLockLock(lock);
    __atomic_store_n(&stop, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gRoleState, __ATOMIC_ACQUIRE) == kRoleRunning)
        __atomic_store_n(&gRoleState, kRoleHolding, __ATOMIC_RELEASE);
    gHostStartPending = false;
    gPortFollowPending = false;
    IOLockUnlock(lock);
    (void)thread_call_cancel(roleCall);
    if (iopmCall)
        (void)thread_call_cancel(iopmCall);
#if DEVELOPMENT || DEBUG
    if (thread_call_t reportCall = __atomic_load_n(&gReportCall, __ATOMIC_ACQUIRE))
        (void)thread_call_cancel_wait(reportCall);
#endif
    IOLockLock(lock);
    while (gApplyingRole) {
        if (IOLockSleepDeadline(lock, &gApplyingRole, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
    while (gUsbThreadRunning) {
        if (IOLockSleepDeadline(lock, &gUsbThreadRunning, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
    __atomic_store_n(&gRoleState, kRoleHeld, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
}

constexpr unsigned kUsbDataDpdPads[] = {
    XUSB_DPD_USB0_PAD,
    XUSB_DPD_USB1_PAD,
    XUSB_DPD_USB2_PAD,
    XUSB_DPD_USB3_PAD,
};
constexpr uint32_t kPmcIoDpdStatus = 0x1bc;

// Park unused USB2 pads and PMC_USB_AO VBUS/ID/line detectors when unplugged; plug wake uses BM92T36 PK4.
void usbPadsDpdOff()
{
    bool plugged = false;
    bool attached = false;
    bool deviceVbus = false;
    bool wantHost = false;
    bool hostRole = false;
    if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        plugged = gPlugged;
        attached = gAttached;
        deviceVbus = gDeviceVbus;
        wantHost = gWantHost;
        hostRole = gHostRole;
        IOLockUnlock(lock);
    }
    if (!xusb_can_dpd_pads(gDevicePort != nullptr || gHostPackaged, plugged, attached, deviceVbus, wantHost, hostRole,
                           switch_usb_remote_wake())) {
        return;
    }
    switch_pmc_rmw(XUSB_PMC_USB_AO, 0, XUSB_USB_AO_LINE_PD | XUSB_USB_AO_VBUS_ID_PD);
    for (unsigned pad : kUsbDataDpdPads)
        (void)switch_pmc_io_pad_off(pad);
    (void)switch_pmc_io_pad_off(XUSB_DPD_USB_BIAS_PAD);
    gUsbPadsDpded = true;
}

void usbPadsDpdOn()
{
    if (!gUsbPadsDpded)
        return;
    gUsbPadsDpded = false;
    bool ok = switch_pmc_io_pad_on(XUSB_DPD_USB_BIAS_PAD);
    for (unsigned pad : kUsbDataDpdPads)
        ok = switch_pmc_io_pad_on(pad) && ok;
    if (!ok)
        IOLog("SwitchUSB: USB pads stayed in DPD on wake (DPD_STATUS %#x)\n", switch_pmc_read(kPmcIoDpdStatus));
    switch_pmc_rmw(XUSB_PMC_USB_AO, XUSB_USB_AO_VBUS_ID_PD, 0);
    IODelay(1);
}
}  // namespace

// SC7 takes the pad controller and the UPHY PLL: the lane is down and the PLL uncalibrated until PCIe's next
// calibration announces it (SwitchUPHY.h), the PLL first so the role thread cannot take the lane up in between.
extern "C" void switch_usb_suspend(void)
{
    holdRoleThread(gSleeping);
    if (gDevicePort)
        switchxudc_sleep(true);
    if (__atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE))
        switchxhci_sleep(true);
    switch_uphy_lost();
    switch_usb_ss_lost();
    switch_pd_sleep(true);
    usbPadsDpdOff();
}

extern "C" void switch_usb_shutdown(void)
{
    holdRoleThread(gShuttingDown);
    if (gDevicePort)
        switchxudc_sleep(true);
    if (__atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE))
        switchxhci_halt();
    switch_uphy_lost();
    switch_usb_ss_lost();
    switch_pd_shutdown();
    (void)switch_battery_set_otg_boost(false, false);
}

extern "C" bool switch_usb_remote_wake()
{
    return __atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE) && switchxhci_remote_wake_armed();
}

// The host block comes back here, before IOKit raises AppleUSBXHCI; the pad's host role, which the XUDC's own power-up
// does not keep, from the role thread.
extern "C" void switch_usb_resume(void)
{
    char why[160] = "";
    if ((gDevicePort || gHostPackaged) && !railOn(why, sizeof(why)))
        IOLog("SwitchUSB: resume rail check failed: %s\n", why);
    usbPadsDpdOn();
    if (gDevicePort)
        switchxudc_sleep(false);
    if (__atomic_load_n(&gHostUp, __ATOMIC_ACQUIRE)) {
        switchxhci_sleep(false);
        if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lock);
            gPadLost = true;
            IOLockUnlock(lock);
        }
    }
    if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        gPortSsOutForReset = false;
        __atomic_store_n(&gSleeping, false, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gShuttingDown, __ATOMIC_ACQUIRE))
            __atomic_store_n(&gRoleState, kRoleRunning, __ATOMIC_RELEASE);
        IOLockUnlock(lock);
    }
    switch_pd_sleep(false);  // last: a sink attached while asleep is found now, with the host block already back
    scheduleRole();          // a cable that came or went while asleep
}

// DisplayPort's sequencer, on the PD work loop: record and let the role thread follow. The dock's hub, once enabled,
// connects as any device does: nothing here waits for it.
void switch_usb_set_alt_lanes(enum switch_usb3_lanes lanes, bool)
{
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock || !__atomic_load_n(&gRoleCall, __ATOMIC_ACQUIRE))
        return;
    IOLockLock(lock);
    const bool changed = lanes != gLanes;
    gLanes = lanes;
    IOLockUnlock(lock);
    if (changed)
        scheduleRole();
}
