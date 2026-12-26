// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Switch OLED's ambient light sensor (ROHM BH1730FVC on I2C2 0x29) as iPadOS CoreBrightness's ALS.
//
// All I2C2 transfers run asynchronously through TegraI2C's per-bus submission queue; first-time I2C2 init and
// give-up diagnostics (I2C5 PMIC supply readout + debug I2C2 bus scan) run off this work loop on thread calls; and
// cross-driver state updates (SwitchBacklight, SwitchTouch, SwitchSuspend) publish an atomic condition bitmask and
// kick the work loop without blocking the caller.
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
#include <os/log.h>
#endif
#include <pexpert/pexpert.h>
#include "../TegraGPIO/TegraGPIO.h"
#include "../TegraI2C/TegraI2C.h"
#include "../SwitchTouch/SwitchHID.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "SwitchALSMath.h"
#include "SwitchBrightness.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"
#include "../../kits/SwitchLock/SwitchRetainedService.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
#include "TegraPanel.h"
#endif

namespace {
using namespace switch_als;
constexpr unsigned kBus = 2;
constexpr uint8_t kSensor = 0x29;

enum : uint8_t {
    RegControl = 0x00,
    RegTiming = 0x01,
    RegGain = 0x07,
    RegId = 0x12,
    RegData0 = 0x14
};

constexpr uint8_t kCommand = 0x80, kSoftwareReset = 0xe4;
constexpr uint8_t kPowerOn = 1u << 0, kAdcEnable = 1u << 1;

constexpr uint32_t kCondLit = 1u << 0;
constexpr uint32_t kCondSuspended = 1u << 1;
constexpr uint32_t kCondSupply = 1u << 2;

constexpr unsigned kSupplyDeadlineMS = 20000;
constexpr uint32_t kDrainTimeoutMS = 500;
constexpr unsigned kErrorLimit = 20;
constexpr unsigned kUnclaimedLimit = 300;
constexpr uint64_t kOnDemandRefreshMS = 4000;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
constexpr unsigned kStatsSamples = 43;
#endif

constexpr unsigned kSetTimeStamp = 17, kSetType = 19, kSetIntegerValue = 24;
constexpr uint32_t kAmbientLightType = 12, kFieldLevel = 0xc0000, kFieldChannel0 = 0xc0001, kFieldChannel1 = 0xc0002;

template <typename R, typename... A> R vcall(OSObject *object, unsigned slot, A... args)
{
    return reinterpret_cast<R (*)(OSObject *, A...)>((*reinterpret_cast<uintptr_t *const *>(object))[slot])(object,
                                                                                                            args...);
}

uint64_t msSince(uint64_t then)
{
    const uint64_t now = mach_absolute_time();
    return now > then ? switch_abs_to_ms(now - then) : 0;
}

struct DiagWait {
    IOLock *lock;
    bool done;
    int status;
};

void diagI2cComplete(void *ctx, int status)
{
    auto *wait = static_cast<DiagWait *>(ctx);
    IOLockLock(wait->lock);
    wait->status = status;
    wait->done = true;
    IOLockWakeup(wait->lock, wait, false);
    IOLockUnlock(wait->lock);
}

int diagSubmitI2c(unsigned bus, uint8_t addr, const void *tx, size_t txLen, void *rx, size_t rxLen, IOLock *lock)
{
    struct tegra_i2c_request req = {};
    DiagWait wait = {lock, false, TEGRA_I2C_EIO};
    req.addr = addr;
    req.tx = tx;
    req.txlen = txLen;
    req.rx = rx;
    req.rxlen = rxLen;
    req.complete = &diagI2cComplete;
    req.ctx = &wait;
    const int err = tegra_i2c_submit_async(bus, &req);
    if (err != TEGRA_I2C_OK)
        return err;
    IOLockLock(lock);
    while (!wait.done)
        IOLockSleep(lock, &wait, THREAD_UNINT);
    const int status = wait.status;
    IOLockUnlock(lock);
    return status;
}

int diagReadReg(unsigned bus, uint8_t addr, uint8_t reg, void *rx, size_t len, IOLock *lock)
{
    return diagSubmitI2c(bus, addr, &reg, 1, rx, len, lock);
}

void describeSupplies(char *buffer, size_t size, IOLock *lock)
{
    constexpr unsigned kPmicBus = 5;
    constexpr uint8_t kPmic = 0x3c;
    constexpr uint8_t kLdo6Cfg = 0x2f;
    constexpr uint8_t kGpio3 = 0x39;
    constexpr uint8_t kAmeGpio = 0x40;
    constexpr uint8_t kFpsLdo6 = 0x4c;
    constexpr uint8_t kFpsGpio3 = 0x56;
    uint8_t ldo[2] = {};
    uint8_t gpio3 = 0, ame = 0, fps = 0, fpsGpio3 = 0;
    int err = diagReadReg(kPmicBus, kPmic, kLdo6Cfg, ldo, sizeof(ldo), lock);
    if (!err)
        err = diagReadReg(kPmicBus, kPmic, kGpio3, &gpio3, 1, lock);
    if (!err)
        err = diagReadReg(kPmicBus, kPmic, kAmeGpio, &ame, 1, lock);
    if (!err)
        err = diagReadReg(kPmicBus, kPmic, kFpsLdo6, &fps, 1, lock);
    if (!err)
        err = diagReadReg(kPmicBus, kPmic, kFpsGpio3, &fpsGpio3, 1, lock);
    snprintf(buffer, size,
             "LDO6_CFG %#x (mode %u, %u mV) LDO6_CFG2 %#x (POK %u) FPS_LDO6 %#x, GPIO3 %#x AME %#x FPS_GPIO3 %#x (PMIC "
             "read %d)",
             ldo[0], ldo[0] >> 6, 800 + 50 * (ldo[0] & 0x3f), ldo[1], (static_cast<unsigned>(ldo[1]) >> 3) & 1u, fps,
             gpio3, ame, fpsGpio3, err);
}

#if DEVELOPMENT || DEBUG
void describeBus(char *buffer, size_t size, IOLock *lock, const bool *stopping, const uint32_t *quiesceCount)
{
    unsigned sclConfig = 0;
    unsigned sdaConfig = 0;
    const int scl = tegra_gpio_sample(TEGRA_GPIO(J, 2), &sclConfig);
    const int sda = tegra_gpio_sample(TEGRA_GPIO(J, 3), &sdaConfig);
    const int controls[4] = {tegra_gpio_read(TEGRA_GPIO(J, 1)), tegra_gpio_read(TEGRA_GPIO(J, 0)),
                             tegra_gpio_read(TEGRA_GPIO(F, 0)), tegra_gpio_read(TEGRA_GPIO(F, 1))};
    uint32_t pmc[4] = {};
    const uint32_t offsets[4] = {0x44, 0xe4, 0x1bc, 0x1c4};
    for (unsigned i = 0; i < 4; ++i)
        pmc[i] = switch_pmc_read(offsets[i]);
    char acks[64] = "";
    size_t used = 0;
    unsigned found = 0;
    for (uint8_t addr = 0x08; addr <= 0x77; ++addr) {
        if (__atomic_load_n(stopping, __ATOMIC_ACQUIRE) || __atomic_load_n(quiesceCount, __ATOMIC_ACQUIRE) != 0u)
            break;
        uint8_t byte = 0;
        if (diagSubmitI2c(kBus, addr, nullptr, 0, &byte, 1, lock) != TEGRA_I2C_OK)
            continue;
        if (found++ < 10)
            used += static_cast<size_t>(snprintf(acks + used, sizeof(acks) - used, " 0x%02x", addr));
    }
    snprintf(buffer, size,
             "I2C2 as GPIO inputs SCL %d SDA %d (PJ2/PJ3 cnf|oe<<1|out<<2|in<<3 %#x %#x), SFIO GPIO_IN of the working "
             "I2C1 %d %d and I2C3 %d %d; PMC NO_IOPOWER %#x PWR_DET_VAL %#x IO_DPD_STATUS %#x IO_DPD2_STATUS %#x; "
             "%u addresses ACK on I2C2 0x08-0x77%s",
             scl, sda, sclConfig, sdaConfig, controls[0], controls[1], controls[2], controls[3], pmc[0], pmc[1], pmc[2],
             pmc[3], found, acks);
}
#endif
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchALS : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchALS) IOWorkLoop *loop = nullptr;

    enum class State : uint8_t {
        Off,
        Configuring,
        Running,
        Broken,
    };

    enum class IoOp : uint8_t {
        None,
        InitBus,
        ReadId,
        SoftReset,
        WriteGain,
        WriteTiming,
        WriteControlOn,
        ReadData,
        WriteNextGain,
        WritePowerDown,
    };

    IOTimerEventSource *clock = nullptr;
    IOTimerEventSource *supplyCheck = nullptr;
    IOInterruptEventSource *kick = nullptr;
    IOService *hid = nullptr;
    IOLock *callbackLock = nullptr;
    thread_call_t initCall = nullptr;
    thread_call_t diagCall = nullptr;

    struct CachedSample {
        uint32_t seq = 0;
        uint64_t timestamp = 0;
        uint32_t level = 0;
        uint32_t visible = 0;
        uint32_t ir = 0;
    };

    // Written by callers off-workloop, consumed on this work loop.
    uint32_t desiredConditions = kCondLit;
    uint32_t requestedSampleUS = 0;
    uint32_t quiesceCount = 0;
    bool intervalDirty = false;
    bool oneShotRequested = false;
    bool stopping = false;

    // Async I2C2 / init handoff.
    struct tegra_i2c_request i2cReq = {};
    uint8_t i2cBuf[4] = {};
    uint8_t txVal = 0;
    uint8_t partId = 0;
    uint8_t pendingNextGain = 0;
    IoOp ioOp = IoOp::None;
    uint32_t ioDoneSeq = 0;
    bool ioInFlight = false;
    bool ioCompleted = false;
    int ioStatus = TEGRA_I2C_OK;
    bool busInitialized = false;
    bool powerDownPending = false;
    bool samplePending = false;
    bool pendingOneShotFinish = false;
    bool inKick = false;
    bool kickAgain = false;

    // Diagnostics handoff (off-workloop via diagCall).
    int diagErr = 0;
    unsigned diagErrors = 0;
    uint64_t diagSupplyMs = 0;
    bool diagIdentified = false;
    bool diagScheduled = false;

    // Published on the work loop, read lock-free by copyEvent (client thread).
    CachedSample cached = {};
    bool copyReady = false;
    bool streaming = false;

    // Work loop state.
    State state = State::Off;
    unsigned gain = 2;  // 64x, as bh1730_init_config and hekate
    unsigned errors = 0, unclaimed = 0, skip = 0;
    bool lit = true, suspended = false, supply = false, identified = false;
    bool supplied = false;
    uint64_t supplyAt = 0;
    uint32_t sampleUS = 0;
    uint32_t pollUS = 0;
    unsigned steadyCount = 0;
    bool oneShot = false;
    unsigned oneShotSteps = 0;
    bool hasDispatched = false;
    uint32_t lastLevel = 0;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
    unsigned samples = 0, luxMin = ~0u, luxMax = 0;
    unsigned loggedLux = 0, loggedGain = ~0u;
    int loggedPanel = -1;
