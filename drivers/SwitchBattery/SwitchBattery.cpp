// SPDX-License-Identifier: BSD-2-Clause-Patent
// Nintendo Switch (OLED, T210B01) battery for iPadOS: MAX17050 fuel gauge (0x36) and BQ24193 charger (0x6B) on I2C1,
// published as an IOPMPowerSource, and the charger's settings (SwitchChargePolicy.h has every limit and its source).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <os/log.h>
#include "../TegraI2C/TegraI2C.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../SwitchUSB/SwitchPD.h"
#include "../SwitchUSB/SwitchPDPolicy.h"
#include "SwitchBattery.h"
#include "SwitchChargePolicy.h"
#include "SwitchBatteryPack.h"
#include "SwitchBatteryStore.h"
#include "../SwitchPower/SwitchEMC.h"
#include "../SwitchPower/SwitchEMCGovernor.h"
#include "../SwitchPower/SwitchPower.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "../SwitchPower/SwitchSensors.h"
#include "../SwitchSuspend/SwitchWake.h"
#include "../../kits/SwitchEndian/SwitchEndian.h"
#include "../../kits/SwitchLock/SwitchAsyncFlight.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

class SwitchBattery;
static SwitchBattery *gBatteryService;

namespace {
namespace bq = charge::bq;
constexpr unsigned kBus = 1;
constexpr uint32_t kIdentifyRetryMS = 30000;
constexpr uint32_t kIdentifyLeewayMS = 5000;
constexpr uint32_t kRefreshMS = 120000;
constexpr uint32_t kRefreshLeewayMS = 20000;
#if SWITCH_STATS_POWER
constexpr unsigned kStatsEvery = 2;
#endif
constexpr uint32_t kSettleMS = 250;
constexpr unsigned kAlertBurst = 20;
constexpr unsigned kLostLimit = 3;
constexpr uint8_t kGauge = 0x36, kCharger = 0x6b;

enum : uint8_t {
    Status = 0x00,
    VAlrtTh = 0x01,
    TAlrtTh = 0x02,
    SAlrtTh = 0x03,
    Config = 0x1d,
    RepCap = 0x05,
    RepSOC = 0x06,
    Temp = 0x08,
    VCell = 0x09,
    Current = 0x0a,
    AvgCurrent = 0x0b,
    QH = 0x4d,
    FullCap = 0x10,
    Cycles = 0x17,
    DesignCap = 0x18,
    DevName = 0x21,
};

constexpr uint8_t kGaugeReadRegs[10] = {
    RepCap, RepSOC, Temp, VCell, Current, AvgCurrent, FullCap, Cycles, DesignCap, QH,
};

constexpr unsigned kStatusKeep = (1u << 1) | (1u << 3);  // POR, BST; the rest are alert flags
constexpr unsigned kStatusVmn = 1u << 8, kStatusSmn = 1u << 10;
// MAX17047/MAX17050 Config (1Dh): Vs (12), Ts (13), Ss (14) keep alert flags latched until Status is written.
constexpr unsigned kConfigAlerts = (1u << 2) | (1u << 12) | (1u << 13) | (1u << 14);

struct Alert {
    unsigned gpio, trigger;
    const char *name;
};

constexpr Alert kAlerts[] = {
    {TEGRA_GPIO_PZ0, TEGRA_GPIO_EDGE_FALLING, "BQ24193 INT (PZ0)"},
    {TEGRA_GPIO_PY0, TEGRA_GPIO_EDGE_FALLING, "MAX17050 ALRT (PY0)"},
};
constexpr unsigned kAlertCount = sizeof(kAlerts) / sizeof(kAlerts[0]);

struct PdSnapshot {
    bool plugged, pdSource;
    unsigned millivolts, inputLimit;
};

const char *inputSource(bool boosting, bool good, const PdSnapshot &pd, unsigned vbus)
{
    if (boosting)
        return "our OTG boost";
    if (!good)
        return "none";
    if (pd.inputLimit)
        return "USB-PD";
    if (pd.pdSource)
        return "USB-PD (controller's contract)";
    if (vbus == 1)
        return "USB host";
    return vbus == 2 ? "adapter" : "unknown";
}

#if DEVELOPMENT || DEBUG
unsigned flag(unsigned value, unsigned mask)
{
    return (value & mask) ? 1 : 0;
}
#endif

uint64_t packPd(const SwitchPDState *s)
{
    return 1ULL | static_cast<uint64_t>(s->plugged) << 1 | static_cast<uint64_t>(s->pdSource) << 2 |
           static_cast<uint64_t>(s->contractMillivolts) << 16 | static_cast<uint64_t>(s->inputLimitMilliamps) << 32;
}

PdSnapshot unpackPd(uint64_t w)
{
    if (!(w & 1))
        return PdSnapshot{true, false, 0, 0};
    return PdSnapshot{(w >> 1 & 1) != 0, (w >> 2 & 1) != 0, static_cast<unsigned>(w >> 16 & 0xffff),
                      static_cast<unsigned>(w >> 32 & 0xffff)};
}

struct Reading {
    unsigned percent, rawPercent, millivolts, cycles;
    uint16_t qh;
    int rawCapacity, fullCapacity, designCapacity, milliamps, avgMilliamps, centiCelsius, milliCelsius, chargeAccum;
    bool external, charging, full;
    uint8_t charger[9];
    uint8_t fault;
};

void armRefreshTimer(IOTimerEventSource *timer, uint32_t ms)
{
    if (ms >= kIdentifyRetryMS) {
        const uint32_t leewayMs = ms >= kRefreshMS ? kRefreshLeewayMS : kIdentifyLeewayMS;
        timer->setTimeout(kIOTimeOptionsWithLeeway, switch_abs_from_ms(ms), switch_abs_from_ms(leewayMs));
        return;
    }
    timer->setTimeoutMS(ms);
}

int gaugeWord(uint8_t reg, uint16_t *value)
{
    uint8_t b[2] = {};
    const int err = tegra_i2c_read(kBus, kGauge, reg, b, sizeof(b));
    *value = static_cast<uint16_t>(b[0] | static_cast<unsigned>(b[1]) << 8);
    return err;
}

int gaugeWrite(uint8_t reg, uint16_t value)
{
    const uint8_t b[2] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8)};
    return tegra_i2c_write(kBus, kGauge, reg, b, sizeof(b));
}

int gaugeAlertsOn()
{
    uint16_t config = 0;
    int err = gaugeWord(Config, &config);
    if (!err && (static_cast<unsigned>(config) & kConfigAlerts) != kConfigAlerts)
        err = gaugeWrite(Config, static_cast<uint16_t>(static_cast<unsigned>(config) | kConfigAlerts));
    return err;
}

uint8_t gFaultsSeen;

#if DEVELOPMENT || DEBUG
int readFaults(uint8_t *latched, uint8_t *now)
{
    int err = tegra_i2c_read(kBus, kCharger, bq::Fault, latched, 1);
    if (!err)
        err = tegra_i2c_read(kBus, kCharger, bq::Fault, now, 1);
    if (!err)
        __atomic_fetch_or(&gFaultsSeen, static_cast<uint8_t>(*latched | *now), __ATOMIC_ACQ_REL);
    return err;
}
#endif

int chargerUpdate(uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t current = 0;
    int err = tegra_i2c_read(kBus, kCharger, reg, &current, 1);
    const unsigned bits = mask;
    const uint8_t next = static_cast<uint8_t>((current & ~bits) | (value & bits));
    if (!err && next != current)
        err = tegra_i2c_write(kBus, kCharger, reg, &next, 1);
    return err;
}

bool chargerMatches(const uint8_t regs[9], const charge::Decision &d)
{
    const charge::ChargerSetting s = charge::chargerSetting(d);
    return (regs[0] & bq::kVindpmMask) == charge::kReg00Vindpm &&
           (regs[2] & (bq::kIchgMask | bq::kForce20Pct)) == s.reg02 && regs[3] == s.reg03 &&
           (regs[4] & bq::kVregMask) == s.reg04 && (regs[5] & charge::kReg05Mask) == s.reg05 &&
           (regs[6] & charge::kReg06Mask) == s.reg06;
}

void setNumber(OSDictionary *dict, const char *key, int64_t value)
{
    if (const OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(value), 32)) {
        dict->setObject(key, n);
        n->release();
    }
}

OSDictionary *chargerData(const charge::Decision &d, uint8_t reg00, bool charging)
{
    OSDictionary *dict = OSDictionary::withCapacity(5);
    if (!dict)
        return nullptr;
    setNumber(dict, "NotChargingReason", d.notChargingReason);
    setNumber(dict, "ChargingCurrent", charging ? d.chargeCurrentMA : 0);
    setNumber(dict, "ChargingVoltage", d.chargeVoltageMV);
    setNumber(dict, "VacVoltageLimit", d.chargeVoltageMV);
    setNumber(dict, "InputCurrentLimit", (reg00 & bq::kHiZ) ? 0 : bq::decodeInputLimit(reg00));
    return dict;
}

void setAdapterPowerTier(OSDictionary *dict, int millivolts, int milliamps)
{
#if SWITCH_IPSW_KIND_24B119
    setNumber(dict, "AdapterPowerTier",
              charge::adapterPowerTier(static_cast<unsigned>(millivolts), static_cast<unsigned>(milliamps)));
#else
    (void)dict;
    (void)millivolts;
    (void)milliamps;
#endif
}

OSDictionary *adapterDetails(bool external, uint8_t reg00, uint8_t reg08, const PdSnapshot &pd)
{
    OSDictionary *dict = OSDictionary::withCapacity(8);
    if (!dict)
        return nullptr;
    if (!external && !pd.millivolts) {
        setNumber(dict, kIOPMPSAdapterDetailsFamilyKey, kIOPSFamilyCodeDisconnected);
        setAdapterPowerTier(dict, 0, 0);
        return dict;
    }
    int millivolts = 5000;
    const int milliamps = (reg00 & bq::kHiZ) ? 0 : static_cast<int>(bq::decodeInputLimit(reg00));
    int family = bq::vbusStat(reg08) == 1 ? kIOPSFamilyCodeUSBHost : kIOPSFamilyCodeUSBChargingPort;
    const char *description = "usb charger";
    if (pd.millivolts) {
        millivolts = static_cast<int>(pd.millivolts);
        family = kIOPSFamilyCodeUSBCPD;
        description = "pd charger";
    } else if (pd.pdSource) {
        family = kIOPSFamilyCodeUSBCPD;
        description = "pd charger";
    }
    setNumber(dict, kIOPMPSAdapterDetailsFamilyKey, family);
    setNumber(dict, kIOPMPSAdapterDetailsWattsKey, static_cast<int64_t>(millivolts) * milliamps / 1000000);
    setNumber(dict, kIOPMPSAdapterDetailsVoltage, millivolts);
    setNumber(dict, kIOPMPSAdapterDetailsAmperageKey, milliamps);
    setNumber(dict, "PMUConfiguration", milliamps);
    // A USB-PD source's input limit before its contract is the 500 mA of an unknown source, not what the adapter gives.
    setAdapterPowerTier(dict, pd.pdSource && !pd.millivolts ? 0 : millivolts, milliamps);
    dict->setObject("IsWireless", kOSBooleanFalse);
    if (const OSString *text = OSString::withCString(description)) {
        dict->setObject(kIOPMPSAdapterDetailsDescriptionKey, text);
        text->release();
    }
    return dict;
}

// Token serializer for all BQ24193 REG00/REG01/REG05 RMWs across SwitchBattery's async FSM and SwitchPD's sync
// callers. gBoostLock is only held briefly to test/flip gChargerBusy, never across I2C or sleep.
IOLock *gBoostLock;
bool gChargerBusy;
bool gChargerLoopWaiting;
bool gBoosting;
bool gChargeAllowed = true;
bool gManaged;
bool gPdInputBlocked;
uint8_t gWatchdogSaved = 0xff;

void notifyChargerReady();

IOLock *boostLock()
{
    return switch_lazy_lock(gBoostLock);
}

bool acquireChargerSync()
{
    IOLock *lock = boostLock();
    if (!lock)
        return false;
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    IOLockLock(lock);
    while (gChargerBusy) {
        if (IOLockSleepDeadline(lock, &gChargerBusy, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && gChargerBusy) {
            IOLockUnlock(lock);
            return false;
        }
    }
    gChargerBusy = true;
    IOLockUnlock(lock);
    return true;
}

bool tryAcquireChargerAsync()
{
    IOLock *lock = boostLock();
    if (!lock)
        return false;
    IOLockLock(lock);
    if (gChargerBusy) {
        gChargerLoopWaiting = true;
        IOLockUnlock(lock);
        return false;
    }
    gChargerBusy = true;
    IOLockUnlock(lock);
    return true;
}

void releaseCharger()
{
    IOLock *lock = boostLock();
    if (!lock)
        return;
    IOLockLock(lock);
    gChargerBusy = false;
    const bool wakeLoop = gChargerLoopWaiting;
    gChargerLoopWaiting = false;
    IOLockWakeup(lock, &gChargerBusy, false);
    IOLockUnlock(lock);
    if (wakeLoop)
        notifyChargerReady();
}

bool watchdogNeedsWrite(uint8_t reg, uint8_t *nextOut)
{
    const bool boosting = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    const bool pdBlocked = __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE);
    if (gManaged && !pdBlocked)
        return false;
    uint8_t next = reg;
    if (boosting || !gChargeAllowed || pdBlocked) {
        if ((reg & bq::kWatchdogMask) && gWatchdogSaved == 0xff)
            gWatchdogSaved = reg & bq::kWatchdogMask;
        next = static_cast<uint8_t>(reg & ~bq::kWatchdogMask);
    } else if (gWatchdogSaved != 0xff) {
        next = static_cast<uint8_t>((reg & ~bq::kWatchdogMask) | gWatchdogSaved);
    }
    *nextOut = next;
    return next != reg;
}

void watchdogFinishWrite()
{
    const bool boosting = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    const bool pdBlocked = __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE);
    if (!boosting && gChargeAllowed && !pdBlocked)
        gWatchdogSaved = 0xff;
}

