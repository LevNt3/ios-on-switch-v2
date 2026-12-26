// SPDX-License-Identifier: BSD-2-Clause-Patent
// System sleep (SC7) coordinator for the Switch OLED: see SwitchSuspend.h for the path and the order.
//
// Firmware (feasibility, switchroot ATF = CTCaer/switch-l4t-atf, the bl31.bin this boot chain uses):
//   * plat_supports_system_suspend() is true on T210B01 (soc/t210/plat_setup.c), so PSCI 1.0 SYSTEM_SUSPEND is
//     offered; it needs every other core OFF (lib/psci psci_system_suspend -> PSCI_E_DENIED otherwise).
//   * SC7 entry is the BPMP firmware's (tegra_bpmp_init sees its SIGN_OF_LIFE: hekate's l4t.c starts
//     bootloader/sys/l4t/bpmpfw_b01.bin with mtc_tbl_b01.bin on the COP; it refuses to launch L4T without them),
//     exit is the bootrom running hekate's warmboot (sc7exit_b01.bin, matched to the burnt fuses; hekate warns
//     "Failed to match warmboot with fuses! If you continue, sleep wont work!" at boot otherwise).
//   * ATF resumes the boot CPU at the SYSTEM_SUSPEND entry: physical address, MMU and caches off, at EL2 (BL33 was
//     entered in EL2, so SCR_EL3.HCE is set: lib/psci psci_get_ns_ep_info), x0 = context id, GIC distributor and
//     CPU interface re-initialized by ATF (tegra_gic_init), memory controller restored, CNTFRQ written.
// The PMC (always-on, non-secure on B01: hekate FLAGS_PMC_NON_SECURE) keeps its registers across SC7; the GIC,
// legacy interrupt controller, GPIO controller, pinmux and every clock/reset come back at their reset values.
//
// PMC as switchroot L4T's pmc.c sets it up for this DT (tegra20_pmc_init, tegra210_pmc_irq_set_wake/_set_type;
// OLED DTB pmc@7000e400: core-pwr-good-time 13100/7800 us, core-pwr-off-time 44160 us, core-pwr-req-active-high,
// sys-clock-req-active-high; max77620 nvidia,pmc-wakeup = wake 51 level low, pwr_int_n).
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <libkern/c++/OSSymbol.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include "../SwitchBattery/SwitchBattery.h"
#include "../SwitchJoyCon/SwitchJoyCon.h"
#include "../SwitchPower/SwitchPower.h"
#include "../SwitchPower/SwitchRtcWake.h"
#include "../SwitchPower/SwitchTegraRTC.h"
#include "../SwitchUSB/SwitchPD.h"
#include "../SwitchUSB/SwitchUSB.h"
#include "../TegraAPBDMA/TegraAPBDMA.h"
#include "../TegraBPMP/TegraBPMP.h"
#include "../TegraDFLL/TegraDFLL.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../TegraSMMU/TegraSMMU.h"
#include "../../diagnostics/switch/SwitchPowerTrail.h"
#include "../../kernel/switch/include/switch/idle.h"
#include "../../kits/SwitchMMIO/SwitchKernelContext.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "SwitchSc7Wake.h"
#include "SwitchSleepDevices.h"
#include "SwitchSleepSteps.h"
#include "SwitchSuspend.h"
#include "SwitchSuspendService.h"
#include "SwitchWake.h"

using namespace switchsuspend;

// The SoC's hooks (strong: the kernel link takes no undefined weak references; every one below is in a linked
// driver). The devices' are in SwitchSleepDevices.cpp.
extern "C" {
int armcpu_system_sleep_enable(char *why, size_t size);
void arm_gic_suspend(void);
void arm_gic_resume(void);
void tegra_i2c_suspend(void);
void tegra_i2c_resume(void);
bool switch_pmic_power_key_pending(void);
#if DEVELOPMENT || DEBUG
void switch_pmic_sleep_report(char *line, size_t size);
void switch_pmic_rails_report(char *line, size_t size);
void switch_pmic_rail_cfg_report(char *line, size_t size);
#endif
bool switch_display_power_enabled(void);  // SwitchBrightness
}

