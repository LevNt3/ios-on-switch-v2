// SPDX-License-Identifier: BSD-2-Clause-Patent
// What XNU's platform layer needs from the Switch OLED's (T210B01) PMICs on I2C5 (PWR_I2C), early in boot:
//   * the boot report: one console line with the CPU and EMC clocks as the CAR has them and VDD_CPU as the MAX77812
//     has it (SwitchClocks.h), always;
//   * the wall clock: the MAX77620 RTC, published as the "IORTC" resource that ArmDTPlatform forwards
//     PEGetUTCTimeOfDay() / PESetUTCTimeOfDay() to, read only (rtcMode 1; 2 would write it back);
//   * Shut Down and Restart: PE_halt_restart, which IOPlatformExpert::haltRestart() calls from PEHaltRestart();
//   * the EMC (DRAM) clock: 1600 MHz, asked of hekate's BPMP firmware over the L4T mailbox (drivers/TegraBPMP); the
//     loader has usually raised it already (boot/loader/emc.h). Afterwards the clock line is printed again;
//   * the thermal service (SwitchThermal.cpp, and with it the CPU operating point), started here rather than on
//     the board thread after the root disk: the fan is under control and the CPU raised before the root mount
//     (the board thread's later call is then a no-op).
// switch_pmic_start() is called by XNU's IOKitInitializeTime() on the bsd_init thread, right before
// clock_initialize_calendar() reads the platform clock, so the calendar starts at the RTC's time instead of 1970.
// It sleeps on I2C5 transfers (interrupt-driven, TegraI2C), on BPMP answers (interrupt-driven, TegraBPMP) and, the
// first time, until the GIC is up.
//
// MAX77620 RTC (Linux drivers/rtc/rtc-max77686.c max77620_drv_data; hekate bdk/rtc/max77620-rtc.{c,h}): its own I2C
// address 0x68. Writing RBUDR (UPDATE0 bit 4) copies the counters into SEC 0x07 .. DATE 0x0D (sec, min, hour,
// weekday one-hot, month 1-12, year 0-99 from 2000, day of month); writing them and then UDR (bit 0) loads them.
// Either takes 16 ms before the registers can be trusted (Linux .delay = 16000 us). Registers are written one at a
// time (tegra210b01-nx-pmic.dtsi maxim,avoid-rtc-bulk-register-write); reads may be bulk. CONTROL 0x03: bit 0 BCD,
// bit 1 24-hour; L4T forces binary 24-hour at probe (max77686_rtc_init_reg: CONTROLM 0x02 = mask), and so do we
// before the first write. The RTC holds whatever was last written: L4T and Android keep it in UTC; Horizon is said to
// use it as a steady clock plus an offset kept in its settings (not verified here), so on a console that only ran
// Horizon the first boot may start at the RTC's own date until timed sets the time, which is then written back in
// UTC, as L4T does. Horizon then shows that shift until it next syncs its own clock.
//
// Shut Down: userspace reboot(RB_HALT) -> reboot_kernel() (sync, unmount, buffers clean) -> host_reboot() ->
// halt_all_cpus(FALSE) -> PEHaltRestart(kPEHaltCPU) -> IOPMrootDomain's shutdown notifications -> IOPlatformExpert::
// haltRestart() -> PE_halt_restart; Restart the same with kPERestartCPU. Both end here, in that thread:
//   1. the panel goes dark first, as hekate's power_set_state() does (hw_deinit -> display_end) and L4T's suspend list
//      for this panel: TegraPanel's brightness 0, DCS display off, sleep in, while the DC still scans out;
//   2. the MAX77620 soft reset, through tegra_i2c_final_transfer(): polled, I2C5 kept from then on (TegraI2C.h).
// Power-off (Linux drivers/power/reset/max77620-poweroff.c max77620_pm_power_off, selected by the DT's
// maxim,system-pmic-power-off; hekate power_set_state(POWER_OFF_RESET)): read ONOFFIRQ 0x0B and IRQTOP 0x05 to clear
// what is latched, clear ONOFFCNFG2 0x42 SFT_RST_WK (bit 7) and, as hekate does, WK_ALARM1/WK_ALARM2 (bits 2, 1) so an
// RTC alarm left by Horizon (it uses ALARM2) does not wake the console, then set ONOFFCNFG1 0x41 SFT_RST (bit 7). The
// PMIC then runs its power-down sequence and stays off until the power button (hekate comes up next). PSCI SYSTEM_OFF
// is no option: switchroot ATF's tegra_soc_prepare_system_off() panics "operation not handled".
// Restart: the same with SFT_RST_WK set, a full PMIC power cycle: switchroot U-Boot's reset_misc() does exactly this
// on T210B01 ("r2p is not possible on T210B01, so do a full power off reboot", board/nintendo/switch), and hekate's
// POWER_OFF_REBOOT the same. If that fails, PSCI SYSTEM_RESET, L4T Linux's path (pmc.c restart handler -> psci):
// switchroot ATF tegra_soc_prepare_system_reset() sets SCLK to its POR default and writes PMC_CNTRL MAIN_RST; should
// that return, PMC_CNTRL MAIN_RST from here (hekate's reboot, L4T tegra_pmc_restart).
// A power-off or restart that does not happen panics with one line, the panel lit again first so that it is seen: a
// console left dark and running would pass for off and drain the battery.
//
// Panics keep their screen: PE_halt_restart is also handed the panic callouts and, from halt_all_cpus(TRUE) at the
// end of a panic, kPERestartCPU; with a panic in progress it returns -1 and XNU spins with the panic on the display,
// as it did with PE_halt_restart unset (SwitchPanicSave.c decides about a reset there).
//
// The Wi-Fi/Bluetooth module's 32.768 kHz sleep clock (the BCM4356's LPO) comes from the MAX77620, set as L4T sets it
// when the PMIC is probed (switchroot tegra210b01-nx-pmic.dtsi): GPIO4 in its alternate function 32K_OUT1 (pin_gpio4
// function "32k-out1"; Linux pinctrl-max77620.c sets AME_GPIO 0x40 bit 4) and the 32 kHz output enabled
// (maxim,enable-clock32k-out: CNFG1_32K 0x03 OUT0_EN, bit 2). Neither hekate nor switchroot U-Boot sets either, and
// the soft reset above puts the PMIC back to its OTP defaults, GPIO4 a plain GPIO. Before r7a XNU's halt never
// reached the soft reset, so the PMIC kept what Horizon or L4T had set. Without the clock (r7h, every boot after an
// r7a+ power-off) the Bluetooth ROM answers HCI Reset and Read Local Version, acknowledges the 3 Mbaud switch (0xFC18)
// and is never heard from again; Wi-Fi gets by on the module's internal oscillator. switch_pmic_start() sets both,
// before the board thread brings up Wi-Fi and Bluetooth.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/rtc/IORTCController.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include "../../diagnostics/switch/SwitchPanicSave.h"
#include "../../diagnostics/switch/SwitchPowerTrail.h"
#include "../../kernel/switch/include/switch/heartbeat.h"
#include "../../kernel/switch/include/switch/idle.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#include "../SwitchBrightness/TegraPanel.h"
#include "../TegraBPMP/TegraBPMP.h"
#include "../TegraI2C/TegraI2C.h"
#include "SwitchClocks.h"
#include "SwitchEMC.h"
#include "SwitchEMCGovernor.h"
#include "SwitchMAX77620.h"
#include "SwitchMonotonicClock.h"
#include "SwitchPmicSleep.h"
#include "SwitchPower.h"
#include "SwitchRtcWake.h"
#include "../../kits/SwitchMMIO/SwitchKernelContext.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"

extern "C" void switch_shutdown_paging_off(void);
extern "C" bool switch_shutdown_devices(bool restart);
extern "C" bool native_legacy_display_set_scanout(bool on);

