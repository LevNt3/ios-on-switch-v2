// SPDX-License-Identifier: BSD-2-Clause-Patent
// DCS commands to the Switch OLED panel while the display controller scans out, and the LCD panels' PWM backlight; see
// TegraPanel.h.
// DC and DSI offsets are 32-bit word indices as in hekate bdk/display/di.h (DISPLAY_A(off) is 0x54200000 + off * 4,
// DSI(off) is 0x54300000 + off * 4); the packet sequence is hekate di.c display_dsi_vblank_write(), the panel commands
// are hekate's PANEL_SAM_AMS699VC01 paths and switchroot L4T's panel-s-720p-7-0.dtsi (init and suspend command lists).
//
// Timing. Every DSI write of a command packet is made at a fixed offset after a DC A FRAME_END in primary interrupt
// context (tegra_panel_frame_end_filter or gStepTimer, SYS_CRITICAL). Multi-command sequences and their post-command
// settle delays (100/40/120/180/20 ms) advance asynchronously on gSeqCall / gWatchdogCall without holding gSeqLock
// across frame waits or delays.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
extern "C" {
#include <kern/timer_call.h>  // no C linkage of its own
}
#include <pexpert/pexpert.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "SwitchBrightness.h"
#include "TegraPanel.h"
#include "TegraPanelPwm.h"
#include "TegraPanelSteps.h"
#include "../NativeMobileDisplay/TegraDisplayPower.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchMMIO/SwitchMMIOWords.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#include "../../kits/SwitchLock/SwitchLazySimpleLock.h"

extern "C" __attribute__((weak)) void native_legacy_frame_end_hold(void)
{}

extern "C" __attribute__((weak)) void native_legacy_frame_end_release(void)
{}

extern "C" bool native_legacy_frame_end_held(void);