#endif

    static void ticked(OSObject *owner, IOTimerEventSource *sender);
    static void kickFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void reportIntervalSet(void *context, const uint8_t *report, size_t length);
    static OSObject *copyEvent(void *context);
    static OSObject *makeEvent(uint32_t level, uint32_t visible, uint32_t ir, uint64_t timestamp,
                               const char **why = nullptr);
    static void supplyLate(OSObject *owner, IOTimerEventSource *sender);
    static void i2cComplete(void *ctx, int status);
    static void initWorker(thread_call_param_t arg, thread_call_param_t);
    static void diagWorker(thread_call_param_t arg, thread_call_param_t);

    void kickWorkLoop();
    void drainKick();
    void processKick();
    bool quiescing() const;
    void quiesceCondition(uint32_t bit, bool value);
    void armClock(IOTimerEventSource *sender, uint32_t intervalUS);
    void rearmClock();

    uint32_t effectiveSampleUS() const
    {
        return sampleUS ? sampleUS : kSampleUS;
    }

    void resetBackoff()
    {
        steadyCount = 0;
        pollUS = effectiveSampleUS();
    }

    void update();
    void giveUp();
    void startBusInit();
    void startRegRead(IoOp op, uint8_t reg, size_t len);
    void startRegWrite(IoOp op, uint8_t cmdByte, const uint8_t *val, size_t len);
    void startConfigure();
    void startPowerDown();
    void handleIoComplete(IoOp op, int status);
    void handleConfigureStep(IoOp op, int status);
    void handleSampleData(int status);
    void handleNextGain(int status);
    void failed(int err);
    void recordSample(uint32_t level, uint32_t visible, uint32_t ir, uint64_t timestamp);
    bool readCachedSample(uint32_t &level, uint32_t &visible, uint32_t &ir, uint64_t &timestamp) const;
    void dispatch(uint32_t level, uint32_t visible, uint32_t ir, uint64_t timestamp);
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
    void noteStats(uint32_t level, uint32_t visible, uint32_t ir);
