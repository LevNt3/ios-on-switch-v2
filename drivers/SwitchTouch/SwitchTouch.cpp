// SPDX-License-Identifier: BSD-2-Clause-Patent
// Nintendo Switch OLED touch screen: STMicro FingerTip S (FTM4CD60/FTM4CD50, chip id 0x3670) on I2C3 0x49, reported
// to iPadOS as a ten-finger touch screen through SwitchHIDDevice (SwitchHID.h).
//
// Hardware (switchroot tegra210b01-nx-common.dtsi fts@49; hekate bdk/input/touch.c; switchroot Linux ftm4.c):
//   * Power: hekate's hw_deinit runs touch_power_off (reset/VIO low, MAX77620 LDO6 off, I2C3 clock off), so the
//     panel is brought up from scratch as touch_power_on does: PJ7 (stm,vio-gpio) low, LDO6 2.9 V on (PMIC 0x3C on
//     I2C5), I2C3 up, PJ7 high, 10 ms.
//   * Init (touch_init, Linux fts_init): chip id at hardware register 0x0004, system reset (register 0x0028 = 0x80,
//     then the controller-ready event 0x10), finger sense mode (C3 01), sense on (93), clear the event stack (A1),
//     and the interrupt enable Linux sets and hekate (which polls) does not: register 0x002C = 0x48.
//   * Interrupt: INT on GPIO PX1, level low while the event FIFO holds events (DT IRQ_TYPE_LEVEL_LOW, IRQF_ONESHOT).
//     The action reads the event count (register 0x0023: byte 1 >> 1) and then the events (86, 8 bytes each) once, as
//     Linux fts_interrupt_handler does: two I2C transactions per interrupt (r17-touch; a third that re-read the count
//     to see the FIFO empty is gone). Events that arrive meanwhile keep INT low, so the pin fires again as soon as the
//     action returns and TegraGPIO unmasks it (enableVector clears the latch first, a still-low line latches again).
//   * Timing (r17-touch): the interrupt's filter (primary interrupt context) stamps the time INT reached the CPU and
//     raises the CPU governor; every HID report of that interrupt carries that time (switch_hid_post_at, strictly
//     increasing), the scan's own time as near as the CPU can know it, not the time the I2C reads ended. iOS's touch
//     resampling and velocity work from these stamps. Every 10 s with touches, one os_log line (never the console):
//     interrupts, reports, events, the FTM4's report interval while a contact is down, and filter->action, the count
//     read, the event read, the HID post and filter->post, mean/p99/max, with the bus's I2C interrupts per report.
//   * Contacts (r17-touch, after r8a: keyboard taps read as flicks down, the app switcher hard to reach, 4-finger
//     swipes slow to start): a palm (strength 500 or more, as Linux ftm4 and hekate) is not a contact; a contact's
//     reported point is SwitchTouchFilter.h's (r29-touch: what MultitouchHID does for Apple's screens); the edge band is
//     40 px. A second os_log line beside the stats one measures the touch-down drift, taps' raw and reported travel,
//     where edge swipes start, how far apart a 4-finger touch's contacts arrive, contact strength, palms and re-touches
//     (a contact back within 40 ms where it left).
//   * Events: byte 0 low nibble = type (3 enter, 4 leave, 5 motion), high nibble = contact 0..9; X = b1 << 4 | b3 >> 4,
//     Y = b2 << 4 | b3 & 0xf, already in the landscape frame hekate's GUI uses (stm,max_coords 1280 x 720); scaled
//     from the panel's active area (stm,max-real-coords 1264 x 704, stm,edge-offset 15) as fts_coordinates_factor.
// That landscape frame is the one the display shows iOS (NativeScanout.h and the rotate-3 console both put landscape
// pixel (x, y) at portrait row 1279 - x, column y, upright in handheld use, as hekate's GUI). Portrait-native
// (SwitchPortrait.h): iOS's screen is the portrait panel, so contacts are reported at that row and column (position).
//
// A panel that does not come up or stops answering is one log line and touch off until the screen next lights, whose
// power-on brings it up from scratch; a lost interrupt panics (a 10 s watchdog checks that a latched INT reached the
// CPU, tegra_gpio_check_delivery). There is no polled mode.
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "../ArmGIC/SwitchInterrupts.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../TegraI2C/TegraI2C.h"
#include "../SwitchJoyCon/SwitchJoyConTouch.h"
#include "../SwitchPower/SwitchPower.h"
#include "SwitchHID.h"
#include "SwitchTouch.h"
#include "SwitchTouchFilter.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
#define SWITCH_TOUCH_STATS 1
#include "SwitchTouchTrace.h"
#else
#define SWITCH_TOUCH_STATS 0
#endif

// SwitchBrightness (SwitchBacklight.cpp): false while the panel is dark (display power off). Weak, so
// the touch screen links and reports as before without it.
extern "C" __attribute__((weak)) bool switch_display_is_on(void)
{
    return true;
}

// SwitchBrightness (SwitchALS.cpp): LDO6 also feeds the ambient light sensor's I2C side, which waits for it. Weak, as
// above.
extern "C" __attribute__((weak)) void switch_als_supply(bool)
{}

extern "C" __attribute__((weak)) void switch_joycon_note_touch_ms(uint64_t)
{}

extern "C" __attribute__((weak)) void switch_display_note_touch(void)
{}

// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t thread_policy_set(thread_t thread, thread_policy_flavor_t flavor, thread_policy_t policy_info,
                                           mach_msg_type_number_t count);

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_FRAME) && SWITCH_STATS_FRAME
// For NativeLegacyDisplay's touch->swap / touch->scan (below, after the driver).
static void switch_touch_note_report(uint64_t stamp);
// XNU (kernel/switch/diag/frames.c): each report, for the display's touch interaction windows and their latency;
// `changes` has kFramesBegan if a contact went down in it, kFramesEnded if one lifted (diag/latency.h's bits).
extern "C" void switch_frames_touch(uint64_t stamp, bool down, unsigned changes);
constexpr unsigned kFramesBegan = 1, kFramesEnded = 2;
#endif

namespace {
constexpr unsigned kBus = 3, kPmicBus = 5;
constexpr uint8_t kTouch = 0x49, kPmic = 0x3c;
// MAX77620 LDO6_CFG: output voltage 5:0 in 50 mV steps from 800 mV, power mode 7:6 (3 = normal); hekate
// max7762x_regulator_set_voltage / _enable (LDO6 = touch, 2.9 V).
constexpr uint8_t kLdo6Cfg = 0x2f, kLdoVoltMask = 0x3f, kLdoModeNormal = 0xc0, kLdo6Volt = (2900 - 800) / 50;

enum : uint8_t {  // FTM4 commands (hekate touch.h FTS4_CMD_*, Linux ftm4.h)
    CmdReadOneEvent = 0x85,
    CmdReadAllEvents = 0x86,
    CmdSenseOn = 0x93,
    CmdClearEvents = 0xa1,
    CmdHwReg = 0xb6,
    CmdSenseMode = 0xc3,
};

enum : uint8_t {
    EvNoEvent = 0x00,
    EvEnter = 0x03,
    EvLeave = 0x04,
    EvMotion = 0x05,
    EvReady = 0x10
};

enum : uint16_t {
    RegChipId = 0x0004,
    RegEventCount = 0x0023,
    RegReset = 0x0028,
    RegInterrupt = 0x002c
};

constexpr uint8_t kFingerMode = 0x01, kResetValue = 0x80, kInterruptEnable = 0x48;
constexpr uint16_t kChipId = 0x3670;
constexpr unsigned kEventSize = 8, kFifoDepth = 32, kSlots = kSwitchTouchSlots;
constexpr unsigned kRealMaxX = 1264, kRealMaxY = 704, kEdgeOffset = 15;
// px: ~4.8 mm on the 155 x 87 mm panel (8.26 px/mm). A swipe in from the bezel is first seen several mm in (the FTM4
// needs the pad on the glass, and the finger travels a few mm per scan), so a 3 mm band missed most of them (r8a: 2 of
// 9 touches from the edge; the app switcher hard to reach). The geometry line measures where edge swipes start.
constexpr unsigned kEdgeBand = 40;
#if DEVELOPMENT || DEBUG
constexpr uint32_t kWatchdogMS = 10000;  // with as much leeway (switch_check_after_ms): no wakeup of its own
#endif
constexpr unsigned kEmptyLimit = 64;  // interrupts in a row that found the FIFO empty: INT is stuck low
constexpr unsigned kReadyWaitSteps = 4;
constexpr uint32_t kReadyWaitMS = 5;
constexpr uint32_t kBringUpRetryMS = 10;
// Stationary holds pace to 16000 us (50-60 Hz inside SpringBoard's 42 ms window); active moves report 1:1 at 200 Hz.
constexpr uint32_t kStationaryReportIntervalUs = 16000;

// The touch-down drift is only measured: the largest raw distance from the first point over the first kDriftMs.
// Palm: contact strength z (Linux ftm4 / hekate: bytes 4-5 << 6 over the gain in byte 6) at kPalmStrength or more is a
// palm, as both reject it (L4T then lifts every contact; here only that one, so a gesture's fingers stay down).
constexpr unsigned kPalmStrength = 500;
#if SWITCH_TOUCH_STATS
constexpr uint64_t kDriftMs = 30;
constexpr uint64_t kTapMs = 300, kEdgeSwipeMs = 200, kRetouchMs = 40;
constexpr uint64_t kTraceMs = 3000;  // contacts traced (SwitchTouchTrace.h): taps, flicks, swipes, a paused swipe
constexpr int kEdgeNear = 120, kEdgeSwipe = 100, kRetouchPx = 64, kTapTravel = 64;

int distance(int dx, int dy)
{
    const int ax = dx < 0 ? -dx : dx;
    const int ay = dy < 0 ? -dy : dy;
    return ax > ay ? ax + ay / 2 : ay + ax / 2;  // within 12 % of the Euclidean length, no square root
}
#endif

// Linux ftm4 fts_event_handler_type_b / hekate _touch_process_contact_event: the contact's strength.
unsigned strength(const uint8_t *event)
{
    unsigned gain = event[6] & 0x3f;
    if (gain == 1 || gain == 0x3f)
        gain = 0x40;
    return ((static_cast<unsigned>(event[4]) | static_cast<unsigned>(event[5]) << 8) << 6) / (gain + 0x40);
}

uint64_t ticksToUs(uint64_t ticks)
{
    return switch_abs_to_us(ticks);
}

#if SWITCH_TOUCH_STATS
// The FTM4's report interval is measured between interrupts that both carried contact events with a contact down in
// between; a gap this long is a finger resting still (the FTM4 reports only changes), not a report period.
constexpr uint64_t kIntervalLimitUs = 50000;

// Microsecond spans for the stats line: count, sum, min, max and a log histogram for the p99 (exact below 16 us, then
// 8 steps per octave, so a quantile is within 12.5 %; the top bucket holds everything from 2^24 us).
struct Spread {
    static constexpr unsigned kBuckets = 16 + 8 * 20;
    uint32_t n = 0, hist[kBuckets] = {};
    uint64_t sum = 0, max = 0, min = UINT64_MAX;