namespace {
constexpr vm_offset_t kPmcPagePA = 0x7000E000, kApbMiscPA = 0x70000000, kCarPA = 0x60006000, kTmrPA = 0x60005000;

constexpr uint32_t kPmc = 0x400;  // PMC registers within their page

enum : uint32_t {
    PMC_CNTRL = kPmc + 0x000,
    PMC_WAKE_MASK = kPmc + 0x00c,
    PMC_WAKE_LVL = kPmc + 0x010,
    PMC_WAKE_STATUS = kPmc + 0x014,
    PMC_SW_WAKE_STATUS = kPmc + 0x018,
    PMC_DPD_SAMPLE = kPmc + 0x020,
    PMC_DPD_ENABLE = kPmc + 0x024,
    PMC_COREPWRGOOD_TIMER = kPmc + 0x03c,
    PMC_CPUPWRGOOD_TIMER = kPmc + 0x0c8,
    PMC_CPUPWROFF_TIMER = kPmc + 0x0cc,
    PMC_COREPWROFF_TIMER = kPmc + 0x0e0,
    PMC_WAKE2_MASK = kPmc + 0x160,
    PMC_WAKE2_LVL = kPmc + 0x164,
    PMC_WAKE2_STATUS = kPmc + 0x168,
    PMC_SW_WAKE2_STATUS = kPmc + 0x16c,
    PMC_CNTRL2 = kPmc + 0x440,
#if DEVELOPMENT || DEBUG
    PMC_PWRGATE_STATUS = kPmc + 0x038,
    PMC_NO_IOPOWER = kPmc + 0x044,
    PMC_PWR_DET_VAL = kPmc + 0x0e4,
    PMC_USB_AO = kPmc + 0x0f0,
    PMC_IO_DPD_STATUS = kPmc + 0x1bc,
    PMC_IO_DPD2_STATUS = kPmc + 0x1c4,
    PMC_SCRATCH201 = kPmc + 0x844,
#endif
};

#if DEVELOPMENT || DEBUG
enum : uint32_t {
    CAR_RST_DEVICES_H = 0x008,
    CAR_CLK_OUT_ENB_H = 0x014,
    CAR_CLK_SOURCE_I2C5 = 0x128,
    CAR_RST_DEVICES_W = 0x35c,
    CAR_CLK_OUT_ENB_W = 0x364,
};
#endif

enum : uint32_t {
    CNTRL_LATCH_WAKEUPS = 1u << 5,
    CNTRL_PWRREQ_POLARITY = 1u << 8,
    CNTRL_SYSCLK_POLARITY = 1u << 10,
    CNTRL_SYSCLK_OE = 1u << 11,
    CNTRL_SIDE_EFFECT_LP0 = 1u << 14,
    CNTRL_CPU_PWRREQ_OE = 1u << 16,
    CNTRL2_WAKE_DET_EN = 1u << 9,
    CNTRL2_ALLOW_PULSE_WAKE = 1u << 14,
};

// The wake events (SwitchSc7Wake.h switch_wake_pmc_events): 51 pwr_int_n (MAX77620 nIRQ: power key, RTC alarm),
// level low; 14 gpio_pk4 (BM92T36 USB-PD ALERT: plug, unplug, charger contract), level low (OLED DTB bm92t@18
// nvidia,pmc-wakeup), armed whatever the line reads unless SwitchPD masked it as stuck (switch_pd_alert_wake).
// DIV_ROUND_UP(13100 us * 8192 Hz), DIV_ROUND_UP(7800 us * 32768 Hz) clamped to 8-bit PMU_TIMER,
// DIV_ROUND_UP(44160 us * 32768 Hz). TRM p. 469: PMC_COREPWRGOOD_TIMER[7:0] is 8 bits (256 would wrap to 0).
constexpr uint32_t kCoreOscRaw = (13100u * 8192u + 999999u) / 1000000u;
constexpr uint32_t kCorePmuRaw = (7800u * 32768u + 999999u) / 1000000u;
constexpr uint32_t kCoreOsc = kCoreOscRaw > 0xffu ? 0xffu : kCoreOscRaw;
constexpr uint32_t kCorePmu = kCorePmuRaw > 0xffu ? 0xffu : kCorePmuRaw;
constexpr uint32_t kCorePowerGood = (kCoreOsc << 8) | kCorePmu;
static_assert(kCorePmu == 0xffu, "kCorePmu must saturate to 0xff instead of wrapping to 0");
constexpr uint32_t kCorePowerOff = (44160u * 32768u + 999999u) / 1000000u;
// Platform action priorities (one service, so they only place it among other services' actions).
constexpr uint32_t kActionPriority = 1000;
// The SoC watchdog over the sleep and wake actions (debug kernels): longer than IOPMrootDomain's 35 s sleep/wake
// watchdog, so that a hung hook ends in its panic (whose stackshot names the hook) and this only catches what that misses.
constexpr unsigned kActionWatchSeconds = 60;
constexpr unsigned kWakeWatchSeconds = 16;

// ArmCpu panics on a halt unless SC7 is on (armcpu_system_sleep_enable), so whenever it is not, a CPU assertion
// keeps IOPMrootDomain from sleeping (checkSystemSleepAllowed: kPMCPUAssertion), idle and demand sleep alike.
IOPMDriverAssertionID switch_suspend_hold(IOService *owner, const char *why)
{
    IOPMrootDomain *root = IOService::getPMRootDomain();
    const IOPMDriverAssertionID id =
        root ? root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn, owner, "SwitchSuspend")
             : 0;
    IOLog("SwitchSuspend: system sleep held off%s: %s\n", id ? "" : " (NO assertion: a sleep would panic)", why);
    switch_power_journal("SwitchSuspend: system sleep held off: %s", why);
    return id;
}

volatile uint8_t *mapMmio(volatile uint8_t **cache, uint64_t pa, size_t size)
{
    if (!*cache)
        *cache = switch_mmio_map(pa, size);
    return *cache;
}

SwitchSuspend *volatile gSuspend;
}  // namespace

OSDefineMetaClassAndStructors(SwitchSuspend, IOService)

    uint64_t SwitchSuspend::rtcMS() const
{
    const switch_tegra_rtc_reading rtc = switch_tegra_rtc_read(pmc);
    return switch_sleep_rtc_ms(rtc.seconds, rtc.millis);
}