uint8_t reg01Desired(uint8_t reg)
{
    const bool boosting = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    uint8_t next = static_cast<uint8_t>(reg & ~(bq::kChgConfigMask | bq::kWatchdogReset | 0x80));
    unsigned mode = gChargeAllowed ? bq::kChgConfigCharge : bq::kChgConfigOff;
    if (boosting)
        mode = bq::kChgConfigOtg;
    next |= mode;
    if (boosting)
        next |= bq::kBoostLim1300;
    if (gManaged)
        next = static_cast<uint8_t>((next & ~bq::kSysMinMask) | charge::kReg01SysMin);
    return next;
}

int watchdogLocked()
{
    if (gManaged && !__atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE))
        return 0;
    uint8_t reg = 0;
    int err = tegra_i2c_read(kBus, kCharger, bq::TerminationTimer, &reg, 1);
    if (err)
        return err;
    uint8_t next = reg;
    if (watchdogNeedsWrite(reg, &next))
        err = tegra_i2c_write(kBus, kCharger, bq::TerminationTimer, &next, 1);
    if (!err)
        watchdogFinishWrite();
    return err;
}

int reg01Locked(uint8_t *was, uint8_t *now)
{
    uint8_t reg = 0;
    int err = watchdogLocked();
    if (!err)
        err = tegra_i2c_read(kBus, kCharger, bq::PowerOnConfig, &reg, 1);
    if (err)
        return err;
    const uint8_t next = reg01Desired(reg);
    if (was)
        *was = reg;
    if (now)
        *now = next;
    return next == reg ? 0 : tegra_i2c_write(kBus, kCharger, bq::PowerOnConfig, &next, 1);
}

int disableInputSync(bool preparePd)
{
    if (!acquireChargerSync())
        return -1;
    if (preparePd)
        __atomic_store_n(&gPdInputBlocked, true, __ATOMIC_RELEASE);
    int err = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE) ? -1 : tegra_i2c_init(kBus);
    if (!err && __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE))
        err = watchdogLocked();
    if (!err)
        err = chargerUpdate(bq::InputSource, bq::kHiZ, bq::kHiZ);
    releaseCharger();
    return err;
}

void logStartMode(int err, uint8_t was, uint8_t now)
{
    static const char *const kModes[] = {"off", "charge", "OTG", "OTG"};
    if (err) {
        IOLog("SwitchBattery: charge mode check failed (I2C %d)\n", err);
    } else if ((was & bq::kChgConfigMask) != (now & bq::kChgConfigMask)) {
        IOLog("SwitchBattery: charger was left with CHG_CONFIG %u (REG01 %#x), now %s (REG01 %#x)\n",
              (was & bq::kChgConfigMask) >> 4, was, kModes[(now & bq::kChgConfigMask) >> 4], now);
    }
}

uint32_t gTempGen;
int gTempMilliC;
uint64_t gTempAt;

uint32_t gGaugeGen;
switch_battery_gauge gGauge;
bool gGaugeReady;

void storeGauge(uint16_t qh, int avgMa, int nowMa, unsigned mv)
{
    __atomic_store_n(&gGaugeGen, gGaugeGen + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&gGauge.qh, qh, __ATOMIC_RELAXED);
    __atomic_store_n(&gGauge.avg_ma, avgMa, __ATOMIC_RELAXED);
    __atomic_store_n(&gGauge.now_ma, nowMa, __ATOMIC_RELAXED);
    __atomic_store_n(&gGauge.mv, mv, __ATOMIC_RELAXED);
    __atomic_store_n(&gGaugeReady, true, __ATOMIC_RELAXED);
    __atomic_store_n(&gGaugeGen, gGaugeGen + 1, __ATOMIC_RELEASE);
}

void storeTemperature(bool good, int milliC)
{
    const uint64_t before = __atomic_load_n(&gTempAt, __ATOMIC_RELAXED);
    __atomic_store_n(&gTempGen, gTempGen + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&gTempMilliC, milliC, __ATOMIC_RELAXED);
    __atomic_store_n(&gTempAt, good ? mach_absolute_time() : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gTempGen, gTempGen + 1, __ATOMIC_RELEASE);
    if ((before == 0u) != !good)
        switch_sensors_note();
}

void formatCentiC(char *out, size_t size, int centi)
{
    const unsigned a = static_cast<unsigned>(centi < 0 ? -centi : centi);
    snprintf(out, size, "%s%u.%02u", centi < 0 ? "-" : "", a / 100, a % 100);
}

void statusFields(Reading *r)
{
    const uint8_t status = r->charger[bq::SystemStatus];
    const unsigned vbus = bq::vbusStat(status);
    const unsigned chrg = bq::chargeStat(status);
    r->external = ((status & bq::kPowerGood) != 0) && vbus != 3 && !__atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    r->charging = r->external && (chrg == 1 || chrg == 2);
    r->full = r->external && chrg == 3;
}

#if SWITCH_IPSW_KIND_24B119
uint64_t calendarSeconds()
{
    clock_sec_t secs = 0;
    clock_usec_t usecs = 0;
    clock_get_calendar_microtime(&secs, &usecs);
    return static_cast<uint64_t>(secs);
}
#endif

uint16_t le16(const uint8_t b[2])
{
    return switch_le16(b);
}

void decodeReading(const uint8_t gaugeBuf[10][2], Reading *r)
{
    const uint16_t repCap = le16(gaugeBuf[0]);
    const uint16_t repSoc = le16(gaugeBuf[1]);
    const uint16_t temp = le16(gaugeBuf[2]);
    const uint16_t vcell = le16(gaugeBuf[3]);
    const uint16_t current = le16(gaugeBuf[4]);
    const uint16_t avgCurrent = le16(gaugeBuf[5]);
    const uint16_t fullCap = le16(gaugeBuf[6]);
    const uint16_t cycles = le16(gaugeBuf[7]);
    const uint16_t designCap = le16(gaugeBuf[8]);
    const uint16_t qh = le16(gaugeBuf[9]);
    r->qh = qh;
#if SWITCH_IPSW_KIND_24B119
    r->chargeAccum = static_cast<int16_t>(qh) * static_cast<int>(SWITCH_BATTERY_QH_UAH) / 1000;
#endif
    r->fault = __atomic_exchange_n(&gFaultsSeen, 0, __ATOMIC_ACQ_REL);
    statusFields(r);
    r->rawPercent = repSoc >> 8;
    r->percent = r->full ? 100 : (repSoc + 128u) >> 8;
    if (r->percent > 100)
        r->percent = 100;
    r->rawCapacity = repCap / 2;
    r->fullCapacity = fullCap / 2;
    r->designCapacity = designCap / 2;
    r->cycles = cycles / 100u;
    r->millivolts = (vcell >> 3) * 625u / 1000;
    r->milliamps = static_cast<int16_t>(current) * 15625 / 100000;
    r->avgMilliamps = static_cast<int16_t>(avgCurrent) * 15625 / 100000;
    r->centiCelsius = static_cast<int16_t>(temp) * 100 / 256;
    r->milliCelsius = switch_max17050_millic(temp);
}
}  // namespace

static int gBatteryAvgMa = INT32_MIN;
static bool gBatteryExternal;
static bool gPowerIn;
static bool gWakeCriticalPending;

constexpr unsigned kCriticalPercent = charge::kSleepCriticalPercent;
constexpr unsigned kCriticalMilliVolts = charge::kSleepCriticalMilliVolts;

extern "C" bool native_aks_device_digest(const char *label, uint8_t out[32]);

#if SWITCH_IPSW_KIND_24B119
#define SWITCH_BATTERY_SUPER AppleSmartBattery
#else
#define SWITCH_BATTERY_SUPER IOPMPowerSource
#endif

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchBattery : public SWITCH_BATTERY_SUPER {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchBattery);

    enum class FsmPhase : uint8_t {
        Idle,
        IdentifyDev,
        IdentifyFound,
        IdentifyTemp,
        IdentifySetup,
        IdentifyFallback,
        IdentifyStartMode,
        RefreshRead,
        RefreshManage,
        RefreshRampReadback,
        RefreshArmGauge,
        RampStep,
        RampReadback,
        EndPdInput,
        RequestApply,
    };

    enum class StepKind : uint8_t {
        Read,
        Write,
        ChargerRmw,
        Watchdog,
        Reg01,
        GaugeAlertsOn,
        GaugeClearAlert,
    };

    struct I2cStep {
        StepKind kind = StepKind::Read;
        uint8_t addr = 0;
        uint8_t reg = 0;
        uint8_t len = 0;
        uint8_t mask = 0;
        uint8_t val = 0;
        uint8_t tx[2] = {};
        uint8_t *dst = nullptr;
        bool hasCharge = false;
        bool chargeVal = false;
        bool hasManaged = false;
        bool managedVal = false;
        bool recordReg01 = false;
        bool updateFaults = false;
        bool ignoreErr = false;
    };

    static constexpr unsigned kMaxSteps = 24;

    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    IOTimerEventSource *rampTimer = nullptr;
    IOInterruptEventSource *alerts[kAlertCount] = {};
    IOInterruptEventSource *i2cDone = nullptr;
    IOInterruptEventSource *pdSignal = nullptr;
    IOInterruptEventSource *chargerReadySignal = nullptr;
    IOSimpleLock *pdSignalLock = nullptr;
    SwitchAsyncFlight i2cFlight = {};
    bool published = false;
    bool asleep = false;
    bool pdListening = false;
    bool serialPublished = false;
    bool reportedFailure = false;
    switch_burst_window alertBurst[kAlertCount] = {};
    bool managed = false;
    bool zoneControl = false;
    charge::Zone zone = charge::Zone::Cold;
    charge::Requests requests = {};
    charge::Decision decision = charge::decide(charge::Zone::Cold, charge::Requests{});
    bool wasExternal = false;
    int lastCentiCelsius = 0;
    unsigned lastPercent = 100, lastMilliVolts = 4000;
    bool emcBoostAllowed = true, emcBoostPublished = false;
    bool appliedPd = false;
    bool boosting = false;
    bool statsDue = true;
    unsigned refreshes = 0, lostInARow = 0;
    uint64_t pdWord = 0;
    bool pdEndPending = false, pdCancelRamp = false, pdSettlePending = false, pdSignalQueued = false;
    OSString *serialString = nullptr;

    // Async I2C FSM state (owned exclusively by `loop`, except `i2cInFlight`/`i2cStatus`).
    FsmPhase phase = FsmPhase::Idle;
    bool chargerTokenHeld = false;
    bool waitingForCharger = false;
    bool needEndPd = false;
    bool needRequestApply = false;
    bool needRampStep = false;
    bool needRefresh = false;
    tegra_i2c_request i2cReq = {};
    I2cStep steps[kMaxSteps] = {};
    unsigned stepCount = 0, stepIdx = 0;
    uint8_t stepSub = 0;
    int stepErr = 0;
    uint8_t stepScratch[2] = {};
    uint8_t lastReg01Was = 0, lastReg01Now = 0;
    bool lastReg01Boosting = false;

    // Identify scratch.
    uint8_t idDev[2] = {};
    uint8_t idVendor = 0;
    uint8_t idFound[11] = {};
    uint8_t idTemp[2] = {};
    int idTempErr = 0;
    uint8_t setupNow[9] = {};
    uint8_t setupFaults[2] = {};
    char idCelsius[16] = "";

    // Refresh & ramp scratch.
    uint8_t gaugeBuf[10][2] = {};
    uint8_t refreshFaults[2] = {};
    Reading curReading = {};
    PdSnapshot curPd = {};
    bool manageZoneChanged = false;
    charge::Decision manageApplyDecision = {};
    char manageApplyWhy[48] = "";
    bool manageLogReg01 = false;
    bool followZoneChanged = false;
    charge::Zone followZoneFrom = charge::Zone::Cold;
    bool inputHiZChanged = false;
    bool inputHiZHadHiZ = false;
    bool inputHiZForPd = false;
    bool inputDirectReadback = false;
    bool rampActive = false;
    uint8_t rampReg00 = 0;
    unsigned rampFound = 0;
    bool rampHadHiZ = false;
    uint8_t rampWant = 0;
    uint8_t rampStep = 0;
    const char *rampWhy = nullptr;
    PdSnapshot rampPd = {};
    uint8_t readbackReg00 = 0, readbackReg02 = 0, readbackReg08 = 0;
    int rampWriteErr = 0;
    bool endPdResetApplied = false;
    bool reqApplyManaged = false;
    charge::Decision reqApplyFrom = {};
    charge::Decision reqApplyNext = {};
    int reqApplyTemp = 0;

#if SWITCH_IPSW_KIND_24B119
    AppleSmartBatteryPack *pack = nullptr;
    SwitchPackReading packReading = {};
    uint64_t updateTime = 0;
    uint64_t dateOfFirstUse = 0;
    OSDictionary *shipChargeLimit = nullptr;
    IOLock *storeLock = nullptr;
    thread_call_t storeSaveCall = nullptr;
    uint64_t pendingSaveDate = 0;
    uint8_t pendingSaveLimit[SWITCH_BATTERY_SHIP_LIMIT_MAX] = {};
    size_t pendingSaveLimitLen = 0;
    bool pendingSaveDirty = false;
    bool storeSaveFailed = false;
    bool lastSaveFailed = false;
