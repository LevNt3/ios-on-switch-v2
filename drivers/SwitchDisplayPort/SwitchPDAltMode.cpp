// SPDX-License-Identifier: GPL-2.0-only
// The BM92T36 alternate-mode engine on SwitchPD's work loop: SwitchPDAltModeSteps.h decides, this file drives async
// I2C1 transactions, the step timer and the hand-offs without sleeping on SwitchPD's work loop. DisplayPort's lanes go
// to SwitchDisplayPort; the SuperSpeed pair's fate and the dock's hub go to SwitchUSB (XusbLanes.h).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>

#include "../SwitchUSB/XusbLanes.h"
#include "../TegraI2C/TegraI2C.h"
#include "SwitchDisplayPort.h"
#include "SwitchPDAltModeHook.h"
#include "SwitchPDAltModeSteps.h"

// Host tests that link SwitchPDAltMode without TegraI2C.cpp supply synchronous tegra_i2c_* stubs; in the kernel
// TegraI2C.cpp's strong definition wins and always completes asynchronously off IRQ and off qLock.
extern "C" __attribute__((weak)) int tegra_i2c_submit_async(unsigned bus, struct tegra_i2c_request *req)
{
    if (!req || !req->complete)
        return TEGRA_I2C_EINVAL;
    int status = TEGRA_I2C_EIO;
    const auto *tx = static_cast<const uint8_t *>(req->tx);
    if (req->txlen == 1 && req->rxlen > 0 && tx != nullptr && req->rx != nullptr)
        status = tegra_i2c_read(bus, req->addr, tx[0], req->rx, req->rxlen);
    else if (req->txlen > 1 && req->rxlen == 0 && tx != nullptr)
        status = tegra_i2c_write(bus, req->addr, tx[0], tx + 1, req->txlen - 1);
    else
        status = tegra_i2c_transfer(bus, req->addr, req->tx, req->txlen, req->rx, req->rxlen);
    req->complete(req->ctx, status);
    return TEGRA_I2C_OK;
}