#endif
    void setCondition(uint32_t bit, bool value);
    void teardownHidAndSources();

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    void setLit(bool on)
    {
        setCondition(kCondLit, on);
    }

    void setSuspended(bool on)
    {
        if (on)
            quiesceCondition(kCondSuspended, true);
        else
            setCondition(kCondSuspended, false);
    }

    void setSupply(bool on)
    {
        if (on)
            setCondition(kCondSupply, true);
        else
            quiesceCondition(kCondSupply, false);
    }

    bool published() const
    {
        return __atomic_load_n(&hid, __ATOMIC_ACQUIRE) != nullptr;
    }
};

OSDefineMetaClassAndStructors(SwitchALS, IOService)

    namespace
{
    SwitchALS *gALS = nullptr;
    IOSimpleLock *gAlsLock = nullptr;
    IOLock *gAlsStartLock = nullptr;
    bool gSupply = false;

    IOSimpleLock *ensureAlsLock()
    {
        return switch_lazy_simple_lock(gAlsLock);
    }

    IOLock *ensureAlsStartLock()
    {
        return switch_lazy_lock(gAlsStartLock);
    }

    SwitchALS *retainALS()
    {
        return switch_retained_service_retain<SwitchALS, __ATOMIC_SEQ_CST>(gAlsLock, gALS);
    }

    void clearALS(SwitchALS * self)
    {
        switch_retained_service_clear<SwitchALS, __ATOMIC_SEQ_CST>(gAlsLock, gALS, self);
    }
}  // namespace

void SwitchALS::kickWorkLoop()
{
    if (!callbackLock)
        return;
    IOLockLock(callbackLock);
    if (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) && kick)
        kick->interruptOccurred(nullptr, nullptr, 0);
    IOLockUnlock(callbackLock);
}

void SwitchALS::armClock(IOTimerEventSource *sender, uint32_t intervalUS)
{
    const uint32_t leeway = leewayUS(intervalUS);
    uint64_t intervalAbs = 0;
    uint64_t leewayAbs = 0;
    clock_interval_to_absolutetime_interval(intervalUS, kMicrosecondScale, &intervalAbs);
    clock_interval_to_absolutetime_interval(leeway, kMicrosecondScale, &leewayAbs);
    sender->setTimeout(kIOTimeOptionsWithLeeway, intervalAbs, leewayAbs);
}

void SwitchALS::rearmClock()
{
    if ((state == State::Configuring || state == State::Running) && clock) {
        const uint32_t interval = sampleUS && pollUS ? pollUS : effectiveSampleUS();
        armClock(clock, interval);
    }
}

bool SwitchALS::quiescing() const
{
    return __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&quiesceCount, __ATOMIC_ACQUIRE) != 0u;
}

void SwitchALS::i2cComplete(void *ctx, int status)
{
    auto *self = static_cast<SwitchALS *>(ctx);
    if (self->callbackLock) {
        IOLockLock(self->callbackLock);
        __atomic_store_n(&self->ioStatus, status, __ATOMIC_RELEASE);
        __atomic_store_n(&self->ioCompleted, true, __ATOMIC_RELEASE);
        __atomic_fetch_add(&self->ioDoneSeq, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(self->callbackLock, &self->ioDoneSeq, false);
        if (!__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) && self->kick)
            self->kick->interruptOccurred(nullptr, nullptr, 0);
        IOLockUnlock(self->callbackLock);
    }
    self->release();
}

void SwitchALS::initWorker(thread_call_param_t arg, thread_call_param_t)
{
    auto *self = static_cast<SwitchALS *>(arg);
    const int err = self->quiescing() ? TEGRA_I2C_ENOTREADY : tegra_i2c_init(kBus);
    i2cComplete(self, err);
}