#endif

    static void timerFired(OSObject *owner, IOTimerEventSource *sender);
    static void rampTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void alertFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void i2cCallback(void *ctx, int status);
    static void i2cDoneFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void pdSignalFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void chargerReadyFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void pdChanged(void *context, const SwitchPDState *state);
    void attachAlerts();
    void publishSerial();
    void drainI2c();
    void releaseChargerToken();
    bool acquireChargerForPhase();
    void resetSteps();
    void addStep(const I2cStep &s);
    void queueRead(uint8_t addr, uint8_t reg, uint8_t *dst, uint8_t len, bool updateFaults = false);
    void queueWrite(uint8_t addr, uint8_t reg, const uint8_t *data, uint8_t len, bool ignoreErr = false);
    void queueGaugeWrite(uint8_t reg, uint16_t value);
    void queueChargerUpdate(uint8_t reg, uint8_t mask, uint8_t value, bool ignoreErr = false);
    void queueWriteCharger(const charge::Decision &d);
    void queueWatchdog();
    void queueReg01(const bool *chargeAllowed, const bool *managedVal, bool record, bool ignoreErr = false);
    void queueApplySteps(const charge::Decision &from, const charge::Decision &next);
    void startSteps();
    void advanceStep();
    bool submitRead(uint8_t addr, uint8_t reg, void *dst, size_t len);
    bool submitWrite(uint8_t addr, uint8_t reg, const void *src, size_t len);
    void kickFsm();
    void onPhaseComplete();
    void startIdentifyDev();
    void beginIdentifySetupOrFallback();
    void startRefreshRead();
    void beginRefreshManage();
    void applyInput(Reading &r, const PdSnapshot &pd);
    void beginRampReadback(FsmPhase nextPhase);
    void finishRampReadback(bool fromRampTimer);
    void publishRefresh();
    void publishRampUpdate();
    void startArmGauge();
    void beginEndPdInput();
    void beginRequestApply();
    void beginRampStep();
    void cancelRamp();
    void reportAsFoundLine(const uint8_t found[11]);
    void stats(const Reading &r, const PdSnapshot &pd);
    static IOReturn requestAction(OSObject *owner, void *dict, void *, void *, void *);
    IOReturn request(const OSDictionary *dict);
#if SWITCH_IPSW_KIND_24B119
    bool takeStored(const OSDictionary *dict);
    void publishStored();
    void applyRestored(uint64_t date, OSDictionary *limit);
    static void saveStoredWorker(thread_call_param_t owner, thread_call_param_t);
#endif
    void setKey(const char *key, OSObject *value);
    void setKeyNumber(const char *key, int64_t value);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
#if SWITCH_IPSW_KIND_24B119
    void restoreStored();
#endif

    IOWorkLoop *getWorkLoop() const override
    {
        return loop;
    }

    void signalChargerReady();
    void sleep(bool entering);
    void flushNvram();
    void shutdown();
    int preparePdInput(const SwitchPDState &current);
};

OSDefineMetaClassAndStructors(SwitchBattery, SWITCH_BATTERY_SUPER);

namespace {
void notifyChargerReady()
{
    if (SwitchBattery *b = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        b->signalChargerReady();
}
}  // namespace

void SwitchBattery::signalChargerReady()
{
    if (chargerReadySignal)
        chargerReadySignal->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchBattery::setKey(const char *key, OSObject *value)
{
    if (const OSSymbol *symbol = OSSymbol::withCString(key)) {
        setPSProperty(symbol, value);
        symbol->release();
    }
}

void SwitchBattery::publishSerial()
{
    static const char kAlphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    uint8_t digest[32];
    if (serialPublished || !native_aks_device_digest("Switch battery serial", digest))
        return;
    char serial[18];
    for (size_t i = 0; i < 17; ++i)
        serial[i] = kAlphabet[digest[i] % (sizeof(kAlphabet) - 1)];
    serial[17] = '\0';
    if (OSString *value = OSString::withCString(serial)) {
        setKey(kIOPMPSSerialKey, value);
        serialString = value;
        serialPublished = true;
    }
}

void SwitchBattery::setKeyNumber(const char *key, int64_t value)
{
    if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(value), 32)) {
        setKey(key, n);
        n->release();
    }
}

void SwitchBattery::i2cCallback(void *ctx, int status)
{
    auto *self = static_cast<SwitchBattery *>(ctx);
    self->i2cFlight.complete(status, self->i2cDone);
}

bool SwitchBattery::submitRead(uint8_t addr, uint8_t reg, void *dst, size_t len)
{
    if (addr != kGauge && addr != kCharger) {
        stepErr = TEGRA_I2C_EINVAL;
        return false;
    }
    i2cFlight.begin();
    const int err = tegra_i2c_read_async(kBus, &i2cReq, addr, reg, dst, len, &SwitchBattery::i2cCallback, this);
    if (err) {
        i2cFlight.abort();
        stepErr = err;
        return false;
    }
    return true;
}

bool SwitchBattery::submitWrite(uint8_t addr, uint8_t reg, const void *src, size_t len)
{
    if (addr != kGauge && addr != kCharger) {
        stepErr = TEGRA_I2C_EINVAL;
        return false;
    }
    i2cFlight.begin();
    const int err = tegra_i2c_write_async(kBus, &i2cReq, addr, reg, src, len, &SwitchBattery::i2cCallback, this);
    if (err) {
        i2cFlight.abort();
        stepErr = err;
        return false;
    }
    return true;
}

void SwitchBattery::drainI2c()
{
    if (!i2cFlight.drainTimeoutMs(500))
        IOLog("SwitchBattery: I2C transfer still in flight after 500 ms\n");
}

bool SwitchBattery::acquireChargerForPhase()
{
    if (chargerTokenHeld)
        return true;
    if (tryAcquireChargerAsync()) {
        chargerTokenHeld = true;
        return true;
    }
    waitingForCharger = true;
    return false;
}

void SwitchBattery::releaseChargerToken()
{
    if (!chargerTokenHeld)
        return;
    chargerTokenHeld = false;
    releaseCharger();
}

void SwitchBattery::resetSteps()
{
    stepCount = 0;
    stepIdx = 0;
    stepSub = 0;
    stepErr = 0;
}

void SwitchBattery::addStep(const I2cStep &s)
{
    if (stepCount >= kMaxSteps)
        panic("SwitchBattery: I2C step queue overflow");
    steps[stepCount++] = s;
}

void SwitchBattery::queueRead(uint8_t addr, uint8_t reg, uint8_t *dst, uint8_t len, bool updateFaults)
{
    I2cStep s = {};
    s.kind = StepKind::Read;
    s.addr = addr;
    s.reg = reg;
    s.dst = dst;
    s.len = len;
    s.updateFaults = updateFaults;
    addStep(s);
}

void SwitchBattery::queueWrite(uint8_t addr, uint8_t reg, const uint8_t *data, uint8_t len, bool ignoreErr)
{
    I2cStep s = {};
    s.kind = StepKind::Write;
    s.addr = addr;
    s.reg = reg;
    s.len = len;
    s.ignoreErr = ignoreErr;
    for (unsigned i = 0; i < len && i < sizeof(s.tx); ++i)
        s.tx[i] = data[i];
    addStep(s);
}

void SwitchBattery::queueGaugeWrite(uint8_t reg, uint16_t value)
{
    const uint8_t b[2] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8)};
    queueWrite(kGauge, reg, b, 2);
}

void SwitchBattery::queueChargerUpdate(uint8_t reg, uint8_t mask, uint8_t value, bool ignoreErr)
{
    I2cStep s = {};
    s.kind = StepKind::ChargerRmw;
    s.addr = kCharger;
    s.reg = reg;
    s.mask = mask;
    s.val = value;
    s.ignoreErr = ignoreErr;
    addStep(s);
}

void SwitchBattery::queueWriteCharger(const charge::Decision &d)
{
    const charge::ChargerSetting s = charge::chargerSetting(d);
    queueChargerUpdate(bq::TerminationTimer, charge::kReg05Mask, s.reg05);
    queueChargerUpdate(bq::ChargeCurrent, bq::kIchgMask | bq::kForce20Pct, s.reg02);
    queueChargerUpdate(bq::PreChargeTermination, 0xff, s.reg03);
    queueChargerUpdate(bq::ChargeVoltage, bq::kVregMask, s.reg04);
    queueChargerUpdate(bq::IrThermal, charge::kReg06Mask, s.reg06);
    queueChargerUpdate(bq::InputSource, bq::kVindpmMask, charge::kReg00Vindpm);
}

void SwitchBattery::queueWatchdog()
{
    I2cStep s = {};
    s.kind = StepKind::Watchdog;
    s.addr = kCharger;
    s.reg = bq::TerminationTimer;
    addStep(s);
}

void SwitchBattery::queueReg01(const bool *chargeAllowed, const bool *managedVal, bool record, bool ignoreErr)
{
    I2cStep s = {};
    s.kind = StepKind::Reg01;
    s.addr = kCharger;
    s.reg = bq::PowerOnConfig;
    if (chargeAllowed) {
        s.hasCharge = true;
        s.chargeVal = *chargeAllowed;
    }
    if (managedVal) {
        s.hasManaged = true;
        s.managedVal = *managedVal;
    }
    s.recordReg01 = record;
    s.ignoreErr = ignoreErr;
    addStep(s);
}

void SwitchBattery::queueApplySteps(const charge::Decision &from, const charge::Decision &next)
{
    const charge::ChargerSetting s = charge::chargerSetting(next);
    const bool charges = next.charge;
    if (!charge::raises(from, next)) {
        queueReg01(&charges, nullptr, false);
        queueChargerUpdate(bq::ChargeCurrent, bq::kIchgMask | bq::kForce20Pct, s.reg02);
        queueChargerUpdate(bq::ChargeVoltage, bq::kVregMask, s.reg04);
    } else {
        queueChargerUpdate(bq::ChargeVoltage, bq::kVregMask, s.reg04);
        queueChargerUpdate(bq::ChargeCurrent, bq::kIchgMask | bq::kForce20Pct, s.reg02);
        queueReg01(&charges, nullptr, false);
    }
}

void SwitchBattery::startSteps()
{
    stepIdx = 0;
    stepSub = 0;
    stepErr = 0;
    advanceStep();
}

void SwitchBattery::advanceStep()
{
    while (stepIdx < stepCount) {
        const I2cStep &s = steps[stepIdx];
        switch (s.kind) {
        case StepKind::Read:
            if (submitRead(s.addr, s.reg, s.dst, s.len))
                return;
            break;
        case StepKind::Write:
            if (submitWrite(s.addr, s.reg, s.tx, s.len))
                return;
            break;
        case StepKind::ChargerRmw:
            if (submitRead(kCharger, s.reg, stepScratch, 1))
                return;
            break;
        case StepKind::Watchdog:
            if (gManaged && !__atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE)) {
                ++stepIdx;
                stepSub = 0;
                continue;
            }
            if (submitRead(kCharger, bq::TerminationTimer, stepScratch, 1))
                return;
            break;
        case StepKind::Reg01:
            if (s.hasCharge)
                gChargeAllowed = s.chargeVal;
            if (s.hasManaged)
                gManaged = s.managedVal;
            if (gManaged && !__atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE)) {
                stepSub = 2;
                if (submitRead(kCharger, bq::PowerOnConfig, stepScratch, 1))
                    return;
            } else {
                stepSub = 0;
                if (submitRead(kCharger, bq::TerminationTimer, stepScratch, 1))
                    return;
            }
            break;
        case StepKind::GaugeAlertsOn:
            if (submitRead(kGauge, Config, stepScratch, 2))
                return;
            break;
        case StepKind::GaugeClearAlert:
            if (submitRead(kGauge, Status, stepScratch, 2))
                return;
            break;
        }
        if (s.ignoreErr) {
            ++stepIdx;
            stepSub = 0;
            continue;
        }
        onPhaseComplete();
        return;
    }
    onPhaseComplete();
}

void SwitchBattery::i2cDoneFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchBattery, owner);
    if (!self || self->phase == FsmPhase::Idle)
        return;
    if (self->asleep) {
        self->releaseChargerToken();
        self->phase = FsmPhase::Idle;
        return;
    }
    const int status = self->i2cFlight.status();
    const I2cStep &s = self->steps[self->stepIdx];
    if (status != TEGRA_I2C_OK) {
        if (!s.ignoreErr) {
            self->stepErr = status;
            self->onPhaseComplete();
            return;
        }
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    }
    switch (s.kind) {
    case StepKind::Read:
        if (s.updateFaults && s.dst)
            __atomic_fetch_or(&gFaultsSeen, *s.dst, __ATOMIC_ACQ_REL);
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    case StepKind::Write:
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    case StepKind::ChargerRmw:
        if (self->stepSub == 0) {
            const uint8_t cur = self->stepScratch[0];
            const unsigned bits = s.mask;
            const uint8_t next = static_cast<uint8_t>((cur & ~bits) | (s.val & bits));
            if (next != cur) {
                self->stepSub = 1;
                if (self->submitWrite(kCharger, s.reg, &next, 1))
                    return;
                if (!s.ignoreErr) {
                    self->onPhaseComplete();
                    return;
                }
            }
        }
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    case StepKind::Watchdog:
        if (self->stepSub == 0) {
            uint8_t next = self->stepScratch[0];
            if (watchdogNeedsWrite(self->stepScratch[0], &next)) {
                self->stepSub = 1;
                if (self->submitWrite(kCharger, bq::TerminationTimer, &next, 1))
                    return;
                if (!s.ignoreErr) {
                    self->onPhaseComplete();
                    return;
                }
            } else {
                watchdogFinishWrite();
            }
        } else {
            watchdogFinishWrite();
        }
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    case StepKind::Reg01:
        if (self->stepSub == 0) {
            uint8_t next = self->stepScratch[0];
            if (watchdogNeedsWrite(self->stepScratch[0], &next)) {
                self->stepSub = 1;
                if (self->submitWrite(kCharger, bq::TerminationTimer, &next, 1))
                    return;
                if (!s.ignoreErr) {
                    self->onPhaseComplete();
                    return;
                }
            } else {
                watchdogFinishWrite();
                self->stepSub = 2;
                if (self->submitRead(kCharger, bq::PowerOnConfig, self->stepScratch, 1))
                    return;
                if (!s.ignoreErr) {
                    self->onPhaseComplete();
                    return;
                }
            }
        } else if (self->stepSub == 1) {
            watchdogFinishWrite();
            self->stepSub = 2;
            if (self->submitRead(kCharger, bq::PowerOnConfig, self->stepScratch, 1))
                return;
            if (!s.ignoreErr) {
                self->onPhaseComplete();
                return;
            }
        } else if (self->stepSub == 2) {
            const uint8_t cur = self->stepScratch[0];
            const uint8_t next = reg01Desired(cur);
            if (s.recordReg01) {
                self->lastReg01Was = cur;
                self->lastReg01Now = next;
                self->lastReg01Boosting = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
            }
            if (next != cur) {
                self->stepSub = 3;
                if (self->submitWrite(kCharger, bq::PowerOnConfig, &next, 1))
                    return;
                if (!s.ignoreErr) {
                    self->onPhaseComplete();
                    return;
                }
            }
        }
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    case StepKind::GaugeAlertsOn:
        if (self->stepSub == 0) {
            const uint16_t cfg = le16(self->stepScratch);
            if ((static_cast<unsigned>(cfg) & kConfigAlerts) != kConfigAlerts) {
                const uint16_t val = static_cast<uint16_t>(static_cast<unsigned>(cfg) | kConfigAlerts);
                const uint8_t b[2] = {static_cast<uint8_t>(val), static_cast<uint8_t>(val >> 8)};
                self->stepSub = 1;
                if (self->submitWrite(kGauge, Config, b, 2))
                    return;
                self->onPhaseComplete();
                return;
            }
        }
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    case StepKind::GaugeClearAlert:
        if (self->stepSub == 0) {
            const uint16_t st = le16(self->stepScratch);
            if (st & ~kStatusKeep) {
                const uint16_t val = static_cast<uint16_t>(st & kStatusKeep);
                const uint8_t b[2] = {static_cast<uint8_t>(val), static_cast<uint8_t>(val >> 8)};
                self->stepSub = 1;
                if (self->submitWrite(kGauge, Status, b, 2))
                    return;
                self->onPhaseComplete();
                return;
            }
        }
        ++self->stepIdx;
        self->stepSub = 0;
        self->advanceStep();
        return;
    }
}