    static unsigned bucket(uint64_t us)
    {
        if (us < 16)
            return static_cast<unsigned>(us);
        const unsigned msb = 63u - static_cast<unsigned>(__builtin_clzll(us));
        const unsigned b = 16 + (msb - 4) * 8 + static_cast<unsigned>((us >> (msb - 3)) & 7);
        return b < kBuckets ? b : kBuckets - 1;
    }

    static uint64_t lower(unsigned b)
    {
        if (b < 16)
            return b;
        return (8ULL + (b - 16) % 8) << ((b - 16) / 8 + 1);
    }

    void add(uint64_t us)
    {
        ++n;
        sum += us;
        if (us > max)
            max = us;
        if (us < min)
            min = us;
        ++hist[bucket(us)];
    }

    uint64_t mean() const
    {
        return n ? sum / n : 0;
    }

    void reset()
    {
        n = 0;
        sum = max = 0;
        min = UINT64_MAX;
        for (uint32_t &h : hist)
            h = 0;
    }

    // The smallest bucket bound at or above `permille` of the values (never above the maximum).
    uint64_t quantile(unsigned permille) const
    {
        if (!n)
            return 0;
        const uint64_t want = (static_cast<uint64_t>(n) * permille + 999) / 1000;
        uint64_t seen = 0;
        for (unsigned b = 0; b < kBuckets; ++b) {
            seen += hist[b];
            if (seen >= want) {
                const uint64_t top = b + 1 < kBuckets ? lower(b + 1) - 1 : max;
                return top < max ? top : max;
            }
        }
        return max;
    }
};
#endif

uint16_t scale(unsigned raw, unsigned realMax, unsigned size)
{
    if (raw < kEdgeOffset)
        raw = kEdgeOffset;
    if (raw > realMax)
        raw = realMax;
    return static_cast<uint16_t>((raw - kEdgeOffset) * (size - 1) / (realMax - kEdgeOffset));
}
}  // namespace

class SwitchTouch;

namespace {
SwitchTouch *gTouch;
// The interrupt time of the last report in which a contact went down, moved or lifted, on a lit screen (0 after sleep):
// a finger is doing something (switch_touch_last_contact_change). Written by the work loop alone.
volatile uint64_t gLastContactChange;
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchTouch : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchTouch)

        struct Contact {
        bool down;
        uint16_t x, y;            // as reported
        uint16_t stampX, stampY;  // reported where it last stamped gLastContactChange
        bool palm;                // rejected until it leaves
        switch_touch_filter::Contact filter;
#if SWITCH_TOUCH_STATS
        int16_t startX, startY;  // raw first point
        uint64_t downAt;
        // Geometry stats: the largest raw distance from the first point (in the first kDriftMs, and over the contact),
        // whether it was reported moving, its edge swipe (the nearest edge and the first point's distance from it).
        uint16_t drift, rawTravel, reportedTravel;
        bool driftSeen, moved, edgeCandidate, edgeSwipeSeen;
        uint8_t nearEdge;
        uint16_t edgeDistance;
        // Where and when it last left (re-touch stat).
        uint64_t leftAt;
        int16_t leftX, leftY;
        SwitchTouchTrace trace;
#endif
    };

#if SWITCH_TOUCH_STATS
    // One stats window (file comment): counts, and the spans in microseconds.
    struct Stats {
        uint64_t start = 0;  // mach time the window began
        uint32_t irqs = 0, empty = 0, reports = 0, events = 0, maxEvents = 0;
        tegra_i2c_counters i2c = {};  // the bus's counters at the window's start
        Spread wake, countRead, eventRead, post, total, interval;
        // Geometry (pixels, ms): touch-down drift, taps' raw travel, edge swipes' first point, 4-finger arrival spread,
        // contact strength; taps reported moving, re-touches, palms.
        Spread settle, tapRaw, tapReported, edgeStart, arrival, strength;
        uint32_t tapsMoved = 0, retouches = 0, palms = 0;

        void reset()
        {
            start = 0;
            irqs = empty = reports = events = maxEvents = 0;
            tapsMoved = retouches = palms = 0;
            i2c = {};
            Spread *const spreads[] = {&wake,   &countRead, &eventRead,   &post,      &total,   &interval,
                                       &settle, &tapRaw,    &tapReported, &edgeStart, &arrival, &strength};
            for (Spread *spread : spreads)
                spread->reset();
        }
    };
#endif

    enum class BringUpState : uint8_t {
        Idle,
        PowerStart,
        PmicBusInit,
        LdoEnable,
        BusInit,
        ReleaseReset,
        PowerReadyWait,
        ChipId,
        CheckPaths,
        ResetReadyWait,
        SenseMode,
        SenseFinish,
        Running,
    };

    enum class I2cOp : uint8_t {
        None,
        PowerLdoRead,
        PowerLdoVoltWrite,
        PowerLdoEnableWrite,
        PowerReadyCount,
        PowerReadyEvent,
        ChipIdRead,
        ResetWrite,
        ResetReadyCount,
        ResetReadyBurst,
        ResetReadyVerifyCount,
        ResetReadyOneEvent,
        SenseModeWrite,
        SenseOnWrite,
        ClearEventsWrite,
        InterruptEnableWrite,
        IrqSingleBurst,
        IrqSingleMoreCount,
        IrqSingleMoreEvents,
        IrqCountRead,
        IrqEventsRead,
        PowerDownLdoRead,
        PowerDownLdoWrite,
    };

    IOWorkLoop *loop = nullptr;
    IOFilterInterruptEventSource *irq = nullptr;
    IOInterruptEventSource *kick = nullptr;
    IOTimerEventSource *timer = nullptr;
    IOService *hid = nullptr;
    IOLock *stateLock = nullptr;
    thread_call_t alsCall = nullptr;
    thread_call_t busInitCall = nullptr;
    thread_call_t checkPathsCall = nullptr;
    Contact contacts[kSlots] = {};
    uint32_t edge = 0;     // contacts that began within kEdgeBand of a panel edge
    uint32_t changed = 0;  // contacts that went down or up since the last report
    unsigned downCount = 0;
    bool dirty = false, moved = false, lastReportMoved = false;
    bool running = false, announced = false;
    bool powered = false, alsSupplied = false;
    bool screenOff = false;  // display power off (switch_touch_display_power): stays down until the screen lights
    bool pendingPowerDown = false;
    bool pendingBringUp = false;
    bool powerDownWaitAls = false;
    bool suspendRequested = false;
    bool tornDown = false;
    bool sourcesRemoved = false;
    bool stopped = false;
    bool sawReady = false;
    bool contactChanged = false;  // this interrupt's events put a contact down, moved one or lifted one
    bool timed = false;           // reports carry the interrupt's time (switch_hid_supports_timestamps)
    bool pathsChecked = false;    // I2C3's chained and DMA paths checked (once a boot, checkPaths)
    bool singleRead = false;      // CmdReadAllEvents zero-pads past FIFO end (proven once at bring-up)
    bool singleReadChecked = false;
    uint8_t burstTail = 0;
    BringUpState bringUpState = BringUpState::Idle;
    uint8_t bringUpLdo = 0;
    uint8_t powerDownLdo = 0;
    uint8_t bringUpId[7] = {};
    unsigned bringUpAttempt = 0;
    unsigned bringUpWaitTicks = 0;
    int bringUpErr = 0;
    // Async I2C & off-workloop handoff state (synchronized under stateLock where touched off-gate).
    tegra_i2c_request i2cReq = {};
    uint8_t i2cTx[8] = {};
    uint8_t i2cRx[kFifoDepth * kEventSize] = {};
    uint8_t irqCountBuf[2] = {};
    I2cOp i2cOp = I2cOp::None;
    bool i2cInFlight = false;
    bool i2cDone = false;
    int i2cStatus = 0;
    int alsTarget = -1;
    int alsNotified = -1;
    bool alsCallBusy = false;
    unsigned busInitWhich = 0;
    int busInitErr = 0;
    bool busInitBusy = false;
    bool busInitDone = false;
    bool checkPathsBusy = false;
    bool checkPathsDone = false;
    bool powerDownDone = true;
    uint8_t desiredScreenOff = 0;  // atomic: displayPower() -> kick
    uint8_t displayEvents = 0;     // atomic bitmask: bit 0 off requested, bit 1 on requested
    // Per-IRQ read state while async I2C3 transfer is in flight.
    uint64_t irqReadAt = 0;
    uint64_t irqBegan = 0;
    bool irqShown = true;
    unsigned irqBurst = 0;
    unsigned irqEventCount = 0;
    unsigned irqMoreCount = 0;
#if SWITCH_TOUCH_STATS
    bool irqReadCount = false;
    uint64_t irqCountStart = 0;
    uint64_t irqCounted = 0;
#endif
#if DEVELOPMENT || DEBUG
    bool watchdogArmed = false;
#endif
    unsigned empty = 0;
    uint64_t irqStamp = 0;     // atomic: when INT last reached the CPU (mach time)
    uint64_t reportStamp = 0;  // the interrupt's time, for the reports flush() posts now
    uint64_t lastStamp = 0;    // the last report's time: each report's is later
    uint64_t lastPostedStamp = 0;
    uint64_t pendingMoveStamp = 0;
#if SWITCH_TOUCH_STATS
    uint64_t lastContactIrq = 0;  // the last interrupt with contact events after which a contact stayed down
    uint64_t postTicks = 0;       // this interrupt's HID posts so far
    Stats stats;