void SwitchALS::diagWorker(thread_call_param_t arg, thread_call_param_t)
{
    auto *self = static_cast<SwitchALS *>(arg);
    IOLock *waitLock = IOLockAlloc();
    if (waitLock && !self->quiescing()) {
        char line[400] = "";
        describeSupplies(line, sizeof(line), waitLock);
        IOLog("SwitchALS: off: BH1730 on I2C2 0x29 %s: I2C error %d (%s) %u times in a row, LDO6 on for %llu ms; %s\n",
              self->diagIdentified ? "stopped answering" : "never answered", self->diagErr,
              self->diagErr == TEGRA_I2C_ENACK ? "no ACK" : "bus fault", self->diagErrors, self->diagSupplyMs, line);
#if DEVELOPMENT || DEBUG
        if (!self->quiescing()) {
            tegra_i2c_describe(kBus, line, sizeof(line));
            IOLog("SwitchALS: %s\n", line);
            if (!self->diagIdentified && !self->quiescing()) {
                describeBus(line, sizeof(line), waitLock, &self->stopping, &self->quiesceCount);
                IOLog("SwitchALS: probe: %s\n", line);
            }
        }
#endif
    }
    if (waitLock)
        IOLockFree(waitLock);
    self->release();
}

void SwitchALS::startBusInit()
{
    ioOp = IoOp::InitBus;
    ioInFlight = true;
    retain();
    if (thread_call_enter(initCall))
        release();
}

void SwitchALS::startRegRead(IoOp op, uint8_t reg, size_t len)
{
    ioOp = op;
    ioInFlight = true;
    retain();
    const int err = tegra_i2c_read_async(kBus, &i2cReq, kSensor, kCommand | reg, i2cBuf, len, &i2cComplete, this);
    if (err != TEGRA_I2C_OK) {
        ioInFlight = false;
        ioOp = IoOp::None;
        release();
        handleIoComplete(op, err);
    }
}

void SwitchALS::startRegWrite(IoOp op, uint8_t cmdByte, const uint8_t *val, size_t len)
{
    ioOp = op;
    ioInFlight = true;
    retain();
    const int err = tegra_i2c_write_async(kBus, &i2cReq, kSensor, cmdByte, val, len, &i2cComplete, this);
    if (err != TEGRA_I2C_OK) {
        ioInFlight = false;
        ioOp = IoOp::None;
        release();
        handleIoComplete(op, err);
    }
}

void SwitchALS::startPowerDown()
{
    powerDownPending = false;
    txVal = 0;
    startRegWrite(IoOp::WritePowerDown, kCommand | RegControl, &txVal, 1);
}

void SwitchALS::startConfigure()
{
    if (ioInFlight)
        return;
    if (!busInitialized) {
        startBusInit();
        return;
    }
    if (!identified) {
        startRegRead(IoOp::ReadId, RegId, 1);
        return;
    }
    txVal = static_cast<uint8_t>(gain);
    startRegWrite(IoOp::WriteGain, kCommand | RegGain, &txVal, 1);
}

void SwitchALS::update()
{
    if (state == State::Broken) {
        oneShot = false;
        __atomic_store_n(&oneShotRequested, false, __ATOMIC_RELEASE);
        __atomic_store_n(&copyReady, false, __ATOMIC_RELEASE);
        __atomic_store_n(&streaming, false, __ATOMIC_RELEASE);
        clock->cancelTimeout();
        return;
    }
    const bool hardwareReady = lit && !suspended && supply;
    __atomic_store_n(&copyReady, hardwareReady, __ATOMIC_RELEASE);
    __atomic_store_n(&streaming, sampleUS > 0, __ATOMIC_RELEASE);
    if (sampleUS > 0) {
        oneShot = false;
        __atomic_store_n(&oneShotRequested, false, __ATOMIC_RELEASE);
    }
    const bool want = hardwareReady && (sampleUS > 0 || oneShot);
    if (!want) {
        const bool wasRunning = state == State::Running;
        state = State::Off;
        oneShot = false;
        samplePending = false;
        __atomic_store_n(&oneShotRequested, false, __ATOMIC_RELEASE);
        hasDispatched = false;
        resetBackoff();
        clock->cancelTimeout();
        if (wasRunning) {
            if (ioInFlight)
                powerDownPending = true;
            else
                startPowerDown();
        }
        return;
    }
    if (state != State::Off)
        return;
    errors = 0;
    hasDispatched = false;
    resetBackoff();
    powerDownPending = false;
    state = State::Configuring;
    clock->setTimeoutUS(kFirstSampleUS);
    startConfigure();
}

void SwitchALS::giveUp()
{
    const bool wasRunning = state == State::Running;
    state = State::Broken;
    oneShot = false;
    samplePending = false;
    __atomic_store_n(&oneShotRequested, false, __ATOMIC_RELEASE);
    __atomic_store_n(&copyReady, false, __ATOMIC_RELEASE);
    __atomic_store_n(&streaming, false, __ATOMIC_RELEASE);
    hasDispatched = false;
    clock->cancelTimeout();
    if (wasRunning) {
        if (ioInFlight)
            powerDownPending = true;
        else
            startPowerDown();
    }
}