void SwitchBattery::cancelRamp()
{
    rampActive = false;
    needRampStep = false;
    if (rampTimer)
        rampTimer->cancelTimeout();
}

void SwitchBattery::kickFsm()
{
    if (asleep || phase != FsmPhase::Idle)
        return;
    if (needEndPd) {
        if (!acquireChargerForPhase())
            return;
        needEndPd = false;
        beginEndPdInput();
        return;
    }
    if (needRequestApply) {
        if (!acquireChargerForPhase())
            return;
        needRequestApply = false;
        beginRequestApply();
        return;
    }
    if (needRampStep) {
        if (!rampActive) {
            needRampStep = false;
        } else {
            if (!acquireChargerForPhase())
                return;
            needRampStep = false;
            beginRampStep();
            return;
        }
    }
    if (needRefresh) {
        needRefresh = false;
        if (!__atomic_load_n(&published, __ATOMIC_ACQUIRE)) {
            startIdentifyDev();
        } else {
            ++refreshes;
            startRefreshRead();
        }
    }
}

void SwitchBattery::chargerReadyFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchBattery, owner);
    if (!self || self->asleep || !self->waitingForCharger)
        return;
    self->waitingForCharger = false;
    if (self->phase == FsmPhase::IdentifyTemp) {
        self->beginIdentifySetupOrFallback();
        return;
    }
    if (self->phase == FsmPhase::IdentifyStartMode) {
        if (!self->acquireChargerForPhase())
            return;
        self->resetSteps();
        self->queueReg01(nullptr, nullptr, true);
        self->startSteps();
        return;
    }
    if (self->phase == FsmPhase::RefreshRead) {
        self->beginRefreshManage();
        return;
    }
    self->kickFsm();
}

void SwitchBattery::beginIdentifySetupOrFallback()
{
    if (!acquireChargerForPhase())
        return;
    if (idTempErr) {
        __builtin_memset(setupNow, 0, sizeof(setupNow));
        rampWriteErr = idTempErr;
        phase = FsmPhase::IdentifyFallback;
        resetSteps();
        for (uint8_t reg = bq::ChargeCurrent; reg <= bq::IrThermal; ++reg)
            queueWrite(kCharger, reg, &idFound[reg], 1, true);
        queueChargerUpdate(bq::InputSource, bq::kVindpmMask, idFound[bq::InputSource], true);
        const bool allowed = decision.charge;
        const bool no = false;
        queueReg01(&allowed, &no, true, true);
        queueChargerUpdate(bq::PowerOnConfig, bq::kSysMinMask, idFound[bq::PowerOnConfig], true);
        startSteps();
        return;
    }
    phase = FsmPhase::IdentifySetup;
    __builtin_memset(setupNow, 0, sizeof(setupNow));
    resetSteps();
    queueWriteCharger(decision);
    const bool charges = decision.charge;
    const bool yes = true;
    queueReg01(&charges, &yes, true);
    queueRead(kCharger, bq::InputSource, setupNow, 9);
    queueRead(kCharger, bq::Fault, &setupFaults[0], 1, true);
    queueRead(kCharger, bq::Fault, &setupFaults[1], 1, true);
    startSteps();
}

void SwitchBattery::reportAsFoundLine(const uint8_t found[11])
{
    static const char *const kVbus[] = {"none", "USB host", "adapter", "OTG"};
    static const char *const kCharge[] = {"not charging", "pre-charge", "fast charge", "done"};
    const uint8_t now = found[9];
    const uint8_t latched = found[10];
    IOLog("SwitchBattery: BQ24193 as found: REG00-09 %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x/%02x: input "
          "limit %u mA%s, VINDPM %u mV, ICHG %u mA%s, VREG %u mV, watchdog %u s, safety timer %s, VBUS %s%s%s, %s, %s "
          "mode\n",
          found[0], found[1], found[2], found[3], found[4], found[5], found[6], found[7], found[8], latched, now,
          bq::decodeInputLimit(found[0]), (found[0] & bq::kHiZ) ? " (Hi-Z)" : "", bq::decodeInputVoltage(found[0]),
          bq::decodeChargeCurrent(found[2]), (found[2] & bq::kForce20Pct) ? " (20 %)" : "",
          bq::decodeChargeVoltage(found[4]), bq::watchdogSeconds(found[5]), (found[5] & bq::kEnTimer) ? "on" : "off",
          kVbus[bq::vbusStat(found[8])], (found[8] & bq::kPowerGood) ? ", power good" : "",
          (found[8] & bq::kDpm) ? ", in DPM" : "", kCharge[bq::chargeStat(found[8])],
          ((static_cast<unsigned>(latched) | now) & bq::kFaultWatchdog) ? "default" : "host");
}

void SwitchBattery::startIdentifyDev()
{
    phase = FsmPhase::IdentifyDev;
    idDev[0] = idDev[1] = 0;
    idVendor = 0;
    resetSteps();
    queueRead(kGauge, DevName, idDev, 2);
    queueRead(kCharger, bq::VendorPart, &idVendor, 1);
    startSteps();
}

void SwitchBattery::startRefreshRead()
{
    phase = FsmPhase::RefreshRead;
    curReading = {};
    resetSteps();
    for (unsigned i = 0; i < 10; ++i)
        queueRead(kGauge, kGaugeReadRegs[i], gaugeBuf[i], 2);
    queueRead(kCharger, bq::InputSource, curReading.charger, 9);
    queueRead(kCharger, bq::Fault, &refreshFaults[0], 1, true);
    queueRead(kCharger, bq::Fault, &refreshFaults[1], 1, true);
    startSteps();
}

void SwitchBattery::beginRefreshManage()
{
    const bool pdBlocked = __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE);
    const bool applied = __atomic_load_n(&appliedPd, __ATOMIC_ACQUIRE);
    const bool needInput =
        managed || pdBlocked || (applied && (!curPd.inputLimit || (curReading.charger[bq::InputSource] & bq::kHiZ)));
    if (!managed && !zoneControl && !needInput) {
        publishRefresh();
        startArmGauge();
        return;
    }
    if (!acquireChargerForPhase())
        return;
    phase = FsmPhase::RefreshManage;
    boosting = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    manageZoneChanged = false;
    manageLogReg01 = false;
    followZoneChanged = false;
    inputHiZChanged = false;
    inputDirectReadback = false;
    resetSteps();

    if (managed) {
        if ((curReading.fault & bq::kFaultWatchdog) || !chargerMatches(curReading.charger, decision)) {
            if (++lostInARow > kLostLimit) {
                const bool allowed = decision.charge;
                const bool no = false;
                queueReg01(&allowed, &no, false);
                managed = false;
                IOLog("SwitchBattery: charger keeps losing its settings (REG00-06 %02x %02x %02x %02x %02x %02x %02x, "
                      "REG09 %#x): left alone from now but for charging on/off by temperature\n",
                      curReading.charger[0], curReading.charger[1], curReading.charger[2], curReading.charger[3],
                      curReading.charger[4], curReading.charger[5], curReading.charger[6], curReading.fault);
            } else {
                IOLog("SwitchBattery: charger settings lost (REG00-06 %02x %02x %02x %02x %02x %02x %02x, REG09 %#x): "
                      "set again\n",
                      curReading.charger[0], curReading.charger[1], curReading.charger[2], curReading.charger[3],
                      curReading.charger[4], curReading.charger[5], curReading.charger[6], curReading.fault);
                queueWriteCharger(decision);
                statsDue = true;
            }
        } else {
            lostInARow = 0;
        }
        if (managed) {
            const charge::Zone next = charge::nextZone(zone, curReading.centiCelsius);
            if (next != zone) {
                const charge::Zone from = zone;
                zone = next;
                snprintf(manageApplyWhy, sizeof(manageApplyWhy), "%s -> %s", charge::zoneName(from),
                         charge::zoneName(next));
                const charge::Decision prev = decision;
                decision = charge::decide(zone, requests);
                manageApplyDecision = decision;
                manageZoneChanged = true;
                queueApplySteps(prev, decision);
                statsDue = true;
            }
            queueReg01(nullptr, nullptr, true);
            manageLogReg01 = true;
        }
    } else if (zoneControl) {
        const charge::Zone next = charge::nextZone(zone, curReading.centiCelsius);
        decision = charge::decide(next, requests);
        const bool charges = decision.charge;
        queueReg01(&charges, nullptr, false);
        if (next != zone) {
            followZoneFrom = zone;
            zone = next;
            followZoneChanged = true;
            statsDue = true;
        }
    }

    const bool doInput =
        managed || pdBlocked || (applied && (!curPd.inputLimit || (curReading.charger[bq::InputSource] & bq::kHiZ)));
    if (doInput)
        applyInput(curReading, curPd);

    if (zoneControl && !inputDirectReadback)
        queueRead(kCharger, bq::SystemStatus, &curReading.charger[bq::SystemStatus], 1);

    startSteps();
}

void SwitchBattery::applyInput(Reading &r, const PdSnapshot &pd)
{
    const uint8_t reg00 = r.charger[bq::InputSource];
    const bool hiZ = (reg00 & bq::kHiZ) != 0;
    const bool pdBlocked = __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE);
    if (requests.inflowDisabled || (pdBlocked && !pd.inputLimit)) {
        cancelRamp();
        const bool watchdogNeedsOff = pdBlocked && (r.charger[bq::TerminationTimer] & bq::kWatchdogMask);
        if (!boosting && (!hiZ || watchdogNeedsOff)) {
            if (pdBlocked)
                queueWatchdog();
            queueChargerUpdate(bq::InputSource, bq::kHiZ, bq::kHiZ);
            inputHiZChanged = true;
            inputHiZHadHiZ = hiZ;
            inputHiZForPd = pdBlocked;
        }
        return;
    }
    if (boosting || (!(r.charger[bq::SystemStatus] & bq::kPowerGood) && !hiZ)) {
        if (boosting)
            cancelRamp();
        return;
    }
    const unsigned found = bq::decodeInputLimit(reg00);
    unsigned target = found;
    const char *why = "the charger's own detection";
    if (pd.inputLimit) {
        target = pd.inputLimit;
        why = "USB-PD contract";
        __atomic_store_n(&appliedPd, true, __ATOMIC_RELEASE);
    } else if (__atomic_load_n(&appliedPd, __ATOMIC_ACQUIRE)) {
        target = charge::kUnknownSourceMA;
        why = "USB-PD contract withdrawn";
    } else if (pd.pdSource) {
        target = charge::kUnknownSourceMA;
        why = "USB-PD source without our contract";
    } else if (hiZ) {
        target = charge::kUnknownSourceMA;
        why = "out of Hi-Z, unknown source";
    } else if (target < charge::kUnknownSourceMA) {
        target = charge::kUnknownSourceMA;
        why = "the charger's own detection, raised to 500 mA";
    }
    const uint8_t want = bq::encodeInputLimit(target);
    if ((reg00 & bq::kIinlimMask) == want && !hiZ) {
        cancelRamp();
        if (pd.inputLimit) {
            if (pdBlocked) {
                __atomic_store_n(&gPdInputBlocked, false, __ATOMIC_RELEASE);
                if (!requests.inflowDisabled)
                    queueWatchdog();
            }
        } else {
            __atomic_store_n(&appliedPd, false, __ATOMIC_RELEASE);
        }
        return;
    }
    uint8_t step = reg00 & bq::kIinlimMask;
    const uint8_t floor = bq::encodeInputLimit(charge::kUnknownSourceMA);
    if (want > step && step < floor)
        step = floor;
    if (want < step)
        step = want;

    rampReg00 = reg00;
    rampFound = found;
    rampHadHiZ = hiZ;
    rampWant = want;
    rampStep = step;
    rampWhy = why;
    rampPd = pd;
    rampActive = true;
    const unsigned keepHiZ = pdBlocked && step != want ? bq::kHiZ : 0;
    const uint8_t next = static_cast<uint8_t>((reg00 & ~(bq::kHiZ | bq::kIinlimMask)) | keepHiZ | step);
    queueChargerUpdate(bq::InputSource, bq::kHiZ | bq::kIinlimMask, static_cast<uint8_t>(keepHiZ | step));
    rampReg00 = next;
    if (step >= want) {
        inputDirectReadback = true;
    } else {
        rampStep = static_cast<uint8_t>(step + 1);
        rampTimer->setTimeoutMS(1);
    }
}