namespace {
constexpr unsigned kBus = 1;
constexpr uint8_t kPD = 0x18;

enum : uint8_t {
    STATUS1 = 0x03,
    COMMAND = 0x05,
    DP_STATUS = 0x18,
    INCOMING_VDM = 0x50,
    OUTGOING_VDM = 0x60
};

enum class IoKind : uint8_t {
    None,
    DpStatus,
    IncomingVdm,
    Status1BeforeSwap,
    OutgoingVdm,
    Command
};

struct AlertArgs {
    uint16_t alert;
    uint16_t status1;
    bool portSession;
    bool dockPower;
    bool isSource;
};

constexpr bool kWantDisplayPort = true;

IOWorkLoop *gLoop = nullptr;
IOTimerEventSource *gTimer = nullptr;
IOTimerEventSource *gIoKick = nullptr;
IOLock *gCallbackLock = nullptr;
IOService *gPD = nullptr;
bool (*gAtRest)(const void *) = nullptr;
void (*gUsbHostCallback)(IOService *) = nullptr;

struct switch_pd_alt gAlt = {};
uint16_t gStatus1 = 0;
enum switch_pd_alt_lanes gToldLanes = SWITCH_PD_ALT_LANES_FREE;
bool gToldHub = false, gToldFlipped = false, gResumePending = false, gToldUsbHost = false;
unsigned gToldDisplayPort = 0;

struct tegra_i2c_request gReq = {};
uint8_t gRxBuf[SWITCH_PD_ALT_INCOMING_MAX] = {};
IoKind gIoKind = IoKind::None;
bool gIoInFlight = false;
uint32_t gIoGen = 0;
uint32_t gStepGen = 0;
AlertArgs gPendingAlert = {};
struct switch_pd_alt_out gPendingOut = {};
enum switch_pd_alt_step gPendingFrom = SWITCH_PD_ALT_IDLE;

bool gQueuedAlertValid = false;
AlertArgs gQueuedAlert = {};
bool gQueuedTimer = false;
uint32_t gQueuedTimerStepGen = 0;

bool gStopping = false;
bool gAsyncCompleted = false;
uint32_t gAsyncGen = 0;
int gAsyncStatus = TEGRA_I2C_OK;

bool gInSubmit = false;
bool gInInlineLoop = false;
bool gInlineDone = false;
uint32_t gInlineGen = 0;
int gInlineStatus = TEGRA_I2C_OK;

void drainQueued();
void handleIoComplete(uint32_t gen, int status);
void perform(struct switch_pd_alt_out out, enum switch_pd_alt_step from, bool checkedSwap = false);

void handOff()
{
    if (gAlt.lanes != gToldLanes || gAlt.hub_enabled != gToldHub) {
        enum switch_usb3_lanes lanes = SWITCH_USB3_LANES_FREE;
        if (gAlt.lanes == SWITCH_PD_ALT_LANES_PENDING) {
            lanes = SWITCH_USB3_LANES_PENDING;
        } else if (gAlt.lanes == SWITCH_PD_ALT_LANES_TAKEN) {
            lanes = SWITCH_USB3_LANES_TAKEN;
        }
        switch_usb_set_alt_lanes(lanes, gAlt.hub_enabled);
    }
    gToldLanes = gAlt.lanes;
    gToldHub = gAlt.hub_enabled;
    const bool flipped = (gStatus1 & SWITCH_PD_ALT_STATUS1_CSIDE) != 0;
    const unsigned displayLanes = switch_pd_alt_display_lanes(&gAlt, gResumePending);
    if (displayLanes != gToldDisplayPort || (displayLanes && flipped != gToldFlipped)) {
        switch_displayport_alt_mode(displayLanes, flipped, gAlt.dock);
        gToldFlipped = flipped;
    }
    gToldDisplayPort = displayLanes;
}

#if DEVELOPMENT || DEBUG
void logIncomingVdm(const uint8_t *incoming, size_t maxLen)
{
    const size_t count = incoming[0];
    const size_t avail = count + 1 <= maxLen ? count : maxLen - 1;
    char words[96] = {};
    size_t used = 0;
    for (size_t i = 0; i + 4 <= avail && used + 1 < sizeof(words); i += 4) {
        const uint32_t word = static_cast<uint32_t>(incoming[1 + i]) | (static_cast<uint32_t>(incoming[2 + i]) << 8U) |
                              (static_cast<uint32_t>(incoming[3 + i]) << 16U) |
                              (static_cast<uint32_t>(incoming[4 + i]) << 24U);
        const int n = snprintf(words + used, sizeof(words) - used, "%s%#010x", i ? " " : "", word);
        if (n < 0)
            break;
        used += static_cast<size_t>(n) < sizeof(words) - used ? static_cast<size_t>(n) : sizeof(words) - used - 1;
    }
    IOLog("SwitchPD: alt incoming VDM (%zu B): %s\n", count, words);
}
#endif

void ioComplete(void *ctx, int status)
{
    const auto gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx));
    if (gInSubmit) {
        gInlineDone = true;
        gInlineGen = gen;
        gInlineStatus = status;
        return;
    }
    if (!gCallbackLock)
        return;
    IOLockLock(gCallbackLock);
    if (!gStopping && gIoKick != nullptr) {
        gAsyncGen = gen;
        gAsyncStatus = status;
        gAsyncCompleted = true;
        gIoKick->setTimeoutMS(0);
    } else {
        gAsyncCompleted = false;
        __atomic_store_n(&gIoInFlight, false, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gCallbackLock);
}