// The power-request setup L4T's PMC probe makes (CPU and system-clock requests driven, core and system-clock requests
// active high, no LP0 side effect of a CPU power gate) must already be there: flipping a request's polarity or drive
// while it is live could drop a rail, so it is checked, never written. The core power-good/off timers only time an
// SC7 entry/exit and are written as L4T writes them.
const char *SwitchSuspend::checkPmc(char *why, size_t size)
{
    const uint32_t control = rd(PMC_CNTRL);
    const uint32_t wanted = CNTRL_CPU_PWRREQ_OE | CNTRL_SYSCLK_OE;
    const uint32_t unwanted = CNTRL_SIDE_EFFECT_LP0 | CNTRL_PWRREQ_POLARITY | CNTRL_SYSCLK_POLARITY;
    if ((control & wanted) != wanted || (control & unwanted)) {
        snprintf(why, size, "PMC_CNTRL %#x is not L4T's power-request setup (wants bits 16, 11 set, 14, 10, 8 clear)",
                 control);
        return why;
    }
    // Preserve OSC_PREPWR [23:16] (TRM p. 469, reset 0x3f = 7.7 ms) when setting [15:0].
    wr(PMC_COREPWRGOOD_TIMER, (rd(PMC_COREPWRGOOD_TIMER) & ~0xffffu) | kCorePowerGood);
    wr(PMC_COREPWROFF_TIMER, kCorePowerOff);
    wr(PMC_CPUPWRGOOD_TIMER, 0);
    wr(PMC_CPUPWROFF_TIMER, 0);
    (void)rd(PMC_CPUPWROFF_TIMER);
    return nullptr;
}

bool SwitchSuspend::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    static volatile uint8_t *gPmc, *gApb, *gCar, *gTmr;
    pmc = mapMmio(&gPmc, kPmcPagePA, 0x1000);
    apb = mapMmio(&gApb, kApbMiscPA, 0x4000);
    car = mapMmio(&gCar, kCarPA, 0x1000);
    tmr = mapMmio(&gTmr, kTmrPA, 0x1000);
    setName("SwitchSuspend");
    rtcUsable = (pmc != nullptr) && (car != nullptr) && rtcClockOn(true);
    char why[224] = "";
    const char *blocker = nullptr;
#if DEVELOPMENT || DEBUG
    const char *tag = "none";
#endif
    if (!pmc || !apb) {
        blocker = "the PMC/APB_MISC could not be mapped";
#if DEVELOPMENT || DEBUG
        tag = "no_mmio";
#endif
    } else if (!switch_display_power_enabled()) {
        blocker = "display power is off (switch-no-sleep)";
#if DEVELOPMENT || DEBUG
        tag = "display_off";
#endif
    } else if (!tegra_bpmp_sc7_ready()) {
        blocker = "BPMP firmware is not ready for SC7";
#if DEVELOPMENT || DEBUG
        tag = "bpmp_unready";
#endif
    } else {
        blocker = checkPmc(why, sizeof(why));
#if DEVELOPMENT || DEBUG
        if (blocker != nullptr)
            tag = "pmc_cntrl";
#endif
        if (!blocker && armcpu_system_sleep_enable(why, sizeof(why))) {
            blocker = why;
#if DEVELOPMENT || DEBUG
            tag = "armcpu_sleep";
#endif
        }
    }
#if DEVELOPMENT || DEBUG
    strlcpy(blockerTag, tag, sizeof(blockerTag));
#endif
    if (getPMRootDomain())
        powerNotifier = registerPrioritySleepWakeInterest(&SwitchSuspend::powerMessage, this);
    setProperty("IOPlatformHaltRestartAction", kActionPriority, 32);
    if (blocker) {
        hold = switch_suspend_hold(this, blocker);
        registerService();
        return true;
    }
    wakeHoldLock = IOLockAlloc();
    wakeHoldBegin = thread_call_allocate_with_options(&SwitchSuspend::beginWakeHold, this, THREAD_CALL_PRIORITY_KERNEL,
                                                      THREAD_CALL_OPTIONS_ONCE);
    wakeHoldEnd = thread_call_allocate_with_options(&SwitchSuspend::endWakeHold, this, THREAD_CALL_PRIORITY_KERNEL,
                                                    THREAD_CALL_OPTIONS_ONCE);
    switch_rtc_sleep_enable();
    // IOService::registerService() installs these as platform actions (iokit/Kernel/IOPlatformActions.cpp).
    setProperty("IOPlatformSleepAction", kActionPriority, 32);
    setProperty("IOPlatformQuiesceAction", kActionPriority, 32);
    setProperty("IOPlatformActiveAction", kActionPriority, 32);
    setProperty("IOPlatformWakeAction", kActionPriority, 32);
    registerService();
    IOLog("SwitchSuspend: started (PSCI SYSTEM_SUSPEND to SC7, wake on the power key and the MAX77620 RTC)\n");
    switch_power_journal("SwitchSuspend: system sleep on (SC7): PMC_CNTRL %#x, CPUPWRGOOD %#x CPUPWROFF %#x",
                         rd(PMC_CNTRL), rd(PMC_CPUPWRGOOD_TIMER), rd(PMC_CPUPWROFF_TIMER));
    return true;
}