#endif

    static bool filterInterrupt(OSObject *owner, IOFilterInterruptEventSource *sender);
    static void interruptOccurred(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void kickOccurred(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void timerFired(OSObject *owner, IOTimerEventSource *sender);
    static void i2cCompleted(void *ctx, int status);
    static void alsCallEntry(void *param0, void *param1);
    static void busInitEntry(void *param0, void *param1);
    static void checkPathsEntry(void *param0, void *param1);
#if SWITCH_TOUCH_STATS
    void logStats();
    bool anyDown() const;
#endif
    void notifyAlsSupply(bool on);
    void startBusInit(unsigned bus);
    void startCheckPaths();
    void submitI2cTransfer(I2cOp op, unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx, size_t rxlen);
    void submitI2cReadReg(I2cOp op, unsigned bus, uint8_t addr, uint8_t reg, void *rx, size_t len);
    void submitI2cWriteReg(I2cOp op, unsigned bus, uint8_t addr, uint8_t reg, uint8_t value);
    void submitTouchCommand(I2cOp op, const uint8_t *bytes, size_t len);
    void submitTouchReadReg(I2cOp op, uint16_t reg, void *rx, size_t len);
    void submitTouchWriteReg(I2cOp op, uint16_t reg, uint8_t value);
    void handleI2cCompletion(I2cOp op, int status);
    void finishIrqRead();
    void scheduleBringUp();
    void stepBringUp(IOTimerEventSource *sender);
    void startChipId();
    void retryBringUpAttempt();
    void startSenseMode();
    void bringUpFailed();
    static bool checkPath(bool dma, const uint8_t *id, size_t size, char *why, size_t whySize);
    void checkPaths(const uint8_t *id, size_t size);
    void startPowerDown();
    void continuePowerDown();
    void finishPowerDown();
    void teardown();
    void handle(const uint8_t *event);
    static void position(const uint8_t *event, int &x, int &y);
    void begin(Contact &contact, int x, int y, unsigned z, uint64_t now);
    bool track(Contact &contact, int x, int y, unsigned z, uint64_t now);
    void noteMove(Contact &contact);
#if SWITCH_TOUCH_STATS
    void noteDrift(Contact &contact);
    void ended(Contact &contact, uint64_t now);
#endif
    static void report(Contact &contact, int x, int y);
    void flush(bool force = false, uint64_t overrideStamp = 0, bool live = true);
    void releaseAll();

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    void suspend();
    void resume();
    void displayPower(bool on);
};

OSDefineMetaClassAndStructors(SwitchTouch, IOService)

    bool SwitchTouch::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    IOService *nub = tegra_gpio_interrupt_nub(TEGRA_GPIO_TOUCH_INT, TEGRA_GPIO_LEVEL_LOW);
    if (!nub) {
        char state[256];
        tegra_gpio_describe(TEGRA_GPIO_TOUCH_INT, state, sizeof(state));
        panic("SwitchTouch: no interrupt nub for the touch INT line (PX1): %s", state);
    }
    loop = IOWorkLoop::workLoop();
    if (loop) {
        if (thread_t touchThread = loop->getThread()) {
            thread_set_thread_name(touchThread, "SwitchTouch");
            thread_precedence_policy_data_t policy = {.importance = 2};
            (void)thread_policy_set(touchThread, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                                    THREAD_PRECEDENCE_POLICY_COUNT);
        }
    }
    stateLock = IOLockAlloc();
    alsCall = thread_call_allocate_with_options(&SwitchTouch::alsCallEntry, this, THREAD_CALL_PRIORITY_KERNEL,
                                                THREAD_CALL_OPTIONS_ONCE);
    busInitCall = thread_call_allocate_with_options(&SwitchTouch::busInitEntry, this, THREAD_CALL_PRIORITY_KERNEL,
                                                    THREAD_CALL_OPTIONS_ONCE);
    checkPathsCall = thread_call_allocate_with_options(&SwitchTouch::checkPathsEntry, this, THREAD_CALL_PRIORITY_KERNEL,
                                                       THREAD_CALL_OPTIONS_ONCE);
    irq = IOFilterInterruptEventSource::filterInterruptEventSource(this, &SwitchTouch::interruptOccurred,
                                                                   &SwitchTouch::filterInterrupt, nub, 0);
    kick = IOInterruptEventSource::interruptEventSource(this, &SwitchTouch::kickOccurred);
    timer = IOTimerEventSource::timerEventSource(this, &SwitchTouch::timerFired);
    if (!loop || !stateLock || !alsCall || !busInitCall || !checkPathsCall || !irq || !kick || !timer ||
        loop->addEventSource(irq) != kIOReturnSuccess || loop->addEventSource(kick) != kIOReturnSuccess ||
        loop->addEventSource(timer) != kIOReturnSuccess) {
        panic("SwitchTouch: work loop setup failed");
    }
    kick->enable();
    hid = switch_hid_create(kSwitchHIDTouch, loop);
    timed = switch_hid_supports_timestamps(hid);
    if (!timed) {
        IOLog("SwitchTouch: HID reports cannot carry the interrupt's time here (SwitchHID); stamped at the post "
              "instead\n");
    }
    scheduleBringUp();  // power the panel up asynchronously on the work loop, off the caller's thread
    return true;
}

void SwitchTouch::teardown()
{
    SwitchTouch *expected = this;
    __atomic_compare_exchange_n(&gTouch, &expected, static_cast<SwitchTouch *>(nullptr), false, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
    __atomic_store_n(&stopped, true, __ATOMIC_RELEASE);
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchTouch *>(owner);
                if (self->tornDown)
                    return kIOReturnSuccess;
                self->tornDown = true;
                self->pendingPowerDown = true;
                self->pendingBringUp = false;
                if (self->stateLock) {
                    IOLockLock(self->stateLock);
                    self->powerDownWaitAls = false;
                    IOLockUnlock(self->stateLock);
                } else {
                    self->powerDownWaitAls = false;
                }
                self->bringUpState = BringUpState::Idle;
#if DEVELOPMENT || DEBUG
                self->watchdogArmed = false;
#endif
                if (self->timer) {
                    self->timer->cancelTimeout();
                    self->timer->disable();
                }
                if (self->irq)
                    self->irq->disable();
                if (self->kick)
                    self->kick->disable();
                if (self->running) {
                    self->releaseAll();
                    self->running = false;
                }
                if (self->alsSupplied) {
                    self->alsSupplied = false;
                    self->notifyAlsSupply(false);
                }
                if (self->powered) {
                    tegra_gpio_output(TEGRA_GPIO_TOUCH_RESET, 0);
                    self->powered = false;
                }
                return kIOReturnSuccess;
            },
            this);
    }
    if (busInitCall)
        (void)thread_call_cancel_wait(busInitCall);
    if (checkPathsCall)
        (void)thread_call_cancel_wait(checkPathsCall);
    if (alsCall)
        (void)thread_call_cancel_wait(alsCall);
    if (stateLock) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
        IOLockLock(stateLock);
        while (i2cInFlight || busInitBusy || checkPathsBusy || alsCallBusy) {
            if (IOLockSleepDeadline(stateLock, &i2cInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                break;
        }
        IOLockUnlock(stateLock);
    }
    if (loop && !sourcesRemoved) {
        sourcesRemoved = true;
        if (irq)
            loop->removeEventSource(irq);
        if (kick)
            loop->removeEventSource(kick);
        if (timer)
            loop->removeEventSource(timer);
    }
}

void SwitchTouch::stop(IOService *provider)
{
    teardown();
    IOService::stop(provider);
}

void SwitchTouch::free()
{
    teardown();
    if (alsCall) {
        thread_call_free(alsCall);
        alsCall = nullptr;
    }
    if (busInitCall) {
        thread_call_free(busInitCall);
        busInitCall = nullptr;
    }
    if (checkPathsCall) {
        thread_call_free(checkPathsCall);
        checkPathsCall = nullptr;
    }
    if (stateLock) {
        IOLockFree(stateLock);
        stateLock = nullptr;
    }
    OSSafeReleaseNULL(irq);
    OSSafeReleaseNULL(kick);
    OSSafeReleaseNULL(timer);
    OSSafeReleaseNULL(loop);
    IOService::free();
}

void SwitchTouch::notifyAlsSupply(bool on)
{
    if (!stateLock || !alsCall)
        return;
    IOLockLock(stateLock);
    alsTarget = on ? 1 : 0;
    IOLockUnlock(stateLock);
    (void)thread_call_enter(alsCall);
}

void SwitchTouch::alsCallEntry(void *param0, void *)
{
    auto *self = static_cast<SwitchTouch *>(param0);
    if (!self || !self->stateLock)
        return;
    bool notifiedOff = false;
    for (;;) {
        IOLockLock(self->stateLock);
        const int want = self->alsTarget;
        if (want < 0 || want == self->alsNotified) {
            self->alsCallBusy = false;
            const bool shouldKick = notifiedOff || self->powerDownWaitAls;
            IOLockWakeup(self->stateLock, &self->i2cInFlight, false);
            IOLockUnlock(self->stateLock);
            if (shouldKick && !__atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE) && self->kick)
                self->kick->interruptOccurred(nullptr, nullptr, 0);
            return;
        }
        self->alsCallBusy = true;
        self->alsNotified = want;
        IOLockUnlock(self->stateLock);
        switch_als_supply(want != 0);
        if (want == 0)
            notifiedOff = true;
    }
}

void SwitchTouch::startBusInit(unsigned bus)
{
    IOLockLock(stateLock);
    busInitWhich = bus;
    busInitErr = 0;
    busInitDone = false;
    busInitBusy = true;
    IOLockUnlock(stateLock);
    (void)thread_call_enter(busInitCall);
}

void SwitchTouch::busInitEntry(void *param0, void *)
{
    auto *self = static_cast<SwitchTouch *>(param0);
    if (!self || !self->stateLock)
        return;
    IOLockLock(self->stateLock);
    const unsigned bus = self->busInitWhich;
    IOLockUnlock(self->stateLock);
    const int err = tegra_i2c_init(bus);
    IOLockLock(self->stateLock);
    self->busInitErr = err;
    self->busInitDone = true;
    self->busInitBusy = false;
    IOLockWakeup(self->stateLock, &self->i2cInFlight, false);
    IOLockUnlock(self->stateLock);
    if (!__atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE) && self->kick)
        self->kick->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchTouch::startCheckPaths()
{
    IOLockLock(stateLock);
    checkPathsDone = false;
    checkPathsBusy = true;
    IOLockUnlock(stateLock);
    (void)thread_call_enter(checkPathsCall);
}

void SwitchTouch::checkPathsEntry(void *param0, void *)
{
    auto *self = static_cast<SwitchTouch *>(param0);
    if (!self || !self->stateLock)
        return;
    self->checkPaths(self->bringUpId, sizeof(self->bringUpId));
    IOLockLock(self->stateLock);
    self->checkPathsDone = true;
    self->checkPathsBusy = false;
    IOLockWakeup(self->stateLock, &self->i2cInFlight, false);
    IOLockUnlock(self->stateLock);
    if (!__atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE) && self->kick)
        self->kick->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchTouch::i2cCompleted(void *ctx, int status)
{
    auto *self = static_cast<SwitchTouch *>(ctx);
    if (!self || !self->stateLock)
        return;
    IOLockLock(self->stateLock);
    self->i2cStatus = status;
    self->i2cDone = true;
    self->i2cInFlight = false;
    IOLockWakeup(self->stateLock, &self->i2cInFlight, false);
    IOLockUnlock(self->stateLock);
    if (!__atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE) && self->kick)
        self->kick->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchTouch::submitI2cTransfer(I2cOp op, unsigned bus, uint8_t addr, const void *tx, size_t txlen, void *rx,
                                    size_t rxlen)
{
    if (txlen > sizeof(i2cTx))
        panic("SwitchTouch: I2C tx length %zu exceeds staging buffer", txlen);
    if (txlen)
        memcpy(i2cTx, tx, txlen);
    i2cOp = op;
    IOLockLock(stateLock);
    i2cInFlight = true;
    i2cDone = false;
    i2cStatus = 0;
    IOLockUnlock(stateLock);

    memset(&i2cReq, 0, sizeof(i2cReq));
    i2cReq.addr = addr;
    i2cReq.tx = txlen ? i2cTx : nullptr;
    i2cReq.txlen = txlen;
    i2cReq.rx = rx;
    i2cReq.rxlen = rxlen;
    i2cReq.complete = &SwitchTouch::i2cCompleted;
    i2cReq.ctx = this;
    const int err = tegra_i2c_submit_async(bus, &i2cReq);
    if (err != TEGRA_I2C_OK)
        i2cCompleted(this, err);
}