namespace {
using namespace max77620;

enum : uint8_t {
    IRQTOP = 0x05,
    ONOFFIRQ = 0x0b,
    ONOFFIRQM = 0x12,
    ONOFFSTAT = 0x15,
    LDO0_CFG = 0x23,
    LDO1_CFG = 0x25,
    ONOFFCNFG1 = 0x41,
    ONOFFCNFG2 = 0x42
};

constexpr uint8_t kTopOnOff = 1u << 1, kEn0Pressed = 1u << 2;

constexpr uint8_t kSoftReset = 1u << 7, kSleepEnable = 1u << 2;  // ONOFFCNFG1 SFT_RST, SLPEN
constexpr uint8_t kWakeOnSoftReset = 1u << 7, kWakeAlarm1 = 1u << 2, kWakeAlarm2 = 1u << 1,
                  kWakeEn0 = 1u << 0;  // ONOFFCNFG2
constexpr uint8_t kLdoPowerModeMask = 3u << 6;
constexpr uint8_t kMax77801 = 0x18, kMax77801Config1 = 0x02, kMax77801Cfg1Fpwm = 1u << 0;

// The module's 32 kHz clock (top of file; hekate bdk/power/max77620.h, Linux pinctrl-max77620.c).
enum : uint8_t {
    CNFG1_32K = 0x03,
    AME_GPIO = 0x40
};

constexpr uint8_t k32kOut0Enable = 1u << 2, kGpio4Alternate = 1u << 4;  // CNFG1_32K OUT0_EN; AME_GPIO GPIO4 32K_OUT1

// Sleep wake alarm (Linux rtc-max77686.c, hekate max77620-rtc.h): RTCINT 0x00 (clear on read) / RTCINTM 0x01, bit 1 =
// ALARM1; ALARM1 SEC 0x0E .. DATE 0x14 laid out like the time registers, bit 7 of each = compare this field. The
// alarm reaches the SoC as the PMIC's nIRQ through IRQTOP bit 3 (RTC), masked in IRQTOPM 0x0D.
enum : uint8_t {
    IRQTOPM = 0x0d
};

constexpr uint8_t kRtcAlarm1 = 1u << 1, kRtcIntMaskAll = 0x3f, kAlarmCompare = 1u << 7, kTopRtc = 1u << 3;
constexpr uint8_t kRtcBcd = 1u << 0, kRtc24Hour = 1u << 1, kRtcHourPm = 1u << 6;
constexpr uint32_t kPowerDownUS = 2000000;  // the PMIC cuts power within milliseconds of SFT_RST
// PMC_CNTRL (APBDEV_PMC_CNTRL, PMC at 0x7000E400) MAIN_RST: the SoC's warm reset (hekate, L4T tegra_pmc_restart).
constexpr vm_offset_t kPmcPA = 0x7000E000;
constexpr uint32_t kPmcCntrl = 0x400, kPmcMainReset = 1u << 4;
constexpr uint32_t kCarSclkBurstPolicy = 0x028, kCarSuperSclkDivider = 0x030, kCarSclkPor = 0x10000000u;
volatile uint8_t *gPmc;  // mapped at start: nothing is mapped on the restart path
volatile uint8_t *gCar;

// The Wi-Fi/Bluetooth module's 32 kHz clock on, as L4T has it (top of file); read-modify-write, other bits kept.
// One line to the log (not the console) when it was off, which is every boot after a PMIC power-off.
int moduleClockOn()
{
    uint8_t cnfg = 0;
    uint8_t ame = 0;
    int err = readByte(kPmic, CNFG1_32K, &cnfg);
    if (!err)
        err = readByte(kPmic, AME_GPIO, &ame);
    if (err)
        return err;
    const uint8_t cnfgOn = cnfg | k32kOut0Enable;
    const uint8_t ameOn = ame | kGpio4Alternate;
    if (cnfgOn != cnfg)
        err = writeByte(kPmic, CNFG1_32K, cnfgOn);
    if (!err && ameOn != ame)
        err = writeByte(kPmic, AME_GPIO, ameOn);
    if (!err && (cnfgOn != cnfg || ameOn != ame)) {
        os_log(OS_LOG_DEFAULT,
               "SwitchPMIC: Wi-Fi/Bluetooth 32 kHz clock on (CNFG1_32K %#04x -> %#04x, AME_GPIO %#04x -> %#04x)", cnfg,
               cnfgOn, ame, ameOn);
    }
    return err;
}

// Days since 1970-01-01 of a proleptic Gregorian date, and back (H. Hinnant's days_from_civil / civil_from_days).
int64_t daysFromCivil(int year, int month, int day)
{
    year -= static_cast<int>(month <= 2);
    const int era = (year >= 0 ? year : year - 399) / 400;
    const int yoe = year - era * 400;
    const int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + doe - 719468;
}

void civilFromDays(int64_t days, int *year, int *month, int *day)
{
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int doe = static_cast<int>(days - era * 146097);
    const int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int mp = (5 * doy + 2) / 153;
    *day = doy - (153 * mp + 2) / 5 + 1;
    *month = mp < 10 ? mp + 3 : mp - 9;
    *year = static_cast<int>(yoe + era * 400) + static_cast<int>(*month <= 2);
}

// Sets `bit` in UPDATE0 (the others, e.g. the auto-clear mode, stay) and waits out the transfer.
int rtcUpdate(uint8_t bit)
{
    rtcQuiet(true);
    uint8_t update = 0;
    int err = readByte(kRtc, RTC_UPDATE0, &update);
    if (!err)
        err = writeByte(kRtc, RTC_UPDATE0, update | bit);
    if (!err) {
        rtcUpdated();
        IOSleep(kRtcUpdateMS);
    }
    return err;
}

// The RTC's time in seconds since 1970 (UTC), or -1 with `why` filled in.
int64_t rtcRead(char *why, size_t size)
{
    uint8_t control = 0;
    uint8_t t[kTimeRegs] = {};
    max77620::rtcLock();
    int err = rtcUpdate(kRtcReadUpdate);
    if (!err)
        err = readByte(kRtc, RTC_CONTROL, &control);
    if (!err)
        err = tegra_i2c_read(kBus, kRtc, RTC_SEC, t, sizeof(t));
    max77620::rtcUnlock();
    if (err) {
        snprintf(why, size, "I2C5 error %d", err);
        return -1;
    }
    const bool bcd = (control & kRtcBcd) != 0;
    const auto value = [bcd](uint8_t raw, uint8_t mask) {
        raw &= mask;
        return bcd ? (raw >> 4) * 10 + (raw & 15) : static_cast<int>(raw);
    };
    int hour = 0;
    if (control & kRtc24Hour) {
        hour = value(t[HOUR], bcd ? 0x3f : 0x1f);
    } else {
        hour = value(t[HOUR], 0x1f) % 12 + ((t[HOUR] & kRtcHourPm) ? 12 : 0);
    }
    const int sec = value(t[SEC], 0x7f);
    const int min = value(t[MIN], 0x7f);
    const int day = value(t[DATE], 0x3f);
    const int month = value(t[MONTH], 0x1f);
    const int year = 2000 + value(t[YEAR], bcd ? 0xff : 0x7f);
    if (sec > 59 || min > 59 || hour > 23 || month < 1 || month > 12 || day < 1 || day > 31 || year > 2099) {
        snprintf(why, size, "invalid date %04d-%02d-%02d %02d:%02d:%02d (CONTROL %#x)", year, month, day, hour, min,
                 sec, control);
        return -1;
    }
    return daysFromCivil(year, month, day) * 86400 + static_cast<int64_t>(hour) * 3600 +
           static_cast<int64_t>(min) * 60 + sec;
}

int rtcWrite(int64_t secs)
{
    if (secs < 946684800 || secs >= 4102444800)
        return TEGRA_I2C_EINVAL;  // the RTC holds 2000 .. 2099 only
    int year = 0;
    int month = 0;
    int day = 0;
    const int64_t days = secs / 86400;
    const int rest = static_cast<int>(secs % 86400);
    civilFromDays(days, &year, &month, &day);
    const uint8_t t[kTimeRegs] = {
        static_cast<uint8_t>(rest % 60),   static_cast<uint8_t>(rest / 60 % 60),
        static_cast<uint8_t>(rest / 3600), static_cast<uint8_t>(1u << static_cast<unsigned>((days + 4) % 7)),
        static_cast<uint8_t>(month),       static_cast<uint8_t>(year - 2000),
        static_cast<uint8_t>(day),
    };
    max77620::rtcLock();
    rtcQuiet(true);
    uint8_t control = 0;
    int err = readByte(kRtc, RTC_CONTROL, &control);
    if (!err && (control & static_cast<unsigned>(kRtcBcd | kRtc24Hour)) != kRtc24Hour) {
        err = writeByte(kRtc, RTC_CONTROLM, kRtcBcd | kRtc24Hour);
        if (!err)
            err = writeByte(kRtc, RTC_CONTROL, kRtc24Hour);
        if (!err)
            err = rtcUpdate(kRtcWriteUpdate);
    }
    for (unsigned i = 0; !err && i < kTimeRegs; ++i)
        err = writeByte(kRtc, static_cast<uint8_t>(RTC_SEC + i), t[i]);
    if (!err)
        err = rtcUpdate(kRtcWriteUpdate);
    max77620::rtcUnlock();
    return err;
}

// ALARM1 at `secs` (RTC time), each field in the RTC's current format (left as the boot chain set it: read-only mode
// must not change the RTC), all but the weekday compared; or, for secs < 0, every compare off.
int alarmWrite(int64_t secs)
{
    max77620::rtcLock();
    rtcQuiet(true);
    uint8_t control = 0;
    int err = readByte(kRtc, RTC_CONTROL, &control);
    uint8_t t[kTimeRegs] = {};
    if (!err && secs >= 0) {
        const bool bcd = (control & kRtcBcd) != 0;
        const auto field = [bcd](int value) {
            return static_cast<uint8_t>(
                bcd ? (static_cast<unsigned>(value / 10) << 4 | static_cast<unsigned>(value % 10))
                    : static_cast<unsigned>(value));
        };
        int year = 0;
        int month = 0;
        int day = 0;
        const int rest = static_cast<int>(secs % 86400);
        civilFromDays(secs / 86400, &year, &month, &day);
        const int hour = rest / 3600;
        t[SEC] = field(rest % 60) | kAlarmCompare;
        t[MIN] = field(rest / 60 % 60) | kAlarmCompare;
        t[HOUR] = (control & kRtc24Hour
                       ? field(hour)
                       : static_cast<uint8_t>(field(hour % 12 ? hour % 12 : 12) | (hour >= 12 ? kRtcHourPm : 0u))) |
                  kAlarmCompare;
        t[MONTH] = field(month) | kAlarmCompare;
        t[YEAR] = field(year - 2000) | kAlarmCompare;
        t[DATE] = field(day) | kAlarmCompare;
    }
    for (unsigned i = 0; !err && i < kTimeRegs; ++i)
        err = writeByte(kRtc, static_cast<uint8_t>(RTC_ALARM1 + i), t[i]);
    if (!err)
        err = rtcUpdate(kRtcWriteUpdate);
    max77620::rtcUnlock();
    return err;
}

// The terminal transfers, polled (TegraI2C.h tegra_i2c_final_transfer): the first one keeps I2C5 for good.
int finalRead(uint8_t reg, uint8_t *value)
{
    return tegra_i2c_final_transfer(kBus, kPmic, &reg, 1, value, 1);
}

int finalWrite(uint8_t reg, uint8_t value)
{
    const uint8_t data[2] = {reg, value};
    return tegra_i2c_final_transfer(kBus, kPmic, data, sizeof(data), nullptr, 0);
}

// MAX77620 soft reset: L4T max77620_pm_power_off / max77620_pm_power_reset (read-modify-write), hekate
// power_set_state(POWER_OFF_RESET / POWER_OFF_REBOOT). Restart keeps SFT_RST_WK set: the PMIC powers up again.
int pmicSoftReset(bool restart)
{
    uint8_t value = 0;
    if (!restart) {  // max77620_pm_power_off: mask PMIC interrupts and clear latched power-key / top-level status
        (void)finalWrite(IRQTOPM, 0xff);
        (void)finalWrite(ONOFFIRQM, 0xff);
        (void)finalRead(ONOFFIRQ, &value);
        (void)finalRead(IRQTOP, &value);
    }
    int err = finalRead(ONOFFCNFG2, &value);
    if (!err) {
        value =
            restart
                ? static_cast<uint8_t>(value | kWakeOnSoftReset)
                : static_cast<uint8_t>(value & ~(static_cast<unsigned>(kWakeOnSoftReset) | kWakeAlarm1 | kWakeAlarm2));
        err = finalWrite(ONOFFCNFG2, value);
    }
    if (!err)
        err = finalRead(ONOFFCNFG1, &value);
    if (!err)
        err = finalWrite(ONOFFCNFG1, static_cast<uint8_t>((value & ~static_cast<unsigned>(kSleepEnable)) | kSoftReset));
    return err;
}

void psciSystemReset()
{
    // PSCI 0.2 SYSTEM_RESET over the /psci node's SMC conduit (ArmCpu's CPU_ON uses the same one).
    // NOLINTNEXTLINE(misc-const-correctness): the SMC returns in x0 ("+r")
    register uint64_t x0 __asm__("x0") = 0x84000009;
    __asm__ volatile("smc #0"
                     : "+r"(x0)
                     :
                     : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                       "x16", "x17", "memory");
}

// PE_halt_restart. A Shut Down or Restart outside a panic ends here; everything else returns -1 (see the top).
int haltRestart(unsigned int type)
{
    if ((type != kPEHaltCPU && type != kPERestartCPU) || panic_active())
        return -1;
    const bool restart = type == kPERestartCPU;
    switch_heartbeat_hold(SWITCH_HEARTBEAT_HOLD_POWER);
    switch_idle_set_c7_paused(true);
    switch_power_trail("PE_halt_restart(%u)", type);
    // Storage needs nothing more: reboot_kernel() synced and unmounted every file system and waited out the dirty
    // buffers before halt_all_cpus(), and NativeSwitchBlock completes a write only once the card has it.
    bool dark = false;
    // XNU's path is thread context; the steps below sleep (the panel's commands ride DC frame ends). Each durable mark
    // is in the RTC before its step, the last one before the soft reset takes I2C5 for good.
    if (switch_can_sleep_context()) {
        switch_power_trail_mark(SWITCH_MARK_HALT_PLATFORM);
        switch_power_trail_mark_flush();
        switch_shutdown_paging_off();
        dark = switch_shutdown_devices(restart);
        switch_thermal_cpu_quiesce();  // fallback if SwitchThermal was not already shut down above
        switch_power_trail_mark(SWITCH_MARK_HALT_CPU);
        switch_power_trail_mark_flush();
        switch_power_trail("panel %s", dark ? "dark" : "not running");
        switch_power_trail_mark(SWITCH_MARK_HALT_PMIC);
        switch_power_trail_mark_flush();
#if DEVELOPMENT || DEBUG
        switch_pmic_mark_suspend();
#endif
    }
    const int err = pmicSoftReset(restart);
    switch_power_trail("MAX77620 soft reset written: %d", err);
    if (!err)
        IODelay(kPowerDownUS);  // busy: interrupts may be off here
    switch_power_trail_mark_now(SWITCH_MARK_HALT_NOT_OFF);
    if (restart) {
        psciSystemReset();
        if (gCar) {
            switch_mmio_write32(gCar, kCarSclkBurstPolicy, kCarSclkPor);
            switch_mmio_write32(gCar, kCarSuperSclkDivider, 0);
            (void)switch_mmio_read32(gCar, kCarSclkBurstPolicy);
            IODelay(2);
        }
        if (gPmc)
            switch_mmio_rmw32(gPmc, kPmcCntrl, 0, kPmcMainReset);
        IODelay(kPowerDownUS);
    }
    if (dark) {
        (void)native_legacy_display_set_scanout(true);
        (void)tegra_panel_power_on(-1);
    }
    if (restart) {
        panic("SwitchPMIC: restart failed: MAX77620 soft reset %s (%d), PSCI SYSTEM_RESET and PMC main reset returned",
              err ? "write failed" : "did not take", err);
    }
    panic("SwitchPMIC: power-off failed: MAX77620 soft reset %s (%d)", err ? "write failed" : "did not take", err);
}
}  // namespace