namespace {
using namespace tegra_panel;
constexpr vm_offset_t kCarPA = 0x60006000, kDisplayAPA = 0x54200000, kDsiPA = 0x54300000, kPwmPA = 0x7000A000;
constexpr vm_size_t kDcMapBytes = 0x2000;  // through DC_DISP_DISPLAY_DBG_TIMING
constexpr uint32_t kDisplayAInterrupt = 105;

enum : uint32_t {
    RST_DEVICES_L = 0x004,
    RST_DEVICES_H = 0x008,
    CLK_OUT_ENB_L = 0x010,
    CLK_OUT_ENB_H = 0x014
};

constexpr uint32_t kPwmClock = 1u << 17, kDisp1 = 1u << 27, kDsiClock = 1u << 16;
constexpr uint32_t PWM_CSR_0 = 0x00;

enum : uint32_t {
    DC_CMD_DISPLAY_COMMAND = 0x32,
    DC_CMD_INT_STATUS = 0x37,
    DC_CMD_INT_MASK = 0x38,
    DC_CMD_INT_ENABLE = 0x39,
    DC_COM_SCRATCH_REGISTER_B = 0x326,
    DC_DISP_DISPLAY_DBG_TIMING = 0x4f6,
};

constexpr uint32_t kDisplayModeMask = 3u << 5, kFrameEndInt = 1u << 1;
constexpr uint32_t kDbgVBlank = 1u << 15;

enum : uint32_t {
    DSI_INCR_SYNCPT_CNTRL = 0x01,
    DSI_WR_DATA = 0x0a,
    DSI_POWER_CONTROL = 0x0b,
    DSI_CONTROL = 0x10,
    DSI_STATUS = 0x15,
    DSI_VIDEO_MODE_CONTROL = 0x4e,
};

constexpr uint32_t kSyncptSoftReset = 1u << 0, kDsiPowerEnable = 1u << 0, kDsiVideoEnable = 1u << 1;
constexpr uint32_t kCommandsInVideo = 1u << 0, kOnLine4 = 4u << 1;
constexpr uint32_t kLineBufferErrors = 3u << 8;

constexpr uint32_t kShortWrite = 0x05, kShortWriteParam = 0x15, kLongWrite = 0x39;
constexpr uint32_t kEnterSleep = 0x10, kExitSleep = 0x11, kDisplayOff = 0x28, kDisplayOn = 0x29;
constexpr uint32_t kSetBrightness = 0x51, kControlDisplay = 0x53;
constexpr uint32_t kBrightnessControl = 1u << 5, kDimmingControl = 1u << 3;

constexpr unsigned kFrameTimeoutUS = 50000;
constexpr uint32_t kShutdownTimeoutMs = 700;
constexpr unsigned kMaxSeqSteps = 5;

struct Command {
    uint32_t step;
    uint32_t gen;
    uint32_t words[2];
    unsigned count;
    unsigned deferrals;
    uint32_t timing;
    uint32_t status;
};

struct SeqStep {
    uint32_t words[2];
    uint8_t count;
    uint32_t delayMs;
    const char *what;
    bool markControlSent;
    bool clearControlSent;
};

struct SyncWait {
    bool done;
    int result;
};

struct Sequence {
    bool active;
    bool panicOnLoss;
    bool waitingDelay;
    bool frameEndHeld;
    bool commitLevel;
    unsigned targetLevel;
    uint32_t gen;
    uint32_t cmdGen;
    uint32_t beforeDsiStatus;
    uint64_t watchdogFrames;
    uint64_t delayDeadline;
    unsigned stepCount;
    unsigned stepIndex;
    SeqStep steps[kMaxSeqSteps];
    SyncWait *syncWait;
    tegra_panel_callback complete;
    void *ctx;
};

Command gCommand = {};
bool gCommandActive = false;
uint64_t gFrames = 0;  // single writer: tegra_panel_frame_end_filter
bool gFrameEndsDriven = false;
timer_call_data_t gStepTimer = {};
uint64_t gStepDeadline = 0;

IOSimpleLock *gCmdLock = nullptr;
IOLock *gSeqLock = nullptr;
thread_call_t gSeqCall = nullptr;
thread_call_t gWatchdogCall = nullptr;
uint8_t gSeqIdleEvent = 0;
bool gInitDone = false;
bool gShuttingDown = false;

Sequence gSeq = {};
volatile uint8_t *gCar = nullptr, *gPwm = nullptr;
SwitchMMIOWords gDc, gDsi;
bool gControlSent = false, gHaveLevel = false;
unsigned gLevel = 0;
bool gLateResetLogged = false, gLineBufferLogged = false;

void stepTimerFired(timer_call_param_t, timer_call_param_t);
void seqWorker(thread_call_param_t, thread_call_param_t);
void watchdogWorker(thread_call_param_t, thread_call_param_t);

IOSimpleLock *ensureCmdLock()
{
    return switch_lazy_simple_lock(gCmdLock);
}

IOLock *ensureSeqLock()
{
    return switch_lazy_lock(gSeqLock);
}

void publishLevel(unsigned level)
{
    __atomic_store_n(&gLevel, level, __ATOMIC_RELAXED);
    __atomic_store_n(&gHaveLevel, true, __ATOMIC_RELEASE);
}

uint64_t frames()
{
    return __atomic_load_n(&gFrames, __ATOMIC_ACQUIRE);
}

uint64_t frameDeadline()
{
    uint64_t deadline = 0;
    clock_interval_to_deadline(kFrameTimeoutUS, kMicrosecondScale, &deadline);
    return deadline;
}

SeqStep makeShortStep(uint32_t command, uint32_t delayMs, const char *what, bool clearControl = false)
{
    return {{command << 8 | kShortWrite, 0}, 1, delayMs, what, false, clearControl};
}

SeqStep makeShortParamStep(uint32_t command, uint32_t parameter, uint32_t delayMs, const char *what,
                           bool markControl = false)
{
    return {{(command | parameter << 8) << 8 | kShortWriteParam, 0}, 1, delayMs, what, markControl, false};
}

SeqStep makeBrightnessStep(unsigned level, uint32_t delayMs)
{
    return {{3u << 8 | kLongWrite, kSetBrightness | (level >> 8) << 8 | (level & 0xff) << 16},
            2,
            delayMs,
            "brightness",
            false,
            false};
}

// Primary interrupt context under gCmdLock. Publishes the step, then arms its timer so an immediate callout still sees
// the step it is for.
void advanceLocked(Move move)
{
    __atomic_store_n(&gCommand.step, move.next, __ATOMIC_RELEASE);
    if (move.next == kDone || move.next == kIdle)
        __atomic_store_n(&gCommandActive, false, __ATOMIC_RELEASE);
    if (!move.timerUS)
        return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(move.timerUS, kMicrosecondScale, &deadline);
    __atomic_store_n(&gStepDeadline, deadline, __ATOMIC_RELAXED);
    timer_call_enter(&gStepTimer, deadline, TIMER_CALL_SYS_CRITICAL | TIMER_CALL_LOCAL);
}

// Under gSeqLock. Maps each MMIO window independently so a partial failure never leaks prior mappings or re-runs
// one-time timer/thread-call setup.
bool displayRunning()
{
    if (!gInitDone) {
        timer_call_setup(&gStepTimer, stepTimerFired, nullptr);
        gSeqCall =
            thread_call_allocate_with_options(seqWorker, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
        gWatchdogCall = thread_call_allocate_with_options(watchdogWorker, nullptr, THREAD_CALL_PRIORITY_HIGH,
                                                          THREAD_CALL_OPTIONS_ONCE);
        gInitDone = true;
    }
    if (!gDc)
        gDc = SwitchMMIOWords(switch_mmio_map(kDisplayAPA, kDcMapBytes));
    if (!gDsi)
        gDsi = SwitchMMIOWords(switch_mmio_map(kDsiPA, 0x1000));
    if (!gCar)
        gCar = switch_mmio_map(kCarPA, 0x1000);
    if (!gCar || !gDc || !gDsi || !gSeqCall || !gWatchdogCall)
        return false;
    if (!(switch_mmio_read32(gCar, CLK_OUT_ENB_L) & kDisp1) || (switch_mmio_read32(gCar, RST_DEVICES_L) & kDisp1) ||
        !(switch_mmio_read32(gCar, CLK_OUT_ENB_H) & kDsiClock) ||
        (switch_mmio_read32(gCar, RST_DEVICES_H) & kDsiClock)) {
        return false;
    }
    return ((gDsi[DSI_POWER_CONTROL] & kDsiPowerEnable) != 0u) && ((gDsi[DSI_CONTROL] & kDsiVideoEnable) != 0u) &&
           ((gDc[DC_CMD_DISPLAY_COMMAND] & kDisplayModeMask) != 0u);
}

int bootLevelLocked()
{
    if (!displayRunning())
        return -1;
    const uint32_t duty = gDc[DC_COM_SCRATCH_REGISTER_B];
    if (!duty || duty > 255)
        return -1;
    return static_cast<int>(duty * TEGRA_PANEL_BRIGHTNESS_MAX / 255);
}

[[noreturn]] void lostFrameEnd(const char *what, Step now)
{
    if (movesAtTimer(now)) {
        panic("TegraPanel: %s: step %u's timer callout, due at %llu, had not run 50 ms later (now %llu)", what,
              static_cast<unsigned>(now), __atomic_load_n(&gStepDeadline, __ATOMIC_RELAXED), mach_absolute_time());
    }
    char gic[192] = "";
    switch_interrupt_describe(kDisplayAInterrupt, gic, sizeof(gic));
    panic("TegraPanel: %s: no DC A frame end in 50 ms (step %u): INT_STATUS %#x MASK %#x ENABLE %#x CMD %#x DBG_TIMING "
          "%#x, %s",
          what, static_cast<unsigned>(now), static_cast<uint32_t>(gDc[DC_CMD_INT_STATUS]),
          static_cast<uint32_t>(gDc[DC_CMD_INT_MASK]), static_cast<uint32_t>(gDc[DC_CMD_INT_ENABLE]),
          static_cast<uint32_t>(gDc[DC_CMD_DISPLAY_COMMAND]), static_cast<uint32_t>(gDc[DC_DISP_DISPLAY_DBG_TIMING]),
          gic);
}

// Cancels any in-flight packet cleanly under gCmdLock so primary IRQ filter and step timer cannot touch gCommand or
// DSI registers after this returns.
Step cancelPacketLocked()
{
    IOSimpleLock *cmdLock = ensureCmdLock();
    if (!cmdLock)
        return kIdle;
    const IOInterruptState irqState = IOSimpleLockLockDisableInterrupt(cmdLock);
    const Step was = static_cast<Step>(gCommand.step);
    const unsigned wasCount = gCommand.count;
    ++gCommand.gen;
    __atomic_store_n(&gCommand.step, kIdle, __ATOMIC_RELEASE);
    __atomic_store_n(&gCommandActive, false, __ATOMIC_RELEASE);
    (void)timer_call_cancel(&gStepTimer);
    if (was != kIdle && was != kDone && gDsi) {
        if (was == kResetHeld)
            gDsi[DSI_INCR_SYNCPT_CNTRL] = 0;
        if (wasCount > 0)
            gDsi[DSI_VIDEO_MODE_CONTROL] = 0;
    }
    IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
    return was;
}

void drainSeqCalls(thread_call_t watchdog, thread_call_t seq)
{
    if (watchdog)
        (void)thread_call_cancel_wait(watchdog);
    if (seq)
        (void)thread_call_cancel_wait(seq);
}

// Under gSeqLock. Returns 0 once queued, -1 on non-panicking failure; panics on lost interrupt/hold when panicOnLoss.
int startCurrentStepLocked(IOLock *seqLock)
{
    if (!displayRunning())
        return -1;
    const SeqStep &s = gSeq.steps[gSeq.stepIndex];
    if (!__atomic_load_n(&gFrameEndsDriven, __ATOMIC_ACQUIRE)) {
        if (!gSeq.panicOnLoss)
            return -1;
        const char *what = s.what;
        IOLockUnlock(seqLock);
        panic("TegraPanel: %s: the display reports no DC A frame ends (it does not call tegra_panel_frame_end_filter)",
              what);
    }
    native_legacy_frame_end_hold();
    if (!native_legacy_frame_end_held()) {
        native_legacy_frame_end_release();
        if (!gSeq.panicOnLoss)
            return -1;
        const char *what = s.what;
        const uint32_t enable = gDc[DC_CMD_INT_ENABLE];
        const uint32_t mask = gDc[DC_CMD_INT_MASK];
        IOLockUnlock(seqLock);
        panic("TegraPanel: %s: DC A FRAME_END is not enabled and unmasked (INT_ENABLE %#x MASK %#x)", what, enable,
              mask);
    }
    IOSimpleLock *cmdLock = ensureCmdLock();
    if (!cmdLock) {
        native_legacy_frame_end_release();
        return -1;
    }
    gSeq.frameEndHeld = true;
    gSeq.waitingDelay = false;
    gSeq.beforeDsiStatus = gDsi[DSI_STATUS];
    gSeq.watchdogFrames = frames();
    const IOInterruptState irqState = IOSimpleLockLockDisableInterrupt(cmdLock);
    gCommand.words[0] = s.words[0];
    gCommand.words[1] = s.words[1];
    gCommand.count = s.count;
    gCommand.deferrals = 0;
    gCommand.timing = 0;
    gCommand.status = 0;
    gSeq.cmdGen = ++gCommand.gen;
    __atomic_store_n(&gCommand.step, kQueued, __ATOMIC_RELEASE);
    __atomic_store_n(&gCommandActive, true, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
    thread_call_enter_delayed(gWatchdogCall, frameDeadline());
    return 0;
}

// Under gSeqLock. Finishes the active sequence, wakes any sync waiter under gSeqLock (before its stack frame can exit),
// and extracts any async callback to invoke after unlocking gSeqLock.
void completeSequenceLocked(int result, tegra_panel_callback &outCb, void *&outCtx, bool &releaseHold)
{
    outCb = gSeq.complete;
    outCtx = gSeq.ctx;
    SyncWait *syncWait = gSeq.syncWait;
    releaseHold = gSeq.frameEndHeld;
    gSeq.frameEndHeld = false;
    gSeq.waitingDelay = false;
    gSeq.active = false;
    gSeq.syncWait = nullptr;
    gSeq.complete = nullptr;
    gSeq.ctx = nullptr;
    ++gSeq.gen;
    if (result == 0 && gSeq.commitLevel)
        publishLevel(gSeq.targetLevel);
    if (syncWait) {
        syncWait->result = result;
        syncWait->done = true;
        IOLockWakeup(gSeqLock, syncWait, false);
    }
    IOLockWakeup(gSeqLock, &gSeqIdleEvent, false);
}

struct PacketDiag {
    bool lateReset;
    bool lineBuffer;
    const char *what;
    unsigned deferrals;
    uint32_t timing;
    uint32_t before;
    uint32_t status;
};

void capturePacketDiag(const SeqStep &s, unsigned deferrals, uint32_t timing, uint32_t status, PacketDiag &diag)
{
    if (s.count == 0)
        return;
    if (!(timing & kDbgVBlank) && !gLateResetLogged) {
        gLateResetLogged = true;
        diag.lateReset = true;
        diag.what = s.what;
        diag.deferrals = deferrals;
        diag.timing = timing;
    }
    if ((status & ~gSeq.beforeDsiStatus & kLineBufferErrors) && !gLineBufferLogged) {
        gLineBufferLogged = true;
        diag.lineBuffer = true;
        diag.what = s.what;
        diag.before = gSeq.beforeDsiStatus;
        diag.status = status;
    }
}

void logPacketDiag(const PacketDiag &diag)
{
    if (diag.lateReset) {
        IOLog("TegraPanel: %s: step 4 ran outside vertical blanking after %u frame ends (DBG_TIMING %#x)\n", diag.what,
              diag.deferrals, diag.timing);
    }
    if (diag.lineBuffer) {
        IOLog("TegraPanel: %s: DSI line buffer over/underflow (DSI_STATUS %#x before, %#x after)\n", diag.what,
              diag.before, diag.status);
    }
}

void handleSeqDelay(IOLock *seqLock)
{
    tegra_panel_callback cb = nullptr;
    void *ctx = nullptr;
    int finishResult = 0;
    bool finish = false;
    bool releaseHold = false;
    if (mach_absolute_time() < gSeq.delayDeadline) {
        thread_call_enter_delayed(gSeqCall, gSeq.delayDeadline);
        IOLockUnlock(seqLock);
        return;
    }
    gSeq.waitingDelay = false;
    ++gSeq.stepIndex;
    if (gSeq.stepIndex >= gSeq.stepCount) {
        completeSequenceLocked(0, cb, ctx, releaseHold);
        finish = true;
    } else if (startCurrentStepLocked(seqLock) != 0) {
        completeSequenceLocked(-1, cb, ctx, releaseHold);
        finishResult = -1;
        finish = true;
    }
    IOLockUnlock(seqLock);
    if (releaseHold)
        native_legacy_frame_end_release();
    if (finish && cb)
        cb(ctx, finishResult);
}

void seqWorker(thread_call_param_t, thread_call_param_t)
{
    IOLock *seqLock = ensureSeqLock();
    IOSimpleLock *cmdLock = ensureCmdLock();
    if (!seqLock || !cmdLock)
        return;

    IOLockLock(seqLock);
    if (!gSeq.active) {
        IOLockUnlock(seqLock);
        return;
    }
    if (gSeq.waitingDelay) {
        handleSeqDelay(seqLock);
        return;
    }

    const IOInterruptState irqState = IOSimpleLockLockDisableInterrupt(cmdLock);
    const bool packetDone = gCommand.gen == gSeq.cmdGen && static_cast<Step>(gCommand.step) == kDone;
    const unsigned deferrals = gCommand.deferrals;
    const uint32_t timing = gCommand.timing;
    const uint32_t status = gCommand.status;
    if (packetDone)
        __atomic_store_n(&gCommand.step, kIdle, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);

    if (!packetDone) {
        IOLockUnlock(seqLock);
        return;
    }
    (void)thread_call_cancel(gWatchdogCall);
    bool releaseHold = gSeq.frameEndHeld;
    gSeq.frameEndHeld = false;
    const SeqStep &s = gSeq.steps[gSeq.stepIndex];
    if (s.markControlSent)
        gControlSent = true;
    if (s.clearControlSent)
        gControlSent = false;
    PacketDiag diag = {};
    capturePacketDiag(s, deferrals, timing, status, diag);

    tegra_panel_callback cb = nullptr;
    void *ctx = nullptr;
    int finishResult = 0;
    bool finish = false;
    if (s.delayMs > 0) {
        gSeq.waitingDelay = true;
        clock_interval_to_deadline(s.delayMs, kMillisecondScale, &gSeq.delayDeadline);
        thread_call_enter_delayed(gSeqCall, gSeq.delayDeadline);
    } else if (++gSeq.stepIndex >= gSeq.stepCount) {
        bool extraHold = false;
        completeSequenceLocked(0, cb, ctx, extraHold);
        releaseHold = releaseHold || extraHold;
        finish = true;
    } else {
        if (releaseHold) {
            native_legacy_frame_end_release();
            releaseHold = false;
        }
        if (startCurrentStepLocked(seqLock) != 0) {
            bool extraHold = false;
            completeSequenceLocked(-1, cb, ctx, extraHold);
            releaseHold = releaseHold || extraHold;
            finishResult = -1;
            finish = true;
        }
    }
    IOLockUnlock(seqLock);

    if (releaseHold)
        native_legacy_frame_end_release();
    logPacketDiag(diag);
    if (finish && cb)
        cb(ctx, finishResult);
}

void watchdogWorker(thread_call_param_t, thread_call_param_t)
{
    IOLock *seqLock = ensureSeqLock();
    IOSimpleLock *cmdLock = ensureCmdLock();
    if (!seqLock || !cmdLock)
        return;

    tegra_panel_callback cb = nullptr;
    void *ctx = nullptr;
    bool releaseHold = false;
    bool logTimeout = false;
    const char *what = nullptr;
    Step stuckStep = kIdle;

    IOLockLock(seqLock);
    if (!gSeq.active || gSeq.waitingDelay) {
        IOLockUnlock(seqLock);
        return;
    }
    const IOInterruptState irqState = IOSimpleLockLockDisableInterrupt(cmdLock);
    const bool matching = gCommand.gen == gSeq.cmdGen;
    const Step nowStep = static_cast<Step>(gCommand.step);
    IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
    if (!matching || nowStep == kIdle || nowStep == kDone) {
        IOLockUnlock(seqLock);
        return;
    }
    const uint64_t seenNow = frames();
    if (seenNow != gSeq.watchdogFrames) {
        gSeq.watchdogFrames = seenNow;
        thread_call_enter_delayed(gWatchdogCall, frameDeadline());
        IOLockUnlock(seqLock);
        return;
    }
    what = gSeq.steps[gSeq.stepIndex].what;
    if (gSeq.panicOnLoss) {
        IOLockUnlock(seqLock);
        lostFrameEnd(what, nowStep);
    }
    stuckStep = cancelPacketLocked();
    completeSequenceLocked(-1, cb, ctx, releaseHold);
    logTimeout = true;
    IOLockUnlock(seqLock);

    if (releaseHold)
        native_legacy_frame_end_release();
    if (logTimeout)
        IOLog("TegraPanel: %s: shutdown frame end timed out at step %u\n", what, static_cast<unsigned>(stuckStep));
    if (cb)
        cb(ctx, -1);
}

// Under gSeqLock. Starts a prepared sequence (with gSeq.steps/stepCount/panicOnLoss/commitLevel/syncWait/complete set).
int beginPreparedLocked(IOLock *seqLock)
{
    gSeq.active = true;
    gSeq.waitingDelay = false;
    gSeq.frameEndHeld = false;
    gSeq.stepIndex = 0;
    ++gSeq.gen;
    if (startCurrentStepLocked(seqLock) != 0) {
        gSeq.active = false;
        gSeq.syncWait = nullptr;
        gSeq.complete = nullptr;
        gSeq.ctx = nullptr;
        IOLockWakeup(seqLock, &gSeqIdleEvent, false);
        return -1;
    }
    return 0;
}

template <typename Prepare> int runSync(Prepare prepare)
{
    IOLock *seqLock = ensureSeqLock();
    if (!seqLock || !ensureCmdLock())
        return -1;
    SyncWait wait = {false, -1};
    IOLockLock(seqLock);
    while (gSeq.active && !gShuttingDown)
        IOLockSleep(seqLock, &gSeqIdleEvent, THREAD_UNINT);
    if (gShuttingDown || !prepare()) {
        IOLockUnlock(seqLock);
        return -1;
    }
    gSeq.syncWait = &wait;
    gSeq.complete = nullptr;
    gSeq.ctx = nullptr;
    if (beginPreparedLocked(seqLock) != 0) {
        IOLockUnlock(seqLock);
        return -1;
    }
    while (!wait.done)
        IOLockSleep(seqLock, &wait, THREAD_UNINT);
    const int result = wait.result;
    IOLockUnlock(seqLock);
    return result;
}

unsigned clampLevel(unsigned level)
{
    return level > TEGRA_PANEL_BRIGHTNESS_MAX ? TEGRA_PANEL_BRIGHTNESS_MAX : level;
}

unsigned wakeLevel(int level)
{
    if (level >= 0)
        return clampLevel(static_cast<unsigned>(level));
    if (__atomic_load_n(&gHaveLevel, __ATOMIC_ACQUIRE))
        return clampLevel(__atomic_load_n(&gLevel, __ATOMIC_RELAXED));
    return TEGRA_PANEL_BRIGHTNESS_MAX / 2;
}

void rememberBootLevel(int boot)
{
    if (boot >= 0 && !__atomic_load_n(&gHaveLevel, __ATOMIC_ACQUIRE))
        publishLevel(static_cast<unsigned>(boot));
}

// ID 0: the boot chain left none, so keep the OLED path.
bool isLcdPanel()
{
    const uint32_t id = tegra_display_panel_id();
    return id != 0 && id != TEGRA_DISPLAY_PANEL_AMS699VC01;
}

// Under gSeqLock, as are the other pwm functions. A gated PWM controller stalls the bus.
bool pwmRunning()
{
    if (!gCar)
        gCar = switch_mmio_map(kCarPA, 0x1000);
    if (!gPwm)
        gPwm = switch_mmio_map(kPwmPA, 0x100);
    return gCar && gPwm && (switch_mmio_read32(gCar, CLK_OUT_ENB_L) & kPwmClock) &&
           !(switch_mmio_read32(gCar, RST_DEVICES_L) & kPwmClock);
}

int pwmBootLevel()
{
    return pwmRunning() ? pwmLevelFromCsr(switch_mmio_read32(gPwm, PWM_CSR_0)) : -1;
}

int pwmWrite(unsigned level)
{
    if (!pwmRunning())
        return -1;
    switch_mmio_write32(gPwm, PWM_CSR_0, pwmCsrForLevel(level));
    (void)switch_mmio_read32(gPwm, PWM_CSR_0);
    return 0;
}

int pwmLight(unsigned level)
{
    const int result = pwmWrite(level);
    if (!result)
        publishLevel(level);
    return result;
}

int pwmDark()
{
    rememberBootLevel(pwmBootLevel());
    return pwmWrite(0);
}

template <typename Body> int runPwm(Body body)
{
    IOLock *seqLock = ensureSeqLock();
    if (!seqLock)
        return -1;
    const SwitchLockGuard guard(seqLock);
    return gShuttingDown ? -1 : body();
}

void prepareBrightnessLocked(unsigned level)
{
    unsigned n = 0;
    if (!gControlSent)
        gSeq.steps[n++] =
            makeShortParamStep(kControlDisplay, kBrightnessControl | kDimmingControl, 0, "brightness control", true);
    gSeq.steps[n++] = makeBrightnessStep(level, 0);
    gSeq.stepCount = n;
    gSeq.panicOnLoss = true;
    gSeq.commitLevel = true;
    gSeq.targetLevel = level;
}
}  // namespace

extern "C" int tegra_panel_set_brightness_async(unsigned level, tegra_panel_callback complete, void *ctx)
{
    level = clampLevel(level);
    if (isLcdPanel()) {
        const int result = runPwm([level] {
            return pwmLight(level);
        });
        if (!result && complete)
            complete(ctx, 0);
        return result;
    }
    IOLock *seqLock = ensureSeqLock();
    if (!seqLock || !ensureCmdLock())
        return -1;
    IOLockLock(seqLock);
    if (gShuttingDown) {
        IOLockUnlock(seqLock);
        return -1;
    }
    if (gSeq.active) {
        IOLockUnlock(seqLock);
        return -16;
    }
    if (!displayRunning()) {
        IOLockUnlock(seqLock);
        return -1;
    }
    prepareBrightnessLocked(level);
    gSeq.syncWait = nullptr;
    gSeq.complete = complete;
    gSeq.ctx = ctx;
    const int err = beginPreparedLocked(seqLock);
    IOLockUnlock(seqLock);
    return err;
}

extern "C" int tegra_panel_set_brightness(unsigned level)
{
    level = clampLevel(level);
    if (isLcdPanel()) {
        return runPwm([level] {
            return pwmLight(level);
        });
    }
    return runSync([level] {
        if (!displayRunning())
            return false;
        prepareBrightnessLocked(level);
        return true;
    });
}

extern "C" int tegra_panel_power_off(void)
{
    if (isLcdPanel())
        return runPwm(pwmDark);
    return runSync([] {
        if (!displayRunning())
            return false;
        rememberBootLevel(bootLevelLocked());
        gSeq.steps[0] = makeBrightnessStep(0, 100);
        gSeq.steps[1] = makeShortStep(kDisplayOff, 40, "display off");
        gSeq.steps[2] = makeShortStep(kEnterSleep, 120, "sleep in", true);
        gSeq.stepCount = 3;
        gSeq.panicOnLoss = true;
        gSeq.commitLevel = false;
        return true;
    });
}

extern "C" int tegra_panel_shutdown_off(void)
{
    if (isLcdPanel()) {
        return runPwm([] {
            gShuttingDown = true;
            return pwmDark();
        });
    }
    IOLock *seqLock = ensureSeqLock();
    if (!seqLock || !ensureCmdLock())
        return -1;

    IOLockLock(seqLock);
    gShuttingDown = true;
    bool drained = false;
    while (gSeq.active || !drained) {
        tegra_panel_callback preemptedCb = nullptr;
        void *preemptedCtx = nullptr;
        bool preemptedHold = false;
        if (gSeq.active) {
            (void)cancelPacketLocked();
            completeSequenceLocked(-1, preemptedCb, preemptedCtx, preemptedHold);
        }
        thread_call_t watchdog = gWatchdogCall;
        thread_call_t seq = gSeqCall;
        IOLockUnlock(seqLock);
        drainSeqCalls(watchdog, seq);
        if (preemptedHold)
            native_legacy_frame_end_release();
        if (preemptedCb)
            preemptedCb(preemptedCtx, -1);
        drained = true;
        IOLockLock(seqLock);
    }

    SyncWait wait = {false, -1};
    uint64_t deadline = 0;
    clock_interval_to_deadline(kShutdownTimeoutMs, kMillisecondScale, &deadline);
    if (!displayRunning()) {
        IOLockUnlock(seqLock);
        return -1;
    }
    gSeq.steps[0] = makeBrightnessStep(0, 100);
    gSeq.steps[1] = makeShortStep(kDisplayOff, 40, "display off");
    gSeq.steps[2] = makeShortStep(kEnterSleep, 120, "sleep in", true);
    gSeq.stepCount = 3;
    gSeq.panicOnLoss = false;
    gSeq.commitLevel = false;
    gSeq.syncWait = &wait;
    gSeq.complete = nullptr;
    gSeq.ctx = nullptr;
    const uint32_t myGen = gSeq.gen + 1u;
    if (beginPreparedLocked(seqLock) != 0) {
        thread_call_t watchdog = gWatchdogCall;
        thread_call_t seq = gSeqCall;
        IOLockUnlock(seqLock);
        drainSeqCalls(watchdog, seq);
        return -1;
    }
    bool releaseHold = false;
    while (!wait.done) {
        if (IOLockSleepDeadline(seqLock, &wait, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && !wait.done) {
            if (gSeq.active && gSeq.gen == myGen) {
                (void)cancelPacketLocked();
                tegra_panel_callback ignoredCb = nullptr;
                void *ignoredCtx = nullptr;
                completeSequenceLocked(-1, ignoredCb, ignoredCtx, releaseHold);
            }
            wait.result = -1;
            wait.done = true;
            break;
        }
    }
    const int result = wait.result;
    thread_call_t watchdog = gWatchdogCall;
    thread_call_t seq = gSeqCall;
    IOLockUnlock(seqLock);
    drainSeqCalls(watchdog, seq);
    if (releaseHold)
        native_legacy_frame_end_release();
    return result;
}

extern "C" int tegra_panel_power_on(int level)
{
    if (isLcdPanel()) {
        return runPwm([level] {
            return pwmLight(wakeLevel(level));
        });
    }
    return runSync([level] {
        if (!displayRunning())
            return false;
        const unsigned target = wakeLevel(level);
        gSeq.steps[0] = {{0, 0}, 0, 0, "scanout restart", false, false};
        gSeq.steps[1] = makeShortStep(kExitSleep, 180, "sleep out");
        gSeq.steps[2] =
            makeShortParamStep(kControlDisplay, kBrightnessControl | kDimmingControl, 0, "brightness control", true);
        gSeq.steps[3] = makeShortStep(kDisplayOn, 20, "display on");
        gSeq.steps[4] = makeBrightnessStep(target, 0);
        gSeq.stepCount = 5;
        gSeq.panicOnLoss = true;
        gSeq.commitLevel = true;
        gSeq.targetLevel = target;
        return true;
    });
}

extern "C" int tegra_panel_boot_brightness(void)
{
    IOLock *seqLock = ensureSeqLock();
    if (!seqLock)
        return -1;
    IOLockLock(seqLock);
    const int boot = isLcdPanel() ? pwmBootLevel() : bootLevelLocked();
    IOLockUnlock(seqLock);
    return boot;
}

extern "C" int tegra_panel_brightness(void)
{
    return __atomic_load_n(&gHaveLevel, __ATOMIC_ACQUIRE) ? static_cast<int>(__atomic_load_n(&gLevel, __ATOMIC_RELAXED))
                                                          : -1;
}

extern "C" bool tegra_panel_holds_frame_end(void)
{
    return true;
}

extern "C" __attribute__((weak)) bool native_legacy_frame_end_held(void)
{
    return (gDc[DC_CMD_INT_ENABLE] & gDc[DC_CMD_INT_MASK] & kFrameEndInt) != 0;
}

// Primary interrupt context, at every DC A FRAME_END. Idle frames return locklessly on gCommandActive; an active
// command synchronizes against cancelPacketLocked via gCmdLock.
extern "C" void tegra_panel_frame_end_filter(void)
{
    if (!__atomic_load_n(&gFrameEndsDriven, __ATOMIC_RELAXED))
        __atomic_store_n(&gFrameEndsDriven, true, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&gCommandActive, __ATOMIC_ACQUIRE))
        return;
    IOSimpleLock *cmdLock = __atomic_load_n(&gCmdLock, __ATOMIC_ACQUIRE);
    if (!cmdLock)
        return;
    const IOInterruptState irqState = IOSimpleLockLockDisableInterrupt(cmdLock);
    const Step now = static_cast<Step>(gCommand.step);
    if (now == kIdle || now == kDone || movesAtTimer(now)) {
        IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
        return;
    }
    if (now == kQueued && gCommand.count) {
        gDsi[DSI_VIDEO_MODE_CONTROL] = kCommandsInVideo | kOnLine4;
    } else if (now == kEnabled) {
        for (unsigned i = 0; i < gCommand.count; ++i)
            gDsi[DSI_WR_DATA] = gCommand.words[i];
    }
    __atomic_store_n(&gFrames, __atomic_load_n(&gFrames, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
    const Move move = atFrameEnd(now, gCommand.count);
    advanceLocked(move);
    const bool done = move.next == kDone;
    IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
    if (done)
        thread_call_enter(gSeqCall);
}

namespace {
// Primary interrupt context, the step timer's callout: the rest of step 4.
void stepTimerFired(timer_call_param_t, timer_call_param_t)
{
    IOSimpleLock *cmdLock = __atomic_load_n(&gCmdLock, __ATOMIC_ACQUIRE);
    if (!cmdLock)
        return;
    const IOInterruptState irqState = IOSimpleLockLockDisableInterrupt(cmdLock);
    const Step now = static_cast<Step>(gCommand.step);
    if (!movesAtTimer(now)) {
        IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
        return;
    }
    bool inBlanking = false;
    if (now == kBlankCheck) {
        gCommand.timing = gDc[DC_DISP_DISPLAY_DBG_TIMING];
        inBlanking = (gCommand.timing & kDbgVBlank) != 0;
    }
    const Move move = atTimer(now, inBlanking, gCommand.deferrals);
    switch (move.next) {
    case kSettled:
        ++gCommand.deferrals;
        break;
    case kResetHeld:
        gCommand.status = gDsi[DSI_STATUS];
        gDsi[DSI_INCR_SYNCPT_CNTRL] = kSyncptSoftReset;
        break;
    case kResetReleased:
        gDsi[DSI_INCR_SYNCPT_CNTRL] = 0;
        break;
    case kDone:
        gDsi[DSI_VIDEO_MODE_CONTROL] = 0;
        break;
    default:
        IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
        return;
    }
    advanceLocked(move);
    const bool done = move.next == kDone;
    IOSimpleLockUnlockEnableInterrupt(cmdLock, irqState);
    if (done)
        thread_call_enter(gSeqCall);
}
}  // namespace
