// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchSuspend's service: SwitchSuspend.cpp starts it and runs the sleep and wake actions, SwitchSuspendTimers.cpp
// the Tegra RTC's alarms across SC7, the watchdog's journal line and the radio wake hold, SwitchSuspendStatus.cpp
// kern.switch_suspend_status (debug kernels).
#pragma once
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread_call.h>
#include "../SwitchBattery/SwitchBattery.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "SwitchWakeHold.h"

namespace switchsuspend {
// TMR (Linux tegra_wdt.c): TMR5's preset (PTV) and present count (PCR bits 28:0), WDT0's config and status.
enum : uint32_t {
    TIMERUS_USEC_CFG = 0x014,
    TMR5_PTV = 0x060,
    TMR5_PCR = 0x064,
    WDT0_CFG = 0x100,
    WDT0_STATUS = 0x104,
    TMR_COUNT_MASK = 0x1fffffff,
};

constexpr uint32_t kRtcBusyUS = 1000, kSocRtcEvent = 16;
// Pinmux banks, OLED DTB pinmux@700008d4 reg: pad control 0x8d4 + 0x2a5, mux 0x3000 + 0x294 (APB_MISC offsets).
constexpr uint32_t kPadFirst = 0x8d4, kPadWords = 0x2a8 / 4, kMuxFirst = 0x3000, kMuxWords = 0x294 / 4;

}  // namespace switchsuspend

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchSuspend : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchSuspend) volatile uint8_t *pmc = nullptr, *apb = nullptr, *car = nullptr,
                                                              *tmr = nullptr;
    uint32_t usecConfig = 0, usecAfter = 0;  // TIMERUS_USEC_CFG at quiesce and as SC7 exit left it
    uint32_t pad[switchsuspend::kPadWords] = {}, mux[switchsuspend::kMuxWords] = {};
    uint32_t wakeStatus = 0, wake2Status = 0;
    uint64_t wakeArmed = 0;  // PMC wake events, bit n = event n
    uint32_t pendingSocWakeMs = 0;
    volatile bool sc7Aborted = false;
    bool btWake = false;       // the Bluetooth controller was set up to wake the console for this sleep
    bool wifiWake = false;     // reserved for WoWLAN
    bool socRtcArmed = false;  // Tegra AO RTC ms-countdown alarm armed for a sub-2 s scheduled wake
#if DEVELOPMENT || DEBUG
    bool backstopArmed = false;  // debug 180 s Tegra AO RTC backstop alarm armed
    uint32_t dpdSampleAtWake = 0;
    uint32_t dpdEnableAtWake = 0;
#endif
    IOLock *wakeHoldLock = nullptr;
    switchsuspend::WakeHoldState wakeHoldState = {};
    thread_call_t wakeHoldBegin = nullptr, wakeHoldEnd = nullptr;
    static void beginWakeHold(thread_call_param_t owner, thread_call_param_t);
    static void endWakeHold(thread_call_param_t owner, thread_call_param_t);
    void armWakeHold(uint32_t ms);
    void drainWakeHold();
    uint64_t quiesceNS = 0, activateNS = 0, suspendedAt = 0;
    uint64_t rtcBeforeMS = 0, rtcAfterMS = 0;  // the Tegra RTC at quiesce and at activate
    bool rtcUsable = false;
    switch_battery_gauge gaugeBefore = {};
    int gaugeBeforeErr = -1;
    unsigned sleeps = 0;
    IOPMDriverAssertionID hold = 0;
#if DEVELOPMENT || DEBUG
    char blockerTag[32] = "none";
    uint32_t statusGen = 0;
    const char *lastReason = "none";
    const char *lastWakeType = "none";
    bool lastDark = false;
    uint64_t lastAsleepMs = 0;
    int32_t lastAvgMa = 0;
    bool lastGaugeOk = false;
    uint64_t lastPmcArmed = 0;
    uint32_t sc7Aborts = 0;
    int32_t lastSmmuLost = 0;
    uint32_t lastSleepMs = 0;
    uint32_t lastWakeMs = 0;
    uint64_t lastSteps = 0;
#endif
    IONotifier *powerNotifier = nullptr;
    static IOReturn powerMessage(void *target, void *, UInt32 type, IOService *, void *, vm_size_t);

    uint32_t rd(uint32_t o) const
    {
        return switch_mmio_read32(pmc, o);
    }

    uint64_t rtcMS() const;

    bool rtcClockOn(bool log);
    bool rtcWrite(uint32_t o, uint32_t v);
    bool armSocRtcMs(uint32_t ms);
    bool disarmSocRtcMs();
#if DEVELOPMENT || DEBUG
    void journalWatchdog();
    bool armBackstop();
    void disarmBackstop();
#endif

    void wr(uint32_t o, uint32_t v)
    {
        switch_mmio_write32(pmc, o, v);
    }

    const char *checkPmc(char *why, size_t size);
    void sleepDevices();
    void quiesce();
    void activate();
    void wakeDevices();

public:
    using IOService::callPlatformFunction;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn callPlatformFunction(const OSSymbol *function, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    void releaseWakeHold();

    bool isSc7Aborted() const
    {
        return __atomic_load_n(&sc7Aborted, __ATOMIC_ACQUIRE);
    }
#if DEVELOPMENT || DEBUG
    void formatStatus(char *line, size_t size) const;
#endif
};

namespace switchsuspend {
LIBKERN_RETURNS_NOT_RETAINED SwitchSuspend *service();  // the started service (its attachment keeps it), or nullptr
#if DEVELOPMENT || DEBUG
void registerStatus();
void unregisterStatus();
#endif
}  // namespace switchsuspend