void SwitchBattery::beginRampReadback(FsmPhase nextPhase)
{
    phase = nextPhase;
    readbackReg00 = 0;
    readbackReg02 = 0;
    readbackReg08 = curReading.charger[bq::SystemStatus];
    resetSteps();
    if (!rampWriteErr) {
        if (rampPd.inputLimit) {
            if (__atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&gPdInputBlocked, false, __ATOMIC_RELEASE);
                if (!requests.inflowDisabled)
                    queueWatchdog();
            }
        } else {
            __atomic_store_n(&appliedPd, false, __ATOMIC_RELEASE);
        }
    }
    queueRead(kCharger, bq::InputSource, &readbackReg00, 1);
    queueRead(kCharger, bq::ChargeCurrent, &readbackReg02, 1);
    if (zoneControl || nextPhase == FsmPhase::RampReadback)
        queueRead(kCharger, bq::SystemStatus, &readbackReg08, 1);
    startSteps();
}

void SwitchBattery::finishRampReadback(bool fromRampTimer)
{
    const int readErr = stepErr;
    curReading.charger[bq::InputSource] = readErr ? rampReg00 : readbackReg00;
    if (!readErr) {
        curReading.charger[bq::ChargeCurrent] = readbackReg02;
        curReading.charger[bq::SystemStatus] = readbackReg08;
    }
    char contract[40] = "";
    if (rampPd.inputLimit)
        snprintf(contract, sizeof(contract), " %u mV", rampPd.millivolts);
    IOLog("SwitchBattery: input limit %u mA (was %u mA%s): %s%s; read back REG00 %#04x (IINLIM %u mA, VINDPM %u mV%s) "
          "REG02 %#04x (ICHG %u mA)%s%s\n",
          bq::decodeInputLimit(rampWant), rampFound, rampHadHiZ ? ", Hi-Z" : "", rampWhy ? rampWhy : "", contract,
          readbackReg00, bq::decodeInputLimit(readbackReg00), bq::decodeInputVoltage(readbackReg00),
          (readbackReg00 & bq::kHiZ) ? ", Hi-Z" : "", readbackReg02, bq::decodeChargeCurrent(readbackReg02),
          (!readErr && (readbackReg00 & (bq::kHiZ | bq::kIinlimMask)) != rampWant) ? ": NOT what was written" : "",
          rampWriteErr || readErr ? " (I2C error)" : "");
    rampActive = false;
    statsDue = true;
    releaseChargerToken();
    if (fromRampTimer) {
        publishRampUpdate();
#if SWITCH_STATS_POWER
        stats(curReading, rampPd);
        statsDue = false;
#else
        if (curReading.fault)
            stats(curReading, rampPd);
#endif
        phase = FsmPhase::Idle;
        kickFsm();
    } else {
        publishRefresh();
        startArmGauge();
    }
}

void SwitchBattery::beginRampStep()
{
    const PdSnapshot livePd = unpackPd(__atomic_load_n(&pdWord, __ATOMIC_ACQUIRE));
    const bool pdBlocked = __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE);
    const bool boostNow = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    if (!rampActive || requests.inflowDisabled || boostNow || (pdBlocked && !livePd.inputLimit) ||
        livePd.inputLimit != rampPd.inputLimit) {
        cancelRamp();
        releaseChargerToken();
        phase = FsmPhase::Idle;
        kickFsm();
        return;
    }
    phase = FsmPhase::RampStep;
    const uint8_t step = rampStep;
    const unsigned keepHiZ = pdBlocked && step != rampWant ? bq::kHiZ : 0;
    rampReg00 = static_cast<uint8_t>((rampReg00 & ~(bq::kHiZ | bq::kIinlimMask)) | keepHiZ | step);
    resetSteps();
    queueChargerUpdate(bq::InputSource, bq::kHiZ | bq::kIinlimMask, static_cast<uint8_t>(keepHiZ | step));
    startSteps();
}

void SwitchBattery::beginEndPdInput()
{
    const bool wasBlocked = __atomic_load_n(&gPdInputBlocked, __ATOMIC_ACQUIRE);
    const bool wasApplied = __atomic_load_n(&appliedPd, __ATOMIC_ACQUIRE);
    if (!wasBlocked && !wasApplied) {
        releaseChargerToken();
        phase = FsmPhase::Idle;
        kickFsm();
        return;
    }
    phase = FsmPhase::EndPdInput;
    __atomic_store_n(&gPdInputBlocked, false, __ATOMIC_RELEASE);
    const bool boostNow = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    endPdResetApplied = !requests.inflowDisabled || boostNow;
    resetSteps();
    if (endPdResetApplied)
        queueChargerUpdate(bq::InputSource, bq::kHiZ | bq::kIinlimMask, bq::encodeInputLimit(charge::kUnknownSourceMA));
    if (!requests.inflowDisabled)
        queueWatchdog();
    startSteps();
}

void SwitchBattery::beginRequestApply()
{
    phase = FsmPhase::RequestApply;
    resetSteps();
    if (reqApplyManaged) {
        queueApplySteps(reqApplyFrom, reqApplyNext);
    } else {
        const bool charges = reqApplyNext.charge;
        queueReg01(&charges, nullptr, false);
    }
    startSteps();
}

void SwitchBattery::publishRampUpdate()
{
    Reading &r = curReading;
    statusFields(&r);
    const bool inflowOff = (zoneControl && requests.inflowDisabled) || (r.charger[bq::InputSource] & bq::kHiZ);
    const bool charging = r.charging && !inflowOff;
    const bool powerIn = r.external && !inflowOff;
    setExternalConnected(powerIn);
    if (__atomic_exchange_n(&gPowerIn, powerIn, __ATOMIC_RELEASE) != powerIn)
        switch_thermal_dock_changed();
    setExternalChargeCapable(powerIn);
    setIsCharging(charging);
    const bool rawExternal =
        r.external || (inflowOff && rampPd.plugged && !__atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE));
    setKey("AppleRawExternalConnected", rawExternal ? kOSBooleanTrue : kOSBooleanFalse);
    const uint32_t notCharging = zoneControl && r.external && !charging ? decision.notChargingReason : 0;
    setKeyNumber("NotChargingReason", notCharging);
    charge::Decision shown = decision;
    shown.notChargingReason = notCharging;
    if (OSDictionary *data = chargerData(shown, r.charger[bq::InputSource], charging)) {
        setKey("ChargerData", data);
        data->release();
    }
    if (OSDictionary *adapter =
            adapterDetails(r.external, r.charger[bq::InputSource], r.charger[bq::SystemStatus], rampPd)) {
        setKey(kIOPMPSAdapterDetailsKey, adapter);
        adapter->release();
    }
    updateStatus();
}

void SwitchBattery::publishRefresh()
{
    Reading &r = curReading;
    statusFields(&r);
    if (__atomic_load_n(&published, __ATOMIC_ACQUIRE) && r.external && !wasExternal)
        switch_wake_event(SWITCH_WAKE_POWER_IN);
    wasExternal = r.external;
    const bool inflowOff = (zoneControl && requests.inflowDisabled) || (r.charger[bq::InputSource] & bq::kHiZ);
    const bool charging = r.charging && !inflowOff;
    setBatteryInstalled(true);
    setExternalConnected(r.external && !inflowOff);
    const bool powerIn = r.external && !inflowOff;
    if (__atomic_exchange_n(&gPowerIn, powerIn, __ATOMIC_RELEASE) != powerIn)
        switch_thermal_dock_changed();
    setExternalChargeCapable(r.external && !inflowOff);
    setIsCharging(charging);
    const bool critical =
        !r.external && (r.percent <= kCriticalPercent || (r.millivolts > 0 && r.millivolts <= kCriticalMilliVolts));
    setAtCriticalLevel(critical);
    const bool emcBoostOk = switch_emc_battery_boost_safe(emcBoostAllowed, r.external, r.percent, r.millivolts);
    if (!emcBoostPublished || emcBoostOk != emcBoostAllowed) {
        emcBoostAllowed = emcBoostOk;
        emcBoostPublished = true;
        switch_emc_set_battery_boost_allowed(emcBoostOk);
    }
    setCurrentCapacity(r.percent);
    setMaxCapacity(100);
    setVoltage(r.millivolts);
    setAmperage(r.avgMilliamps);
    __atomic_store_n(&gBatteryExternal, r.external, __ATOMIC_RELAXED);
    __atomic_store_n(&gBatteryAvgMa, r.avgMilliamps, __ATOMIC_RELAXED);
    storeGauge(r.qh, r.avgMilliamps, r.milliamps, r.millivolts);
    setCycleCount(r.cycles);
    setKey(kIOPMFullyChargedKey, r.full ? kOSBooleanTrue : kOSBooleanFalse);
    const bool rawExternal =
        r.external || (inflowOff && curPd.plugged && !__atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE));
    setKey("AppleRawExternalConnected", rawExternal ? kOSBooleanTrue : kOSBooleanFalse);
    const uint32_t notCharging = zoneControl && r.external && !charging ? decision.notChargingReason : 0;
    setKeyNumber("NotChargingReason", notCharging);
    setKeyNumber("ChargingOverride", zoneControl ? decision.chargingOverride : 0);
    setKeyNumber("AppleChargeRateLimitIndex", requests.thermalLimitIndex);
    charge::Decision shown = decision;
    shown.notChargingReason = notCharging;
    if (OSDictionary *data = chargerData(shown, r.charger[bq::InputSource], charging)) {
        setKey("ChargerData", data);
        data->release();
    }
    publishSerial();
    setKeyNumber("InstantAmperage", r.milliamps);
    setKeyNumber(kIOPMPSBatteryTemperatureKey, r.centiCelsius);
    setKeyNumber(kIOPMPSDesignCapacityKey, r.designCapacity);
    setKeyNumber("NominalChargeCapacity", r.fullCapacity);
    setKeyNumber("AppleRawCurrentCapacity", r.rawCapacity);
    setKeyNumber("AppleRawMaxCapacity", r.fullCapacity);
    if (OSDictionary *adapter =
            adapterDetails(r.external, r.charger[bq::InputSource], r.charger[bq::SystemStatus], curPd)) {
        setKey(kIOPMPSAdapterDetailsKey, adapter);
        adapter->release();
    }
#if SWITCH_IPSW_KIND_24B119
    packReading = {r.rawCapacity,  r.fullCapacity, r.designCapacity, static_cast<int>(r.millivolts),
                   r.avgMilliamps, r.milliamps,    r.chargeAccum,    r.centiCelsius,
                   r.cycles,       r.percent,      r.full,           dateOfFirstUse};
    if (pack)
        pack->update(packReading, serialString);
    const uint64_t now = calendarSeconds();
    updateTime = updateTime < now ? now : updateTime + 1;
    if (OSNumber *n = OSNumber::withNumber(updateTime, 64)) {
        setKey("UpdateTime", n);
        n->release();
    }
    setKeyNumber("BatteryPackCount", 1);
#endif
    updateStatus();
    if (!__atomic_load_n(&published, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&published, true, __ATOMIC_RELEASE);
#if SWITCH_IPSW_KIND_24B119
        pack = AppleSmartBatteryPack::publish(this, packReading, serialString);
#endif
        registerService();
        IOLog("SwitchBattery: started\n");
    }
    armRefreshTimer(timer, kRefreshMS);
}

void SwitchBattery::startArmGauge()
{
    phase = FsmPhase::RefreshArmGauge;
    const uint16_t around = switch_max17050_talrt(curReading.milliCelsius);
    const uint16_t window =
        zoneControl ? charge::intersectWindows(charge::temperatureWindow(zone, curReading.centiCelsius), around)
                    : around;
    const unsigned pct = curReading.rawPercent;
    resetSteps();
    queueGaugeWrite(SAlrtTh, static_cast<uint16_t>((pct + 1) << 8 | (pct > 1 ? pct - 1 : 0)));
    queueGaugeWrite(VAlrtTh, 0xff00);
    queueGaugeWrite(TAlrtTh, window);
    I2cStep alertsOn = {};
    alertsOn.kind = StepKind::GaugeAlertsOn;
    addStep(alertsOn);
    I2cStep clearAlert = {};
    clearAlert.kind = StepKind::GaugeClearAlert;
    addStep(clearAlert);
    startSteps();
}