// The wall clock between boots. Reads come from the boot-time RTC reading plus elapsed mach time (no I2C on the
// read path, which XNU also takes on wake paths); settimeofday() writes the RTC back in rtcMode 2.
// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchRTC : public IORTC {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchRTC) IOSimpleLock *clockLock = nullptr;
    IOLock *writeLock = nullptr;
    OSObject *pmSettingHandle = nullptr;
    uint64_t baseNS = 0, baseStamp = 0;  // wall time in ns since 1970 at mach_absolute_time() == baseStamp
    uint64_t rtcNS = 0, rtcStamp = 0;    // the last RTC reading (ns since 1970) and its mach_absolute_time()
    bool writeBack = false;
    void setBase(uint64_t ns, uint64_t stamp);

public:
    bool initAt(int64_t secs, uint64_t stamp, bool write);
    void stop(IOService *provider) override;
    void free() override;
    long getGMTTimeOfDay() override;
    void setGMTTimeOfDay(long secs) override;
    void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) override;
    void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) override;
    void setAlarmEnable(IOOptionBits message) override;
    IOReturn getMonotonicClockAndTimestamp(uint64_t *usecs, uint64_t *machTime) override;
    IOReturn getMonotonicClockOffset(int64_t *usecs) override;
    IOReturn setMonotonicClockOffset(int64_t usecs) override;
    // System sleep (SwitchSuspend): powerd's next scheduled wake as ALARM1 before SC7; after it, the wall clock is read
    // from the RTC again (mach time stood still while the SoC was off) and the alarm is turned off.
    void registerWakeSettings();
    void suspend();
    unsigned int resume(bool socAlarmFired);
    static IOReturn wakeSetting(OSObject *target, const OSSymbol *type, OSObject *value, uintptr_t refcon);
    switch_rtc_wake_table wakeTable = {};
    uint32_t socWakeMs = 0;
    bool alarmArmed = false;
    bool alarmFired = false;  // atomic: RTCINT ALARM1 seen (here or by SwitchButtons' PMIC interrupt)
};