void SwitchALS::handleConfigureStep(IoOp op, int status)
{
    if (status != TEGRA_I2C_OK) {
        failed(status);
        return;
    }
    switch (op) {
    case IoOp::InitBus:
        busInitialized = true;
        startRegRead(IoOp::ReadId, RegId, 1);
        return;
    case IoOp::ReadId:
        partId = i2cBuf[0];
        if ((partId >> 4) != 7) {
            IOLog("SwitchALS: off: I2C2 0x29 is not a BH1730 (id %#x)\n", partId);
            giveUp();
            return;
        }
        startRegWrite(IoOp::SoftReset, kSoftwareReset, nullptr, 0);
        return;
    case IoOp::SoftReset:
        identified = true;
        IOLog("SwitchALS: started (BH1730 id %#x after %u failed tries, LDO6 on for %llu ms; a sample every %u us)\n",
              partId, errors, msSince(supplyAt), effectiveSampleUS());
        txVal = static_cast<uint8_t>(gain);
        startRegWrite(IoOp::WriteGain, kCommand | RegGain, &txVal, 1);
        return;
    case IoOp::WriteGain:
        txVal = static_cast<uint8_t>(256 - kCycles);
        startRegWrite(IoOp::WriteTiming, kCommand | RegTiming, &txVal, 1);
        return;
    case IoOp::WriteTiming:
        txVal = kPowerOn | kAdcEnable;
        startRegWrite(IoOp::WriteControlOn, kCommand | RegControl, &txVal, 1);
        return;
    case IoOp::WriteControlOn:
        skip = 0;
        errors = 0;
        state = State::Running;
        if (samplePending) {
            samplePending = false;
            startRegRead(IoOp::ReadData, RegData0, 4);
        }
        return;
    default:
        return;
    }
}

void SwitchALS::handleSampleData(int status)
{
    if (status != TEGRA_I2C_OK) {
        failed(status);
        rearmClock();
        return;
    }
    errors = 0;
    if (skip) {
        --skip;
        rearmClock();
        return;
    }
    const uint32_t visible = static_cast<uint32_t>(i2cBuf[1]) << 8 | i2cBuf[0];
    const uint32_t ir = static_cast<uint32_t>(i2cBuf[3]) << 8 | i2cBuf[2];
    bool valid = false;
    if (!saturated(visible, ir) || gain == 0) {
        valid = true;
        const uint32_t level = lux(visible, ir, gain);
        const uint64_t now = mach_absolute_time();
        recordSample(level, visible, ir, now);
        if (sampleUS > 0) {
            if (shouldReport(hasDispatched, lastLevel, level)) {
                dispatch(level, visible, ir, now);
                resetBackoff();
            } else {
                ++steadyCount;
                pollUS = nextPollIntervalUS(sampleUS, pollUS, steadyCount);
            }
        }
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
        if (sampleUS > 0)
            noteStats(level, visible, ir);
#endif
    }
    if (state != State::Running)
        return;
    const unsigned next = nextGain(gain, visible, ir);
    const bool finishOneShot = oneShot && sampleUS == 0 && (valid || ++oneShotSteps >= kGains);
    if (next != gain) {
        pendingNextGain = static_cast<uint8_t>(next);
        pendingOneShotFinish = finishOneShot;
        txVal = pendingNextGain;
        startRegWrite(IoOp::WriteNextGain, kCommand | RegGain, &txVal, 1);
        return;
    }
    if (finishOneShot) {
        oneShot = false;
        update();
        return;
    }
    rearmClock();
}

void SwitchALS::handleNextGain(int status)
{
    if (status == TEGRA_I2C_OK) {
        gain = pendingNextGain;
        skip = 1;
        resetBackoff();
    }
    const bool finishOneShot = pendingOneShotFinish;
    pendingOneShotFinish = false;
    if (finishOneShot && oneShot && sampleUS == 0) {
        oneShot = false;
        update();
        return;
    }
    rearmClock();
}

void SwitchALS::handleIoComplete(IoOp op, int status)
{
    if (op == IoOp::WritePowerDown) {
        if (state == State::Configuring)
            startConfigure();
        return;
    }
    if (state == State::Off || state == State::Broken) {
        if (powerDownPending || (op == IoOp::WriteControlOn && status == TEGRA_I2C_OK))
            startPowerDown();
        return;
    }
    if (op == IoOp::ReadData) {
        handleSampleData(status);
        return;
    }
    if (op == IoOp::WriteNextGain) {
        handleNextGain(status);
        return;
    }
    handleConfigureStep(op, status);
}

OSObject *SwitchALS::makeEvent(uint32_t level, uint32_t visible, uint32_t ir, uint64_t timestamp, const char **why)
{
    OSObject *event = OSMetaClass::allocClassWithName("IOHIDEvent");
    if (!event) {
        if (why)
            *why = "OSMetaClass::allocClassWithName(\"IOHIDEvent\") failed (IOHIDFamily not loaded?)";
        return nullptr;
    }
    vcall<void, uint32_t>(event, kSetType, kAmbientLightType);
    if (!*reinterpret_cast<void *const *>(reinterpret_cast<const uint8_t *>(event) + 0x10)) {
        event->release();
        if (why)
            *why = "IOHIDEvent setType(12) left no event data (wrong vtable slot or no memory)";
        return nullptr;
    }
    vcall<void, uint64_t>(event, kSetTimeStamp, timestamp);
    vcall<void, uint32_t, int32_t, IOOptionBits>(event, kSetIntegerValue, kFieldLevel, static_cast<int32_t>(level), 0);
    vcall<void, uint32_t, int32_t, IOOptionBits>(event, kSetIntegerValue, kFieldChannel0, static_cast<int32_t>(visible),
                                                 0);
    vcall<void, uint32_t, int32_t, IOOptionBits>(event, kSetIntegerValue, kFieldChannel1, static_cast<int32_t>(ir), 0);
    return event;
}