void SwitchBattery::onPhaseComplete()
{
    switch (phase) {
    case FsmPhase::IdentifyDev:
        if (!stepErr && le16(idDev) == 0x00ac && idVendor == 0x2f) {
            phase = FsmPhase::IdentifyFound;
            __builtin_memset(idFound, 0, sizeof(idFound));
            resetSteps();
            queueRead(kCharger, bq::InputSource, idFound, 9);
            queueRead(kCharger, bq::Fault, &idFound[10], 1, true);
            queueRead(kCharger, bq::Fault, &idFound[9], 1, true);
            startSteps();
            return;
        }
        if (!reportedFailure) {
            IOLog("SwitchBattery: MAX17050/BQ24193 not found on I2C1 (err %d, dev 0x%02x%02x, vendor 0x%02x)\n",
                  stepErr, idDev[1], idDev[0], idVendor);
            reportedFailure = true;
        }
        armRefreshTimer(timer, kIdentifyRetryMS);
        phase = FsmPhase::Idle;
        kickFsm();
        return;

    case FsmPhase::IdentifyFound:
        if (stepErr) {
            IOLog("SwitchBattery: BQ24193 as found: read failed (I2C %d): charger left alone, read only\n", stepErr);
            managed = false;
            phase = FsmPhase::IdentifyStartMode;
            if (!acquireChargerForPhase())
                return;
            resetSteps();
            queueReg01(nullptr, nullptr, true);
            startSteps();
            return;
        }
        reportAsFoundLine(idFound);
        phase = FsmPhase::IdentifyTemp;
        idTemp[0] = idTemp[1] = 0;
        resetSteps();
        queueRead(kGauge, Temp, idTemp, 2);
        startSteps();
        return;

    case FsmPhase::IdentifyTemp: {
        const uint16_t temp = le16(idTemp);
        const int centi = static_cast<int16_t>(temp) * 100 / 256;
        formatCentiC(idCelsius, sizeof(idCelsius), centi);
        if (!stepErr && (!temp || centi < charge::kPlausibleMinCentiC || centi > charge::kPlausibleMaxCentiC)) {
            IOLog("SwitchBattery: battery temperature %s C (TEMP 0x%04x) is not plausible: charger left as found, read "
                  "only\n",
                  idCelsius, temp);
            managed = false;
            phase = FsmPhase::IdentifyStartMode;
            if (!acquireChargerForPhase())
                return;
            resetSteps();
            queueReg01(nullptr, nullptr, true);
            startSteps();
            return;
        }
        zone = charge::nextZone(charge::Zone::Cold, centi);
        zoneControl = true;
        decision = charge::decide(zone, requests);
        idTempErr = stepErr;
        beginIdentifySetupOrFallback();
        return;
    }

    case FsmPhase::IdentifySetup:
        if (!stepErr)
            logStartMode(0, lastReg01Was, lastReg01Now);
        if (!stepErr && chargerMatches(setupNow, decision)) {
            __atomic_store_n(&gFaultsSeen, 0, __ATOMIC_RELEASE);
            managed = true;
            IOLog("SwitchBattery: charger set: VINDPM %u mV, ICHG %u mA, VREG %u mV, pre-charge/termination %u/%u mA, "
                  "watchdog off, safety timer off, battery %s C (%s%s)\n",
                  bq::decodeInputVoltage(setupNow[0]), bq::decodeChargeCurrent(setupNow[2]),
                  bq::decodeChargeVoltage(setupNow[4]), charge::kPreChargeMA, charge::kTerminationMA, idCelsius,
                  charge::zoneName(zone), charge::zoneCharges(zone) ? "" : ": charging off");
            releaseChargerToken();
            startRefreshRead();
            return;
        }
        phase = FsmPhase::IdentifyFallback;
        {
            const int savedErr = stepErr;
            resetSteps();
            for (uint8_t reg = bq::ChargeCurrent; reg <= bq::IrThermal; ++reg)
                queueWrite(kCharger, reg, &idFound[reg], 1, true);
            queueChargerUpdate(bq::InputSource, bq::kVindpmMask, idFound[bq::InputSource], true);
            const bool allowed = decision.charge;
            const bool no = false;
            queueReg01(&allowed, &no, true, true);
            queueChargerUpdate(bq::PowerOnConfig, bq::kSysMinMask, idFound[bq::PowerOnConfig], true);
            rampWriteErr = savedErr;
            startSteps();
        }
        return;

    case FsmPhase::IdentifyFallback:
        logStartMode(0, lastReg01Was, lastReg01Now);
        IOLog("SwitchBattery: charger setup did not take (I2C %d, REG00-06 %02x %02x %02x %02x %02x %02x %02x): left "
              "as found but for charging on/off by temperature\n",
              rampWriteErr, setupNow[0], setupNow[1], setupNow[2], setupNow[3], setupNow[4], setupNow[5], setupNow[6]);
        managed = false;
        releaseChargerToken();
        startRefreshRead();
        return;

    case FsmPhase::IdentifyStartMode:
        logStartMode(stepErr, lastReg01Was, lastReg01Now);
        releaseChargerToken();
        startRefreshRead();
        return;

    case FsmPhase::RefreshRead:
        if (stepErr) {
            if (!reportedFailure)
                IOLog("SwitchBattery: read failed (%d), keeping last values\n", stepErr);
            reportedFailure = true;
            storeTemperature(false, 0);
            armRefreshTimer(timer, __atomic_load_n(&published, __ATOMIC_ACQUIRE) ? kRefreshMS : kIdentifyRetryMS);
            phase = FsmPhase::Idle;
            kickFsm();
            return;
        }
        decodeReading(gaugeBuf, &curReading);
        reportedFailure = false;
        storeTemperature(true, curReading.milliCelsius);
        lastCentiCelsius = curReading.centiCelsius;
        lastPercent = curReading.percent;
        lastMilliVolts = curReading.millivolts;
        curPd = unpackPd(__atomic_load_n(&pdWord, __ATOMIC_ACQUIRE));
        beginRefreshManage();
        return;

    case FsmPhase::RefreshManage: {
        if (manageZoneChanged) {
            const charge::ChargerSetting s = charge::chargerSetting(manageApplyDecision);
            char celsius[16];
            formatCentiC(celsius, sizeof(celsius), curReading.centiCelsius);
            IOLog("SwitchBattery: battery %s C: %s, %s (ICHG %u mA, VREG %u mV%s%s%s)%s\n", celsius, manageApplyWhy,
                  manageApplyDecision.charge ? "charging" : "charging off", bq::decodeChargeCurrent(s.reg02),
                  bq::decodeChargeVoltage(s.reg04), requests.osInhibit ? ", inhibited by powerd" : "",
                  requests.predictiveInhibit ? ", held by PowerUI" : "", requests.inflowDisabled ? ", inflow off" : "",
                  stepErr ? " (I2C error: set again at the next reading)" : "");
        }
        if (manageLogReg01 && !stepErr) {
            boosting = lastReg01Boosting;
            if (lastReg01Was != lastReg01Now) {
                IOLog("SwitchBattery: REG01 was %#x, set %#x (CHG_CONFIG %u)\n", lastReg01Was, lastReg01Now,
                      (lastReg01Now & bq::kChgConfigMask) >> 4);
            }
        }
        if (followZoneChanged) {
            char celsius[16];
            formatCentiC(celsius, sizeof(celsius), curReading.centiCelsius);
            IOLog("SwitchBattery: battery %s C: %s -> %s, %s (charger otherwise as found)%s\n", celsius,
                  charge::zoneName(followZoneFrom), charge::zoneName(zone),
                  decision.charge ? "charging" : "charging off",
                  stepErr ? " (I2C error: set again at the next reading)" : "");
        }
        if (inputHiZChanged) {
            if (!stepErr) {
                curReading.charger[bq::InputSource] |= bq::kHiZ;
                if (inputHiZForPd)
                    curReading.charger[bq::TerminationTimer] &= static_cast<uint8_t>(~bq::kWatchdogMask);
            }
            if (!inputHiZHadHiZ || stepErr) {
                IOLog("SwitchBattery: input off (Hi-Z) for %s%s\n",
                      inputHiZForPd ? "zero-current USB-PD" : "powerd's DisableInflow", stepErr ? " (I2C error)" : "");
                statsDue = true;
            }
        }
        if (inputDirectReadback) {
            curReading.charger[bq::InputSource] = rampReg00;
            rampWriteErr = stepErr;
            beginRampReadback(FsmPhase::RefreshRampReadback);
            return;
        }
        if (rampActive) {
            if (stepErr) {
                rampTimer->cancelTimeout();
                rampWriteErr = stepErr;
                beginRampReadback(FsmPhase::RefreshRampReadback);
                return;
            }
            curReading.charger[bq::InputSource] = rampReg00;
        }
        releaseChargerToken();
        publishRefresh();
        startArmGauge();
        return;
    }

    case FsmPhase::RefreshRampReadback:
        finishRampReadback(false);
        return;

    case FsmPhase::RefreshArmGauge:
        if (stepErr && !reportedFailure)
            IOLog("SwitchBattery: gauge alert setup failed\n");
        if (curReading.fault)
            statsDue = true;
        if (!rampActive) {
#if SWITCH_STATS_POWER
            if (statsDue || refreshes % kStatsEvery == 0) {
                stats(curReading, curPd);
                statsDue = false;
            }
#else
            if (curReading.fault)
                stats(curReading, curPd);
#endif
        }
        phase = FsmPhase::Idle;
        kickFsm();
        return;

    case FsmPhase::RampStep:
        if (stepErr || rampStep >= rampWant) {
            rampWriteErr = stepErr;
            beginRampReadback(FsmPhase::RampReadback);
            return;
        }
        ++rampStep;
        releaseChargerToken();
        rampTimer->setTimeoutMS(1);
        phase = FsmPhase::Idle;
        kickFsm();
        return;

    case FsmPhase::RampReadback:
        finishRampReadback(true);
        return;

    case FsmPhase::EndPdInput:
        if (!stepErr && endPdResetApplied)
            __atomic_store_n(&appliedPd, false, __ATOMIC_RELEASE);
        if (stepErr)
            IOLog("SwitchBattery: USB-PD input release failed (I2C %d)\n", stepErr);
        releaseChargerToken();
        phase = FsmPhase::Idle;
        kickFsm();
        return;

    case FsmPhase::RequestApply:
        if (reqApplyManaged) {
            const charge::ChargerSetting s = charge::chargerSetting(reqApplyNext);
            char celsius[16];
            formatCentiC(celsius, sizeof(celsius), reqApplyTemp);
            IOLog("SwitchBattery: battery %s C: iPadOS request, %s (ICHG %u mA, VREG %u mV%s%s%s)%s\n", celsius,
                  reqApplyNext.charge ? "charging" : "charging off", bq::decodeChargeCurrent(s.reg02),
                  bq::decodeChargeVoltage(s.reg04), requests.osInhibit ? ", inhibited by powerd" : "",
                  requests.predictiveInhibit ? ", held by PowerUI" : "", requests.inflowDisabled ? ", inflow off" : "",
                  stepErr ? " (I2C error: set again at the next reading)" : "");
        }
        releaseChargerToken();
        phase = FsmPhase::Idle;
        kickFsm();
        return;

    case FsmPhase::Idle:
        return;
    }
}

bool SwitchBattery::start(IOService *provider)
{
    if (!SWITCH_BATTERY_SUPER::start(provider))
        return false;
    loop = IOWorkLoop::workLoop();
    // Create `timer` before `rampTimer` so the main refresh timer stays the first timer owned by this service.
    timer = loop ? IOTimerEventSource::timerEventSource(this, &SwitchBattery::timerFired) : nullptr;
    rampTimer = loop ? IOTimerEventSource::timerEventSource(this, &SwitchBattery::rampTimerFired) : nullptr;
    i2cDone = loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchBattery::i2cDoneFired) : nullptr;
    pdSignal = loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchBattery::pdSignalFired) : nullptr;
    chargerReadySignal =
        loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchBattery::chargerReadyFired) : nullptr;
    pdSignalLock = IOSimpleLockAlloc();
    const bool i2cFlightOk = i2cFlight.init();
    if (!loop || !timer || !rampTimer || !i2cDone || !pdSignal || !chargerReadySignal || !pdSignalLock ||
        !i2cFlightOk || loop->addEventSource(timer) != kIOReturnSuccess ||
        loop->addEventSource(rampTimer) != kIOReturnSuccess || loop->addEventSource(i2cDone) != kIOReturnSuccess ||
        loop->addEventSource(pdSignal) != kIOReturnSuccess ||
        loop->addEventSource(chargerReadySignal) != kIOReturnSuccess) {
        IOLog("SwitchBattery: work loop setup failed\n");
        SWITCH_BATTERY_SUPER::stop(provider);
        return false;
    }
    i2cDone->enable();
    pdSignal->enable();
    chargerReadySignal->enable();
    setName("SwitchBattery");
    attachAlerts();
    (void)tegra_i2c_init(kBus);
#if SWITCH_IPSW_KIND_24B119
    storeLock = IOLockAlloc();
    storeSaveCall = storeLock ? thread_call_allocate_with_options(&SwitchBattery::saveStoredWorker, this,
                                                                  THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE)
                              : nullptr;
    if (!storeSaveCall)
        IOLog("SwitchBattery: no NVRAM save worker: powerd's battery data lasts until the next boot\n");
    restoreStored();
#endif
    __atomic_store_n(&gBatteryService, this, __ATOMIC_RELEASE);
    if (switch_pd_add_listener(&SwitchBattery::pdChanged, this)) {
        IOLog("SwitchBattery: no PD controller events\n");
    } else {
        pdListening = true;
    }
    timer->setTimeoutMS(1);
    return true;
}

void SwitchBattery::stop(IOService *provider)
{
    SwitchBattery *expected = this;
    (void)__atomic_compare_exchange_n(&gBatteryService, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (pdListening) {
        switch_pd_remove_listener(&SwitchBattery::pdChanged, this);
        pdListening = false;
    }
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchBattery *>(owner);
                self->asleep = true;
                for (auto *alert : self->alerts) {
                    if (alert)
                        alert->disable();
                }
                if (self->pdSignal)
                    self->pdSignal->disable();
                if (self->chargerReadySignal)
                    self->chargerReadySignal->disable();
                if (self->timer)
                    self->timer->cancelTimeout();
                self->cancelRamp();
                self->needEndPd = false;
                self->needRequestApply = false;
                self->needRefresh = false;
                self->waitingForCharger = false;
                return kIOReturnSuccess;
            },
            this);
    } else {
        asleep = true;
    }
    drainI2c();
#if SWITCH_IPSW_KIND_24B119
    if (storeSaveCall)
        (void)thread_call_cancel_wait(storeSaveCall);
#endif
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchBattery *>(owner);
                if (self->i2cDone)
                    self->i2cDone->disable();
                self->releaseChargerToken();
                self->phase = FsmPhase::Idle;
                return kIOReturnSuccess;
            },
            this);
    }
    SWITCH_BATTERY_SUPER::stop(provider);
}