namespace {
SwitchRTC *volatile gRTC;
uint8_t gSavedOnOffCnfg1, gSavedOnOffCnfg2, gSavedLdo0, gSavedLdo1, gSavedMax77801Cfg1;
bool gSavedLdo0Valid, gSavedLdo1Valid, gSavedMax77801Valid;
uint8_t gSavedSdCfg[sizeof(switch_pmic_sleep::kMax77620SleepSdCfgRegs)];
bool gSavedSdCfgValid[sizeof(switch_pmic_sleep::kMax77620SleepSdCfgRegs)];
bool gSavedSd2PoweredOff;
uint8_t gSavedMax77812M3Cfg;
bool gSavedMax77812M3Valid;
bool gPmicSuspended;

volatile uint8_t *mapCachedMmio(volatile uint8_t **cache, uint64_t pa, size_t size)
{
    if (!*cache)
        *cache = switch_mmio_map(pa, size);
    return *cache;
}
}  // namespace

OSDefineMetaClassAndStructors(SwitchRTC, IORTC)

    bool SwitchRTC::initAt(int64_t secs, uint64_t stamp, bool write)
{
    if (!IORTC::init())
        return false;
    clockLock = IOSimpleLockAlloc();
    writeLock = IOLockAlloc();
    if (!clockLock || !writeLock)
        return false;
    baseNS = static_cast<uint64_t>(secs) * NSEC_PER_SEC;
    rtcNS = baseNS;
    rtcStamp = stamp;
    baseStamp = stamp;
    writeBack = write;
    return true;
}

void SwitchRTC::stop(IOService *provider)
{
    SwitchRTC *expected = this;
    (void)__atomic_compare_exchange_n(&gRTC, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    OSSafeReleaseNULL(pmSettingHandle);
    IORTC::stop(provider);
}

void SwitchRTC::free()
{
    SwitchRTC *expected = this;
    (void)__atomic_compare_exchange_n(&gRTC, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    OSSafeReleaseNULL(pmSettingHandle);
    if (clockLock) {
        IOSimpleLockFree(clockLock);
        clockLock = nullptr;
    }
    if (writeLock) {
        IOLockFree(writeLock);
        writeLock = nullptr;
    }
    IORTC::free();
}

void SwitchRTC::setBase(uint64_t ns, uint64_t stamp)
{
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(clockLock);
    baseNS = ns;
    baseStamp = stamp;
    IOSimpleLockUnlockEnableInterrupt(clockLock, state);
}

void SwitchRTC::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(clockLock);
    const uint64_t ns = baseNS;
    const uint64_t stamp = baseStamp;
    IOSimpleLockUnlockEnableInterrupt(clockLock, state);
    const uint64_t elapsed = switch_ns_since(stamp);
    *secs = static_cast<clock_sec_t>((ns + elapsed) / NSEC_PER_SEC);
    *nsecs = static_cast<clock_nsec_t>((ns + elapsed) % NSEC_PER_SEC);
}

// XNU calls this from clock_set_calendar_microtime() with interrupts enabled ("this call might block").
void SwitchRTC::setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs)
{
    setBase(static_cast<uint64_t>(secs) * NSEC_PER_SEC + nsecs, mach_absolute_time());
    if (!writeBack)
        return;
    IOLockLock(writeLock);
    const int err = rtcWrite(static_cast<int64_t>(secs));
    if (!err) {
        rtcNS = static_cast<uint64_t>(secs) * NSEC_PER_SEC;  // the RTC now reads the wall clock (sleep resync offset 0)
        rtcStamp = mach_absolute_time();
    }
    IOLockUnlock(writeLock);
    if (err)
        IOLog("SwitchRTC: RTC write failed (%d), it keeps its old time\n", err);
}

long SwitchRTC::getGMTTimeOfDay()
{
    clock_sec_t secs = 0;
    clock_nsec_t nsecs = 0;
    getUTCTimeOfDay(&secs, &nsecs);
    return static_cast<long>(secs);
}

void SwitchRTC::setGMTTimeOfDay(long secs)
{
    setUTCTimeOfDay(static_cast<clock_sec_t>(secs), 0);
}

IOReturn SwitchRTC::getMonotonicClockAndTimestamp(uint64_t *usecs, uint64_t *machTime)
{
    return switch_monotonic_clock_read(usecs, machTime) ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn SwitchRTC::getMonotonicClockOffset(int64_t *usecs)
{
    return switch_monotonic_clock_offset(usecs) ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn SwitchRTC::setMonotonicClockOffset(int64_t usecs)
{
    switch_monotonic_clock_set_offset(usecs);
    return kIOReturnSuccess;
}

// No IORTC alarm messages: scheduled wakes come through the root domain's PM settings (registerWakeSettings), and
// power-off clears the alarm wake sources.
void SwitchRTC::setAlarmEnable(IOOptionBits message)
{}

void SwitchRTC::registerWakeSettings()
{
    if (pmSettingHandle)
        return;
    IOPMrootDomain *root = IOService::getPMRootDomain();
    static const char *const kKeys[] = {
        kIOPMSettingAutoWakeSecondsKey,         kIOPMSettingAutoWakeCalendarKey,
        kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey,
        kIOPMSettingDebugWakeRelativeKey,       kIOPMSettingAutoPowerSecondsKey,
        kIOPMSettingAutoPowerCalendarKey,       kIOPMSettingDebugPowerRelativeKey,
        kIOPMSettingLowLatencyAudioModeKey,
    };
    constexpr size_t kCount = sizeof(kKeys) / sizeof(kKeys[0]);
    const OSSymbol *settings[kCount + 1] = {};
    bool ok = root != nullptr;
    for (size_t i = 0; i < kCount; ++i) {
        settings[i] = OSSymbol::withCString(kKeys[i]);
        if (!settings[i])
            ok = false;
    }
    if (!ok || root->registerPMSettingController(settings, &SwitchRTC::wakeSetting, this, 0, &pmSettingHandle) !=
                   kIOReturnSuccess) {
        IOLog("SwitchRTC: cannot register for scheduled wakes; the console only wakes on the power key\n");
    }
    for (size_t i = 0; i < kCount; ++i)
        OSSafeReleaseNULL(settings[i]);
}

static uint64_t calendarToMs(const IOPMCalendarStruct *date)
{
    if (!date || date->year < 2000)
        return 0;
    const int64_t secs = daysFromCivil(date->year, date->month, date->day) * 86400 +
                         static_cast<int64_t>(date->hour) * 3600 + static_cast<int64_t>(date->minute) * 60 +
                         date->second;
    return secs > 0 ? static_cast<uint64_t>(secs) * 1000u : 0;
}

static uint8_t calendarWakeKind(const IOPMCalendarStruct *date, uint8_t defaultKind)
{
    if (!date)
        return defaultKind;
    if (date->selector == kPMCalendarTypeMaintenance)
        return SWITCH_RTC_WAKE_MAINTENANCE;
    if (date->selector == kPMCalendarTypeSleepService)
        return SWITCH_RTC_WAKE_SLEEP_SERVICE;
    return defaultKind;
}

IOReturn SwitchRTC::wakeSetting(OSObject *target, const OSSymbol *type, OSObject *value, uintptr_t)
{
    auto *self = OSDynamicCast(SwitchRTC, target);
    if (!self || !type)
        return kIOReturnBadArgument;
    if (type->isEqualTo(kIOPMSettingLowLatencyAudioModeKey)) {
        bool active = false;
        if (const OSDictionary *dict = OSDynamicCast(OSDictionary, value)) {
            if (const OSNumber *n = OSDynamicCast(OSNumber, dict->getObject("LowLatencyAudioNotifyState")))
                active = n->unsigned32BitValue() != 0;
        } else if (const OSNumber *n = OSDynamicCast(OSNumber, value)) {
            active = n->unsigned32BitValue() != 0;
        }
        switch_perf_set_low_latency_audio(active);
        return kIOReturnSuccess;
    }
    clock_sec_t now = 0;
    clock_nsec_t nsecs = 0;
    self->getUTCTimeOfDay(&now, &nsecs);
    const uint64_t nowMs = static_cast<uint64_t>(now) * 1000u + static_cast<uint64_t>(nsecs) / 1000000u;

    const auto readCalendar = [&] -> const IOPMCalendarStruct * {
        const OSData *data = OSDynamicCast(OSData, value);
        return data && data->getLength() >= sizeof(IOPMCalendarStruct)
                   ? static_cast<const IOPMCalendarStruct *>(data->getBytesNoCopy())
                   : nullptr;
    };
    const auto readSeconds = [&] -> uint32_t {
        const OSNumber *n = OSDynamicCast(OSNumber, value);
        return n ? n->unsigned32BitValue() : 0;
    };

    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(self->clockLock);
    if (type->isEqualTo(kIOPMSettingAutoWakeSecondsKey)) {
        const uint32_t s = readSeconds();
        switch_rtc_wake_set_slot(&self->wakeTable, SWITCH_RTC_SLOT_AUTO_SEC,
                                 s ? nowMs + static_cast<uint64_t>(s) * 1000u : 0, SWITCH_RTC_WAKE_ALARM);
    } else if (type->isEqualTo(kIOPMSettingAutoWakeCalendarKey)) {
        const IOPMCalendarStruct *d = readCalendar();
        switch_rtc_wake_set_slot(&self->wakeTable, SWITCH_RTC_SLOT_AUTO_CAL, calendarToMs(d),
                                 calendarWakeKind(d, SWITCH_RTC_WAKE_ALARM));
    } else if (type->isEqualTo(kIOPMSettingMaintenanceWakeCalendarKey)) {
        const IOPMCalendarStruct *d = readCalendar();
        switch_rtc_wake_set_slot(&self->wakeTable, SWITCH_RTC_SLOT_MAINT_CAL, calendarToMs(d),
                                 SWITCH_RTC_WAKE_MAINTENANCE);
    } else if (type->isEqualTo(kIOPMSettingSleepServiceWakeCalendarKey)) {
        const IOPMCalendarStruct *d = readCalendar();
        switch_rtc_wake_set_slot(&self->wakeTable, SWITCH_RTC_SLOT_SLEEP_SVC_CAL, calendarToMs(d),
                                 SWITCH_RTC_WAKE_SLEEP_SERVICE);
    } else if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey)) {
        switch_rtc_wake_set_relative(&self->wakeTable, false, readSeconds());
    } else if (type->isEqualTo(kIOPMSettingAutoPowerSecondsKey)) {
        const uint32_t s = readSeconds();
        switch_rtc_wake_set_slot(&self->wakeTable, SWITCH_RTC_SLOT_POWER_SEC,
                                 s ? nowMs + static_cast<uint64_t>(s) * 1000u : 0, SWITCH_RTC_WAKE_ALARM);
    } else if (type->isEqualTo(kIOPMSettingAutoPowerCalendarKey)) {
        const IOPMCalendarStruct *d = readCalendar();
        switch_rtc_wake_set_slot(&self->wakeTable, SWITCH_RTC_SLOT_POWER_CAL, calendarToMs(d),
                                 calendarWakeKind(d, SWITCH_RTC_WAKE_ALARM));
    } else if (type->isEqualTo(kIOPMSettingDebugPowerRelativeKey)) {
        switch_rtc_wake_set_relative(&self->wakeTable, true, readSeconds());
    }
    IOSimpleLockUnlockEnableInterrupt(self->clockLock, state);
    return kIOReturnSuccess;
}