void startIo(IoKind kind, uint8_t reg, const void *txData, size_t txLen, void *rxData, size_t rxLen)
{
    gIoKind = kind;
    __atomic_store_n(&gIoInFlight, true, __ATOMIC_RELEASE);
    const uint32_t gen = ++gIoGen;
    gReq = {};
    gReq.addr = kPD;
    gReq.reg_buf[0] = reg;
    if (txLen > 0 && txData != nullptr)
        memcpy(gReq.reg_buf + 1, txData, txLen);
    gReq.tx = gReq.reg_buf;
    gReq.txlen = txLen + 1;
    gReq.rx = rxData;
    gReq.rxlen = rxLen;
    gReq.complete = &ioComplete;
    gReq.ctx = reinterpret_cast<void *>(static_cast<uintptr_t>(gen));

    const bool outer = !gInInlineLoop;
    gInSubmit = true;
    const int err = tegra_i2c_submit_async(kBus, &gReq);
    gInSubmit = false;
    if (err != TEGRA_I2C_OK) {
        gInlineDone = true;
        gInlineGen = gen;
        gInlineStatus = err;
    }
    if (outer && gInlineDone) {
        gInInlineLoop = true;
        while (gInlineDone) {
            gInlineDone = false;
            const uint32_t doneGen = gInlineGen;
            const int doneStatus = gInlineStatus;
            handleIoComplete(doneGen, doneStatus);
        }
        gInInlineLoop = false;
    }
}

void finishStep(const struct switch_pd_alt_out &out, enum switch_pd_alt_step from)
{
    if (out.line != nullptr) {
        if (gAlt.step == SWITCH_PD_ALT_FAILED && from != SWITCH_PD_ALT_FAILED) {
            IOLog("SwitchPD: alternate mode (failed): %s: %s\n", switch_pd_alt_step_name(from), out.line);
        } else {
            IOLog("SwitchPD: alternate mode (%s): %s\n", switch_pd_alt_step_name(gAlt.step), out.line);
        }
    }
#if DEVELOPMENT || DEBUG
    if (gAlt.step != from)
        IOLog("SwitchPD: alt step %s -> %s (cmd %#x timer %u ms)\n", switch_pd_alt_step_name(from),
              switch_pd_alt_step_name(gAlt.step), out.command, out.timer_ms);
#endif
    ++gStepGen;
    if (gTimer != nullptr) {
        if (out.timer_ms != 0)
            gTimer->setTimeoutMS(out.timer_ms);
        else
            gTimer->cancelTimeout();
    }
    handOff();
    if (!gAlt.partner_is_usb_host) {
        gToldUsbHost = false;
    } else if (!gToldUsbHost) {
        gToldUsbHost = true;
        if (gUsbHostCallback != nullptr && gPD != nullptr)
            gUsbHostCallback(gPD);
    }
}

void perform(struct switch_pd_alt_out out, enum switch_pd_alt_step from, bool checkedSwap)
{
    if (out.act == SWITCH_PD_ALT_READ) {
        gPendingFrom = gAlt.step;
        memset(gRxBuf, 0, sizeof(gRxBuf));
        startIo(IoKind::IncomingVdm, INCOMING_VDM, nullptr, 0, gRxBuf, sizeof(gRxBuf));
        return;
    }
    if (out.act == SWITCH_PD_ALT_COMMAND && out.command == SWITCH_PD_ALT_CMD_DR_SWAP && !checkedSwap) {
        gPendingFrom = gAlt.step;
        gPendingOut = out;
        memset(gRxBuf, 0, 2);
        startIo(IoKind::Status1BeforeSwap, STATUS1, nullptr, 0, gRxBuf, 2);
        return;
    }
    if (out.act == SWITCH_PD_ALT_COMMAND) {
        gPendingFrom = gAlt.step;
        gPendingOut = out;
        if (out.message_len > 0) {
            startIo(IoKind::OutgoingVdm, OUTGOING_VDM, out.message, out.message_len, nullptr, 0);
            return;
        }
        const uint8_t command[2] = {static_cast<uint8_t>(out.command), static_cast<uint8_t>(out.command >> 8)};
        startIo(IoKind::Command, COMMAND, command, sizeof(command), nullptr, 0);
        return;
    }
    finishStep(out, from);
}