void SwitchTouch::submitI2cReadReg(I2cOp op, unsigned bus, uint8_t addr, uint8_t reg, void *rx, size_t len)
{
    i2cOp = op;
    IOLockLock(stateLock);
    i2cInFlight = true;
    i2cDone = false;
    i2cStatus = 0;
    IOLockUnlock(stateLock);

    memset(&i2cReq, 0, sizeof(i2cReq));
    const int err = tegra_i2c_read_async(bus, &i2cReq, addr, reg, rx, len, &SwitchTouch::i2cCompleted, this);
    if (err != TEGRA_I2C_OK)
        i2cCompleted(this, err);
}

void SwitchTouch::submitI2cWriteReg(I2cOp op, unsigned bus, uint8_t addr, uint8_t reg, uint8_t value)
{
    i2cOp = op;
    IOLockLock(stateLock);
    i2cInFlight = true;
    i2cDone = false;
    i2cStatus = 0;
    IOLockUnlock(stateLock);

    memset(&i2cReq, 0, sizeof(i2cReq));
    const int err = tegra_i2c_write_async(bus, &i2cReq, addr, reg, &value, 1, &SwitchTouch::i2cCompleted, this);
    if (err != TEGRA_I2C_OK)
        i2cCompleted(this, err);
}

void SwitchTouch::submitTouchCommand(I2cOp op, const uint8_t *bytes, size_t len)
{
    submitI2cTransfer(op, kBus, kTouch, bytes, len, nullptr, 0);
}

void SwitchTouch::submitTouchReadReg(I2cOp op, uint16_t reg, void *rx, size_t len)
{
    const uint8_t tx[3] = {CmdHwReg, static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg)};
    submitI2cTransfer(op, kBus, kTouch, tx, sizeof(tx), rx, len);
}

void SwitchTouch::submitTouchWriteReg(I2cOp op, uint16_t reg, uint8_t value)
{
    const uint8_t tx[4] = {CmdHwReg, static_cast<uint8_t>(reg >> 8), static_cast<uint8_t>(reg), value};
    submitTouchCommand(op, tx, sizeof(tx));
}

void SwitchTouch::scheduleBringUp()
{
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE) || screenOff || suspendRequested)
        return;
    bringUpState = BringUpState::PowerStart;
    bringUpAttempt = 0;
    bringUpWaitTicks = 0;
    bringUpErr = 0;
    memset(bringUpId, 0, sizeof(bringUpId));
#if DEVELOPMENT || DEBUG
    watchdogArmed = false;
#endif
    timer->setTimeoutMS(1);
}

void SwitchTouch::bringUpFailed()
{
    bringUpState = BringUpState::Idle;
    IOLog("SwitchTouch: off: FTM4 on I2C3 0x49 did not come up: I2C error %d, chip id %02x%02x (expected 3670), "
          "no controller-ready event after reset or no sensing otherwise\n",
          bringUpErr, bringUpId[1], bringUpId[2]);
}

void SwitchTouch::startChipId()
{
    if (bringUpAttempt >= 3) {
        bringUpFailed();
        return;
    }
    bringUpState = BringUpState::ChipId;
    submitTouchReadReg(I2cOp::ChipIdRead, RegChipId, bringUpId, sizeof(bringUpId));
}

void SwitchTouch::retryBringUpAttempt()
{
    if (++bringUpAttempt >= 3) {
        bringUpFailed();
        return;
    }
    bringUpState = BringUpState::ChipId;
    timer->setTimeoutMS(kBringUpRetryMS);
}

void SwitchTouch::startSenseMode()
{
    bringUpState = BringUpState::SenseMode;
    const uint8_t mode[2] = {CmdSenseMode, kFingerMode};
    submitTouchCommand(I2cOp::SenseModeWrite, mode, sizeof(mode));
}

// Non-blocking bring-up state machine (hekate touch_power_on + touch_init, three attempts). LDO6 stays on after a
// failure because the ALS shares it.
void SwitchTouch::stepBringUp(IOTimerEventSource *sender)
{
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE) || pendingPowerDown || screenOff || suspendRequested ||
        i2cOp != I2cOp::None) {
        return;
    }
    switch (bringUpState) {
    case BringUpState::PowerStart:
        if (tegra_gpio_output(TEGRA_GPIO_TOUCH_RESET, 0))
            panic("SwitchTouch: cannot drive the touch reset line (PJ7)");
        bringUpState = BringUpState::PmicBusInit;
        startBusInit(kPmicBus);
        return;
    case BringUpState::LdoEnable:
        bringUpLdo |= kLdoModeNormal;
        submitI2cWriteReg(I2cOp::PowerLdoEnableWrite, kPmicBus, kPmic, kLdo6Cfg, bringUpLdo);
        return;
    case BringUpState::BusInit:
        startBusInit(kBus);
        return;
    case BringUpState::ReleaseReset:
        tegra_gpio_output(TEGRA_GPIO_TOUCH_RESET, 1);
        bringUpWaitTicks = 0;
        bringUpState = BringUpState::PowerReadyWait;
        sender->setTimeoutMS(10);
        return;
    case BringUpState::PowerReadyWait:
        if (bringUpWaitTicks == 0) {
            alsSupplied = true;
            notifyAlsSupply(true);  // LDO6 on for 12 ms or more: L4T's bh1730 waits 10 ms after its supplies
        }
        submitTouchReadReg(I2cOp::PowerReadyCount, RegEventCount, i2cRx, 2);
        return;
    case BringUpState::ChipId:
        startChipId();
        return;
    case BringUpState::ResetReadyWait:
        submitTouchReadReg(I2cOp::ResetReadyCount, RegEventCount, i2cRx, 2);
        return;
    case BringUpState::SenseFinish: {
        const uint8_t on = CmdSenseOn;
        submitTouchCommand(I2cOp::SenseOnWrite, &on, 1);
        return;
    }
    case BringUpState::PmicBusInit:
    case BringUpState::CheckPaths:
    case BringUpState::SenseMode:
    case BringUpState::Idle:
    case BringUpState::Running:
        return;
    }
}