// Sleep action, thread context, I2C still up. The RTC may run at an offset from the wall clock (read-only mode keeps
// Horizon's RTC as it is), so the alarm is set in RTC time: RTC now + delta.
void SwitchRTC::suspend()
{
    __atomic_store_n(&alarmFired, false, __ATOMIC_RELEASE);
    alarmArmed = false;
    socWakeMs = 0;
    clock_sec_t now = 0;
    clock_nsec_t nsecs = 0;
    getUTCTimeOfDay(&now, &nsecs);
    const uint64_t nowMs = static_cast<uint64_t>(now) * 1000u + static_cast<uint64_t>(nsecs) / 1000000u;

    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(clockLock);
    const switch_rtc_wake_plan plan = switch_rtc_wake_pick(&wakeTable, nowMs);
    IOSimpleLockUnlockEnableInterrupt(clockLock, state);

    if (plan.use_soc_rtc) {
        socWakeMs = plan.soc_delay_ms;
        return;
    }
    if (!plan.use_pmic_alarm)
        return;
    char why[96] = "";
    uint8_t stale = 0;
    uint8_t top = 0;
    const int64_t rtcNow = rtcRead(why, sizeof(why));
    int err = rtcNow < 0 ? TEGRA_I2C_EIO : alarmWrite(rtcNow + static_cast<int64_t>(plan.pmic_delay_secs));
    if (!err) {
        max77620::rtcLock();
        err = readByte(kRtc, RTC_INT, &stale);
        if (!err)
            err = writeByte(kRtc, RTC_INT_MASK,
                            static_cast<uint8_t>(kRtcIntMaskAll & ~static_cast<unsigned>(kRtcAlarm1)));
        if (!err)
            err = readByte(kPmic, IRQTOPM, &top);
        if (!err)
            err = writeByte(kPmic, IRQTOPM, static_cast<uint8_t>(top & ~static_cast<unsigned>(kTopRtc)));
        max77620::rtcUnlock();
    }
    if (err) {
        IOLog("SwitchRTC: wake alarm not set (%s %d); the console sleeps until the power key\n", why, err);
        return;
    }
    alarmArmed = true;
}

unsigned int SwitchRTC::resume(bool socAlarmFired)
{
    char why[96] = "";
    const int64_t secs = rtcRead(why, sizeof(why));
    if (secs >= 0) {
        // Mach time stood still in SC7 for both the wall clock and the RTC's extrapolation, so their difference (the
        // offset settimeofday() gave the wall clock) is unchanged and carries over to the new reading.
        const uint64_t now = mach_absolute_time();
        const uint64_t elapsed = switch_abs_to_ns(now - rtcStamp);
        clock_sec_t wall = 0;
        clock_nsec_t nsecs = 0;
        getUTCTimeOfDay(&wall, &nsecs);
        const int64_t offsetNS = (static_cast<int64_t>(wall) * static_cast<int64_t>(NSEC_PER_SEC) + nsecs) -
                                 static_cast<int64_t>(rtcNS + elapsed);
        rtcNS = static_cast<uint64_t>(secs) * NSEC_PER_SEC;
        rtcStamp = now;
        setBase(static_cast<uint64_t>(static_cast<int64_t>(rtcNS) + offsetNS), now);
    } else {
        IOLog("SwitchRTC: RTC unreadable after sleep (%s); the clock misses the time asleep\n", why);
    }
    const bool hadSoc = socWakeMs != 0;
    socWakeMs = 0;
    if (alarmArmed) {
        alarmArmed = false;
        uint8_t pending = 0;
        uint8_t top = 0;
        max77620::rtcLock();
        int err = readByte(kRtc, RTC_INT, &pending);
        if (!err && (pending & kRtcAlarm1))
            __atomic_store_n(&alarmFired, true, __ATOMIC_RELEASE);
        if (!err)
            err = writeByte(kRtc, RTC_INT_MASK, kRtcIntMaskAll);
        if (!err)
            err = readByte(kPmic, IRQTOPM, &top);
        if (!err)
            err = writeByte(kPmic, IRQTOPM, static_cast<uint8_t>(top | kTopRtc));
        max77620::rtcUnlock();
        if (!err)
            err = alarmWrite(-1);
        if (err)
            IOLog("SwitchRTC: wake alarm not cleared (I2C5 %d)\n", err);
    }
    const bool fired = __atomic_exchange_n(&alarmFired, false, __ATOMIC_ACQ_REL) || (hadSoc && socAlarmFired);
    clock_sec_t wall = 0;
    clock_nsec_t nsecs = 0;
    getUTCTimeOfDay(&wall, &nsecs);
    const uint64_t nowMs = static_cast<uint64_t>(wall) * 1000u + static_cast<uint64_t>(nsecs) / 1000000u;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(clockLock);
    const unsigned int kind = switch_rtc_wake_consume(&wakeTable, nowMs, fired);
    IOSimpleLockUnlockEnableInterrupt(clockLock, state);
    return kind;
}