void SwitchALS::recordSample(uint32_t level, uint32_t visible, uint32_t ir, uint64_t timestamp)
{
    const uint32_t s = __atomic_load_n(&cached.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&cached.seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&cached.timestamp, timestamp, __ATOMIC_RELAXED);
    __atomic_store_n(&cached.level, level, __ATOMIC_RELAXED);
    __atomic_store_n(&cached.visible, visible, __ATOMIC_RELAXED);
    __atomic_store_n(&cached.ir, ir, __ATOMIC_RELAXED);
    __atomic_store_n(&cached.seq, s + 2u, __ATOMIC_RELEASE);
}

bool SwitchALS::readCachedSample(uint32_t &level, uint32_t &visible, uint32_t &ir, uint64_t &timestamp) const
{
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        const uint32_t s1 = __atomic_load_n(&cached.seq, __ATOMIC_ACQUIRE);
        if (s1 == 0 || (s1 & 1u) != 0)
            continue;
        const uint64_t ts = __atomic_load_n(&cached.timestamp, __ATOMIC_RELAXED);
        const uint32_t lvl = __atomic_load_n(&cached.level, __ATOMIC_RELAXED);
        const uint32_t vis = __atomic_load_n(&cached.visible, __ATOMIC_RELAXED);
        const uint32_t ch1 = __atomic_load_n(&cached.ir, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&cached.seq, __ATOMIC_RELAXED) == s1) {
            level = lvl;
            visible = vis;
            ir = ch1;
            timestamp = ts;
            return true;
        }
    }
    return false;
}

OSObject *SwitchALS::copyEvent(void *context)
{
    auto *self = static_cast<SwitchALS *>(context);
    if (__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) || !__atomic_load_n(&self->copyReady, __ATOMIC_ACQUIRE))
        return nullptr;
    uint32_t level = 0, visible = 0, ir = 0;
    uint64_t stamp = 0;
    const bool have = self->readCachedSample(level, visible, ir, stamp);
    const bool isStreaming = __atomic_load_n(&self->streaming, __ATOMIC_RELAXED);
    const bool stale = !have || msSince(stamp) >= kOnDemandRefreshMS;
    if (!isStreaming && stale && !__atomic_load_n(&self->oneShotRequested, __ATOMIC_RELAXED)) {
        __atomic_store_n(&self->oneShotRequested, true, __ATOMIC_RELEASE);
        self->kickWorkLoop();
    }
    return have ? makeEvent(level, visible, ir, stamp) : nullptr;
}

void SwitchALS::dispatch(uint32_t level, uint32_t visible, uint32_t ir, uint64_t timestamp)
{
    if (!hid)
        return;
    const char *why = nullptr;
    OSObject *event = makeEvent(level, visible, ir, timestamp, &why);
    if (!event) {
        IOLog("SwitchALS: off: %s\n", why ? why : "IOHIDEvent creation failed");
        giveUp();
        return;
    }
    const IOReturn status = switch_hid_dispatch_event(hid, event);
    event->release();
    if (status == kIOReturnSuccess) {
        unclaimed = 0;
        hasDispatched = true;
        lastLevel = level;
    } else if (++unclaimed >= kUnclaimedLimit) {
        IOLog("SwitchALS: off: no IOHIDEventDriver took the ALS HID device in %u samples (dispatch %#x)\n",
              kUnclaimedLimit, status);
        giveUp();
    }
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_POWER) && SWITCH_STATS_POWER
void SwitchALS::noteStats(uint32_t level, uint32_t visible, uint32_t ir)
{
    if (level < luxMin)
        luxMin = level;
    if (level > luxMax)
        luxMax = level;
    if (++samples < kStatsSamples)
        return;
    const int panel = tegra_panel_brightness();
    const unsigned tolerance = loggedLux / 8 > 2 ? loggedLux / 8 : 2;
    if (gain != loggedGain || panel != loggedPanel || luxMin + tolerance < loggedLux ||
        luxMax > loggedLux + tolerance) {
        // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): nextGain() keeps gain under kGains
        os_log(OS_LOG_DEFAULT, "SwitchALS: %u samples, lux %u (%u..%u), ch0 %u ch1 %u gain %ux, panel %d", samples,
               level, luxMin, luxMax, visible, ir, kGainFactor[gain], panel);
        loggedLux = level;
        loggedGain = gain;
        loggedPanel = panel;
    }
    samples = 0;
    luxMin = ~0u;
    luxMax = 0;
}
#endif

void SwitchALS::failed(int err)
{
    if (state == State::Broken) {
        giveUp();
        return;
    }
    if (++errors < kErrorLimit)
        return;
    giveUp();
    if (diagScheduled || !diagCall || quiescing())
        return;
    diagScheduled = true;
    diagErr = err;
    diagErrors = errors;
    diagSupplyMs = msSince(supplyAt);
    diagIdentified = identified;
    retain();
    if (thread_call_enter(diagCall))
        release();
}

void SwitchALS::ticked(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchALS *>(owner);
    if (self->state != State::Configuring && self->state != State::Running)
        return;
    if (self->ioInFlight) {
        self->samplePending = true;
        return;
    }
    if (self->state == State::Configuring) {
        self->rearmClock();
        self->startConfigure();
        return;
    }
    self->startRegRead(IoOp::ReadData, RegData0, 4);
}