void SwitchTouch::handleI2cCompletion(I2cOp op, int status)
{
    switch (op) {
    case I2cOp::None:
        return;
    case I2cOp::PowerLdoRead:
        if (status) {
            IOLog("SwitchTouch: off: MAX77620 LDO6 (touch 2.9 V, I2C5 0x3c reg 0x2f) could not be enabled: I2C error "
                  "%d\n",
                  status);
            bringUpState = BringUpState::Idle;
            return;
        }
        bringUpLdo = static_cast<uint8_t>((bringUpLdo & ~static_cast<unsigned>(kLdoVoltMask)) | kLdo6Volt);
        submitI2cWriteReg(I2cOp::PowerLdoVoltWrite, kPmicBus, kPmic, kLdo6Cfg, bringUpLdo);
        return;
    case I2cOp::PowerLdoVoltWrite:
        if (status) {
            IOLog("SwitchTouch: off: MAX77620 LDO6 (touch 2.9 V, I2C5 0x3c reg 0x2f) could not be enabled: I2C error "
                  "%d\n",
                  status);
            bringUpState = BringUpState::Idle;
            return;
        }
        bringUpState = BringUpState::LdoEnable;
        timer->setTimeoutMS(1);
        return;
    case I2cOp::PowerLdoEnableWrite:
        if (status) {
            IOLog("SwitchTouch: off: MAX77620 LDO6 (touch 2.9 V, I2C5 0x3c reg 0x2f) could not be enabled: I2C error "
                  "%d\n",
                  status);
            bringUpState = BringUpState::Idle;
            return;
        }
        powered = true;
        bringUpState = BringUpState::BusInit;
        timer->setTimeoutMS(1);
        return;
    case I2cOp::PowerReadyCount: {
        const unsigned count = status ? 0 : static_cast<unsigned>(i2cRx[1] >> 1);
        if (!status && count) {
            const uint8_t cmd = CmdReadOneEvent;
            submitI2cTransfer(I2cOp::PowerReadyEvent, kBus, kTouch, &cmd, 1, i2cRx, kEventSize);
            return;
        }
        if (++bringUpWaitTicks < kReadyWaitSteps) {
            timer->setTimeoutMS(kReadyWaitMS);
            return;
        }
        startChipId();
        return;
    }
    case I2cOp::PowerReadyEvent:
        if (!status && i2cRx[0] == EvReady) {
            startChipId();
            return;
        }
        if (++bringUpWaitTicks < kReadyWaitSteps) {
            timer->setTimeoutMS(kReadyWaitMS);
            return;
        }
        startChipId();
        return;
    case I2cOp::ChipIdRead:
        bringUpErr = status;
        if (!status && (static_cast<unsigned>(bringUpId[1]) << 8U | bringUpId[2]) == kChipId) {
            if (!pathsChecked) {
                bringUpState = BringUpState::CheckPaths;
                startCheckPaths();
                return;
            }
            submitTouchWriteReg(I2cOp::ResetWrite, RegReset, kResetValue);
            return;
        }
        retryBringUpAttempt();
        return;
    case I2cOp::ResetWrite:
        bringUpErr = status;
        if (status) {
            retryBringUpAttempt();
            return;
        }
        bringUpWaitTicks = 0;
        bringUpState = BringUpState::ResetReadyWait;
        timer->setTimeoutMS(10);
        return;
    case I2cOp::ResetReadyCount: {
        const unsigned count = status ? 0 : static_cast<unsigned>(i2cRx[1] >> 1);
        if (!status && count) {
            if (!singleReadChecked && count == 1) {
                singleReadChecked = true;
                const uint8_t allCmd = CmdReadAllEvents;
                submitI2cTransfer(I2cOp::ResetReadyBurst, kBus, kTouch, &allCmd, 1, i2cRx, 2 * kEventSize);
                return;
            }
            const uint8_t cmd = CmdReadOneEvent;
            submitI2cTransfer(I2cOp::ResetReadyOneEvent, kBus, kTouch, &cmd, 1, i2cRx, kEventSize);
            return;
        }
        if (++bringUpWaitTicks < kReadyWaitSteps) {
            timer->setTimeoutMS(kReadyWaitMS);
            return;
        }
        retryBringUpAttempt();
        return;
    }
    case I2cOp::ResetReadyBurst:
        if (!status) {
            if (i2cRx[0] == EvReady) {
                burstTail = i2cRx[kEventSize];
                if (burstTail == EvNoEvent) {
                    submitTouchReadReg(I2cOp::ResetReadyVerifyCount, RegEventCount, i2cRx, 2);
                    return;
                }
                IOLog("SwitchTouch: single-transfer event reads off for this boot (tail %#x, rem %u)\n", burstTail, 0u);
                startSenseMode();
                return;
            }
            if (++bringUpWaitTicks < kReadyWaitSteps) {
                timer->setTimeoutMS(kReadyWaitMS);
                return;
            }
            retryBringUpAttempt();
            return;
        }
        IOLog("SwitchTouch: single-transfer event reads off for this boot (burst read failed)\n");
        {
            const uint8_t cmd = CmdReadOneEvent;
            submitI2cTransfer(I2cOp::ResetReadyOneEvent, kBus, kTouch, &cmd, 1, i2cRx, kEventSize);
        }
        return;
    case I2cOp::ResetReadyVerifyCount: {
        const unsigned after = status ? 0 : static_cast<unsigned>(i2cRx[1] >> 1);
        if (!status && after == 0) {
            singleRead = true;
        } else {
            IOLog("SwitchTouch: single-transfer event reads off for this boot (tail %#x, rem %u)\n", burstTail, after);
        }
        startSenseMode();
        return;
    }
    case I2cOp::ResetReadyOneEvent:
        if (!status && i2cRx[0] == EvReady) {
            startSenseMode();
            return;
        }
        if (++bringUpWaitTicks < kReadyWaitSteps) {
            timer->setTimeoutMS(kReadyWaitMS);
            return;
        }
        retryBringUpAttempt();
        return;
    case I2cOp::SenseModeWrite:
        bringUpErr = status;
        if (status) {
            retryBringUpAttempt();
            return;
        }
        bringUpState = BringUpState::SenseFinish;
        timer->setTimeoutMS(10);
        return;
    case I2cOp::SenseOnWrite:
        bringUpErr = status;
        if (status) {
            retryBringUpAttempt();
            return;
        }
        {
            const uint8_t clear = CmdClearEvents;
            submitTouchCommand(I2cOp::ClearEventsWrite, &clear, 1);
        }
        return;
    case I2cOp::ClearEventsWrite:
        bringUpErr = status;
        if (status) {
            retryBringUpAttempt();
            return;
        }
        submitTouchWriteReg(I2cOp::InterruptEnableWrite, RegInterrupt, kInterruptEnable);
        return;
    case I2cOp::InterruptEnableWrite:
        bringUpErr = status;
        if (status) {
            retryBringUpAttempt();
            return;
        }
        if (!announced) {
            IOLog("SwitchTouch: started (FTM4 firmware %02x%02x, config %02x/%02x)\n", bringUpId[3], bringUpId[4],
                  bringUpId[5], bringUpId[6]);
        }
        announced = true;
        running = true;
        bringUpState = BringUpState::Running;
        irq->enable();
        return;
    case I2cOp::IrqSingleBurst:
        if (status) {
            IOLog("SwitchTouch: off: reading the FTM4 event FIFO failed: I2C error %d\n", status);
            startPowerDown();
            return;
        }
        irqEventCount = 0;
        for (unsigned i = 0; i < irqBurst && i2cRx[i * kEventSize] != EvNoEvent; ++i)
            ++irqEventCount;
        if (irqEventCount == irqBurst) {
#if SWITCH_TOUCH_STATS
            irqCountStart = mach_absolute_time();
#endif
            submitTouchReadReg(I2cOp::IrqSingleMoreCount, RegEventCount, irqCountBuf, sizeof(irqCountBuf));
            return;
        }
        finishIrqRead();
        return;
    case I2cOp::IrqSingleMoreCount: {
#if SWITCH_TOUCH_STATS
        irqReadCount = true;
        irqCounted = irqBegan + (mach_absolute_time() - irqCountStart);
#endif
        if (status) {
            IOLog("SwitchTouch: off: reading the FTM4 event FIFO failed: I2C error %d\n", status);
            startPowerDown();
            return;
        }
        unsigned more = static_cast<unsigned>(irqCountBuf[1] >> 1);
        if (more) {
            if (more > kFifoDepth - irqBurst)
                more = kFifoDepth - irqBurst;
            irqMoreCount = more;
            const uint8_t cmd = CmdReadAllEvents;
            submitI2cTransfer(I2cOp::IrqSingleMoreEvents, kBus, kTouch, &cmd, 1,
                              i2cRx + static_cast<size_t>(irqBurst) * kEventSize,
                              static_cast<size_t>(more) * kEventSize);
            return;
        }
        finishIrqRead();
        return;
    }
    case I2cOp::IrqSingleMoreEvents:
        if (status) {
            IOLog("SwitchTouch: off: reading the FTM4 event FIFO failed: I2C error %d\n", status);
            startPowerDown();
            return;
        }
        irqEventCount += irqMoreCount;
        finishIrqRead();
        return;
    case I2cOp::IrqCountRead: {
#if SWITCH_TOUCH_STATS
        irqReadCount = true;
        irqCounted = mach_absolute_time();
#endif
        if (status) {
            IOLog("SwitchTouch: off: reading the FTM4 event FIFO failed: I2C error %d\n", status);
            startPowerDown();
            return;
        }
        unsigned count = static_cast<unsigned>(irqCountBuf[1] >> 1);
        if (count) {
            if (count > kFifoDepth)
                count = kFifoDepth;
            irqEventCount = count;
            const uint8_t cmd = CmdReadAllEvents;
            submitI2cTransfer(I2cOp::IrqEventsRead, kBus, kTouch, &cmd, 1, i2cRx,
                              static_cast<size_t>(count) * kEventSize);
            return;
        }
        irqEventCount = 0;
        finishIrqRead();
        return;
    }
    case I2cOp::IrqEventsRead:
        if (status) {
            IOLog("SwitchTouch: off: reading the FTM4 event FIFO failed: I2C error %d\n", status);
            startPowerDown();
            return;
        }
        finishIrqRead();
        return;
    case I2cOp::PowerDownLdoRead:
        if (!status) {
            powerDownLdo = static_cast<uint8_t>(powerDownLdo & ~static_cast<unsigned>(kLdoModeNormal));
            submitI2cWriteReg(I2cOp::PowerDownLdoWrite, kPmicBus, kPmic, kLdo6Cfg, powerDownLdo);
            return;
        }
        finishPowerDown();
        return;
    case I2cOp::PowerDownLdoWrite:
        finishPowerDown();
        return;
    }
}

void SwitchTouch::kickOccurred(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchTouch, owner);
    if (!self || __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE))
        return;

    const uint8_t disp = __atomic_exchange_n(&self->displayEvents, static_cast<uint8_t>(0), __ATOMIC_ACQ_REL);
    if (disp) {
        self->screenOff = __atomic_load_n(&self->desiredScreenOff, __ATOMIC_ACQUIRE) != 0;
        if (disp & 1u)
            self->pendingPowerDown = true;
        if (self->screenOff) {
            self->pendingBringUp = false;
        } else if (disp & 2u) {
            self->pendingBringUp = true;
        }
    }

    bool busDone = false;
    unsigned busWhich = 0;
    int busErr = 0;
    bool pathsDone = false;
    bool xferDone = false;
    int xferStatus = 0;
    bool anyBusy = false;
    bool alsDone = false;
    bool waitingAls = false;

    IOLockLock(self->stateLock);
    if (self->busInitDone) {
        busDone = true;
        busWhich = self->busInitWhich;
        busErr = self->busInitErr;
        self->busInitDone = false;
    }
    if (self->checkPathsDone) {
        pathsDone = true;
        self->checkPathsDone = false;
    }
    if (self->i2cDone) {
        xferDone = true;
        xferStatus = self->i2cStatus;
        self->i2cDone = false;
    }
    waitingAls = self->powerDownWaitAls;
    alsDone = !self->alsCallBusy && (self->alsTarget < 0 || self->alsNotified == self->alsTarget);
    IOLockUnlock(self->stateLock);

    if (busDone && !self->pendingPowerDown && !self->suspendRequested) {
        if (busWhich == kPmicBus && self->bringUpState == BringUpState::PmicBusInit) {
            if (busErr) {
                IOLog("SwitchTouch: off: MAX77620 LDO6 (touch 2.9 V, I2C5 0x3c reg 0x2f) could not be enabled: I2C "
                      "error %d\n",
                      busErr);
                self->bringUpState = BringUpState::Idle;
            } else {
                self->submitI2cReadReg(I2cOp::PowerLdoRead, kPmicBus, kPmic, kLdo6Cfg, &self->bringUpLdo, 1);
            }
        } else if (busWhich == kBus && self->bringUpState == BringUpState::BusInit) {
            if (busErr)
                panic("SwitchTouch: I2C3 init failed: %d", busErr);
            self->bringUpState = BringUpState::ReleaseReset;
            self->timer->setTimeoutMS(1);
        }
    }

    if (pathsDone && !self->pendingPowerDown && !self->suspendRequested &&
        self->bringUpState == BringUpState::CheckPaths) {
        self->submitTouchWriteReg(I2cOp::ResetWrite, RegReset, kResetValue);
    }

    if (xferDone) {
        const I2cOp completed = self->i2cOp;
        self->i2cOp = I2cOp::None;
        const bool isPowerDownOp = completed == I2cOp::PowerDownLdoRead || completed == I2cOp::PowerDownLdoWrite;
        if (isPowerDownOp || (!self->pendingPowerDown && !self->suspendRequested))
            self->handleI2cCompletion(completed, xferStatus);
    }

    if (waitingAls && alsDone && self->i2cOp == I2cOp::None) {
        IOLockLock(self->stateLock);
        self->powerDownWaitAls = false;
        IOLockUnlock(self->stateLock);
        self->continuePowerDown();
    }

    IOLockLock(self->stateLock);
    anyBusy = self->i2cInFlight || self->busInitBusy || self->checkPathsBusy;
    waitingAls = self->powerDownWaitAls;
    IOLockUnlock(self->stateLock);

    if (self->i2cOp == I2cOp::None && !anyBusy && !waitingAls) {
        if (self->pendingPowerDown) {
            self->startPowerDown();
        } else if (self->pendingBringUp) {
            self->pendingBringUp = false;
            if (!self->suspendRequested && !self->screenOff && !self->running &&
                self->bringUpState == BringUpState::Idle) {
                self->scheduleBringUp();
            }
        }
    }
}

// I2C3's never-booted paths (TegraI2C.h), once a boot, before any event read can use them: the chip ID block just read
// one packet per message, read again chained (one submission, one interrupt), then again with its read by DMA, must
// come back the same each time (bytes 1-6: the ID, firmware and config; byte 0 is the FTM4's dummy byte, which Linux
// ftm4 and hekate skip too). A failed check turns its path (and, for the chain, DMA with it) off for the boot with one
// line, and the bus keeps the path proven before r17-touch; nothing here panics.
bool SwitchTouch::checkPath(bool dma, const uint8_t *id, size_t size, char *why, size_t whySize)
{
    const uint8_t tx[3] = {CmdHwReg, static_cast<uint8_t>(RegChipId >> 8), static_cast<uint8_t>(RegChipId)};
    uint8_t again[8] = {};
    if (size > sizeof(again)) {
        snprintf(why, whySize, "chip ID block too long");
        return false;
    }
    const int err = dma ? tegra_i2c_transfer_dma(kBus, kTouch, tx, sizeof(tx), again, size, why, whySize)
                        : tegra_i2c_transfer_chained(kBus, kTouch, tx, sizeof(tx), again, size, why, whySize);
    if (err)
        return false;
    if (memcmp(again + 1, id + 1, size - 1) != 0) {
        snprintf(
            why, whySize,
            "chip ID block read back %02x%02x %02x%02x %02x%02x, one packet per message %02x%02x %02x%02x %02x%02x",
            again[1], again[2], again[3], again[4], again[5], again[6], id[1], id[2], id[3], id[4], id[5], id[6]);
        return false;
    }
    return true;
}