namespace {
void reportClocks(const char *when)
{
    using namespace switchclk;
    volatile uint8_t *car = mapCachedMmio(&gCar, kCarPA, 0x1000);
    if (!car) {
        IOLog("SwitchClocks %s: CAR not mapped\n", when);
        return;
    }
    const Cpu cpu = readCpu(car);
    const Emc emc = readEmc(car);
    const unsigned ref = refKHz(car);
    char cpuRate[16];
    char pllRate[16];
    char emcRate[16];
    char rail[48];
    formatMHz(cpuRate, sizeof(cpuRate), cpu.kHz);
    formatMHz(pllRate, sizeof(pllRate), pllKHz(cpu.pllx, ref, 8, false));
    formatMHz(emcRate, sizeof(emcRate), emc.kHz);
    uint8_t address = 0;
    uint8_t vout = 0;
    const int err = readCpuRail(&address, &vout);
    if (err) {
        snprintf(rail, sizeof(rail), "VDD_CPU unreadable (I2C5 %d)", err);
    } else {
        snprintf(rail, sizeof(rail), "VDD_CPU %u mV (MAX77812 0x%02x)", voutMilliVolts(vout), address);
    }
    IOLog("SwitchClocks %s: CPU %s from %s (CCLK %#x; PLLX %s = %u.%u x %u / %u / %u), %s; EMC %s from %s"
          " (CLK_SOURCE_EMC %#x)\n",
          when, cpuRate, cpuSourceName(cpu.source), cpu.policy, pllRate, ref / 1000, ref % 1000 / 100,
          (cpu.pllx >> 8) & 0xff, cpu.pllx & 0xff, qlinDivider(cpu.pllx), rail, emcRate, emcSourceName(emc.source),
          emc.clockSource);
}

void publishRTC(unsigned mode, int64_t *readSecs, uint64_t *readStamp)
{
    char why[96] = "";
    const int64_t secs = rtcRead(why, sizeof(why));
    const uint64_t stamp = mach_absolute_time();
    *readSecs = secs;
    *readStamp = stamp;
    if (secs < 0) {
        IOLog("SwitchRTC: MAX77620 RTC not used (%s); the clock starts at 1970\n", why);
        return;
    }
    IOService *resources = IOService::getResourceService();
    SwitchRTC *rtc = OSTypeAlloc(SwitchRTC);
    if (!resources || !rtc || !rtc->initAt(secs, stamp, mode >= 2) || !rtc->attach(resources)) {
        IOLog("SwitchRTC: could not create the RTC service; the clock starts at 1970\n");
        OSSafeReleaseNULL(rtc);
        return;
    }
    rtc->setName("SwitchRTC");
    rtc->registerService();
    IOService::publishResource("IORTC", rtc);
    __atomic_store_n(&gRTC, rtc, __ATOMIC_RELEASE);
    rtc->release();
    int year = 0;
    int month = 0;
    int day = 0;
    civilFromDays(secs / 86400, &year, &month, &day);
    const int rest = static_cast<int>(secs % 86400);
    IOLog("SwitchRTC: %04d-%02d-%02d %02d:%02d:%02d UTC from the MAX77620 RTC%s\n", year, month, day, rest / 3600,
          rest / 60 % 60, rest % 60, mode >= 2 ? " (settimeofday writes it back)" : "");
}
}  // namespace

// L4T max77620_i2c_suspend: enable SLPEN so CORE_PWR_REQ powers FPS1 (VDD_CORE) off during SC7 while FPS0 keeps
// VDD_DDR alive, and clear WK_EN0 | WK_ALARM2 (power key and RTC wake the SoC through nIRQ -> PMC wake 51).
extern "C" void switch_pmic_suspend(void)
{
    if (!gPmc)
        return;
    uint8_t cnfg1 = 0;
    uint8_t cnfg2 = 0;
    int err = readByte(kPmic, ONOFFCNFG1, &cnfg1);
    if (!err)
        err = readByte(kPmic, ONOFFCNFG2, &cnfg2);
    if (err) {
        IOLog("SwitchPMIC: suspend read failed (I2C5 %d)\n", err);
        return;
    }
    gSavedOnOffCnfg1 = cnfg1;
    gSavedOnOffCnfg2 = cnfg2;
    const uint8_t next1 = static_cast<uint8_t>(cnfg1 | kSleepEnable);
    const uint8_t next2 = static_cast<uint8_t>(cnfg2 & ~(static_cast<unsigned>(kWakeEn0) | kWakeAlarm2));
    if (next1 != cnfg1)
        err = writeByte(kPmic, ONOFFCNFG1, next1);
    if (!err && next2 != cnfg2)
        err = writeByte(kPmic, ONOFFCNFG2, next2);
    if (err) {
        IOLog("SwitchPMIC: suspend write failed (I2C5 %d)\n", err);
        return;
    }
    // LDO0 (avdd_dsi_csi, 1.2 V) and LDO1 (avdd_pll_uerefe / vdd-pex / avddio_usb, 1.05 V) have FPS_SRC_NONE
    // in the OLED DT so FPS1 does not turn them off in SC7; SD2 (1.325 V pre-regulator) only feeds LDO0/1/7/8
    // and powers off after they are off. MAX77801 drops FPWM to PFM (regulator-state-mem).
    gSavedLdo0Valid = false;
    gSavedLdo1Valid = false;
    gSavedMax77801Valid = false;
    for (bool &valid : gSavedSdCfgValid)
        valid = false;
    gSavedSd2PoweredOff = false;
    gSavedMax77812M3Valid = false;
    bool ldo0Off = false;
    uint8_t ldo0 = 0;
    if (readByte(kPmic, LDO0_CFG, &ldo0) == 0) {
        gSavedLdo0 = ldo0;
        gSavedLdo0Valid = true;
        uint8_t off = 0;
        if (switch_pmic_sleep::clearMaskIfSet(ldo0, kLdoPowerModeMask, &off)) {
            if (const int ldoErr = writeByte(kPmic, LDO0_CFG, off))
                IOLog("SwitchPMIC: suspend LDO0 disable failed (I2C5 %d)\n", ldoErr);
            else
                ldo0Off = true;
        } else {
            ldo0Off = true;
        }
    }
    bool ldo1Off = false;
    uint8_t ldo1 = 0;
    if (readByte(kPmic, LDO1_CFG, &ldo1) == 0) {
        gSavedLdo1 = ldo1;
        gSavedLdo1Valid = true;
        uint8_t off = 0;
        if (switch_pmic_sleep::clearMaskIfSet(ldo1, kLdoPowerModeMask, &off)) {
            if (const int ldoErr = writeByte(kPmic, LDO1_CFG, off))
                IOLog("SwitchPMIC: suspend LDO1 disable failed (I2C5 %d)\n", ldoErr);
            else
                ldo1Off = true;
        } else {
            ldo1Off = true;
        }
    }
    uint8_t cfg1 = 0;
    if (readByte(kMax77801, kMax77801Config1, &cfg1) == 0) {
        gSavedMax77801Cfg1 = cfg1;
        gSavedMax77801Valid = true;
        uint8_t pfm = 0;
        if (switch_pmic_sleep::clearMaskIfSet(cfg1, kMax77801Cfg1Fpwm, &pfm)) {
            if (const int cfgErr = writeByte(kMax77801, kMax77801Config1, pfm))
                IOLog("SwitchPMIC: suspend MAX77801 PFM switch failed (I2C5 %d)\n", cfgErr);
        }
    }
    uint8_t ldo7Cfg = 0;
    uint8_t ldo8Cfg = 0;
    uint8_t fpsSd2 = 0;
    const bool canPowerOffSd2 = ldo0Off && ldo1Off &&
                                readByte(kPmic, switch_pmic_sleep::kMax77620Ldo7Cfg, &ldo7Cfg) == 0 &&
                                readByte(kPmic, switch_pmic_sleep::kMax77620Ldo8Cfg, &ldo8Cfg) == 0 &&
                                readByte(kPmic, switch_pmic_sleep::kMax77620FpsSd2Reg, &fpsSd2) == 0 &&
                                switch_pmic_sleep::sd2CanPowerOff(ldo0Off, ldo1Off, ldo7Cfg, ldo8Cfg, fpsSd2);
    for (size_t i = 0; i < sizeof(switch_pmic_sleep::kMax77620SleepSdCfgRegs); ++i) {
        uint8_t sdCfg = 0;
        const uint8_t reg = switch_pmic_sleep::kMax77620SleepSdCfgRegs[i];
        if (readByte(kPmic, reg, &sdCfg) == 0) {
            gSavedSdCfg[i] = sdCfg;
            gSavedSdCfgValid[i] = true;
            const uint8_t clearMask = switch_pmic_sleep::sdSleepClearMask(reg, canPowerOffSd2);
            uint8_t next = 0;
            if (switch_pmic_sleep::clearMaskIfSet(sdCfg, clearMask, &next)) {
                if (const int sdErr = writeByte(kPmic, reg, next)) {
                    IOLog("SwitchPMIC: suspend SD%zu sleep config failed (I2C5 %d)\n", i + 1, sdErr);
                } else if (reg == switch_pmic_sleep::kMax77620Sd2Cfg && canPowerOffSd2 &&
                           (sdCfg & switch_pmic_sleep::kMax77620SdPowerModeMask) != 0u) {
                    gSavedSd2PoweredOff = true;
                }
            }
        }
    }
    uint8_t m3Cfg = 0;
    if (readByte(switch_pmic_sleep::kMax77812Phase211, switch_pmic_sleep::kMax77812M3Cfg, &m3Cfg) == 0) {
        gSavedMax77812M3Cfg = m3Cfg;
        gSavedMax77812M3Valid = true;
        uint8_t skip = 0;
        if (switch_pmic_sleep::clearMaskIfSet(m3Cfg, switch_pmic_sleep::kMax77812FpwmMask, &skip)) {
            if (const int m3Err =
                    writeByte(switch_pmic_sleep::kMax77812Phase211, switch_pmic_sleep::kMax77812M3Cfg, skip)) {
                IOLog("SwitchPMIC: suspend MAX77812 M3 skip switch failed (I2C5 %d)\n", m3Err);
            }
        }
    }
#if DEVELOPMENT || DEBUG
    switch_pmic_mark_suspend();
#endif
    gPmicSuspended = true;
}