void SwitchBattery::free()
{
    SwitchBattery *expected = this;
    (void)__atomic_compare_exchange_n(&gBatteryService, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (pdListening) {
        switch_pd_remove_listener(&SwitchBattery::pdChanged, this);
        pdListening = false;
    }
#if SWITCH_IPSW_KIND_24B119
    if (storeSaveCall) {
        (void)thread_call_cancel_wait(storeSaveCall);
        thread_call_free(storeSaveCall);
        storeSaveCall = nullptr;
    }
#endif
    releaseChargerToken();
    for (auto *&alert : alerts) {
        if (!alert)
            continue;
        alert->disable();
        if (loop)
            loop->removeEventSource(alert);
        OSSafeReleaseNULL(alert);
    }
    IOInterruptEventSource *signals[] = {i2cDone, pdSignal, chargerReadySignal};
    for (IOInterruptEventSource *source : signals) {
        if (!source)
            continue;
        source->disable();
        if (loop)
            loop->removeEventSource(source);
        source->release();
    }
    i2cDone = pdSignal = chargerReadySignal = nullptr;
    IOTimerEventSource *timers[] = {timer, rampTimer};
    for (IOTimerEventSource *source : timers) {
        if (!source)
            continue;
        source->cancelTimeout();
        if (loop)
            loop->removeEventSource(source);
        source->release();
    }
    timer = rampTimer = nullptr;
    OSSafeReleaseNULL(loop);
    i2cFlight.destroy();
    if (pdSignalLock) {
        IOSimpleLockFree(pdSignalLock);
        pdSignalLock = nullptr;
    }
#if SWITCH_IPSW_KIND_24B119
    if (storeLock) {
        IOLockFree(storeLock);
        storeLock = nullptr;
    }
    if (pack) {
        pack->unpublish(this);
        OSSafeReleaseNULL(pack);
    }
    OSSafeReleaseNULL(shipChargeLimit);
#endif
    OSSafeReleaseNULL(serialString);
    SWITCH_BATTERY_SUPER::free();
}

int SwitchBattery::preparePdInput(const SwitchPDState &current)
{
    __atomic_store_n(&pdWord, packPd(&current), __ATOMIC_RELEASE);
    __atomic_store_n(&appliedPd, true, __ATOMIC_RELEASE);
    bool kick = false;
    if (pdSignalLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(pdSignalLock);
        pdEndPending = false;
        pdCancelRamp = true;
        kick = !pdSignalQueued;
        pdSignalQueued = true;
        IOSimpleLockUnlockEnableInterrupt(pdSignalLock, s);
    }
    const int err = disableInputSync(true);
    if (kick && pdSignal)
        pdSignal->interruptOccurred(nullptr, nullptr, 0);
    return err;
}

void SwitchBattery::stats(const Reading &r, const PdSnapshot &pd)
{
    static const char *const kCharge[] = {"not charging", "pre-charge", "fast charge", "done"};
    const uint8_t s = r.charger[bq::SystemStatus];
    const unsigned vbus = bq::vbusStat(s);
    const bool good = (s & bq::kPowerGood) != 0;
    const char *source = inputSource(__atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE), good, pd, vbus);
    char celsius[16];
    formatCentiC(celsius, sizeof(celsius), r.centiCelsius);
    os_log(
        OS_LOG_DEFAULT,
        "SwitchBattery: stats: in %s %u mV, limit %u mA%s | charge %d mA (avg %d), %s, ICHG %u mA VREG %u mV, zone %s "
        "%s | battery %u %% %u mV %s C | REG08 %#04x REG09 %#04x",
        source,
        pd.inputLimit ? pd.millivolts
        : good        ? 5000u
                      : 0u,
        bq::decodeInputLimit(r.charger[bq::InputSource]), (s & bq::kDpm) ? " (in DPM: the input limit binds)" : "",
        r.milliamps, r.avgMilliamps, kCharge[bq::chargeStat(s)], bq::decodeChargeCurrent(r.charger[bq::ChargeCurrent]),
        bq::decodeChargeVoltage(r.charger[bq::ChargeVoltage]), zoneControl ? charge::zoneName(zone) : "unknown",
        managed ? "" : " (charger as found)", r.percent, r.millivolts, celsius, s, r.fault);
}

IOReturn SwitchBattery::setProperties(OSObject *properties)
{
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || !loop)
        return kIOReturnBadArgument;
    return loop->runAction(&SwitchBattery::requestAction, this, dict);
}

IOReturn SwitchBattery::requestAction(OSObject *owner, void *dict, void *, void *, void *)
{
    return static_cast<SwitchBattery *>(owner)->request(static_cast<const OSDictionary *>(dict));
}

IOReturn SwitchBattery::request(const OSDictionary *dict)
{
    charge::Requests next = requests;
    bool known = false;
    if (const OSBoolean *b = OSDynamicCast(OSBoolean, dict->getObject("IsCharging"))) {
        next.osInhibit = !b->getValue();
        known = true;
    }
    if (const OSBoolean *b = OSDynamicCast(OSBoolean, dict->getObject("ExternalConnected"))) {
        next.inflowDisabled = !b->getValue();
        known = true;
    }
    if (const OSBoolean *b = OSDynamicCast(OSBoolean, dict->getObject("PredictiveChargingInhibit"))) {
        next.predictiveInhibit = b->getValue();
        known = true;
    }
    if (const OSNumber *n = OSDynamicCast(OSNumber, dict->getObject("AppleChargeRateLimitIndex"))) {
        next.thermalLimitIndex = n->unsigned32BitValue();
        known = true;
    }
#if SWITCH_IPSW_KIND_24B119
    const bool stored = takeStored(dict);
    if (!known)
        return stored ? kIOReturnSuccess : kIOReturnUnsupported;
#else
    if (!known)
        return kIOReturnUnsupported;
#endif
    if (next.osInhibit != requests.osInhibit) {
        IOLog("SwitchBattery: powerd's ChargeInhibit assertion %s\n",
              next.osInhibit ? "held: charging off" : "released");
    }
    if (next.predictiveInhibit != requests.predictiveInhibit) {
        IOLog("SwitchBattery: PowerUI PredictiveChargingInhibit %s\n",
              next.predictiveInhibit ? "on: charging held (Optimized Battery Charging)" : "off");
    }
    if (next.inflowDisabled != requests.inflowDisabled) {
        IOLog("SwitchBattery: powerd's DisableInflow assertion %s\n",
              next.inflowDisabled ? "held: input off" : "released: input on");
    }
    if (next.thermalLimitIndex != requests.thermalLimitIndex) {
        os_log(OS_LOG_DEFAULT, "SwitchBattery: thermalmonitord AppleChargeRateLimitIndex %u (charge current %u %%)",
               next.thermalLimitIndex,
               charge::kThermalRatePercent[next.thermalLimitIndex > 3 ? 3 : next.thermalLimitIndex]);
    }
    requests = next;
    if (requests.inflowDisabled)
        cancelRamp();
    const charge::Decision d = charge::decide(zone, requests);
    if (managed && !charge::sameDecision(d, decision)) {
        reqApplyFrom = decision;
        reqApplyNext = d;
        reqApplyManaged = true;
        reqApplyTemp = lastCentiCelsius;
        decision = d;
        needRequestApply = true;
    } else if (!managed && zoneControl) {
        decision = d;
        reqApplyNext = d;
        reqApplyManaged = false;
        needRequestApply = true;
    }
    statsDue = true;
    if (__atomic_load_n(&published, __ATOMIC_ACQUIRE))
        timer->setTimeoutMS(kSettleMS);
    kickFsm();
    return kIOReturnSuccess;
}

void SwitchBattery::sleep(bool entering)
{
    if (!entering) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchBattery *>(owner);
                self->asleep = false;
                for (auto *alert : self->alerts) {
                    if (alert)
                        alert->enable();
                }
                if (self->pdSignal)
                    self->pdSignal->enable();
                if (self->chargerReadySignal)
                    self->chargerReadySignal->enable();
                const bool criticalWake = __atomic_exchange_n(&gWakeCriticalPending, false, __ATOMIC_ACQ_REL);
                self->timer->setTimeoutMS(criticalWake ? 1u : kSettleMS);
                if (self->needRequestApply)
                    self->kickFsm();
                return kIOReturnSuccess;
            },
            this);
        return;
    }
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBattery *>(owner);
            self->asleep = true;
            for (auto *alert : self->alerts) {
                if (alert)
                    alert->disable();
            }
            if (self->pdSignal)
                self->pdSignal->disable();
            if (self->chargerReadySignal)
                self->chargerReadySignal->disable();
            self->timer->cancelTimeout();
            self->cancelRamp();
            self->needEndPd = false;
            self->needRefresh = false;
            self->waitingForCharger = false;
            return kIOReturnSuccess;
        },
        this);
    drainI2c();
#if SWITCH_IPSW_KIND_24B119
    if (storeSaveCall)
        (void)thread_call_cancel_wait(storeSaveCall);
#endif
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBattery *>(owner);
            self->releaseChargerToken();
            self->phase = FsmPhase::Idle;
            const uint16_t window =
                self->zoneControl ? charge::temperatureWindow(self->zone, self->lastCentiCelsius) : 0x7f80;
            const uint16_t sAlrt = charge::sleepSocAlertThreshold(self->wasExternal, self->lastPercent);
            const uint16_t vAlrt = charge::sleepVoltageAlertThreshold(self->wasExternal, self->lastMilliVolts);
            uint16_t status = 0;
            int err = gaugeAlertsOn();
            if (!err)
                err = gaugeWrite(SAlrtTh, sAlrt);
            if (!err)
                err = gaugeWrite(VAlrtTh, vAlrt);
            if (!err)
                err = gaugeWrite(TAlrtTh, window);
            if (!err)
                err = gaugeWord(Status, &status);
            if (!err && (status & ~kStatusKeep))
                err = gaugeWrite(Status, status & kStatusKeep);
            if (err)
                IOLog("SwitchBattery: gauge sleep window failed (I2C %d)\n", err);
            return kIOReturnSuccess;
        },
        this);
}

void SwitchBattery::flushNvram()
{
#if SWITCH_IPSW_KIND_24B119
    if (storeSaveCall)
        (void)thread_call_cancel_wait(storeSaveCall);
    if (storeLock)
        saveStoredWorker(this, nullptr);
#endif
}

void SwitchBattery::shutdown()
{
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBattery *>(owner);
            self->asleep = true;
            for (auto *alert : self->alerts) {
                if (alert)
                    alert->disable();
            }
            if (self->pdSignal)
                self->pdSignal->disable();
            if (self->chargerReadySignal)
                self->chargerReadySignal->disable();
            if (self->timer)
                self->timer->cancelTimeout();
            self->cancelRamp();
            self->needEndPd = false;
            self->needRequestApply = false;
            self->needRefresh = false;
            self->waitingForCharger = false;
            return kIOReturnSuccess;
        },
        this);
    drainI2c();
#if SWITCH_IPSW_KIND_24B119
    if (storeSaveCall)
        (void)thread_call_cancel_wait(storeSaveCall);
#endif
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBattery *>(owner);
            self->releaseChargerToken();
            self->phase = FsmPhase::Idle;
            return kIOReturnSuccess;
        },
        this);
}

void SwitchBattery::attachAlerts()
{
    for (unsigned i = 0; i < kAlertCount; ++i) {
        IOService *nub = tegra_gpio_interrupt_nub(kAlerts[i].gpio, kAlerts[i].trigger);
        alerts[i] =
            nub ? IOInterruptEventSource::interruptEventSource(this, &SwitchBattery::alertFired, nub, 0) : nullptr;
        if (!alerts[i] || loop->addEventSource(alerts[i]) != kIOReturnSuccess) {
            panic("SwitchBattery: cannot attach %s (GPIO %u)", kAlerts[i].name, kAlerts[i].gpio);
        }
    }
    for (auto *alert : alerts)
        alert->enable();
}

void SwitchBattery::alertFired(OSObject *owner, IOInterruptEventSource *sender, int)
{
    auto *self = OSDynamicCast(SwitchBattery, owner);
    if (!self)
        return;
    unsigned i = 0;
    while (i < kAlertCount && self->alerts[i] != sender)
        ++i;
    if (i == kAlertCount)
        return;
    uint64_t elapsedNS = 0;
    if (switch_burst_window_hit(&self->alertBurst[i], mach_absolute_time(), 1000000000ULL, kAlertBurst, &elapsedNS)) {
        char state[256];
        tegra_gpio_describe(kAlerts[i].gpio, state, sizeof(state));
        panic("SwitchBattery: %s fired %u times in %llu ms, %s", kAlerts[i].name, self->alertBurst[i].count,
              elapsedNS / 1000000, state);
    }
    self->timer->setTimeoutMS(kSettleMS);
}

void SwitchBattery::pdChanged(void *context, const SwitchPDState *state)
{
    auto *self = static_cast<SwitchBattery *>(context);
    const uint64_t word = packPd(state);
    const uint64_t old = __atomic_exchange_n(&self->pdWord, word, __ATOMIC_ACQ_REL);
    const bool source = state->role == SWITCH_PD_ROLE_SOURCE || (state->status1 & SWITCH_PD_STATUS1_SRC_MODE);
    const bool endPd = (old & 2) && (!state->plugged || ((old & 4) && source));
    const bool settle = __atomic_load_n(&self->published, __ATOMIC_ACQUIRE) && (old != word || state->alert);
    if ((!endPd && !settle) || !self->pdSignalLock || !self->pdSignal)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->pdSignalLock);
    if (endPd)
        self->pdEndPending = true;
    if (settle)
        self->pdSettlePending = true;
    const bool kick = !self->pdSignalQueued;
    self->pdSignalQueued = true;
    IOSimpleLockUnlockEnableInterrupt(self->pdSignalLock, s);
    if (kick)
        self->pdSignal->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchBattery::pdSignalFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchBattery, owner);
    if (!self || !self->pdSignalLock)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->pdSignalLock);
    const bool endPd = self->pdEndPending;
    const bool cancelRamp = self->pdCancelRamp;
    const bool settle = self->pdSettlePending;
    self->pdEndPending = false;
    self->pdCancelRamp = false;
    self->pdSettlePending = false;
    self->pdSignalQueued = false;
    IOSimpleLockUnlockEnableInterrupt(self->pdSignalLock, s);
    if (self->asleep)
        return;
    if (cancelRamp || endPd)
        self->cancelRamp();
    if (endPd)
        self->needEndPd = true;
    if (settle && __atomic_load_n(&self->published, __ATOMIC_ACQUIRE))
        self->timer->setTimeoutMS(kSettleMS);
    if (endPd)
        self->kickFsm();
}