void SwitchALS::processKick()
{
    if (__atomic_exchange_n(&ioCompleted, false, __ATOMIC_ACQ_REL)) {
        const IoOp completedOp = ioOp;
        ioOp = IoOp::None;
        ioInFlight = false;
        handleIoComplete(completedOp, __atomic_load_n(&ioStatus, __ATOMIC_ACQUIRE));
    }
    const uint32_t cond = __atomic_load_n(&desiredConditions, __ATOMIC_ACQUIRE);
    const bool nextLit = (cond & kCondLit) != 0;
    const bool nextSuspended = (cond & kCondSuspended) != 0;
    const bool nextSupply = (cond & kCondSupply) != 0;
    if (nextSupply && !supply) {
        supplyAt = mach_absolute_time();
        supplied = true;
        if (supplyCheck)
            supplyCheck->cancelTimeout();
    }
    lit = nextLit;
    suspended = nextSuspended;
    supply = nextSupply;

    const uint32_t prev = sampleUS;
    const uint32_t prevPoll = pollUS;
    const bool intervalUpdated = __atomic_exchange_n(&intervalDirty, false, __ATOMIC_ACQ_REL);
    const uint32_t next = __atomic_load_n(&requestedSampleUS, __ATOMIC_ACQUIRE);
    sampleUS = next;
    if (intervalUpdated && next > 0) {
        hasDispatched = false;
        resetBackoff();
    }
    if (next == 0 && __atomic_load_n(&oneShotRequested, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&oneShotRequested, false, __ATOMIC_RELAXED);
        if (!oneShot && lit && !suspended && supply && state != State::Broken) {
            oneShot = true;
            oneShotSteps = 0;
        }
    }
    update();
    if (intervalUpdated && (state == State::Running || state == State::Configuring) && prev > 0 && next > 0 &&
        (next < prev || next < prevPoll))
        armClock(clock, next);
}

void SwitchALS::drainKick()
{
    if (inKick) {
        kickAgain = true;
        return;
    }
    inKick = true;
    do {
        kickAgain = false;
        processKick();
    } while (kickAgain);
    inKick = false;
}

void SwitchALS::kickFired(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<SwitchALS *>(owner)->drainKick();
}

void SwitchALS::reportIntervalSet(void *context, const uint8_t *report, size_t length)
{
    auto *self = static_cast<SwitchALS *>(context);
    if (__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) || length < 5)
        return;
    const uint32_t asked = static_cast<uint32_t>(report[1]) | static_cast<uint32_t>(report[2]) << 8 |
                           static_cast<uint32_t>(report[3]) << 16 | static_cast<uint32_t>(report[4]) << 24;
    uint32_t interval = asked;
    if (asked && asked < kSampleUS) {
        switch_refusal("als", "interval-below-conversion",
                       "report interval %u us asked; the BH1730 converts every %u us, so it reports at that", asked,
                       kSampleUS);
        interval = kSampleUS;
    }
    __atomic_store_n(&self->requestedSampleUS, interval, __ATOMIC_RELEASE);
    __atomic_store_n(&self->intervalDirty, true, __ATOMIC_RELEASE);
    self->kickWorkLoop();
}

void SwitchALS::supplyLate(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchALS *>(owner);
    if (self->supplied || self->state == State::Broken)
        return;
    IOLog("SwitchALS: off: LDO6, the sensor's I2C supply, did not come on in %u s (SwitchTouch turns it on with the "
          "touch panel)\n",
          kSupplyDeadlineMS / 1000);
    self->giveUp();
}

void SwitchALS::setCondition(uint32_t bit, bool value)
{
    if (value)
        __atomic_fetch_or(&desiredConditions, bit, __ATOMIC_ACQ_REL);
    else
        __atomic_fetch_and(&desiredConditions, ~bit, __ATOMIC_ACQ_REL);
    kickWorkLoop();
}