extern "C" void switch_pmic_resume(void)
{
    if (!gPmicSuspended)
        return;
    gPmicSuspended = false;
    int err = writeByte(kPmic, ONOFFCNFG1, gSavedOnOffCnfg1);
    if (!err)
        err = writeByte(kPmic, ONOFFCNFG2, gSavedOnOffCnfg2);
    if (err)
        IOLog("SwitchPMIC: resume restore failed (I2C5 %d)\n", err);
    const bool sd2Early = switch_pmic_sleep::sd2NeedsEarlyRestore(
        gSavedSdCfgValid[switch_pmic_sleep::kMax77620SleepSd2Index],
        gSavedSdCfg[switch_pmic_sleep::kMax77620SleepSd2Index], gSavedSd2PoweredOff);
    gSavedSd2PoweredOff = false;
    if (sd2Early) {
        if (const int sdErr = writeByte(kPmic, switch_pmic_sleep::kMax77620Sd2Cfg,
                                        gSavedSdCfg[switch_pmic_sleep::kMax77620SleepSd2Index])) {
            IOLog("SwitchPMIC: resume SD2 restore failed (I2C5 %d)\n", sdErr);
        } else {
            IOSleep(1);
        }
        gSavedSdCfgValid[switch_pmic_sleep::kMax77620SleepSd2Index] = false;
    }
    bool ldoRestored = false;
    if (gSavedLdo0Valid && (gSavedLdo0 & kLdoPowerModeMask) != 0) {
        if (const int ldoErr = writeByte(kPmic, LDO0_CFG, gSavedLdo0))
            IOLog("SwitchPMIC: resume LDO0 restore failed (I2C5 %d)\n", ldoErr);
        else
            ldoRestored = true;
    }
    if (gSavedLdo1Valid && (gSavedLdo1 & kLdoPowerModeMask) != 0) {
        if (const int ldoErr = writeByte(kPmic, LDO1_CFG, gSavedLdo1))
            IOLog("SwitchPMIC: resume LDO1 restore failed (I2C5 %d)\n", ldoErr);
        else
            ldoRestored = true;
    }
    if (switch_pmic_sleep::shouldRestoreMask(gSavedMax77801Valid, gSavedMax77801Cfg1, kMax77801Cfg1Fpwm)) {
        if (const int cfgErr = writeByte(kMax77801, kMax77801Config1, gSavedMax77801Cfg1))
            IOLog("SwitchPMIC: resume MAX77801 FPWM restore failed (I2C5 %d)\n", cfgErr);
    }
    for (size_t i = 0; i < sizeof(switch_pmic_sleep::kMax77620SleepSdCfgRegs); ++i) {
        if (switch_pmic_sleep::shouldRestoreMask(gSavedSdCfgValid[i], gSavedSdCfg[i],
                                                 switch_pmic_sleep::kMax77620SdFpwmMask)) {
            if (const int sdErr = writeByte(kPmic, switch_pmic_sleep::kMax77620SleepSdCfgRegs[i], gSavedSdCfg[i]))
                IOLog("SwitchPMIC: resume SD%zu FPWM restore failed (I2C5 %d)\n", i + 1, sdErr);
        }
        gSavedSdCfgValid[i] = false;
    }
    if (switch_pmic_sleep::shouldRestoreMask(gSavedMax77812M3Valid, gSavedMax77812M3Cfg,
                                             switch_pmic_sleep::kMax77812FpwmMask)) {
        if (const int m3Err = writeByte(switch_pmic_sleep::kMax77812Phase211, switch_pmic_sleep::kMax77812M3Cfg,
                                        gSavedMax77812M3Cfg)) {
            IOLog("SwitchPMIC: resume MAX77812 M3 FPWM restore failed (I2C5 %d)\n", m3Err);
        }
    }
    gSavedLdo0Valid = false;
    gSavedLdo1Valid = false;
    gSavedMax77801Valid = false;
    gSavedMax77812M3Valid = false;
    if (ldoRestored)
        IOSleep(1);
#if DEVELOPMENT || DEBUG
    switch_pmic_mark_resume();
#endif
}

// System sleep hooks (SwitchSuspend), and the PMIC interrupt's RTC part (SwitchButtons owns the nIRQ): reading RTCINT
// releases the line; an ALARM1 seen there is remembered for the wake reason.
extern "C" void switch_rtc_sleep_enable(void)
{
    if (SwitchRTC *rtc = __atomic_load_n(&gRTC, __ATOMIC_ACQUIRE))
        rtc->registerWakeSettings();
}

extern "C" void switch_rtc_suspend(void)
{
    if (SwitchRTC *rtc = __atomic_load_n(&gRTC, __ATOMIC_ACQUIRE))
        rtc->suspend();
}

extern "C" uint32_t switch_rtc_soc_wake_ms(void)
{
    SwitchRTC *rtc = __atomic_load_n(&gRTC, __ATOMIC_ACQUIRE);
    return rtc ? rtc->socWakeMs : 0;
}

extern "C" IOReturn switch_rtc_utc_usec(uint64_t *usec)
{
    SwitchRTC *rtc = __atomic_load_n(&gRTC, __ATOMIC_ACQUIRE);
    if (!rtc)
        return kIOReturnNotReady;
    clock_sec_t secs = 0;
    clock_nsec_t nsecs = 0;
    rtc->getUTCTimeOfDay(&secs, &nsecs);
    *usec = (uint64_t)secs * USEC_PER_SEC + nsecs / NSEC_PER_USEC;
    return kIOReturnSuccess;
}

extern "C" unsigned int switch_rtc_resume_kind(bool soc_alarm_fired)
{
    SwitchRTC *rtc = __atomic_load_n(&gRTC, __ATOMIC_ACQUIRE);
    return rtc ? rtc->resume(soc_alarm_fired) : SWITCH_RTC_WAKE_NONE;
}

extern "C" int switch_rtc_resume(void)
{
    return switch_rtc_resume_kind(false) != SWITCH_RTC_WAKE_NONE ? 1 : 0;
}

extern "C" bool switch_pmic_power_key_pending(void)
{
    uint8_t top = 0;
    uint8_t stat = 0;
    // Non-destructive status reads only: ONOFFIRQ is clear-on-read and owned by SwitchButtons.
    const int topErr = readByte(kPmic, IRQTOP, &top);
    const int statErr = readByte(kPmic, ONOFFSTAT, &stat);
    return (topErr == 0 && (top & kTopOnOff) != 0) || (statErr == 0 && (stat & kEn0Pressed) != 0);
}

#if DEVELOPMENT || DEBUG
// SwitchSuspend's journal before SC7: the PMIC's sleep and wake setup as the SoC leaves it, against what L4T's
// max77620_i2c_suspend sets (ONOFFCNFG1 SLPEN bit 2 for the DT's FPS sleep; ONOFFCNFG2 WK_EN0 bit 0 cleared).
extern "C" void switch_pmic_sleep_report(char *line, size_t size)
{
    static const uint8_t regs[] = {ONOFFCNFG1, ONOFFCNFG2, IRQTOPM, 0x0e,     0x12,    0x43,
                                   0x44,       0x45,       0x4f,    LDO0_CFG, LDO1_CFG};
    uint8_t v[sizeof(regs)] = {};
    uint8_t rtcMask = 0;
    uint8_t m77801 = 0;
    int err = 0;
    for (size_t i = 0; i < sizeof(regs) && !err; ++i)
        err = readByte(kPmic, regs[i], &v[i]);
    if (!err)
        err = readByte(kRtc, RTC_INT_MASK, &rtcMask);
    const int m77801Err = readByte(kMax77801, kMax77801Config1, &m77801);
    snprintf(
        line, size,
        "ONOFF %02x/%02x IRQM %02x/%02x/%02x/%02x FPS %02x/%02x/%02x SD0F %02x L0/1 %02x/%02x M801 %02x(%d) err %d",
        v[0], v[1], v[2], v[3], v[4], rtcMask, v[5], v[6], v[7], v[8], v[9], v[10], m77801, m77801Err, err);
}