void processAlert(const AlertArgs &args, uint16_t dpStatus)
{
    const bool atRest = gAtRest != nullptr && gAtRest(gPD);
    gStatus1 = args.status1;
    const struct switch_pd_alt_in in = {args.alert, args.status1,   dpStatus,     args.portSession,
                                        atRest,     args.dockPower, args.isSource};
    const enum switch_pd_alt_step before = gAlt.step;
    const struct switch_pd_alt_out out = switch_pd_alt_event(&gAlt, &in);
#if DEVELOPMENT || DEBUG
    if (gAlt.step != before || (args.alert & (SWITCH_PD_ALT_ALERT_CMD_DONE | SWITCH_PD_ALT_ALERT_VDM_RECEIVED)) != 0) {
        IOLog("SwitchPD: alt event %s -> %s (alert %#x status1 %#x dp %#x last %u)\n", switch_pd_alt_step_name(before),
              switch_pd_alt_step_name(gAlt.step), args.alert, args.status1, dpStatus,
              switch_pd_alt_last_command(args.status1));
    }
#endif
    if (!args.portSession || (args.alert & SWITCH_PD_ALT_ALERT_PLUGPULL) != 0)
        gResumePending = false;
    if (gResumePending && atRest && (args.status1 & SWITCH_PD_ALT_STATUS1_CMD_BUSY) == 0 &&
        gAlt.step == SWITCH_PD_ALT_DONE) {
        switch_pd_alt_resume();
        return;
    }
    if (out.act == SWITCH_PD_ALT_NONE && out.line == nullptr && out.timer_ms == 0 && gAlt.step == before) {
        handOff();
        return;
    }
    perform(out, before);
}

void dispatchAlert(const AlertArgs &args)
{
    const bool atRest = gAtRest != nullptr && gAtRest(gPD);
    gStatus1 = args.status1;
    if (gAlt.step == SWITCH_PD_ALT_IDLE && args.portSession && atRest &&
        (args.alert & SWITCH_PD_ALT_ALERT_PLUGPULL) == 0) {
        gPendingAlert = args;
        memset(gRxBuf, 0, 2);
        startIo(IoKind::DpStatus, DP_STATUS, nullptr, 0, gRxBuf, 2);
        return;
    }
    processAlert(args, 0);
}

void handleIoComplete(uint32_t gen, int status)
{
    const IoKind kind = gIoKind;
    gIoKind = IoKind::None;
    __atomic_store_n(&gIoInFlight, false, __ATOMIC_RELEASE);
    if (gen != gIoGen) {
        drainQueued();
        return;
    }
    switch (kind) {
    case IoKind::DpStatus: {
        const uint16_t dpStatus =
            status == TEGRA_I2C_OK ? static_cast<uint16_t>(gRxBuf[0] | (static_cast<unsigned>(gRxBuf[1]) << 8U)) : 0;
        processAlert(gPendingAlert, dpStatus);
        break;
    }
    case IoKind::IncomingVdm: {
        struct switch_pd_alt_out out = {};
        if (status != TEGRA_I2C_OK) {
            if (gAlt.step == SWITCH_PD_ALT_DRAIN_VDM)
                out = switch_pd_alt_reply(&gAlt, gRxBuf, sizeof(gRxBuf));
            else
                out = switch_pd_alt_finish(&gAlt, SWITCH_PD_ALT_FAILED, "INCOMING_VDM could not be read");
        } else {
#if DEVELOPMENT || DEBUG
            logIncomingVdm(gRxBuf, sizeof(gRxBuf));
#endif
            out = switch_pd_alt_reply(&gAlt, gRxBuf, sizeof(gRxBuf));
        }
        perform(out, gPendingFrom);
        break;
    }
    case IoKind::Status1BeforeSwap: {
        struct switch_pd_alt_out out = {};
        if (status != TEGRA_I2C_OK) {
            out = switch_pd_alt_finish(&gAlt, SWITCH_PD_ALT_FAILED, "STATUS1 could not be read before the swap");
        } else {
            const uint16_t status1 = static_cast<uint16_t>(gRxBuf[0] | (static_cast<unsigned>(gRxBuf[1]) << 8U));
            out = switch_pd_alt_before_swap(&gAlt, gPendingOut, status1);
        }
        perform(out, gPendingFrom, true);
        break;
    }
    case IoKind::OutgoingVdm: {
        if (status != TEGRA_I2C_OK) {
            finishStep(switch_pd_alt_finish(&gAlt, SWITCH_PD_ALT_FAILED, "the command could not be written"),
                       gPendingFrom);
            break;
        }
        const uint8_t command[2] = {static_cast<uint8_t>(gPendingOut.command),
                                    static_cast<uint8_t>(gPendingOut.command >> 8)};
        startIo(IoKind::Command, COMMAND, command, sizeof(command), nullptr, 0);
        break;
    }
    case IoKind::Command:
        if (status != TEGRA_I2C_OK) {
            finishStep(switch_pd_alt_finish(&gAlt, SWITCH_PD_ALT_FAILED, "the command could not be written"),
                       gPendingFrom);
        } else {
            finishStep(gPendingOut, gPendingFrom);
        }
        break;
    case IoKind::None:
        break;
    }
    if (!__atomic_load_n(&gIoInFlight, __ATOMIC_ACQUIRE))
        drainQueued();
}