void SwitchTouch::checkPaths(const uint8_t *id, size_t size)
{
    if (pathsChecked)
        return;
    pathsChecked = true;
    char why[224] = "";
#if DEVELOPMENT || DEBUG
    const uint64_t began = mach_absolute_time();
#endif
    if (!checkPath(false, id, size, why, sizeof(why))) {
        IOLog("SwitchTouch: I2C3 chained reads off for this boot: %s; one packet per message, no DMA\n", why);
        return;
    }
    tegra_i2c_set_chained(kBus, true);
#if DEVELOPMENT || DEBUG
    const uint64_t chained = mach_absolute_time();
#endif
    if (!checkPath(true, id, size, why, sizeof(why))) {
        IOLog("SwitchTouch: I2C3 DMA off for this boot: %s; event reads by PIO\n", why);
        return;
    }
    tegra_i2c_set_dma(kBus, true);
#if DEVELOPMENT || DEBUG
    os_log(
        OS_LOG_DEFAULT, "SwitchTouch: I2C3 chained reads and DMA on: the chip ID block reads the same (%llu, %llu us)",
        (unsigned long long)ticksToUs(chained - began), (unsigned long long)ticksToUs(mach_absolute_time() - chained));
#endif
}

void SwitchTouch::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(SwitchTouch, owner);
    if (!self || __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE))
        return;
    if (self->bringUpState != BringUpState::Running) {
        self->stepBringUp(sender);
        return;
    }
#if DEVELOPMENT || DEBUG
    self->watchdogArmed = false;
#if SWITCH_TOUCH_STATS
    self->logStats();
#endif
    tegra_gpio_check_delivery(TEGRA_GPIO_TOUCH_INT, "SwitchTouch");
    if (self->downCount > 0) {
        self->watchdogArmed = true;
        switch_check_after_ms(sender, kWatchdogMS);
    }
#else
    (void)sender;
#endif
}

// Primary interrupt context, PX1's vector (TegraGPIO::serviceBank): when INT reached the CPU, and the CPU governor to its
// top point now, so the work loop and the frame that answers this touch already run at full clock (SwitchPower.h: any
// context, a few stores). True: IOFilterInterruptEventSource masks the level pin and wakes the work loop, as the plain
// source did.
bool SwitchTouch::filterInterrupt(OSObject *owner, IOFilterInterruptEventSource *)
{
    auto *self = static_cast<SwitchTouch *>(owner);
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&self->irqStamp, now, __ATOMIC_RELEASE);
    if (switch_display_is_on())
        switch_perf_hint(SWITCH_PERF_HINT_TOUCH);
    return true;
}

extern "C" uint64_t switch_touch_last_contact_change(void)
{
    return __atomic_load_n(&gLastContactChange, __ATOMIC_ACQUIRE);
}

// Work loop: masks PX1 while the asynchronous I2C3 FIFO read is in flight; kickOccurred() finishes processing and
// re-enables PX1 so any events that arrived meanwhile re-fire immediately.
void SwitchTouch::interruptOccurred(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchTouch, owner);
    if (!self || !self->running || __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE) || self->i2cOp != I2cOp::None)
        return;
    self->irqReadAt = __atomic_load_n(&self->irqStamp, __ATOMIC_ACQUIRE);
    self->irqBegan = mach_absolute_time();
#if SWITCH_TOUCH_STATS
    Stats &st = self->stats;
    if (!st.start) {  // a window begins with its first interrupt, before that interrupt's transfers
        st.start = self->irqBegan;
        tegra_i2c_get_counters(kBus, &st.i2c);
    }
    self->irqReadCount = false;
    self->irqCounted = self->irqBegan;
#endif
    self->irqShown = switch_display_is_on();
    self->irqEventCount = 0;
    self->irq->disable();
    const bool useSingle = self->singleRead && self->downCount <= 2;
    if (useSingle) {
        self->irqBurst = self->downCount <= 1 ? 2u : 3u;
        const uint8_t cmd = CmdReadAllEvents;
        self->submitI2cTransfer(I2cOp::IrqSingleBurst, kBus, kTouch, &cmd, 1, self->i2cRx,
                                static_cast<size_t>(self->irqBurst) * kEventSize);
    } else {
        self->submitTouchReadReg(I2cOp::IrqCountRead, RegEventCount, self->irqCountBuf, sizeof(self->irqCountBuf));
    }
}

void SwitchTouch::finishIrqRead()
{
    const uint64_t irqAt = irqReadAt;
    const uint64_t began = irqBegan;
    const bool shown = irqShown;
    const unsigned count = irqEventCount;
#if SWITCH_TOUCH_STATS
    Stats &st = stats;
    const uint64_t read = mach_absolute_time();
    postTicks = 0;
    const uint32_t reportsBefore = st.reports;
    bool contactEvents = false;
#endif
    reportStamp = irqAt && irqAt <= began ? irqAt : began;
    sawReady = false;
    for (size_t i = 0; i < count; ++i) {
#if SWITCH_TOUCH_STATS
        const uint8_t type = i2cRx[i * kEventSize] & 0x0f;
        contactEvents |= type == EvEnter || type == EvMotion || type == EvLeave;
#endif
        if (shown || i2cRx[i * kEventSize] == EvReady)
            handle(i2cRx + i * kEventSize);
        if (sawReady)
            break;
    }
    if (sawReady) {
        reportStamp = 0;
        startSenseMode();
        return;
    }
    if (shown) {
        flush();
    } else {
        releaseAll();
    }
    if (shown && contactChanged) {
        __atomic_store_n(&gLastContactChange, reportStamp, __ATOMIC_RELEASE);
        switch_perf_contact();
    }
    contactChanged = false;
    reportStamp = 0;  // reports outside an interrupt (power-down's lift) are stamped when posted
#if SWITCH_TOUCH_STATS
    const uint64_t done = mach_absolute_time();
#endif
    if (count) {
        empty = 0;
    } else if (++empty > kEmptyLimit) {
        char state[256];
        tegra_gpio_describe(TEGRA_GPIO_TOUCH_INT, state, sizeof(state));
        IOLog("SwitchTouch: off: INT (PX1) fired %u times in a row with an empty event FIFO: %s\n", empty, state);
        empty = 0;
        startPowerDown();
        return;
    }

#if SWITCH_TOUCH_STATS
    ++st.irqs;
    if (!count)
        ++st.empty;
    st.events += count;
    if (count > st.maxEvents)
        st.maxEvents = count;
    if (irqAt && irqAt <= began) {
        st.wake.add(ticksToUs(began - irqAt));
        if (st.reports != reportsBefore)
            st.total.add(ticksToUs(done - irqAt));
        // The FTM4's report period: from the last interrupt with contact events after which a contact stayed down.
        if (contactEvents && lastContactIrq && irqAt > lastContactIrq) {
            const uint64_t us = ticksToUs(irqAt - lastContactIrq);
            if (us < kIntervalLimitUs)
                st.interval.add(us);
        }
        if (contactEvents)
            lastContactIrq = anyDown() ? irqAt : 0;
    }
    if (irqReadCount)
        st.countRead.add(ticksToUs(irqCounted - began));
    if (count)
        st.eventRead.add(ticksToUs(read - (irqReadCount ? irqCounted : began)));
    if (st.reports != reportsBefore)
        st.post.add(ticksToUs(postTicks));
#endif
#if DEVELOPMENT || DEBUG
    if (running) {
#if SWITCH_TOUCH_STATS
        const bool needWatchdog = downCount > 0 || st.irqs > 0;
#else
        const bool needWatchdog = downCount > 0;
#endif
        if (needWatchdog && !watchdogArmed) {
            watchdogArmed = true;
            switch_check_after_ms(timer, kWatchdogMS);
        } else if (!needWatchdog && watchdogArmed) {
            watchdogArmed = false;
            timer->cancelTimeout();
        }
    }
#endif
    if (running && !__atomic_load_n(&stopped, __ATOMIC_ACQUIRE) && !pendingPowerDown && !screenOff)
        irq->enable();
}

#if SWITCH_TOUCH_STATS
bool SwitchTouch::anyDown() const
{
    for (const Contact &contact : contacts) {
        if (contact.down)
            return true;
    }
    return false;
}

// Work loop, from the watchdog (every 10 s): one os_log line for the window if it had an interrupt (file comment), then
// a new window. Formatted here and logged as one string (the kernel's os_log drops a message whose scalar arguments do
// not fit its 256-byte buffer; NativeLegacyDisplay noteStatsWindow).
void SwitchTouch::logStats()
{
    Stats &st = stats;
    if (!st.irqs)
        return;
    const uint64_t now = mach_absolute_time();
    const uint64_t ms = ticksToUs(now - st.start) / 1000;
    tegra_i2c_counters i2c = {};
    tegra_i2c_get_counters(kBus, &i2c);
    const uint32_t i2cIrqs = i2c.interrupts - st.i2c.interrupts;
    const uint32_t dma = i2c.dmaReads - st.i2c.dmaReads;
    char line[768];
    size_t at = 0;
    auto add = [&](const char *format, auto... values) {
        if (at < sizeof(line))
            at += static_cast<size_t>(snprintf(line + at, sizeof(line) - at, format, values...));
    };
    auto const span = [&](const char *name, const Spread &value) {
        add("%s %llu/%llu/%llu", name, static_cast<unsigned long long>(value.mean()),
            static_cast<unsigned long long>(value.quantile(990)), static_cast<unsigned long long>(value.max));
    };
    add("%llu ms: %u interrupts (%u empty), %u reports, %u events (max %u); ", static_cast<unsigned long long>(ms),
        st.irqs, st.empty, st.reports, st.events, st.maxEvents);
    if (st.interval.n) {
        const uint64_t mean = st.interval.mean();
        span("report interval", st.interval);
        add(" us mean/p99/max (min %llu, %llu.%llu Hz, %u)", static_cast<unsigned long long>(st.interval.min),
            static_cast<unsigned long long>(mean ? 1000000 / mean : 0),
            static_cast<unsigned long long>(mean ? 10000000 / mean % 10 : 0), st.interval.n);
    } else {
        add("%s", "report interval none");
    }
    span("; irq->action", st.wake);
    span(", count read", st.countRead);
    span(", event read", st.eventRead);
    span(", HID post", st.post);
    span(", irq->post", st.total);
    add(" us mean/p99/max; I2C%u %u interrupts (%u.%u per interrupt)%s, %u DMA reads%s; stamps %s", kBus, i2cIrqs,
        i2cIrqs / st.irqs, i2cIrqs * 10 / st.irqs % 10, i2c.chainOff ? " unchained" : "", dma,
        i2c.dmaOff ? " (DMA off)" : "", timed ? "irq" : "post");
    os_log(OS_LOG_DEFAULT, "SwitchTouch stats: %s", line);  // log only, never the boot console
    // The contact filter's view (file comment): what it took out of touches, and the numbers its constants answer to.
    at = 0;
    span("touch-down drift", st.settle);
    add(" px mean/p99/max (%u; first %llu ms, measured only)", st.settle.n, static_cast<unsigned long long>(kDriftMs));
    span("; taps raw travel", st.tapRaw);
    add(" px (%u, reported moving %u", st.tapRaw.n, st.tapsMoved);
    span(", reported travel", st.tapReported);
    add(" px; hysteresis %d.%d px)", switch_touch_filter::kHysteresis / switch_touch_filter::kQ,
        switch_touch_filter::kHysteresis % switch_touch_filter::kQ * 10 / switch_touch_filter::kQ);
    span("; edge swipes start", st.edgeStart);
    add(" px from the edge (%u; band %u)", st.edgeStart.n, kEdgeBand);
    span("; 4-finger arrival", st.arrival);
    add(" ms (%u)", st.arrival.n);
    span("; strength", st.strength);
    add(" (palms %u); re-touches %u", st.palms, st.retouches);
    os_log(OS_LOG_DEFAULT, "SwitchTouch geometry: %s", line);  // log only, never the boot console
    st.reset();
}
#endif