extern "C" void switch_pmic_rails_report(char *line, size_t size)
{
    static const uint8_t m812Regs[] = {0x06, 0x23, 0x24, 0x25, 0x26};
    static const uint8_t pmicRegs[] = {0x16, 0x17, 0x18, 0x19, 0x27, 0x29, 0x2b, 0x2d, 0x2f, 0x31, 0x33};
    uint8_t m812Addr = 0;
    uint8_t m812[sizeof(m812Regs)] = {};
    int m812Err = TEGRA_I2C_EIO;
    for (uint8_t addr : switchclk::kMax77812Addresses) {
        if (readByte(addr, m812Regs[0], &m812[0]) == 0) {
            m812Addr = addr;
            m812Err = 0;
            for (size_t i = 1; i < sizeof(m812Regs) && !m812Err; ++i)
                m812Err = readByte(addr, m812Regs[i], &m812[i]);
            break;
        }
    }
    uint8_t p[sizeof(pmicRegs)] = {};
    int pmicErr = 0;
    for (size_t i = 0; i < sizeof(pmicRegs) && !pmicErr; ++i)
        pmicErr = readByte(kPmic, pmicRegs[i], &p[i]);
    snprintf(line, size,
             "M812@%02x EN %02x V %02x/%02x/%02x/%02x SD %02x/%02x/%02x/%02x L2..8 %02x/%02x/%02x/%02x/%02x/%02x/%02x "
             "(%d/%d)",
             m812Addr, m812[0], m812[1], m812[2], m812[3], m812[4], p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
             p[8], p[9], p[10], m812Err, pmicErr);
}

extern "C" void switch_pmic_rail_cfg_report(char *line, size_t size)
{
    uint8_t m812Cfg[4] = {};
    int m812Err = TEGRA_I2C_EIO;
    for (uint8_t addr : switchclk::kMax77812Addresses) {
        if (readByte(addr, switch_pmic_sleep::kMax77812CfgRegs[0], &m812Cfg[0]) == 0) {
            m812Err = 0;
            for (size_t i = 1; i < sizeof(m812Cfg) && !m812Err; ++i)
                m812Err = readByte(addr, switch_pmic_sleep::kMax77812CfgRegs[i], &m812Cfg[i]);
            break;
        }
    }
    uint8_t sdCfg[4] = {};
    uint8_t fpsSd[4] = {};
    uint8_t fpsLdo[9] = {};
    uint8_t fpsGpio[3] = {};
    uint8_t gpioCfg[8] = {};
    uint8_t ameGpio = 0;
    uint8_t cnfg32k = 0;
    int pmicErr = 0;
    for (size_t i = 0; i < sizeof(sdCfg) && !pmicErr; ++i)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620SdCfgRegs[i], &sdCfg[i]);
    for (size_t i = 0; i < sizeof(fpsSd) && !pmicErr; ++i)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620FpsSdRegs[i], &fpsSd[i]);
    for (size_t i = 0; i < sizeof(fpsLdo) && !pmicErr; ++i)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620FpsLdoRegs[i], &fpsLdo[i]);
    for (size_t i = 0; i < sizeof(fpsGpio) && !pmicErr; ++i)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620FpsGpioRegs[i], &fpsGpio[i]);
    for (size_t i = 0; i < sizeof(gpioCfg) && !pmicErr; ++i)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620GpioCfgRegs[i], &gpioCfg[i]);
    if (!pmicErr)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620AmeGpioReg, &ameGpio);
    if (!pmicErr)
        pmicErr = readByte(kPmic, switch_pmic_sleep::kMax77620Cnfg1_32kReg, &cnfg32k);
    snprintf(line, size,
             "M812CFG %02x/%02x/%02x/%02x SDCFG %02x/%02x/%02x/%02x FPS_SD %02x/%02x/%02x/%02x "
             "FPS_L %02x/%02x/%02x/%02x/%02x/%02x/%02x/%02x/%02x FPS_G %02x/%02x/%02x "
             "GPIO %02x/%02x/%02x/%02x/%02x/%02x/%02x/%02x AME %02x 32K %02x (%d/%d)",
             m812Cfg[0], m812Cfg[1], m812Cfg[2], m812Cfg[3], sdCfg[0], sdCfg[1], sdCfg[2], sdCfg[3], fpsSd[0], fpsSd[1],
             fpsSd[2], fpsSd[3], fpsLdo[0], fpsLdo[1], fpsLdo[2], fpsLdo[3], fpsLdo[4], fpsLdo[5], fpsLdo[6], fpsLdo[7],
             fpsLdo[8], fpsGpio[0], fpsGpio[1], fpsGpio[2], gpioCfg[0], gpioCfg[1], gpioCfg[2], gpioCfg[3], gpioCfg[4],
             gpioCfg[5], gpioCfg[6], gpioCfg[7], ameGpio, cnfg32k, m812Err, pmicErr);
}
#endif

extern "C" void switch_rtc_interrupt(void)
{
    uint8_t pending = 0;
    SwitchRTC *rtc = __atomic_load_n(&gRTC, __ATOMIC_ACQUIRE);
    max77620::rtcLock();
    const int err = readByte(kRtc, RTC_INT, &pending);
    max77620::rtcUnlock();
    if (!err && (pending & kRtcAlarm1) && rtc)
        __atomic_store_n(&rtc->alarmFired, true, __ATOMIC_RELEASE);
}

extern "C" int switch_pmic_start(void)
{
    static bool started;
    if (started)
        return 0;
    started = true;
    reportClocks("at boot");

    // Read-only: Horizon keeps its clock in the same RTC, and writing ours would shift it.
    constexpr unsigned rtcMode = 1;
    uint8_t control = 0;
    int64_t rtcSecs = -1;
    uint64_t rtcStamp = 0;
    const int err = tegra_i2c_init(kBus) ? TEGRA_I2C_ENOTREADY : readByte(kPmic, ONOFFCNFG1, &control);
    if (err) {
        IOLog("SwitchPMIC: MAX77620 not answering on I2C5 (%d): no RTC, no power-off\n", err);
    } else {
        // Hekate programs MRT=3 (5 s); match OLED DT maxim,hard-power-off-time = <12> (Horizon OS's 12 s hold).
        const uint8_t nextControl = switch_pmic_sleep::withHardPowerOff12s(control);
        if (nextControl != control) {
            if (const int mrtErr = writeByte(kPmic, ONOFFCNFG1, nextControl))
                IOLog("SwitchPMIC: hard power-off timer not raised to 12 s (I2C5 %d)\n", mrtErr);
        }
        if (const int clockErr = moduleClockOn()) {
            IOLog("SwitchPMIC: Wi-Fi/Bluetooth 32 kHz clock not set (%d): Bluetooth will not come up\n", clockErr);
        }
        publishRTC(rtcMode, &rtcSecs, &rtcStamp);
        int recordMillic = 0;
        const enum switch_thermal_sensor recorded = switch_pmic_thermal_take(&recordMillic);
        switch_panic_save_thermal(recorded, recordMillic);
#if DEVELOPMENT || DEBUG
        switch_pmic_mark_start();
#endif
        gPmc = switch_mmio_map(kPmcPA, 0x1000);
        PE_halt_restart = haltRestart;
    }
    (void)switch_monotonic_clock_start(rtcSecs, rtcStamp);

    {
        char line[256];
        unsigned targetKhz = SWITCH_EMC_STOCK_MAX_KHZ;
        int emcErr = tegra_bpmp_emc_boot(0, line, sizeof(line));
        if (!emcErr) {
            uint32_t table[SWITCH_EMC_MAX_RATES * 2] = {};
            const int rows = tegra_bpmp_emc_rates(table, sizeof(table) / sizeof(table[0]));
            if (rows > 0) {
                static volatile uint8_t *gChipProfile, *gEmcProfile;
                volatile uint8_t *chipProfile = mapCachedMmio(&gChipProfile, 0x70000800, 0x100);
                volatile uint8_t *emcProfile = mapCachedMmio(&gEmcProfile, 0x7001b000, 0x1000);
                const uint32_t hidrev = chipProfile ? switch_mmio_read32(chipProfile, 4) : 0;
                const uint32_t fbio = emcProfile ? switch_mmio_read32(emcProfile, 0x104) : 0;
                uint8_t sd0 = 0;
                const uint32_t coreMv =
                    !err && !readByte(kPmic, 0x16, &sd0) ? 600u + static_cast<uint32_t>(sd0 & 0x7fu) * 25u / 2u : 0u;
                targetKhz = switch_emc_unlock_ceiling(table, static_cast<unsigned>(rows), SWITCH_EMC_STOCK_MAX_KHZ,
                                                      hidrev, fbio, coreMv, true);
            }
            emcErr = tegra_bpmp_emc_boot(targetKhz, line, sizeof(line));
            if (emcErr && targetKhz > SWITCH_EMC_STOCK_MAX_KHZ)
                emcErr = tegra_bpmp_emc_boot(SWITCH_EMC_STOCK_MAX_KHZ, line, sizeof(line));
        }
        IOLog("SwitchEMC: %s\n", line);
        if (!emcErr) {
            reportClocks("after EMC");
            switch_emc_start();
        }
    }
    if (switch_thermal_start())
        IOLog("SwitchPMIC: SwitchThermal did not start, the board thread retries\n");
    return err ? -1 : 0;
}