void drainQueued()
{
    if (__atomic_load_n(&gIoInFlight, __ATOMIC_ACQUIRE) || gStopping)
        return;
    if (gQueuedAlertValid) {
        const AlertArgs next = gQueuedAlert;
        gQueuedAlertValid = false;
        dispatchAlert(next);
        return;
    }
    if (gQueuedTimer) {
        gQueuedTimer = false;
        if (gQueuedTimerStepGen == gStepGen && gAtRest != nullptr) {
            const enum switch_pd_alt_step before = gAlt.step;
            perform(switch_pd_alt_timer(&gAlt, gAtRest(gPD)), before);
            return;
        }
    }
    if (gResumePending && gAlt.step == SWITCH_PD_ALT_DONE && gAtRest != nullptr && gAtRest(gPD) &&
        (gStatus1 & SWITCH_PD_ALT_STATUS1_CMD_BUSY) == 0)
        switch_pd_alt_resume();
}

void timerFired(OSObject *, IOTimerEventSource *)
{
    if (__atomic_load_n(&gIoInFlight, __ATOMIC_ACQUIRE)) {
        gQueuedTimer = true;
        gQueuedTimerStepGen = gStepGen;
        return;
    }
    const enum switch_pd_alt_step before = gAlt.step;
    perform(switch_pd_alt_timer(&gAlt, gAtRest(gPD)), before);
}

void ioKickFired(OSObject *, IOTimerEventSource *)
{
    if (!gCallbackLock)
        return;
    bool completed = false;
    uint32_t gen = 0;
    int status = TEGRA_I2C_OK;
    IOLockLock(gCallbackLock);
    if (gAsyncCompleted) {
        completed = true;
        gen = gAsyncGen;
        status = gAsyncStatus;
        gAsyncCompleted = false;
    }
    IOLockUnlock(gCallbackLock);
    if (completed)
        handleIoComplete(gen, status);
}

void ensureAttached(IOService *pd, IOWorkLoop *loop, bool (*atRestOf)(const void *))
{
    if (gCallbackLock == nullptr) {
        gCallbackLock = IOLockAlloc();
        if (gCallbackLock == nullptr)
            panic("SwitchPD: cannot allocate the alternate-mode callback lock");
    }
    if (gTimer != nullptr && gLoop == loop) {
        gPD = pd;
        gAtRest = atRestOf;
        return;
    }
    if (gTimer != nullptr)
        switch_pd_alt_stop();
    switch_pd_alt_init(&gAlt, kWantDisplayPort);
    gTimer = IOTimerEventSource::timerEventSource(pd, &timerFired);
    gIoKick = IOTimerEventSource::timerEventSource(pd, &ioKickFired);
    if (gTimer == nullptr || gIoKick == nullptr || loop->addEventSource(gTimer) != kIOReturnSuccess ||
        loop->addEventSource(gIoKick) != kIOReturnSuccess) {
        panic("SwitchPD: cannot add the alternate-mode timers to the PD work loop");
    }
    gLoop = loop;
    gLoop->retain();
    gPD = pd;
    gAtRest = atRestOf;
    IOLockLock(gCallbackLock);
    gStopping = false;
    gAsyncCompleted = false;
    IOLockUnlock(gCallbackLock);
}
}  // namespace