void SwitchALS::quiesceCondition(uint32_t bit, bool value)
{
    __atomic_fetch_add(&quiesceCount, 1u, __ATOMIC_ACQ_REL);
    if (value)
        __atomic_fetch_or(&desiredConditions, bit, __ATOMIC_ACQ_REL);
    else
        __atomic_fetch_and(&desiredConditions, ~bit, __ATOMIC_ACQ_REL);

    struct DrainStep {
        uint32_t seenSeq = 0;
        IoOp activeOp = IoOp::None;
        bool cancelInit = false;
        bool inFlight = false;
    };

    auto stepOnLoop = [this](DrainStep &step) {
        if (!loop)
            return;
        loop->runAction(
            [](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchALS *>(owner);
                auto *st = static_cast<DrainStep *>(arg);
                if (st->cancelInit && self->ioInFlight && self->ioOp == IoOp::InitBus) {
                    self->ioInFlight = false;
                    self->ioOp = IoOp::None;
                    self->powerDownPending = false;
                }
                st->seenSeq = __atomic_load_n(&self->ioDoneSeq, __ATOMIC_ACQUIRE);
                self->drainKick();
                st->inFlight = self->ioInFlight;
                st->activeOp = self->ioOp;
                return kIOReturnSuccess;
            },
            this, &step);
    };

    DrainStep step = {};
    stepOnLoop(step);
    const bool cancelledInit = initCall && thread_call_cancel_wait(initCall);
    if (cancelledInit)
        release();
    if (diagCall && thread_call_cancel_wait(diagCall))
        release();
    if (cancelledInit) {
        step.cancelInit = true;
        stepOnLoop(step);
        step.cancelInit = false;
    }

    uint64_t deadline = 0;
    if (step.inFlight && loop && callbackLock)
        clock_interval_to_deadline(kDrainTimeoutMS, kMillisecondScale, &deadline);
    while (step.inFlight && loop && callbackLock) {
        bool timedOut = false;
        IOLockLock(callbackLock);
        while (__atomic_load_n(&ioDoneSeq, __ATOMIC_ACQUIRE) == step.seenSeq) {
            if (IOLockSleepDeadline(callbackLock, &ioDoneSeq, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
                __atomic_load_n(&ioDoneSeq, __ATOMIC_ACQUIRE) == step.seenSeq) {
                timedOut = true;
                break;
            }
        }
        IOLockUnlock(callbackLock);
        stepOnLoop(step);
        if (timedOut) {
            if (step.inFlight)
                IOLog("SwitchALS: timed out waiting for I2C2 transfer (op %u) to drain\n",
                      static_cast<unsigned>(step.activeOp));
            break;
        }
    }
    __atomic_fetch_sub(&quiesceCount, 1u, __ATOMIC_ACQ_REL);
}

void SwitchALS::teardownHidAndSources()
{
    if (IOService *device = __atomic_exchange_n(&hid, static_cast<IOService *>(nullptr), __ATOMIC_ACQ_REL)) {
        switch_hid_set_feature_handler(device, nullptr, nullptr);
        switch_hid_set_light_copy_handler(device, nullptr, nullptr);
        device->release();
    }
    if (callbackLock) {
        IOLockLock(callbackLock);
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
        __atomic_store_n(&copyReady, false, __ATOMIC_RELEASE);
        __atomic_store_n(&streaming, false, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
    }
    if (initCall && thread_call_cancel_wait(initCall))
        release();
    if (diagCall && thread_call_cancel_wait(diagCall))
        release();
    if (clock) {
        clock->cancelTimeout();
        if (loop)
            loop->removeEventSource(clock);
        OSSafeReleaseNULL(clock);
    }
    if (supplyCheck) {
        supplyCheck->cancelTimeout();
        if (loop)
            loop->removeEventSource(supplyCheck);
        OSSafeReleaseNULL(supplyCheck);
    }
    if (kick) {
        kick->disable();
        if (loop)
            loop->removeEventSource(kick);
        OSSafeReleaseNULL(kick);
    }
}

bool SwitchALS::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    callbackLock = IOLockAlloc();
    initCall =
        thread_call_allocate_with_options(initWorker, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    diagCall =
        thread_call_allocate_with_options(diagWorker, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    loop = IOWorkLoop::workLoop();
    clock = IOTimerEventSource::timerEventSource(kIOTimerEventSourceOptionsPriorityKernel, this, &SwitchALS::ticked);
    supplyCheck = IOTimerEventSource::timerEventSource(this, &SwitchALS::supplyLate);
    kick = IOInterruptEventSource::interruptEventSource(this, &SwitchALS::kickFired);
    if (!callbackLock || !initCall || !diagCall || !loop || !clock || !supplyCheck || !kick ||
        loop->addEventSource(clock) != kIOReturnSuccess || loop->addEventSource(supplyCheck) != kIOReturnSuccess ||
        loop->addEventSource(kick) != kIOReturnSuccess) {
        panic("SwitchALS: work loop setup failed");
    }
    kick->enable();
    IOService *device = switch_hid_create(kSwitchHIDLight, loop);
    if (device) {
        device->retain();
        __atomic_store_n(&hid, device, __ATOMIC_RELEASE);
        switch_hid_set_feature_handler(device, &SwitchALS::reportIntervalSet, this);
        switch_hid_set_light_copy_handler(device, &SwitchALS::copyEvent, this);
    }
    registerService();
    supplyCheck->setTimeoutMS(kSupplyDeadlineMS);
    setLit(switch_display_is_on());
    return true;
}

void SwitchALS::stop(IOService *provider)
{
    clearALS(this);
    teardownHidAndSources();
    IOService::stop(provider);
}

void SwitchALS::free()
{
    clearALS(this);
    teardownHidAndSources();
    if (initCall) {
        thread_call_free(initCall);
        initCall = nullptr;
    }
    if (diagCall) {
        thread_call_free(diagCall);
        diagCall = nullptr;
    }
    OSSafeReleaseNULL(loop);
    if (callbackLock) {
        IOLockFree(callbackLock);
        callbackLock = nullptr;
    }
    IOService::free();
}

extern "C" int switch_als_start(void)
{
    if (__atomic_load_n(&gALS, __ATOMIC_SEQ_CST))
        return 0;
    IOSimpleLock *alsLock = ensureAlsLock();
    IOLock *startLock = ensureAlsStartLock();
    if (!alsLock || !startLock)
        return -1;
    IOLockLock(startLock);
    if (__atomic_load_n(&gALS, __ATOMIC_SEQ_CST)) {
        IOLockUnlock(startLock);
        return 0;
    }
    IOService *resources = IOService::getResourceService();
    SwitchALS *candidate = OSTypeAlloc(SwitchALS);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources) ||
        !candidate->start(resources)) {
        panic("SwitchALS: attach or start failed");
    }
    candidate->retain();
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(alsLock);
    __atomic_store_n(&gALS, candidate, __ATOMIC_SEQ_CST);
    IOSimpleLockUnlockEnableInterrupt(alsLock, state);
    IOLockUnlock(startLock);
    if (__atomic_load_n(&gSupply, __ATOMIC_SEQ_CST))
        candidate->setSupply(true);
    candidate->release();
    return 0;
}

extern "C" bool switch_als_published(void)
{
    SwitchALS *als = retainALS();
    if (!als)
        return false;
    const bool pub = als->published();
    als->release();
    return pub;
}

extern "C" void switch_als_set_active(bool active)
{
    SwitchALS *als = retainALS();
    if (!als)
        return;
    als->setLit(active);
    als->release();
}

extern "C" void switch_als_supply(bool on)
{
    __atomic_store_n(&gSupply, on, __ATOMIC_SEQ_CST);
    SwitchALS *als = retainALS();
    if (!als)
        return;
    als->setSupply(on);
    als->release();
}

extern "C" void switch_als_suspend(void)
{
    SwitchALS *als = retainALS();
    if (!als)
        return;
    als->setSuspended(true);
    als->release();
}

extern "C" void switch_als_resume(void)
{
    SwitchALS *als = retainALS();
    if (!als)
        return;
    als->setSuspended(false);
    als->release();
}