void SwitchSuspend::stop(IOService *provider)
{
    SwitchSuspend *expected = this;
    (void)__atomic_compare_exchange_n(&gSuspend, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
#if DEVELOPMENT || DEBUG
    unregisterStatus();
#endif
    if (powerNotifier) {
        powerNotifier->remove();
        powerNotifier = nullptr;
    }
    drainWakeHold();
    if (hold) {
        if (IOPMrootDomain *root = getPMRootDomain())
            root->releasePMAssertion(hold);
        hold = 0;
    }
    IOService::stop(provider);
}

void SwitchSuspend::free()
{
    SwitchSuspend *expected = this;
    (void)__atomic_compare_exchange_n(&gSuspend, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (powerNotifier) {
        powerNotifier->remove();
        powerNotifier = nullptr;
    }
    if (wakeHoldBegin) {
        (void)thread_call_cancel_wait(wakeHoldBegin);
        thread_call_free(wakeHoldBegin);
        wakeHoldBegin = nullptr;
    }
    if (wakeHoldEnd) {
        (void)thread_call_cancel_wait(wakeHoldEnd);
        thread_call_free(wakeHoldEnd);
        wakeHoldEnd = nullptr;
    }
    if (wakeHoldLock) {
        IOLockFree(wakeHoldLock);
        wakeHoldLock = nullptr;
    }
    pmc = apb = car = tmr = nullptr;
    IOService::free();
}

IOReturn SwitchSuspend::powerMessage(void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
    if (type == kIOMessageSystemPagingOff)
        switch_shutdown_paging_off();
    return kIOReturnSuccess;
}

IOReturn SwitchSuspend::callPlatformFunction(const OSSymbol *function, bool wait, void *p1, void *p2, void *p3,
                                             void *p4)
{
    if (function->isEqualTo("IOPlatformHaltRestartAction")) {
        const unsigned int peType = switch_platform_halt_type(p2);
        if (peType == kPEHaltCPU || peType == kPERestartCPU || peType == kPEUPSDelayHaltCPU)
            (void)switch_shutdown_devices(peType == kPERestartCPU);
        return kIOReturnSuccess;
    }
    if (function->isEqualTo("IOPlatformSleepAction")) {
        sleepDevices();
        return kIOReturnSuccess;
    }
    if (function->isEqualTo("IOPlatformQuiesceAction")) {
        quiesce();
        return kIOReturnSuccess;
    }
    if (function->isEqualTo("IOPlatformActiveAction")) {
        activate();
        return kIOReturnSuccess;
    }
    if (function->isEqualTo("IOPlatformWakeAction")) {
        wakeDevices();
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(function, wait, p1, p2, p3, p4);
}

// Thread context, before any core goes down. I2C last: from here to wakeDevices() every transfer waits.
void SwitchSuspend::sleepDevices()
{
    const uint64_t start = mach_absolute_time();
    __atomic_store_n(&sc7Aborted, false, __ATOMIC_RELEASE);
    drainWakeHold();
    switch_idle_set_c7_paused(true);
    switch_sleep_mark(SWITCH_STEP_SLEEP);
    switch_power_trail_watch(kActionWatchSeconds, "sleep action");
    switch_sleep_mark(SWITCH_STEP_SLEEP_WATCHDOG);
    switch_power_journal("SwitchSuspend: sleep %u: entering SC7", sleeps + 1);
#if DEVELOPMENT || DEBUG
    journalWatchdog();
#endif
    switch_power_journal_flush(true);
    const SwitchSleepWakeFlags radioWake = switch_sleep_devices();
    btWake = radioWake.btWake;
    wifiWake = radioWake.wifiWake;
#if DEVELOPMENT || DEBUG
    gaugeBeforeErr = switch_battery_gauge_sample(&gaugeBefore);
#endif
    if (!gaugeBeforeErr) {
        switch_power_journal("SwitchSuspend: sleep gauge: AvgCurrent %d mA, Current %d mA, QH %u", gaugeBefore.avg_ma,
                             gaugeBefore.now_ma, gaugeBefore.qh);
    }
    switch_sleep_mark(SWITCH_STEP_SLEEP_PMC_WAKE);
    switch_pd_wake_baseline();
    const switch_wake_arming arming = {
        .usb_pd = switch_pd_alert_wake_armable(),
        .gauge_high = tegra_gpio_read(TEGRA_GPIO_GAUGE_ALERT) == 1,
        .bt = btWake,
        .wifi = wifiWake,
        .usb_device = switch_usb_remote_wake(),
        .usb_ss = false,
        .joycon_rail = switch_joycon_rail_wake_ready(),
    };
    wakeArmed = switch_wake_pmc_armed(&arming);
    pendingSocWakeMs = switch_rtc_soc_wake_ms();
    socRtcArmed = false;
#if DEVELOPMENT || DEBUG
    backstopArmed = false;
#endif
    switch_power_journal("SwitchSuspend: sleep pmc wake planned: events %#llx, soc_rtc %u ms",
                         static_cast<unsigned long long>(wakeArmed), pendingSocWakeMs);
    {
        char line[160] = "";
        switch_sleep_mark(SWITCH_STEP_SLEEP_BPMP);
        const uint64_t at = mach_absolute_time();
        const int pasrErr = tegra_bpmp_set_pasr_mask(0);
        if (pasrErr && pasrErr != -TEGRA_BPMP_ENOSYS && pasrErr != -TEGRA_BPMP_ENODEV)
            switch_power_journal("SwitchSuspend: sleep bpmp pasr full-retain skipped (%d)", pasrErr);
        const int err = tegra_bpmp_sc7_suspend(line, sizeof(line));
        if (err) {
            __atomic_store_n(&sc7Aborted, true, __ATOMIC_RELEASE);
#if DEVELOPMENT || DEBUG
            __atomic_fetch_add(&sc7Aborts, 1u, __ATOMIC_RELAXED);
#endif
        }
        switch_power_journal("SwitchSuspend: sleep bpmp: %llu us: %s%s", switch_ns_since(at) / 1000, line,
                             err ? " (aborting SC7 entry)" : "");
#if !(DEVELOPMENT || DEBUG)
        if (err)
            switch_power_event("SwitchSuspend: sleep %u: BPMP SC7 entry refused: %s (aborting SC7 entry)", sleeps + 1,
                               line);
#endif
    }
    switch_sleep_storage();
    switch_sleep_mark(SWITCH_STEP_SLEEP_I2C);
    switch_pmic_suspend();
    if (!__atomic_load_n(&sc7Aborted, __ATOMIC_ACQUIRE)) {
        char dfllLine[160] = "";
        const int dfllErr = tegra_dfll_cpu_sc7_arm(dfllLine, sizeof(dfllLine));
        if (dfllErr) {
            __atomic_store_n(&sc7Aborted, true, __ATOMIC_RELEASE);
#if DEVELOPMENT || DEBUG
            __atomic_fetch_add(&sc7Aborts, 1u, __ATOMIC_RELAXED);
#endif
            switch_power_event("SwitchSuspend: sleep %u: DFLL SC7 arm failed (%d: %s); aborting SC7 entry", sleeps + 1,
                               dfllErr, dfllLine);
        } else {
            switch_power_journal("SwitchSuspend: sleep dfll: %s", dfllLine);
        }
    }
#if DEVELOPMENT || DEBUG
    {
        char pmic[160] = "";
        switch_pmic_sleep_report(pmic, sizeof(pmic));
        switch_power_journal("SwitchSuspend: sleep pmic: %s", pmic);
        char rails[160] = "";
        switch_pmic_rails_report(rails, sizeof(rails));
        switch_power_journal("SwitchSuspend: sleep rails: %s", rails);
        char railCfg[256] = "";
        switch_pmic_rail_cfg_report(railCfg, sizeof(railCfg));
        switch_power_journal("SwitchSuspend: sleep railcfg: %s", railCfg);
    }
#endif
    const uint64_t us = switch_ns_since(start) / 1000;
#if DEVELOPMENT || DEBUG
    __atomic_store_n(&lastSleepMs, static_cast<uint32_t>(us / 1000), __ATOMIC_RELEASE);
#endif
    switch_power_journal("SwitchSuspend: sleep i2c (last; devices took %llu.%03llu ms)", us / 1000, us % 1000);
    tegra_i2c_suspend();
    tegra_apbdma_suspend();
#if DEVELOPMENT || DEBUG
    switch_power_journal("SwitchSuspend: sleep sc7diag: S201 %#x PG %#x DPD %#x/%#x PDET %#x NOIO %#x USBAO %#x I2C5 "
                         "%u/%u/%#x DVFS %u/%u",
                         rd(PMC_SCRATCH201), rd(PMC_PWRGATE_STATUS), rd(PMC_IO_DPD_STATUS), rd(PMC_IO_DPD2_STATUS),
                         rd(PMC_PWR_DET_VAL), rd(PMC_NO_IOPOWER), rd(PMC_USB_AO),
                         car ? ((switch_mmio_read32(car, CAR_CLK_OUT_ENB_H) >> 15) & 1u) : 0u,
                         car ? ((switch_mmio_read32(car, CAR_RST_DEVICES_H) >> 15) & 1u) : 0u,
                         car ? switch_mmio_read32(car, CAR_CLK_SOURCE_I2C5) : 0u,
                         car ? ((switch_mmio_read32(car, CAR_CLK_OUT_ENB_W) >> 27) & 1u) : 0u,
                         car ? ((switch_mmio_read32(car, CAR_RST_DEVICES_W) >> 27) & 1u) : 0u);
#endif
    suspendedAt = mach_absolute_time();
}

// Boot CPU, interrupts off, the other cores already off: the state ATF does not keep.
void SwitchSuspend::quiesce()
{
    const uint64_t start = mach_absolute_time();
    tegra_gpio_suspend();
    for (uint32_t i = 0; i < kPadWords; ++i)
        pad[i] = switch_mmio_read32(apb, kPadFirst + 4 * i);
    for (uint32_t i = 0; i < kMuxWords; ++i)
        mux[i] = switch_mmio_read32(apb, kMuxFirst + 4 * i);
    arm_gic_suspend();
    usecConfig = tmr ? switch_mmio_read32(tmr, TIMERUS_USEC_CFG) : 0;
    rtcBeforeMS = rtcUsable ? rtcMS() : 0;
    if (!__atomic_load_n(&sc7Aborted, __ATOMIC_ACQUIRE)) {
        if (pendingSocWakeMs && armSocRtcMs(pendingSocWakeMs)) {
            socRtcArmed = true;
            wakeArmed |= UINT64_C(1) << kSocRtcEvent;
        }
#if DEVELOPMENT || DEBUG
        if (armBackstop()) {
            backstopArmed = true;
            wakeArmed |= UINT64_C(1) << kSocRtcEvent;
        }
#endif
        uint32_t mask[2];
        uint32_t high[2];
        uint32_t low[2];
        switch_wake_pmc_registers(wakeArmed, mask, high, low);
        // Tegra210 TRM pp. 440-441 / L4T pmc.c: keep WAKE_DET_EN clear so PMC auto-clears WakeStatus on LP0 entry
        // and does not raise WakeInterrupt outside LP0; settle polarities >2 32 kHz ticks, latch, clear, unmask.
        wr(PMC_CNTRL2, rd(PMC_CNTRL2) & ~CNTRL2_WAKE_DET_EN);
        wr(PMC_WAKE_LVL, (rd(PMC_WAKE_LVL) | high[0]) & ~low[0]);
        wr(PMC_WAKE2_LVL, (rd(PMC_WAKE2_LVL) | high[1]) & ~low[1]);
        IODelay(80);
        wr(PMC_SW_WAKE_STATUS, 0);
        wr(PMC_SW_WAKE2_STATUS, 0);
        wr(PMC_CNTRL, rd(PMC_CNTRL) | CNTRL_LATCH_WAKEUPS);
        IODelay(120);
        wr(PMC_CNTRL, rd(PMC_CNTRL) & ~CNTRL_LATCH_WAKEUPS);
        IODelay(120);
        wr(PMC_WAKE_STATUS, rd(PMC_WAKE_STATUS));
        wr(PMC_WAKE2_STATUS, rd(PMC_WAKE2_STATUS));
        wr(PMC_WAKE_MASK, mask[0]);
        wr(PMC_WAKE2_MASK, mask[1]);
        wr(PMC_CNTRL2, (rd(PMC_CNTRL2) & ~CNTRL2_WAKE_DET_EN) | CNTRL2_ALLOW_PULSE_WAKE);
        (void)rd(PMC_CNTRL2);
    }
    quiesceNS = switch_ns_since(start);  // journaled at wake: nothing here may take a lock
    // What ATF's SYSTEM_SUSPEND and the PMC will act on (debug kernels; the power trail keeps it through a warm reset).
    switch_power_trail("bpmp channels %#010x", tegra_bpmp_semaphore());
    switch_power_trail("pmc msk %08x %08x st %08x %08x", rd(PMC_WAKE_MASK), rd(PMC_WAKE2_MASK), rd(PMC_WAKE_STATUS),
                       rd(PMC_WAKE2_STATUS));
    switch_power_trail("pmc lvl %08x %08x cntrl %08x", rd(PMC_WAKE_LVL), rd(PMC_WAKE2_LVL), rd(PMC_CNTRL));
}

// Boot CPU after SC7, interrupts still off: pads and GPIOs before any interrupt can be unmasked.
void SwitchSuspend::activate()
{
    const uint64_t start = mach_absolute_time();
    rtcAfterMS = rtcUsable && rtcClockOn(false) ? rtcMS() : rtcBeforeMS;
    // The microsecond timer's divider (the SoC watchdog counts in its ticks), as Linux tegra210_timer.c restores it.
    if (tmr && usecConfig) {
        usecAfter = switch_mmio_read32(tmr, TIMERUS_USEC_CFG);
        switch_mmio_write32(tmr, TIMERUS_USEC_CFG, usecConfig);
    }
    for (uint32_t i = 0; i < kMuxWords; ++i)
        switch_mmio_write32(apb, kMuxFirst + 4 * i, mux[i]);
    for (uint32_t i = 0; i < kPadWords; ++i)
        switch_mmio_write32(apb, kPadFirst + 4 * i, pad[i]);
    __asm__ volatile("dsb sy" ::: "memory");
    tegra_gpio_resume();
    // The pads held their levels in deep power-down through SC7; released as Linux tegra_pmc_resume does, once the
    // pinmux and GPIO state they come back to is in place.
#if DEVELOPMENT || DEBUG
    dpdSampleAtWake = rd(PMC_DPD_SAMPLE);
    dpdEnableAtWake = rd(PMC_DPD_ENABLE);
#endif
    wr(PMC_DPD_SAMPLE, 0);
    wr(PMC_DPD_ENABLE, 0);
    (void)rd(PMC_DPD_ENABLE);
    arm_gic_resume();
    wakeStatus = rd(PMC_WAKE_STATUS) | rd(PMC_SW_WAKE_STATUS);
    wake2Status = rd(PMC_WAKE2_STATUS) | rd(PMC_SW_WAKE2_STATUS);
    wr(PMC_CNTRL2, rd(PMC_CNTRL2) & ~CNTRL2_WAKE_DET_EN);
    activateNS = switch_ns_since(start);
}

void SwitchSuspend::wakeDevices()
{
    sc7Aborted = false;
    const uint64_t start = mach_absolute_time();
    // The time between the last sleep step and the first wake step: SC7 and the firmware's warm boot, by this clock.
    const uint64_t asleepMS = suspendedAt ? switch_ns_since(suspendedAt) / 1000000 : 0;
    switch_sleep_trail(SWITCH_STEP_WAKE);
    switch_power_trail_watch(kWakeWatchSeconds, "wake action");
    const bool socRtcFired = disarmSocRtcMs();
#if DEVELOPMENT || DEBUG
    disarmBackstop();
#endif
    {
        switch_sleep_trail(SWITCH_STEP_WAKE_I2C);
        const uint64_t at = mach_absolute_time();
        tegra_apbdma_resume();
        tegra_i2c_resume();
        switch_power_journal("SwitchSuspend: wake i2c: %llu us", switch_ns_since(at) / 1000);
    }
#if DEVELOPMENT || DEBUG
    {
        char rails[160] = "";
        switch_pmic_rails_report(rails, sizeof(rails));
        switch_power_journal(
            "SwitchSuspend: wake sc7diag: S201 %#x PG %#x DPD %#x/%#x DPDG %#x/%#x PDET %#x NOIO %#x USBAO %#x",
            rd(PMC_SCRATCH201), rd(PMC_PWRGATE_STATUS), rd(PMC_IO_DPD_STATUS), rd(PMC_IO_DPD2_STATUS), dpdSampleAtWake,
            dpdEnableAtWake, rd(PMC_PWR_DET_VAL), rd(PMC_NO_IOPOWER), rd(PMC_USB_AO));
        switch_power_journal("SwitchSuspend: wake rails: %s", rails);
        char railCfg[256] = "";
        switch_pmic_rail_cfg_report(railCfg, sizeof(railCfg));
        switch_power_journal("SwitchSuspend: wake railcfg: %s", railCfg);
    }
#endif
    switch_pmic_resume();
    tegra_dfll_cpu_sc7_disarm();
    switch_sleep_mark(SWITCH_STEP_RESUME);
    switch_battery_gauge gaugeAfter = {};
#if DEVELOPMENT || DEBUG
    const int gaugeAfterErr = switch_battery_gauge_sample(&gaugeAfter);
#else
    const int gaugeAfterErr = -1;
#endif
    const uint64_t sc7MS = rtcUsable ? switch_sleep_elapsed_ms(rtcBeforeMS, rtcAfterMS) : 0;
    switch_power_journal("SwitchSuspend: wake %u: asleep %llu.%03llu s (Tegra RTC, quiesce to activate); entry to wake "
                         "%llu ms by the timebase; quiesce %llu us, activate %llu us (interrupts off)",
                         sleeps + 1, sc7MS / 1000, sc7MS % 1000, asleepMS, quiesceNS / 1000, activateNS / 1000);
    switch_power_journal("SwitchSuspend: wake %u: TIMERUS_USEC_CFG %#x after SC7, %#x restored", sleeps + 1, usecAfter,
                         usecConfig);
    if (!gaugeBeforeErr && !gaugeAfterErr) {
        switch_power_journal(
            "SwitchSuspend: wake %u battery: %d mA average asleep (QH %u -> %u, %u uAh a count), "
            "AvgCurrent %d mA, Current %d mA at wake",
            sleeps + 1, switch_sleep_average_ma(gaugeBefore.qh, gaugeAfter.qh, SWITCH_BATTERY_QH_UAH, sc7MS),
            gaugeBefore.qh, gaugeAfter.qh, SWITCH_BATTERY_QH_UAH, gaugeAfter.avg_ma, gaugeAfter.now_ma);
    } else {
        switch_power_journal("SwitchSuspend: wake %u battery: gauge not read (I2C %d before, %d after)", sleeps + 1,
                             gaugeBeforeErr, gaugeAfterErr);
    }
    {
        char line[160] = "";
        switch_sleep_mark(SWITCH_STEP_WAKE_BPMP);
        const uint64_t at = mach_absolute_time();
        (void)tegra_bpmp_sc7_resume(line, sizeof(line));
        switch_power_journal("SwitchSuspend: wake bpmp: %llu us: %s", switch_ns_since(at) / 1000, line);
    }
    unsigned rtcWake = SWITCH_RTC_WAKE_NONE;
    {
        switch_sleep_mark(SWITCH_STEP_WAKE_RTC);
        const uint64_t at = mach_absolute_time();
        rtcWake = switch_rtc_resume_kind(socRtcFired);
        switch_power_journal("SwitchSuspend: wake rtc: %llu us%s", switch_ns_since(at) / 1000,
                             rtcWake != SWITCH_RTC_WAKE_NONE ? " (alarm)" : "");
    }
    int smmuLost = 0;
    {
        switch_sleep_mark(SWITCH_STEP_WAKE_SMMU);
        const uint64_t at = mach_absolute_time();
        smmuLost = tegra_smmu_resume();  // before any translated client (host1x engines, display) runs
        switch_power_journal("SwitchSuspend: wake smmu: %llu us%s", switch_ns_since(at) / 1000,
                             smmuLost ? " (a swgroup was not restored)" : "");
    }
    const uint32_t status[2] = {wakeStatus, wake2Status};
    const char *reason = switch_wake_pmc_reason(status, wakeArmed);
    const bool powerKeyPending = switch_wake_str_eq(reason, "pwrbtn") && switch_pmic_power_key_pending();
    if (rtcWake != SWITCH_RTC_WAKE_NONE && switch_wake_rtc_overrides(reason, powerKeyPending))
        reason = "rtc";
    if (switch_wake_str_eq(reason, "usb-c"))
        reason = switch_pd_wake_reason();
    const bool lowBattery = switch_wake_str_eq(reason, "battery") && switch_battery_wake_critical();
    IOPMrootDomain *root = getPMRootDomain();
#if XNU_12377_121_6
    const bool lowPowerWake = root != nullptr && root->isLPWMode();
#else
    const bool lowPowerWake = false;
#endif
    const bool darkWake =
        switch_wake_is_dark(reason, rtcWake) || (lowPowerWake && !switch_wake_full_in_lpw(reason, rtcWake));
    switch_wake_devices(darkWake);
    const char *wakeType = switch_wake_type(reason, rtcWake, lowBattery);
#if DEVELOPMENT || DEBUG
    const bool gaugeOk = gaugeBeforeErr == 0 && gaugeAfterErr == 0;
    const int32_t avgMa =
        gaugeOk ? switch_sleep_average_ma(gaugeBefore.qh, gaugeAfter.qh, SWITCH_BATTERY_QH_UAH, sc7MS) : 0;
    const uint32_t nextGen = __atomic_load_n(&statusGen, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&statusGen, nextGen, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ++sleeps;
    lastReason = reason;
    lastWakeType = wakeType;
    lastDark = darkWake;
    lastAsleepMs = sc7MS ? sc7MS : asleepMS;
    lastAvgMa = avgMa;
    lastGaugeOk = gaugeOk;
    lastPmcArmed = wakeArmed;
    lastSmmuLost = smmuLost;
    lastWakeMs = static_cast<uint32_t>(switch_ns_since(start) / 1000000);
    lastSteps = switch_sleep_last_steps() |
                (UINT64_C(1) << (static_cast<unsigned>(SWITCH_STEP_AWAKE) - static_cast<unsigned>(SWITCH_STEP_SLEEP)));
    __atomic_store_n(&statusGen, nextGen + 1u, __ATOMIC_RELEASE);
#else
    ++sleeps;
#endif
    if (root) {
        root->setProperty(kIOPMRootDomainWakeTypeKey, wakeType);
        root->claimSystemWakeEvent(this, kIOPMWakeEventSource, reason, nullptr);
    }
    if (switch_wake_clicks_home(reason))
        switch_buttons_bt_click(SWITCH_BT_HOME);
    if (strcmp(reason, "bt") == 0) {
        switch_wake_bt_slept();
        armWakeHold(SWITCH_BT_RECONNECT_MS);
    } else if (strcmp(reason, "wifi") == 0) {
        armWakeHold(5000u);
    } else if (lowBattery) {
        armWakeHold(10000u);
    }
    const uint64_t us = switch_ns_since(start) / 1000;
    switch_power_event(
        "SwitchSuspend: wake %u: %s (%s, %s; PMC WAKE_STATUS %#x WAKE2_STATUS %#x), devices %llu.%03llu ms", sleeps,
        reason, wakeType, darkWake ? "dark" : "full", wakeStatus, wake2Status, us / 1000, us % 1000);
    switch_sleep_mark(SWITCH_STEP_AWAKE);
    switch_power_trail_watch(0, "awake");
    switch_power_journal_flush(false);
    switch_idle_set_c7_paused(false);
    if (!strcmp(reason, "unknown")) {
        IOLog("SwitchSuspend: wake %u without an armed PMC wake event (PMC WAKE_STATUS %#x WAKE2_STATUS %#x, armed "
              "%#llx)\n",
              sleeps, wakeStatus, wake2Status, static_cast<unsigned long long>(wakeArmed));
    }
}

SwitchSuspend *switchsuspend::service()
{
    return __atomic_load_n(&gSuspend, __ATOMIC_ACQUIRE);
}

extern "C" void switch_suspend_release_wake_hold(void)
{
    if (SwitchSuspend *s = __atomic_load_n(&gSuspend, __ATOMIC_ACQUIRE))
        s->releaseWakeHold();
}

extern "C" bool switch_suspend_sc7_aborted(void)
{
    SwitchSuspend *s = __atomic_load_n(&gSuspend, __ATOMIC_ACQUIRE);
    return s != nullptr && s->isSc7Aborted();
}

extern "C" int switch_suspend_start(void)
{
    if (__atomic_load_n(&gSuspend, __ATOMIC_ACQUIRE))
        return 0;
    IOService *resources = IOService::getResourceService();
    SwitchSuspend *candidate = OSTypeAlloc(SwitchSuspend);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources)) {
        OSSafeReleaseNULL(candidate);
        if (resources)
            (void)switch_suspend_hold(resources, "SwitchSuspend could not attach");
        return 0;
    }
    if (!candidate->start(resources)) {
        candidate->detach(resources);
        candidate->release();
        (void)switch_suspend_hold(resources, "SwitchSuspend did not start");
        return 0;
    }
    __atomic_store_n(&gSuspend, candidate, __ATOMIC_RELEASE);  // the attachment keeps it
#if DEVELOPMENT || DEBUG
    registerStatus();
#endif
    candidate->release();
    return 0;
}