void switch_pd_alt_alert(IOService *pd, IOWorkLoop *loop, bool (*at_rest_of)(const void *), uint16_t alert,
                         uint16_t status1, bool port_session, bool dock_power, bool is_source)
{
    ensureAttached(pd, loop, at_rest_of);
    const AlertArgs args = {alert, status1, port_session, dock_power, is_source};
    if (__atomic_load_n(&gIoInFlight, __ATOMIC_ACQUIRE)) {
        const bool unplugged = (status1 & SWITCH_PD_ALT_STATUS1_INSERT) == 0 || !port_session ||
                               (gAlt.step != SWITCH_PD_ALT_IDLE && (alert & SWITCH_PD_ALT_ALERT_PLUGPULL) != 0);
        if (unplugged) {
            gResumePending = false;
            gQueuedAlertValid = false;
            gQueuedTimer = false;
            ++gIoGen;
            processAlert(args, 0);
            return;
        }
        if ((alert & SWITCH_PD_ALT_ALERT_PLUGPULL) != 0) {
            gResumePending = false;
            ++gIoGen;
        }
        if (gQueuedAlertValid)
            gQueuedAlert.alert |= alert;
        else
            gQueuedAlert.alert = alert;
        gQueuedAlert.status1 = status1;
        gQueuedAlert.portSession = port_session;
        gQueuedAlert.dockPower = dock_power;
        gQueuedAlert.isSource = is_source;
        gQueuedAlertValid = true;
        return;
    }
    dispatchAlert(args);
}

bool switch_pd_alt_partner_is_usb_host()
{
    return gAlt.partner_is_usb_host;
}

void switch_pd_alt_set_usb_host_callback(void (*callback)(IOService *pd))
{
    gUsbHostCallback = callback;
}

void switch_pd_alt_resume()
{
    gResumePending = false;
    if (!gAlt.dock || !gAlt.dp_lanes || gAlt.step != SWITCH_PD_ALT_DONE)
        return;
    if (__atomic_load_n(&gIoInFlight, __ATOMIC_ACQUIRE) || gAtRest == nullptr || !gAtRest(gPD) ||
        (gStatus1 & SWITCH_PD_ALT_STATUS1_CMD_BUSY) != 0) {
        gResumePending = true;
        handOff();
        return;
    }
    const enum switch_pd_alt_step before = gAlt.step;
    perform(switch_pd_alt_go(&gAlt, SWITCH_PD_ALT_DOCK_DP_SLEEP), before);
}

void switch_pd_alt_sleep()
{
    gResumePending = false;
}

void switch_pd_alt_leave()
{
    if (gTimer != nullptr)
        gTimer->cancelTimeout();
    gResumePending = false;
    gToldUsbHost = false;
    gQueuedAlertValid = false;
    gQueuedTimer = false;
    ++gIoGen;
    switch_pd_alt_init(&gAlt, kWantDisplayPort);
    handOff();
}

void switch_pd_alt_stop()
{
    if (gCallbackLock != nullptr) {
        IOLockLock(gCallbackLock);
        gStopping = true;
        gAsyncCompleted = false;
        IOLockUnlock(gCallbackLock);
    } else {
        gStopping = true;
    }
    ++gIoGen;
    gResumePending = false;
    gToldUsbHost = false;
    gQueuedAlertValid = false;
    gQueuedTimer = false;
    if (gTimer != nullptr) {
        gTimer->cancelTimeout();
        if (gLoop != nullptr)
            gLoop->removeEventSource(gTimer);
        OSSafeReleaseNULL(gTimer);
    }
    if (gIoKick != nullptr) {
        gIoKick->cancelTimeout();
        if (gLoop != nullptr)
            gLoop->removeEventSource(gIoKick);
        OSSafeReleaseNULL(gIoKick);
    }
    OSSafeReleaseNULL(gLoop);
    gPD = nullptr;
    gAtRest = nullptr;
    gUsbHostCallback = nullptr;
    switch_pd_alt_init(&gAlt, kWantDisplayPort);
    handOff();
}