#if SWITCH_IPSW_KIND_24B119
bool SwitchBattery::takeStored(const OSDictionary *dict)
{
    const OSNumber *date = OSDynamicCast(OSNumber, dict->getObject("DateOfFirstUse"));
    const OSDictionary *limit = OSDynamicCast(OSDictionary, dict->getObject("ShipChargeLimitData"));
    OSDictionary *copy = nullptr;
    uint8_t bytes[SWITCH_BATTERY_SHIP_LIMIT_MAX] = {};
    size_t length = 0;
    bool sameLimit = !limit;
    if (limit) {
        uint8_t held[SWITCH_BATTERY_SHIP_LIMIT_MAX] = {};
        length = switch_battery_store_encode(limit, bytes, sizeof(bytes));
        const size_t heldLength =
            shipChargeLimit ? switch_battery_store_encode(shipChargeLimit, held, sizeof(held)) : 0;
        sameLimit = length && switch_battery_store_same(held, heldLength, bytes, length);
        copy = length && !sameLimit ? switch_battery_store_decode(bytes, length) : nullptr;
        if (!length)
            IOLog("SwitchBattery: powerd's ShipChargeLimitData not kept: over %u bytes stored\n",
                  SWITCH_BATTERY_SHIP_LIMIT_MAX);
    }
    if ((!date || date->unsigned64BitValue() == dateOfFirstUse) && sameLimit) {
        bool retry = false;
        if (storeLock && storeSaveCall) {
            IOLockLock(storeLock);
            if (lastSaveFailed) {
                pendingSaveDirty = true;
                retry = true;
            }
            IOLockUnlock(storeLock);
        }
        if (retry)
            thread_call_enter(storeSaveCall);
        return date || limit;
    }
    if (!date && !copy)
        return false;
    if (date)
        dateOfFirstUse = date->unsigned64BitValue();
    if (copy) {
        OSSafeReleaseNULL(shipChargeLimit);
        shipChargeLimit = copy;
    }
    if (storeLock && storeSaveCall) {
        uint8_t snap[SWITCH_BATTERY_SHIP_LIMIT_MAX] = {};
        const size_t snapLen = shipChargeLimit ? switch_battery_store_encode(shipChargeLimit, snap, sizeof(snap)) : 0;
        IOLockLock(storeLock);
        pendingSaveDate = dateOfFirstUse;
        pendingSaveLimitLen = snapLen;
        if (snapLen)
            __builtin_memcpy(pendingSaveLimit, snap, snapLen);
        pendingSaveDirty = true;
        IOLockUnlock(storeLock);
        thread_call_enter(storeSaveCall);
    }
    publishStored();
    return true;
}

void SwitchBattery::saveStoredWorker(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<SwitchBattery *>(owner);
    if (!self || !self->storeLock)
        return;
    for (;;) {
        IOLockLock(self->storeLock);
        if (!self->pendingSaveDirty) {
            IOLockUnlock(self->storeLock);
            return;
        }
        const uint64_t date = self->pendingSaveDate;
        uint8_t bytes[SWITCH_BATTERY_SHIP_LIMIT_MAX] = {};
        const size_t len = self->pendingSaveLimitLen;
        if (len)
            __builtin_memcpy(bytes, self->pendingSaveLimit, len);
        self->pendingSaveDirty = false;
        IOLockUnlock(self->storeLock);

        OSDictionary *limit = len ? switch_battery_store_decode(bytes, len) : nullptr;
        const bool ok = switch_battery_store_save(date, limit);
        OSSafeReleaseNULL(limit);

        bool logOnce = false;
        IOLockLock(self->storeLock);
        self->lastSaveFailed = !ok;
        if (!ok && !self->storeSaveFailed) {
            self->storeSaveFailed = true;
            logOnce = true;
        }
        const bool more = self->pendingSaveDirty;
        IOLockUnlock(self->storeLock);
        if (logOnce) {
            IOLog("SwitchBattery: powerd's battery data not saved to NVRAM; its next write tries again (logged "
                  "once)\n");
        }
        if (!more)
            return;
    }
}

void SwitchBattery::publishStored()
{
    if (dateOfFirstUse) {
        if (OSNumber *n = OSNumber::withNumber(dateOfFirstUse, 64)) {
            setKey("DateOfFirstUse", n);
            n->release();
        }
        packReading.dateOfFirstUse = dateOfFirstUse;
        if (pack)
            pack->update(packReading, serialString);
    }
    if (shipChargeLimit)
        setKey("ShipChargeLimitData", shipChargeLimit);
    if (__atomic_load_n(&published, __ATOMIC_ACQUIRE))
        updateStatus();
}

void SwitchBattery::applyRestored(uint64_t date, OSDictionary *limit)
{
    if (date)
        dateOfFirstUse = date;
    if (limit) {
        OSSafeReleaseNULL(shipChargeLimit);
        shipChargeLimit = limit;
    }
    IOLog("SwitchBattery: powerd's battery data from NVRAM: DateOfFirstUse %llu%s\n",
          static_cast<unsigned long long>(dateOfFirstUse), shipChargeLimit ? ", ShipChargeLimitData" : "");
    publishStored();
}

void SwitchBattery::restoreStored()
{
    uint64_t date = 0;
    OSDictionary *limit = nullptr;
    switch_battery_store_load(&date, &limit);
    if (!date && !limit)
        return;

    struct RestoredArgs {
        uint64_t date;
        OSDictionary *limit;
    } args{date, limit};

    loop->runAction(
        [](OSObject *owner, void *p, void *, void *, void *) -> IOReturn {
            auto *a = static_cast<RestoredArgs *>(p);
            static_cast<SwitchBattery *>(owner)->applyRestored(a->date, a->limit);
            return kIOReturnSuccess;
        },
        this, &args);
}
#endif

void SwitchBattery::timerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchBattery, owner);
    if (!self || self->asleep)
        return;
    self->needRefresh = true;
    self->kickFsm();
}

void SwitchBattery::rampTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchBattery, owner);
    if (!self || self->asleep || !self->rampActive)
        return;
    self->needRampStep = true;
    self->kickFsm();
}

extern "C" int switch_battery_avg_ma(bool *external)
{
    if (external)
        *external = __atomic_load_n(&gBatteryExternal, __ATOMIC_RELAXED);
    return __atomic_load_n(&gBatteryAvgMa, __ATOMIC_RELAXED);
}

extern "C" bool switch_battery_power_in(void)
{
    return __atomic_load_n(&gPowerIn, __ATOMIC_ACQUIRE);
}

extern "C" bool switch_battery_wake_critical(void)
{
    uint16_t status = 0;
    const int err = gaugeWord(Status, &status);
    if (err)
        IOLog("SwitchBattery: gauge status not read at wake (I2C %d)\n", err);
    const bool critical = err == 0 && (static_cast<unsigned>(status) & (kStatusVmn | kStatusSmn)) != 0u;
    if (critical)
        __atomic_store_n(&gWakeCriticalPending, true, __ATOMIC_RELEASE);
    return critical;
}

extern "C" int switch_battery_start(void)
{
    if (__atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        return 0;
    IOService *resources = IOService::getResourceService();
    SwitchBattery *candidate = OSTypeAlloc(SwitchBattery);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources)) {
        IOLog("SwitchBattery: attach failed\n");
        OSSafeReleaseNULL(candidate);
        return -1;
    }
    if (!candidate->start(resources)) {
        candidate->detach(resources);
        candidate->release();
        return -1;
    }
    candidate->release();
    return 0;
}

#if SWITCH_IPSW_KIND_24B119
extern "C" void switch_battery_data_mounted(void)
{
    if (SwitchBattery *battery = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        battery->restoreStored();
}
#endif

extern "C" int switch_battery_prepare_pd_input(const SwitchPDState *current)
{
    SwitchBattery *battery = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE);
    if (!battery || !current)
        return -1;
    return battery->preparePdInput(*current);
}

extern "C" void switch_battery_suspend(void)
{
    if (SwitchBattery *b = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        b->sleep(true);
}

extern "C" void switch_battery_resume(void)
{
    if (SwitchBattery *b = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        b->sleep(false);
}

extern "C" void switch_battery_flush_nvram(void)
{
    if (SwitchBattery *b = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        b->flushNvram();
}

extern "C" void switch_battery_shutdown(void)
{
    if (SwitchBattery *b = __atomic_load_n(&gBatteryService, __ATOMIC_ACQUIRE))
        b->shutdown();
}

extern "C" int switch_battery_gauge_sample(struct switch_battery_gauge *sample)
{
    uint16_t qh = 0;
    uint16_t avg = 0;
    uint16_t now = 0;
    uint16_t vcell = 0;
    int err = gaugeWord(QH, &qh);
    if (!err)
        err = gaugeWord(AvgCurrent, &avg);
    if (!err)
        err = gaugeWord(Current, &now);
    if (!err)
        err = gaugeWord(VCell, &vcell);
    if (err)
        return err;
    sample->qh = qh;
    sample->avg_ma = (int16_t)avg * 15625 / 100000;
    sample->now_ma = (int16_t)now * 15625 / 100000;
    sample->mv = (vcell >> 3) * 625u / 1000;
    return 0;
}

extern "C" int switch_battery_gauge_cached(struct switch_battery_gauge *sample)
{
    for (unsigned tries = 0; tries < 4; ++tries) {
        const uint32_t g1 = __atomic_load_n(&gGaugeGen, __ATOMIC_ACQUIRE);
        const bool ready = __atomic_load_n(&gGaugeReady, __ATOMIC_RELAXED);
        switch_battery_gauge copy = {};
        copy.qh = __atomic_load_n(&gGauge.qh, __ATOMIC_RELAXED);
        copy.avg_ma = __atomic_load_n(&gGauge.avg_ma, __ATOMIC_RELAXED);
        copy.now_ma = __atomic_load_n(&gGauge.now_ma, __ATOMIC_RELAXED);
        copy.mv = __atomic_load_n(&gGauge.mv, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if ((g1 & 1) || g1 != __atomic_load_n(&gGaugeGen, __ATOMIC_RELAXED))
            continue;
        if (!ready)
            return -1;
        *sample = copy;
        return 0;
    }
    return -1;
}

extern "C" int switch_battery_temperature(int *milli_c, unsigned long long *at)
{
    for (unsigned tries = 0; tries < 4; ++tries) {
        const uint32_t g1 = __atomic_load_n(&gTempGen, __ATOMIC_ACQUIRE);
        const int value = __atomic_load_n(&gTempMilliC, __ATOMIC_RELAXED);
        const uint64_t when = __atomic_load_n(&gTempAt, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if ((g1 & 1) || g1 != __atomic_load_n(&gTempGen, __ATOMIC_RELAXED))
            continue;
        if (!when)
            return 0;
        *milli_c = value;
        *at = when;
        return 1;
    }
    return 0;
}

extern "C" int switch_battery_set_otg_boost(bool on, bool ourVbus)
{
    if (!acquireChargerSync())
        return -1;
    uint8_t status = 0;
    bool refused = false;
    int err = tegra_i2c_init(kBus);
    const bool curBoosting = __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE);
    if (!err && on && !curBoosting && !ourVbus) {
        err = tegra_i2c_read(kBus, kCharger, bq::SystemStatus, &status, 1);
        refused =
            (err == 0) && (((status & bq::kPowerGood) != 0) || bq::vbusStat(status) == 1 || bq::vbusStat(status) == 2);
    }
    if (!err && !refused) {
        __atomic_store_n(&gBoosting, on, __ATOMIC_RELEASE);
        err = reg01Locked(nullptr, nullptr);
        if (err)
            __atomic_store_n(&gBoosting, curBoosting, __ATOMIC_RELEASE);
    }
    releaseCharger();
    if (err)
        IOLog("SwitchBattery: OTG boost %s failed (I2C %d)\n", on ? "on" : "off", err);
    if (err)
        return -1;
    return refused ? SWITCH_BATTERY_BOOST_VBUS_PRESENT : 0;
}

#if DEVELOPMENT || DEBUG
extern "C" int switch_battery_describe_otg(char *buffer, size_t size)
{
    if (!buffer || !size)
        return -1;
    static const char *const kVbusStat[4] = {"none", "USB host", "adapter", "OTG"};
    static const char *const kChrgStat[4] = {"not charging", "pre-charge", "fast charge", "done"};
    static const char *const kWatchdog[4] = {"off", "40 s", "80 s", "160 s"};
    uint8_t config = 0;
    uint8_t timer = 0;
    uint8_t status = 0;
    uint8_t latched = 0;
    uint8_t now = 0;
    uint16_t current = 0;
    int err = tegra_i2c_init(kBus);
    if (!err)
        err = tegra_i2c_read(kBus, kCharger, bq::PowerOnConfig, &config, 1);
    if (!err)
        err = tegra_i2c_read(kBus, kCharger, bq::TerminationTimer, &timer, 1);
    if (!err)
        err = tegra_i2c_read(kBus, kCharger, bq::SystemStatus, &status, 1);
    if (!err)
        err = readFaults(&latched, &now);
    const int gauge = err ? err : gaugeWord(Current, &current);
    if (err) {
        snprintf(buffer, size, "BQ24193 not readable (I2C %d)", err);
        return err;
    }
    snprintf(buffer, size,
             "BQ24193 REG01 %#x (CHG_CONFIG %u, %s%s) REG05 %#x (watchdog %s) REG08 %#x (VBUS %s, %s, PG %u) REG09 "
             "%#x/%#x (boost fault %u/%u, watchdog fault %u/%u); battery %d mA",
             config, (config & bq::kChgConfigMask) >> 4, (config & bq::kBoostLim1300) ? "1.3 A" : "500 mA",
             __atomic_load_n(&gBoosting, __ATOMIC_ACQUIRE) ? ", ours" : "", timer,
             kWatchdog[(static_cast<unsigned>(timer) >> 4) & 3], status, kVbusStat[static_cast<unsigned>(status) >> 6],
             kChrgStat[(static_cast<unsigned>(status) >> 4) & 3], flag(status, bq::kPowerGood), latched, now,
             flag(latched, 0x40), flag(now, 0x40), flag(latched, 0x80), flag(now, 0x80),
             gauge ? 0 : (int16_t)current * 15625 / 100000);
    return 0;
}
#endif