void SwitchTouch::position(const uint8_t *event, int &x, int &y)
{
    const uint16_t lx = scale(static_cast<unsigned>(event[1]) << 4U | static_cast<unsigned>(event[3]) >> 4U, kRealMaxX,
                              kSwitchTouchWidth);
    const uint16_t ly = scale(static_cast<unsigned>(event[2]) << 4U | (event[3] & 0xfU), kRealMaxY, kSwitchTouchHeight);
    // Portrait-native (SwitchHID.h): the panel's frame, as the display maps landscape pixel (x, y) to row 1279 - x, column y.
    x = SWITCH_PORTRAIT_NATIVE ? ly : lx;
    y = SWITCH_PORTRAIT_NATIVE ? static_cast<int>(kSwitchTouchWidth - 1 - lx) : ly;
}

void SwitchTouch::report(Contact &contact, int x, int y)
{
    if (x < 0) {
        x = 0;
    } else if (x >= static_cast<int>(kSwitchTouchReportWidth)) {
        x = static_cast<int>(kSwitchTouchReportWidth) - 1;
    }
    if (y < 0) {
        y = 0;
    } else if (y >= static_cast<int>(kSwitchTouchReportHeight)) {
        y = static_cast<int>(kSwitchTouchReportHeight) - 1;
    }
    contact.x = static_cast<uint16_t>(x);
    contact.y = static_cast<uint16_t>(y);
}

// Touch-down at raw (x, y): reported there; its edge flag and edge-swipe candidacy; a re-touch.
void SwitchTouch::begin(Contact &contact, int x, int y, unsigned z, uint64_t now)
{
#if SWITCH_TOUCH_STATS
    if (contact.leftAt && now > contact.leftAt && ticksToUs(now - contact.leftAt) < kRetouchMs * 1000 &&
        distance(x - contact.leftX, y - contact.leftY) < kRetouchPx)
        ++stats.retouches;
#endif
    report(contact, x, y);
    contact.filter.begin(x, y, z, ticksToUs(now));
#if SWITCH_TOUCH_STATS
    contact.startX = static_cast<int16_t>(x);
    contact.startY = static_cast<int16_t>(y);
    contact.downAt = now;
    contact.drift = contact.rawTravel = contact.reportedTravel = 0;
    contact.trace.start(z);
    contact.driftSeen = contact.moved = contact.edgeSwipeSeen = false;
    // The nearest edge (0 left, 1 right, 2 top, 3 bottom of the report frame) and how far the first point is from it.
    const int d[4] = {x, static_cast<int>(kSwitchTouchReportWidth) - 1 - x, y,
                      static_cast<int>(kSwitchTouchReportHeight) - 1 - y};
    unsigned nearest = 0;
    for (unsigned i = 1; i < 4; ++i)
        nearest = d[i] < d[nearest] ? i : nearest;
    contact.nearEdge = static_cast<uint8_t>(nearest);
    contact.edgeDistance = static_cast<uint16_t>(d[nearest]);
    contact.edgeCandidate = d[nearest] < kEdgeNear;
#endif
}

#if SWITCH_TOUCH_STATS
// The touch-down drift, once a contact (after kDriftMs, or at its lift if sooner).
void SwitchTouch::noteDrift(Contact &contact)
{
    if (contact.driftSeen)
        return;
    contact.driftSeen = true;
    stats.settle.add(contact.drift);
}
#endif

// A motion to raw (x, y) at strength z: the contact's reported position (SwitchTouchFilter.h) and its stats.
bool SwitchTouch::track(Contact &contact, int x, int y, unsigned z, uint64_t now)
{
#if SWITCH_TOUCH_STATS
    const int fromStart = distance(x - contact.startX, y - contact.startY);
    if (fromStart > contact.rawTravel)
        contact.rawTravel = static_cast<uint16_t>(fromStart);
    const uint64_t ms = now > contact.downAt ? ticksToUs(now - contact.downAt) / 1000 : 0;
    if (ms < kDriftMs) {
        if (fromStart > contact.drift)
            contact.drift = static_cast<uint16_t>(fromStart);
    } else {
        noteDrift(contact);
    }
    if (contact.edgeCandidate && !contact.edgeSwipeSeen && ms < kEdgeSwipeMs) {
        const int away[4] = {x - contact.startX, contact.startX - x, y - contact.startY, contact.startY - y};
        if (away[contact.nearEdge] >= kEdgeSwipe) {
            contact.edgeSwipeSeen = true;
            stats.edgeStart.add(contact.edgeDistance);
        }
    }
    contact.trace.add(static_cast<unsigned>(ms), x - contact.startX, y - contact.startY, z);
#endif
    if (!contact.filter.sample(x, y, z, ticksToUs(now)))
        return false;
    const uint16_t wasX = contact.x;
    const uint16_t wasY = contact.y;
    report(contact, contact.filter.x.pixel(), contact.filter.y.pixel());
    if (contact.x == wasX && contact.y == wasY)
        return false;
#if SWITCH_TOUCH_STATS
    contact.moved = true;
    const int reported = distance(contact.x - contact.startX, contact.y - contact.startY);
    if (reported > contact.reportedTravel)
        contact.reportedTravel = static_cast<uint16_t>(reported);
#endif
    return true;
}

#if SWITCH_TOUCH_STATS
// A contact lifted (or rejected): its drift, tap and re-touch stats.
void SwitchTouch::ended(Contact &contact, uint64_t now)
{
    noteDrift(contact);
    const uint64_t ms = contact.downAt && now >= contact.downAt ? ticksToUs(now - contact.downAt) / 1000 : UINT64_MAX;
    if (ms < kTapMs && contact.rawTravel < kTapTravel) {
        stats.tapRaw.add(contact.rawTravel);
        stats.tapReported.add(contact.reportedTravel);
        if (contact.moved)
            ++stats.tapsMoved;
    }
    if (ms < kTraceMs) {
        contact.trace.log(static_cast<unsigned>(&contact - contacts), contact.startX, contact.startY,
                          static_cast<unsigned>(ms), contact.x - contact.startX, contact.y - contact.startY);
    }
    contact.leftAt = now;
    contact.leftX = static_cast<int16_t>(contact.x);
    contact.leftY = static_cast<int16_t>(contact.y);
}
#endif

// A reported move is a contact change once the point is the filter's still radius (0.8 mm, what holds a landing still)
// from where it last stamped, after a landing and after a drag alike: a resting finger's jitter, and the drag centre
// catching up with it after a drag, are no change.
void SwitchTouch::noteMove(Contact &contact)
{
    const int32_t dx = (contact.x - contact.stampX) * switch_touch_filter::kQ;
    const int32_t dy = (contact.y - contact.stampY) * switch_touch_filter::kQ;
    if (dx * dx + dy * dy < switch_touch_filter::kStillRadius * switch_touch_filter::kStillRadius)
        return;
    contact.stampX = contact.x;
    contact.stampY = contact.y;
    contactChanged = true;
}

// One FIFO event. A contact that goes down and up within one batch gets each transition in its own report.
void SwitchTouch::handle(const uint8_t *event)
{
    if (event[0] == EvReady) {  // the controller reset itself (ESD): its sensing and interrupt are off again
        sawReady = true;
        releaseAll();
        running = false;
        irq->disable();
#if DEVELOPMENT || DEBUG
        watchdogArmed = false;
#endif
        bringUpAttempt = 0;
        return;
    }
    const uint8_t type = event[0] & 0x0f;
    const uint8_t id = event[0] >> 4;
    if (id >= kSlots || (type != EvEnter && type != EvMotion && type != EvLeave))
        return;
    Contact &contact = contacts[id];
    const uint32_t bit = 1u << id;
    const uint64_t now = reportStamp ? reportStamp : mach_absolute_time();
    if (type == EvLeave) {  // its coordinates are noise (hekate skips them too)
        contact.palm = false;
        if (!contact.down)
            return;
        if ((changed & bit) != 0 || moved)
            flush(true, (changed & bit) != 0 ? 0 : pendingMoveStamp);
        contact.down = false;
        --downCount;
        changed |= bit;
        contactChanged = true;
#if SWITCH_TOUCH_STATS
        ended(contact, now);
#endif
        dirty = true;
        return;
    }
    const unsigned z = strength(event);
    if (z >= kPalmStrength) {  // a palm: lifted once if it was a contact, ignored until it leaves
#if SWITCH_TOUCH_STATS
        if (!contact.palm)
            ++stats.palms;
#endif
        contact.palm = true;
        if (!contact.down)
            return;
        if ((changed & bit) != 0 || moved)
            flush(true, (changed & bit) != 0 ? 0 : pendingMoveStamp);
        contact.down = false;
        --downCount;
        changed |= bit;
        contactChanged = true;
#if SWITCH_TOUCH_STATS
        ended(contact, now);
#endif
        dirty = true;
        return;
    }
    if (contact.palm)
        return;
    int x = 0;
    int y = 0;
    position(event, x, y);
    if (!contact.down) {
        if (type == EvMotion)
            return;  // as Linux: motion of a contact that has left is stale
        if (changed & bit)
            flush(true);
        begin(contact, x, y, z, now);
        if (downCount == 0)
            switch_display_note_touch();
#if SWITCH_TOUCH_STATS
        stats.strength.add(z);
#endif
        contact.down = true;
        ++downCount;
        changed |= bit;
        contactChanged = true;
        contact.stampX = contact.x;
        contact.stampY = contact.y;
        const bool atEdge = contact.x < kEdgeBand || contact.x >= kSwitchTouchReportWidth - kEdgeBand ||
                            contact.y < kEdgeBand || contact.y >= kSwitchTouchReportHeight - kEdgeBand;
        edge = atEdge ? edge | bit : edge & ~bit;
#if SWITCH_TOUCH_STATS
        // The fourth contact down: how long after the earliest of the four it came.
        unsigned down = 0;
        uint64_t earliest = now;
        for (const Contact &c : contacts) {
            if (!c.down)
                continue;
            ++down;
            if (c.downAt < earliest)
                earliest = c.downAt;
        }
        if (down == 4)
            stats.arrival.add(ticksToUs(now - earliest) / 1000);
#endif
        dirty = true;
        return;
    }
    if (track(contact, x, y, z, now)) {
        moved = true;
        pendingMoveStamp = now;
        noteMove(contact);
    }
    dirty = true;
}

void SwitchTouch::flush(bool force, uint64_t overrideStamp, bool live)
{
    if (!dirty)
        return;
#if SWITCH_TOUCH_STATS
    const uint64_t began = mach_absolute_time();
    uint64_t stamp = overrideStamp ? overrideStamp : (reportStamp ? reportStamp : began);
#else
    uint64_t stamp = overrideStamp ? overrideStamp : (reportStamp ? reportStamp : mach_absolute_time());
#endif
    const bool immediate = force || changed != 0 || moved || lastReportMoved || lastPostedStamp == 0;
    if (!immediate && stamp > lastPostedStamp && ticksToUs(stamp - lastPostedStamp) < kStationaryReportIntervalUs)
        return;
    if (stamp <= lastStamp)
        stamp = lastStamp + 1;
    lastStamp = stamp;
    SwitchTouchReport report = {};
    report.id = 1;
    uint8_t activeCount = 0;
    for (unsigned i = 0; i < kSlots; ++i) {
        const bool down = contacts[i].down;
        const bool active = down || ((changed & (1u << i)) != 0);
        report.slot[i].flags = static_cast<uint8_t>((active ? kSwitchTouchValid : 0U) |
                                                    (down ? (kSwitchTouchTip | kSwitchTouchInRange) : 0U));
        report.slot[i].contact = static_cast<uint8_t>(i);
        report.slot[i].x = contacts[i].x;
        report.slot[i].y = contacts[i].y;
        if (active)
            ++activeCount;
    }
    const uint64_t stampUs = ticksToUs(stamp);
    report.contactCount = activeCount;
    report.scanTime = static_cast<uint16_t>(stampUs / 100);
    switch_hid_set_edge_contacts(hid, edge);
    if (timed) {
        switch_hid_post_at(hid, &report, sizeof(report), stamp);
    } else {
        switch_hid_post(hid, &report, sizeof(report));
    }
    if (live && activeCount)
        switch_joycon_note_touch_ms(stampUs / 1000);
#if SWITCH_TOUCH_STATS
    postTicks += mach_absolute_time() - began;
    ++stats.reports;
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_FRAME) && SWITCH_STATS_FRAME
    if (reportStamp && switch_display_is_on()) {
        switch_touch_note_report(stamp);  // an interrupt's, on a lit screen
        bool down = false;
        unsigned changes = 0;
        for (unsigned i = 0; i < kSlots; ++i) {
            down |= contacts[i].down;
            if (changed & 1u << i)
                changes |= contacts[i].down ? kFramesBegan : kFramesEnded;
        }
        switch_frames_touch(stamp, down, changes);
    }
#endif
    lastPostedStamp = stamp;
    lastReportMoved = moved;
    changed = 0;
    moved = false;
    pendingMoveStamp = 0;
    dirty = false;
}

void SwitchTouch::releaseAll()
{
    for (unsigned i = 0; i < kSlots; ++i) {
        contacts[i].palm = false;
        if (contacts[i].down) {
            contacts[i].down = false;
            changed |= 1u << i;
            dirty = true;
        }
    }
    downCount = 0;
    moved = false;
    pendingMoveStamp = 0;
    flush(true, 0, false);
    lastPostedStamp = 0;
    lastReportMoved = false;
}

// Work loop: the panel powered off as hekate's touch_power_off (reset low, LDO6 off) with every contact lifted, the
// watchdog stopped. It comes back up from scratch by the same timer path as at start (touch_power_on, touch_init).
void SwitchTouch::startPowerDown()
{
    timer->cancelTimeout();
    bringUpState = BringUpState::Idle;
    pendingPowerDown = false;
#if DEVELOPMENT || DEBUG
    watchdogArmed = false;
#endif
    if (!running && !powered) {
        IOLockLock(stateLock);
        powerDownDone = true;
        IOLockWakeup(stateLock, &i2cInFlight, false);
        IOLockUnlock(stateLock);
        return;
    }
    if (running) {
        irq->disable();
        releaseAll();
        running = false;
    }
#if SWITCH_TOUCH_STATS
    lastContactIrq = 0;
#endif
    if (alsSupplied) {
        alsSupplied = false;
        bool waitAls = false;
        if (stateLock && alsCall) {
            IOLockLock(stateLock);
            if (alsNotified <= 0 && !alsCallBusy) {
                alsTarget = alsNotified;
                powerDownWaitAls = false;
            } else {
                alsTarget = 0;
                powerDownWaitAls = true;
                waitAls = true;
            }
            IOLockUnlock(stateLock);
        }
        if (waitAls) {
            (void)thread_call_enter(alsCall);  // first: the sensor powers down off-loop while it still has LDO6
            return;
        }
    }
    continuePowerDown();
}

void SwitchTouch::continuePowerDown()
{
    tegra_gpio_output(TEGRA_GPIO_TOUCH_RESET, 0);
    if (powered) {
        submitI2cReadReg(I2cOp::PowerDownLdoRead, kPmicBus, kPmic, kLdo6Cfg, &powerDownLdo, 1);
        return;
    }
    finishPowerDown();
}

void SwitchTouch::finishPowerDown()
{
    powered = false;
    IOLockLock(stateLock);
    powerDownDone = true;
    IOLockWakeup(stateLock, &i2cInFlight, false);
    IOLockUnlock(stateLock);
    if (pendingBringUp && !__atomic_load_n(&stopped, __ATOMIC_ACQUIRE) && !suspendRequested && !screenOff) {
        pendingBringUp = false;
        scheduleBringUp();
    }
}

// System sleep (SwitchSuspend's sleep and wake actions, thread context, I2C up). After SC7 the panel stays down while
// the screen is dark (a wake that did not light it, e.g. the RTC alarm); the next display power-on brings it up.
void SwitchTouch::suspend()
{
    if (!loop || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;
    IOLockLock(stateLock);
    powerDownDone = false;
    IOLockUnlock(stateLock);
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchTouch *>(owner);
            self->suspendRequested = true;
            __atomic_store_n(&gLastContactChange, 0, __ATOMIC_RELEASE);
            self->timer->cancelTimeout();
            IOLockLock(self->stateLock);
            const bool busy = self->i2cInFlight || self->busInitBusy || self->checkPathsBusy;
            IOLockUnlock(self->stateLock);
            if (!busy && self->i2cOp == I2cOp::None) {
                self->startPowerDown();
            } else {
                self->pendingPowerDown = true;
            }
            return kIOReturnSuccess;
        },
        this);
    uint64_t deadline = 0;
    clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
    IOLockLock(stateLock);
    while (!powerDownDone || i2cInFlight || busInitBusy || checkPathsBusy || alsCallBusy ||
           (alsTarget >= 0 && alsNotified != alsTarget)) {
        if (IOLockSleepDeadline(stateLock, &i2cInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
    IOLockUnlock(stateLock);
}

void SwitchTouch::resume()
{
    if (!loop || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchTouch *>(owner);
            self->suspendRequested = false;
            if (!self->screenOff && !self->running && self->bringUpState == BringUpState::Idle &&
                self->i2cOp == I2cOp::None) {
                self->scheduleBringUp();
            }
            return kIOReturnSuccess;
        },
        this);
}

// Display power (SwitchBacklight's work loop): asynchronous kick so SwitchBacklight -> SwitchTouch -> SwitchALS never
// chains synchronously across work loops.
void SwitchTouch::displayPower(bool on)
{
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE) || !kick)
        return;
    __atomic_store_n(&desiredScreenOff, static_cast<uint8_t>(on ? 0 : 1), __ATOMIC_RELEASE);
    __atomic_fetch_or(&displayEvents, static_cast<uint8_t>(on ? 2u : 1u), __ATOMIC_ACQ_REL);
    kick->interruptOccurred(nullptr, nullptr, 0);
}

namespace {
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_FRAME) && SWITCH_STATS_FRAME
// The display's touch->scan stat (NativeLegacyDisplay notePresent, r17-touch): the interrupt time of the oldest report
// posted that no swap has followed since. Set by the touch work loop only while 0, taken by the display's gate.
volatile uint64_t gUnansweredReport;
#endif
}  // namespace

// A report older than the display's idle gap (kGapUs, 250 ms) when the next swap comes was a touch the screen had no
// reason to answer (nothing on it moves): taken and dropped, so it does not stand for a frame's input age.
extern "C" uint64_t switch_touch_take_report(uint64_t before)
{
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_FRAME) && SWITCH_STATS_FRAME
    uint64_t stamp = __atomic_load_n(&gUnansweredReport, __ATOMIC_ACQUIRE);
    if (!stamp || stamp >= before)
        return 0;
    if (!__atomic_compare_exchange_n(&gUnansweredReport, &stamp, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
    return before - stamp < switch_abs_from_ms(250) ? stamp : 0;
#else
    (void)before;
    return 0;
#endif
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_FRAME) && SWITCH_STATS_FRAME
static void switch_touch_note_report(uint64_t stamp)
{
    uint64_t none = 0;
    __atomic_compare_exchange_n(&gUnansweredReport, &none, stamp, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}
#endif

extern "C" void switch_touch_suspend(void)
{
    if (SwitchTouch *driver = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE))
        driver->suspend();
}

extern "C" void switch_touch_resume(void)
{
    if (SwitchTouch *driver = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE))
        driver->resume();
}

extern "C" void switch_touch_display_power(bool on)
{
    if (SwitchTouch *driver = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE))
        driver->displayPower(on);
}

extern "C" int switch_touch_start(void)
{
    if (__atomic_load_n(&gTouch, __ATOMIC_ACQUIRE))
        return 0;
    IOService *resources = IOService::getResourceService();
    SwitchTouch *candidate = OSTypeAlloc(SwitchTouch);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources) ||
        !candidate->start(resources)) {
        panic("SwitchTouch: attach or start failed");
    }
    __atomic_store_n(&gTouch, candidate, __ATOMIC_RELEASE);  // the attachment keeps it
    candidate->release();
    return 0;
}
