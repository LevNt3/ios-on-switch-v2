// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thermal safety for the Nintendo Switch OLED (T210B01, "Aula"): SoC and PCB temperature from the
// TMP451 on I2C1 and the fan on PWM1, on this service's own work loop. The fan curve is evaluated
// when the TMP451 ALERT line fires (temperature left the window programmed around the current fan
// level and the DFLL's limits) and whenever SOC_THERM's CPU, GPU or PLLX group moves a degree
// (SwitchSocTherm.h, its own threshold interrupt), which keeps the TMP451 reading thermalmonitord
// sees current; nothing re-reads on a timer. Each evaluation also checks that a pending ALERT reached
// the CPU (tegra_gpio_check_delivery panics when it did not).
//
// Hardware:
//   * TMP451 at 0x4C on I2C1 (switchroot tegra210b01-nx-common.dtsi temp-sensor@4c; hekate
//     bdk/thermal/tmp451.{c,h}). Remote diode = SoC, local = PCB. Integer degrees in 0x01 / 0x00,
//     sixteenths in bits 7:4 of 0x10 / 0x15, status 0x02 (bit 2 remote open; 3/4 remote low/high,
//     5/6 local low/high), config read 0x03 / write 0x09 (bit 7 ALERT masked, bit 6 shutdown, bit 5
//     THERM2 mode), conversion rate 0x0A, limits: local high/low write 0x0B/0x0C, remote high/low
//     0x0D/0x0E (+ sixteenths 0x13/0x14), remote offset 0x11/0x12, THERM limits 0x19 (remote) /
//     0x20 (local), manufacturer ID 0xFE = 0x55 (L4T drivers/misc/nct1008.c register map).
//   * ALERT (interrupt mode, active low) is wired to GPIO PX4 (DT interrupts = <TEGRA_GPIO(X, 4)
//     IRQ_TYPE_LEVEL_LOW>); it asserts while a reading is above a high or at/below a low limit, and
//     reading the status register clears it once the condition is gone. L4T's nct1008 driver handles
//     it the same way: reprogram the limits around the current trip, then read the status.
//   * Initialized like hekate tmp451_init() (CONFIG 0x80 there: ALERT masked, running, 0..127 C;
//     0x00 here: ALERT unmasked). Nyx's hw_deinit (BDK_HW_EXTRA_DEINIT) leaves
//     the sensor in shutdown (tmp451_end, 0xC0), where the registers keep their last value, so it is
//     always written. Remote offset -12.5 C on T210B01 (hekate 0xF3/0x80; L4T DT offset-hi-res
//     0xF38 agrees). THERM limits as L4T (DT loc-shutdown-limit 120, ext-shutdown-limit 99, written
//     by nct1008_{loc,ext}_sensor_init); where THERM goes on this board is unverified.
//   * Fan (hekate bdk/thermal/fan.c and power/regulator_5v.c, T210B01 path): 5 V battery regulator
//     enable on GPIO PA5 (pinmux SATA_LED_ACTIVE), fan PWM on PWM1 (0x7000A010) through pin
//     LCD_GPIO2 / PV4 in SFIO mode. Inverted: the duty field (bits 24:16, 256 = always high) is the
//     time the line is high, and high stops the fan. Hekate enables the PWM clock for the fan only
//     on Aula (no PWM backlight there): CLK_M / 3 = 6.4 MHz, so 25 kHz with PFM 0. The regulator
//     stays on (it also feeds the Joy-Con rails); a stopped fan is PWM always-high, as in hekate.
//     The fan has no interrupt of its own (tachometer on PS7 is not used).
//   * Curve: L4T thermal-fan-est (CTCaer switch-l4t-kernel-nvidia drivers/misc/therm_tskin_fan_est.c)
//     with the OLED's coefficients and profiles (switchroot tegra210b01-fric.dts, hysteresis from
//     tegra210b01-nx-common.dtsi): skin = max over {SoC, PCB} of (T * a + b * 1000) / 10000 + 500
//     (m C); the trip level rises when skin reaches a trip and falls below trip - hysteresis; the
//     fan gets the pwm-fan active_pwm of that level, out of active_pwm_max 256. Console is L4T's
//     default profile, the one used; Handheld is its quieter-skin, louder-fan one.
//
// Fail-safe: start() runs the fan at kSafeDrive with MMIO only, before any I2C. A failed reading
// (I2C error, wrong ID, open SoC diode, sensor found in shutdown) runs it at full speed until a
// good reading comes back; the sensor is re-initialized a second later. The ALERT event source is
// enabled once the first window is programmed, and is off while the sensor is being re-initialized
// (the line cannot be released then; the fan is at full speed meanwhile). An ALERT line that keeps
// firing without being released (more than kAlertBurst times in a second) panics with the GPIO state.
//
// CPU operating point. XNU does no DVFS, so the A57 cluster otherwise stays
// where hekate left it: 998.4 MHz on PLLX at 800 mV (SwitchClocks.h). Only from this service's own work
// loop, once it has a good reading and the ALERT armed, the CPU goes on L4T's closed-loop DFLL with an on-demand
// governor (the default, see "DFLL on demand" below), or climbs a short ladder of L4T rates on PLLX and stays there
// (boot-arg switch-no-dfll, or a chip the DFLL does not fit). Sources: "L4T" =
// CTCaer/switch-l4t-kernel-4.9 2d0059fd; DT = switchroot tegra210b01-nx-pmic.dtsi / nx-common.dtsi.
//   * L4T has no PLLX voltage for these rates on T210B01. Its PLL table (tegra210-dvfs.c:571-601,
//     CPUB01_PLL_CVB_TABLE) is a flat 1120 mV from 1020 MHz, but set_cpu_dvfs_data() adds CVB_PLL_MARGIN
//     (30 %, :39, :1151) = 1456 mV, above the CPU's DVFS ceiling (rail nominal, :1071, :1179), so
//     tegra-dvfs.c:545-549 refuses every PLLX rate above 918 MHz: L4T runs them only on the DFLL, at the
//     per-chip CVB voltage (clk-tegra124-dfll-fcpu.c:610-648 CPUB01_CVB_TABLE, the row every T210B01
//     speedo takes, :650-676). So the PLL ladder here is our rule, built from L4T's numbers: VDD_CPU at
//     kPerfMilliVolts = 1120 mV, L4T's T210B01 CPU maximum (:654; the vdd-cpu rail max is 1125,
//     tegra210-dvfs.c:187), and a rung only if this chip's L4T CVB voltage for it plus kPllMarginPct
//     (20 %) fits under 1120 mV. A fixed clock cannot slow down under droop as the DFLL does; on T210,
//     where L4T has both tables, the raw PLL characterization asks 5-17 % more than the DFLL CVB at
//     1734 MHz (CPU_PLL_CVB_TABLE vs CPU_CVB_TABLE), and the GPU uses the same 20 % (TegraGM20B gpu_clock.c
//     FIXED_PLL_MARGIN_PCT). The CPU speedo is FUSE_CPU_SPEEDO_0 as L4T's speedo-tegra210.c:273,292-293
//     reads it on T210B01 (process 0 below 1650, :52; speedo ID 3 for SKU 0x87, else 0, :180-207; both
//     IDs use CPUB01_CVB_TABLE). Typical speedos (1600-1700) reach 1683 or 1785 MHz; a slow chip stops
//     lower. Every rung is far below L4T's default top, 1963.5 MHz (nx-common.dtsi max-safe-frequency).
//   * Rungs: L4T's freq-table rows 1224/1428/1581/1683/1785 MHz programmed as
//     tegra210b01_pll_fixed_mdiv_cfg() (clk-tegra210b01.c:1260-1293) does: M = 2 (19.2 MHz comparison),
//     P = ceil(vco_min 1300 MHz / rate), N = rate * P / 19.2 MHz rounded down (1219.2, 1420.8, 1574.4,
//     1670.4, 1766.4 MHz). Each rung parks the cluster on PLLP_OUT4 (408 MHz) while PLLX is stopped,
//     given its dividers and relocked, as L4T's _program_pll (clk-pll.c) under tegra124-cpufreq's backup
//     does. That backup is CCLK source 5, pll_p_out4, not source 4 (pll_p): the T210 cpu node's "pll_p" is
//     TEGRA210_CLK_PLL_P_OUT4 (Linux tegra210.dtsi:1950-1954), and L4T builds it as pll_p -> the
//     pll_p_out_cpu gate (CLK_OUT_ENB_Y bit 31, peripheral 223) -> the PLLP_OUTB OUT4 divider and enable
//     (clk-tegra-periph.c:863,1039-1060). Hekate never opens that gate (only CLK_OUT_ENB_Y = MC_CDPA|MC_CCPA,
//     and on T210 only, hw_init.c:253); it leaves OUT4 at 408 MHz, enabled (PLLP_OUTB 0x30003, :393). The
//     gate is opened before the mux moves and closed once the cluster is back on PLLX, as the clock framework
//     does around clk_set_parent; L4T opens it by hand around SC7 (clk-tegra210.c:3990-3993,4155-4158).
//     (On hardware, moving every source to 4 with the gate shut stopped the cluster at once.) The cluster
//     mux is L4T's CCLKG_BURST_POLICY 0x368 (clk-tegra-super-gen4.c:33), and as clk_super_set_parent
//     (clk-super.c:72-120) only the RUN source field changes, followed by 2 us; SUPER_CCLKG_DIVIDER is left
//     alone (1:1 as hekate sets it; L4T only touches its thermal-control bit). The CCLK_BURST_POLICY alias at
//     0x20 that hekate writes must read the same, and the mux must read back PLLP_OUT4 before PLLX is ever
//     stopped: a cluster still on PLLX would stop dead with it.
//   * VDD_CPU is the MAX77812's M4 on I2C5 (DT max77812@33 m4vout "vdd-cpu"). Hekate never configures
//     the chip (bdk/power/max7762x.c), so its current limit is whatever the PMIC came up with; L4T sets
//     M4's to 7.2 A (DT maxim,peak-current-limit-ua; max77812-regulator.c:283-357) and so, by
//     hekate's note, does HOS (max77812.h M4_CFG). That is done before VDD_CPU moves. The DT's slew is
//     5 mV/us; the 1 ms settle covers the slowest code (1.25 mV/us) for any step here. An ES2 MAX77812,
//     which L4T trims first (:229-276), is refused.
//   * Steps, one log line each with perfTrace (otherwise one line at the end): 1 relock PLLX at
//     the boot dividers through PLLP_OUT4 (the mux path with nothing electrical changed), 2 M4 current limit,
//     3 VDD_CPU 1120 mV at the boot clock, 4.. one rung each. perfSteps = N stops after step N (0:
//     read and report only), so a hardware test can stop below a failing step; both are set in source for such a
//     test, never at boot. perfTrace logs before every sub-step and then sleeps kTraceMS, after a kTraceDelayMS start delay, so the lagging
//     console has drawn the step in flight when anything stops; it holds the work loop meanwhile (ALERTs
//     wait). Down: the clock first, then VDD_CPU. Other CPUs and interrupts keep running throughout: the
//     super-clock mux switches glitch-free (L4T clk-super.c switches it under a spinlock with udelay(2)),
//     the generic timer is not on CCLK, and TegraI2C serializes I2C5 with the GPU's VDD_GPU traffic (it
//     writes M1_VOUT and EN_CTRL, never M4).
//   * DFLL on demand (the default): L4T's normal mode, the DFLL in closed loop (drivers/TegraDFLL,
//     vendored clk-dfll.c), entered at 1785 MHz (Horizon's boost clock, the most this port runs), then moved by
//     SwitchPerfGovernor.cpp between the DFLL's own OPP rows from the CVB Vmin row (918 MHz at 620 mV on speedo 1659)
//     up to 1785 MHz as the scheduler's load, touches, missed frames and launches ask; the boot holds the top until
//     System Boot Complete. Each pair is L4T's: the DFLL's CVB voltage for that row; the rail itself is what the closed
//     loop finds the DVCO needs, never above the LUT's top or the thermal cap. A rate the DFLL refuses fails that
//     request alone (one line, SwitchThermalDfll.h): the DFLL keeps the rate it runs and the governor's next tick asks
//     again.
//   * governed false on the DFLL: the same DFLL, fixed at the measured top (the 1785 MHz row, else 1683), at the per-chip
//     CVB voltage (roughly 875-1015 mV for CPU speedos 1850-1450). In both DFLL modes the thermal trips do not drop
//     the clock; they set the DFLL's L4T voltage cap and floor indices (cap 1060 mV from 64 C, 1010 mV from 84 C,
//     floor 800 mV below 20 C; 1 C hysteresis, tegra210b01-nx-common.dtsi dfll-cap-trip*/dfll-floor-trip0), and the
//     ALERT window is
//     cut at the next of those boundaries so each change comes by interrupt (governed: they also become the
//     governor's lowest and highest points, the rows at or under the floor and cap voltages). If the DFLL cannot be
//     prepared or enabled or its governor started (one log line saying why; it refuses while I2C5 is not in
//     multi-master mode) that raise fails: the CPU stays at the inherited clock and the next raise runs the same path
//     again. Only a chip the DFLL does not fit (-ENODEV) keeps the PLL mode for the boot. Losing the sensor returns
//     the CPU to PLLX until it reads again.
//     switch_thermal_cpu_quiesce() hands the CPU back to PLLX before SwitchPMIC's shut-down and restart
//     traffic on I2C5, where the DFLL would be a second master.
//   * Thermal trip: L4T caps VDD_CPU at 1060 mV from TEGRA210B01_DFLL_THERMAL_CAP_0 = 64 C
//     (dt-bindings/thermal/tegra210b01-trips.h; tegra210b01_thermal_cap_table, clk-tegra124-dfll-fcpu.c),
//     and 1120 mV is above that cap. So the SoC diode reaching kPerfTripMilliC drops the CPU back to
//     the inherited PLLX and voltage, with one log line. The drop is temporary: L4T's trip
//     (tegra210b01-nx-common.dtsi dfll-cap-trip0) has a 1 C hysteresis, so the CPU climbs again once
//     the SoC reads below kPerfTripMilliC - kPerfHysteresisMilliC, but never sooner than kPerfHoldMS
//     after the drop, so it cannot flap faster than that. While raised, the ALERT window's SoC high
//     limit is capped at the trip; while waiting to go up again, its low limit is raised to the
//     re-raise temperature: both edges come by interrupt (the hold-off expiry is a one-shot of the
//     timer). (L4T reads that trip on SOC_THERM's PLL sensor; this is the TMP451's remote diode with
//     hekate's -12.5 C offset: close, not identical.) Losing the sensor drops the CPU until it reads again; a
//     step that fails fails that raise (one line), and the next raise runs from the start.
#include <stdarg.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/thread_policy.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include <sys/reboot.h>
#include "../SwitchBattery/SwitchBattery.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../TegraI2C/TegraI2C.h"
#include "../SwitchSuspend/SwitchWake.h"
#include "SwitchClocks.h"
#include "../TegraDFLL/TegraDFLL.h"
#include "SwitchGovernor.h"
#include "SwitchPerfGovernor.h"
#include "SwitchPllxStart.h"
#include "SwitchPower.h"
#include "SwitchPowerBudget.h"
#include "../../kits/SwitchLock/SwitchAsyncFlight.h"
#include "SwitchEMC.h"
#include "SwitchEMCGovernor.h"
#include "SwitchPowerStats.h"
#include "SwitchMAX77620.h"
#include "SwitchSocTherm.h"
#include "SwitchThermalCurve.h"
#include "SwitchThermalLimits.h"
#include <os/log.h>
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchTime/SwitchTime.h"

extern "C" int tegra_gm20b_bringup_busy(void);  // drivers/TegraGM20B/TegraGM20B.cpp

extern "C" __attribute__((weak)) bool switch_displayport_connected(void)
{
    return false;
}

extern "C" __attribute__((weak)) bool switch_pd_is_docked(void)
{
    return false;
}

extern "C" __attribute__((weak)) bool switch_pd_dock_power(void)
{
    return false;
}

extern "C" __attribute__((weak)) void switch_gpu_power_policy(uint32_t max_khz, int boost_allowed, int gpu_temp_c)
{
    (void)max_khz;
    (void)boost_allowed;
    (void)gpu_temp_c;
}

// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" int reboot_kernel(int howto, char *message);  // bsd/kern/kern_shutdown.c, reboot(2)'s kernel half
// NOLINTNEXTLINE(readability-redundant-declaration): not every kernel configuration's headers declare it
extern "C" kern_return_t thread_policy_set(thread_t thread, thread_policy_flavor_t flavor, thread_policy_t policy_info,
                                           mach_msg_type_number_t count);

namespace {
constexpr vm_offset_t kCarPA = 0x60006000, kGpioPA = 0x6000D000, kPinmuxPA = 0x70003000;
constexpr vm_offset_t kPwmPA = 0x7000A000, kPmcPA = 0x7000E400;
constexpr vm_offset_t kFusePA = 0x7000F800, kApbMiscPA = 0x70000800;

// Clock and reset controller (hekate bdk/soc/clock.{c,h}); PWM is device L17.
enum : uint32_t {
    RST_DEVICES_L = 0x004,
    CLK_OUT_ENB_L = 0x010,
    CLK_SOURCE_PWM = 0x110,
    RST_DEV_L_SET = 0x300,
    RST_DEV_L_CLR = 0x304,
    CLK_ENB_L_SET = 0x320,
    CLK_ENB_L_CLR = 0x324,
    CCLKG_BURST_POLICY = 0x368,
    SUPER_CCLKG_DIVIDER = 0x36c,
    PLLP_BASE = 0x0a0,
    CLK_OUT_ENB_Y = 0x298,
    CLK_ENB_Y_SET = 0x29c,
    CLK_ENB_Y_CLR = 0x2a0,
    RST_DEVICES_Y = 0x2a4,
    RST_DEV_Y_CLR = 0x2ac,
};

constexpr uint32_t kPwmClock = 1u << 17;
constexpr uint32_t kPllpOutCpu = 1u << 31;   // bank Y bit 31: the PLLP branch to the CPU (hekate CLK_Y_PLLP_OUT_CPU)
constexpr uint32_t kOut4Running = 3u << 16;  // PLLP_OUTB OUT4 RSTN (16) and CLKEN (17), divider 31:24
constexpr uint32_t kPwmSource = (6u << 29) | 4u;  // CLK_M, 7.1 divider 4 (/3): 6.4 MHz (hekate _clock_pwm)

// Power management controller (hekate bdk/soc/pmc_t210.h): GPIO pads powered and at 1.8 V.
enum : uint32_t {
    NO_IOPOWER = 0x44,
    PWR_DET_VAL = 0xe4
};

constexpr uint32_t kPmcGpio = 1u << 21;

// Pinmux (hekate bdk/soc/pinmux.h): function 1 = GPIO PA5 / PWM1, no pull, driven.
enum : uint32_t {
    PINMUX_SATA_LED_ACTIVE = 0x04c,
    PINMUX_LCD_GPIO2 = 0x20c
};

// GPIO masked registers (hekate gpio.c port offsets; bits 15:8 select, 7:0 value as in Linux
// gpio-tegra tegra_gpio_mask_write). Port A = bank 0 port 0, port V = bank 5 port 1.
enum : uint32_t {
    MSK_CNF = 0x80,
    MSK_OE = 0x90,
    MSK_OUT = 0xa0
};

constexpr uint32_t kPortA = 0x000, kPortV = 0x504;
constexpr unsigned kPinPA5 = 5, kPinPV4 = 4;

constexpr uint32_t PWM_CSR_1 = 0x10, kPwmEnable = 1u << 31;

constexpr unsigned kBus = 1;
constexpr uint8_t kSensor = 0x4c;

enum : uint8_t {
    LocalTemp = 0x00,
    RemoteTemp = 0x01,
    Status = 0x02,
    ConfigRead = 0x03,
    ConfigWrite = 0x09,
    RateWrite = 0x0a,
    LocalHighWrite = 0x0b,
    LocalLowWrite = 0x0c,
    RemoteHighWrite = 0x0d,
    RemoteLowWrite = 0x0e,
    RemoteFraction = 0x10,
    RemoteOffsetHigh = 0x11,
    RemoteOffsetLow = 0x12,
    RemoteHighFraction = 0x13,
    RemoteLowFraction = 0x14,
    LocalFraction = 0x15,
    RemoteThermLimit = 0x19,
    LocalThermLimit = 0x20,
    ManufacturerID = 0xfe,
};

constexpr uint8_t kConfigAlertMask = 0x80, kConfigShutdown = 0x40, kStatusOpen = 0x04;
constexpr uint8_t kTexasInstruments = 0x55;
constexpr uint8_t kRateFourPerSecond = 6;

constexpr uint32_t kRetryMS = 1000;      // re-initialize a failed sensor (fan at full speed meanwhile)
constexpr uint32_t kConversionMS = 300;  // > one conversion at 4/s: the status then reflects new limits
constexpr unsigned kAlertBurst = 10;
constexpr unsigned kSafeDrive = 153;  // of 256, until the first good reading
constexpr unsigned kFullDrive = 256;
constexpr unsigned kTachMinDrive = 51;
constexpr uint32_t kTachTimeoutMS = 2000;
constexpr uint64_t kTachRecheckNS = 15ULL * 1000000000ULL;
constexpr int kCriticalMilliC = 90000;
using switch_thermal::kLevels;
using switch_thermal::kProfiles;
using switch_thermal::LimitCache;
using switch_thermal::Profile;
using switch_thermal::sensorFor;
using switch_thermal::skin;
using switch_thermal::stepFanLevel;
using switch_thermal::window;

// CPU operating point (see the top of the file).
constexpr unsigned kPerfMilliVolts = 1120;  // L4T's T210B01 CPU max_millivolts
constexpr uint8_t kPerfVout = (kPerfMilliVolts - 250) / 5;
constexpr unsigned kPllMarginPct = 20;  // over the per-chip DFLL CVB voltage, for a fixed clock
constexpr int kPerfTripMilliC = 64000;
constexpr int kPerfHysteresisMilliC = 1000;               // L4T dfll-cap-trip0 hysteresis = <1000>
constexpr uint32_t kPerfHoldMS = 5000;                    // shortest time from a drop to the next raise
constexpr uint32_t kRailSettleMS = 1;                     // 520 mV at the slowest MAX77812 slew, 1.25 mV/us, is 416 us
constexpr uint32_t kTraceMS = 400, kTraceDelayMS = 2000;  // perfTrace pacing
constexpr unsigned kStepRelock = 1, kStepCurrentLimit = 2, kStepRail = 3, kStepFirstRung = 4;

// L4T's T210B01 CPU ladder above the boot clock: freq-table row, PLLX N and P code with M = 2 (top of the
// file), and the row's CPUB01_CVB_TABLE coefficients (clk-tegra124-dfll-fcpu.c:625-630).
constexpr uint32_t kPllxM = 2;

struct Rung {
    unsigned rowMHz;
    uint32_t n, pdivCode;  // P code 0 = /1, 1 = /2 (pll_qlin_pdiv_to_hw)
    int32_t c0, c1, c2;
};

constexpr Rung kRungs[] = {
    {1224, 127, 1, 1141084, -27735, 27},  // 38.4 MHz * 127 / 2 / 2 = 1219.2 MHz
    {1428, 74, 0, 1268729, -30745, 27},   // 1420.8 MHz
    {1581, 82, 0, 1374032, -33005, 27},   // 1574.4 MHz
    {1683, 87, 0, 1448791, -34505, 27},   // 1670.4 MHz
    {1785, 92, 0, 1527196, -36015, 27},   // 1766.4 MHz
};
constexpr unsigned kRungCount = sizeof(kRungs) / sizeof(kRungs[0]);

// Fuses (L4T offsets from the fuse cache at +0x100: fuse-tegra30.c, speedo-tegra210.c) and APB_MISC HIDREV.
constexpr uint32_t FUSE_CACHE = 0x100, FUSE_SKU_INFO = 0x010, FUSE_CPU_SPEEDO_0 = 0x014, APB_MISC_HIDREV = 0x004;
constexpr unsigned kB01ProcessSpeedo = 1650;  // speedo-tegra210.c:52

// MAX77812 (L4T max77812-regulator.c:28-101).
constexpr uint8_t kMax77812Version = 0x14, kMax77812M4Cfg = 0x32, kMax77812GlbCfg2 = 0x34;
constexpr uint8_t kPeakCurrentMask = 0x70, kPeakCurrent7200mA = 7u << 4, kVersionEs2 = 4;

// DFLL mode: the 1785 MHz CVB row (an exact multiple of the DFLL's 25.5 MHz step) and L4T's
// T210B01 thermal boundaries for the DFLL's floor and cap indices (dt-bindings/thermal/tegra210b01-trips.h
// TEGRA210B01_DFLL_THERMAL_FLOOR_0 / _CAP_0 / _CAP_1; 1 C hysteresis as the DT trips), read here on the TMP451's remote
// diode.
constexpr unsigned long kDfllRateHz = 1785000000UL;
static_assert(kDfllRateHz <= TEGRA_DFLL_CPU_MAX_HZ, "a DFLL rate");
constexpr int kDiodeFloorWarmMilliC = 20000, kDiodeCap1MilliC = 64000, kDiodeCap2MilliC = 84000;
constexpr int kDiodeBoundaries[] = {kDiodeFloorWarmMilliC, kDiodeCap1MilliC, kDiodeCap2MilliC};

volatile uint8_t *mapThermalMmio(volatile uint8_t **cache, uint64_t pa, size_t size)
{
    if (!*cache)
        *cache = switch_mmio_map(pa, size);
    return *cache;
}

constexpr uint8_t kTmp451Setup[][2] = {
    {ConfigWrite, 0},  // running, ALERT unmasked, 0..127 C
    {RemoteOffsetHigh, 0xf3}, {RemoteOffsetLow, 0x80},         {RemoteThermLimit, 99},
    {LocalThermLimit, 120},   {RateWrite, kRateFourPerSecond}, {RemoteHighFraction, 0},
    {RemoteLowFraction, 0},
};
constexpr unsigned kTmp451SetupCount = sizeof(kTmp451Setup) / sizeof(kTmp451Setup[0]);
constexpr uint8_t kTmp451ReadRegs[6] = {
    Status, ConfigRead, RemoteTemp, RemoteFraction, LocalTemp, LocalFraction,
};

int milliC(uint8_t whole, uint8_t fraction)
{
    return whole * 1000 + (fraction >> 4) * 625 / 10;
}

// Linux DIV_ROUND_CLOSEST for a positive divisor.
int64_t divRoundClosest(int64_t x, int64_t d)
{
    return x >= 0 ? (x + d / 2) / d : (x - d / 2) / d;
}

// L4T's DFLL CVB voltage for `rung` at CPU speedo `speedo` (cvb.c tegra_get_cvb_voltage, speedo scale 100,
// in uV), plus `marginPct`, rounded up to the rail's 5 mV step as tegra_round_cvb_voltage does: mV.
unsigned cvbMilliVolts(const Rung &rung, int speedo, unsigned marginPct)
{
    int64_t uv = divRoundClosest(static_cast<int64_t>(rung.c2) * speedo, 100);
    uv = divRoundClosest((uv + rung.c1) * speedo, 100) + rung.c0;
    uv = uv * (100 + marginPct) / 100;
    return uv > 0 ? static_cast<unsigned>((uv + 4999) / 5000 * 5) : 0;
}

unsigned rungKHz(const Rung &rung)
{
    return 38400u * rung.n / kPllxM / (rung.pdivCode + 1);
}

// GLB_CFG2 bits 2:0, the ramp-up slew (max77812-regulator.c slew_rate_table), in uV/us.
unsigned rampUpUvPerUs(uint8_t glbCfg2)
{
    static const uint16_t kSlew[8] = {1250, 2500, 5000, 10000, 20000, 40000, 60000, 60000};
    return kSlew[glbCfg2 & 7];
}

}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchThermal : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchThermal) enum class CpuDown {
        Hold,
        Again,
        ForGood
    };
    enum class TmpOp : uint8_t {
        Idle,
        InitId,
        InitWrite,
        ReadRegs,
        WriteLimits,
        ReleaseAlert
    };

    IOWorkLoop *loop = nullptr;
    IOWorkLoop *govLoop = nullptr;
    IOTimerEventSource *timer = nullptr;
    IOInterruptEventSource *alert = nullptr;
    IOInterruptEventSource *tachIrq = nullptr;
    IOTimerEventSource *tachTimer = nullptr;
    IOInterruptEventSource *govRestore = nullptr;
    IOInterruptEventSource *evalSignal = nullptr;
    IOInterruptEventSource *i2cDone = nullptr;
    IOSimpleLock *evalLock = nullptr;
    IOLock *perfLock = nullptr;
    SwitchAsyncFlight i2cFlight = {};
    thread_call_t perfCall = nullptr;
    volatile uint8_t *car = nullptr, *gpio = nullptr, *pinmux = nullptr, *pwm = nullptr, *pmc = nullptr;
    volatile uint8_t *fuse = nullptr, *apbMisc = nullptr;
    const Profile *profile = &kProfiles[1];
    unsigned level = 0, drive = ~0u;
    switch_burst_window alertBurst = {};
    uint64_t tachLastOkNs = 0;
    bool alertArmed = false, tachArmed = false, fanStalled = false;
    bool sensorReady = false, announced = false, reportedFailure = false, socThermListening = false;
    bool asleep = false;  // from suspend to resume: SOC_THERM's events start no evaluation
    bool reportedCritical = false;
    bool evalPending = false;
    bool perfRaiseQueued = false, perfRestoreQueued = false, perfDfllThermalQueued = false;
    int perfRaiseSoc = 0, perfThermalSoc = 0;
    char restoreWhy[64] = "";
    CpuDown restoreDown = CpuDown::Again;
    TmpOp tmpOp = TmpOp::Idle;
    unsigned tmpStep = 0, tmpLimitCount = 0;
    uint8_t tmpRx[6] = {};
    uint8_t tmpLimitRegs[4] = {};
    uint8_t tmpLimitVals[4] = {};
    uint8_t tmpStatus = 0, tmpConfig = 0, tmpRemote = 0, tmpRemoteFrac = 0, tmpLocal = 0, tmpLocalFrac = 0;
    bool evalFromAlert = false, evalDeferred = false, evalDeferredAlert = false, releaseDeferred = false;
    tegra_i2c_request i2cReq = {};
    int64_t pubSoc = INT64_MIN, pubPcb = INT64_MIN, pubSkin = INT64_MIN, pubFan = INT64_MIN;
    int64_t pubCpuMhz = INT64_MIN, pubCpuSource = INT64_MIN;
    uint8_t budgetTier = 0;
    uint32_t lastBudgetCpuKhz = 0, lastBudgetGpuKhz = 0;
    bool lastBudgetBoost = false;
    LimitCache limits = {};
    // CPU operating point: wanted, raised now (VDD_CPU above the boot value), or settled for this boot (shutting down,
    // a chip whose CVB rules the raise out, or stopped by perfSteps: never raised again). A thermal trip only holds it
    // down until perfHoldUntil.
    bool perfWanted = false, perfRaised = false, perfSettled = false, perfKept = false, perfTrace = false;
    bool perfRelocked = false, perfLimited = false;  // steps 1 and 2 are done once per boot (and SC7)
    bool pllxLost = false;                           // SC7 left PLLX as the warm boot set it
    bool dfllMode = false, dfllPrepared = false;     // the CPU raises on the DFLL (no switch-no-dfll, the DFLL fits)
    bool governed = false;                           // on the DFLL, the clock follows the load (switchperf)
    bool govActive = false;                          // published to govLoop while DFLL is up and governed
    bool dfllResume = false;                         // SC7 lost the DFLL's registers and restoring them failed
    unsigned long dfllRefusedHz = 0;                 // the last rate the DFLL refused, logged once until a rate lands
    int dfllRefusedErr = 0;
    // switchperf's signal: software interrupts of this work loop, one per CPU (switchperf::Signal).
    IOInterruptEventSource *governor[switchperf::kSignalCpus] = {};
    IOTimerEventSource *alertRelease = nullptr;  // ALERT unmasked once a conversion against the new window has run
    unsigned dfllFloor = TEGRA_DFLL_FLOOR_COLD, dfllCap = TEGRA_DFLL_CAP_1010MV;  // the driver's boot defaults
    unsigned perfRaises = 0, perfSteps = ~0u;
    unsigned perfTop = 0, perfRung = 0;  // rungs this chip may use; the rung running now (0: boot clock)
    int cpuSpeedo = 0, cpuSpeedoId = 0, cpuProcess = 0;
    uint64_t perfHoldUntil = 0;         // mach_absolute_time() before which no raise happens
    uint8_t cpuRail = 0, keptVout = 0;  // MAX77812 address; VDD_CPU code as the boot chain left it
    uint8_t m4Cfg = 0, m4CfgBoot = 0, glbCfg2 = 0, pmicVersion = 0;  // M4_CFG now, and as first read this boot
    bool m4CfgKept = false;
    char clockState[256] = "";              // CCLKG, divider, PLLP and its CPU branch as found, for the log
    uint32_t keptPolicy = 0, keptPllx = 0;  // CCLKG_BURST_POLICY and PLLX_BASE as the boot chain left them
    uint32_t keptOutb = 0;                  // PLLP_OUTB with OUT4 running, the cluster's park clock

    static void timerFired(OSObject *owner, IOTimerEventSource *sender);
    static void evalSignalFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void tmpI2cCallback(void *ctx, int status);
    static void tmpI2cDoneFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void perfWorker(thread_call_param_t owner, thread_call_param_t);
    static void socThermMoved(void *ctx, enum switch_soctherm_group group, int millic);
    static void thermalShutdown(enum switch_thermal_sensor sensor, int millic);
    static void alertFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void tachFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void tachTimedOut(OSObject *owner, IOTimerEventSource *sender);
    void kickEval();
    void startTmpEvaluation(bool fromAlert);
    bool submitTmpRead(uint8_t reg, uint8_t *dst);
    bool submitTmpWrite(uint8_t reg, uint8_t val);
    void failTmpEval();
    void finishTmpOp();
    void drainTmpI2c();
    void quiesce(bool forShutdown);
    void scheduleRaiseCpu(int soc);
    void scheduleRestoreCpu(const char *why, CpuDown down);
    void scheduleDfllThermal(int soc);
    void signalGovernorHere();
    void selectProfile();
    void kickTachCheck();
    void disarmTach();
    void applyBudget(int soc, int pcb, int estimate);
    bool mapRegisters();
    void gpioMasked(uint32_t port, uint32_t reg, unsigned pin, bool value);
    void fanPowerOn();
    void setDrive(unsigned value);
    bool armAlert(int soc, int pcb);
    void failSafe(const char *what, int err);
    void publish(const char *key, int64_t value);
    void publishCached(const char *key, int64_t value, int64_t &last);
    bool evaluate();
    bool raiseCpu(int soc);
    bool preparePerf();
    bool setCurrentLimit();
    bool raiseRail();
    bool raiseDfll(int soc);
    void resumeDfll();
    void dfllRefused(unsigned long hz, int err);
    bool startGovernor(char *why, size_t len);
    void governorLimits();
    static void governorSignal(void *ctx, unsigned cpu);
    static void governorFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void governorRestoreFired(OSObject *owner, IOInterruptEventSource *sender, int count);
    void syncGovLoop() const;
    void applyGovernor();
    static void alertReleased(OSObject *owner, IOTimerEventSource *sender);
    void trace(const char *format, ...) const __printflike(2, 3);
    void updateDfllThermal(int soc);

public:
    void gpuReady();
    void dockChanged();
    void quiesceCpu();
    void shutdown();
    void suspend();
    void resume();
#if DEVELOPMENT || DEBUG
    static void dfllLandingRegister();
    void policySnapshot(struct switch_thermal_policy_snapshot *out);

private:
    bool dfllLandingRuns = false;  // the landing's steps own the DFLL until its end: governor decisions wait for it
    bool governorPending = false;  // a governor signal came while they did
    int lastSocMc = 0, lastSkinMc = 0;
    void dfllLanding();
    void dfllLandingStep();
    static int dfllLandingSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req);
#endif

private:
    void restoreCpu(const char *why, CpuDown down);

    bool perfPending() const
    {
        return perfWanted && !__atomic_load_n(&perfSettled, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE);
    }

    uint32_t holdRemainingMS() const;
    uint32_t nextTickMS(bool ok) const;
    bool runCpuFromPllx(uint32_t pllxBase, unsigned step);
    uint32_t rungBase(unsigned rung) const;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
};

OSDefineMetaClassAndStructors(SwitchThermal, IOService)

    static SwitchThermal *volatile gThermal;
static IOSimpleLock *g5vLock;
static volatile uint8_t *g5vGpio;
static unsigned g5vMask;
static bool g5vSuspended;

static void drive5vLocked()
{
    if (!g5vGpio || g5vSuspended)
        return;
    const bool on = g5vMask != 0;
    switch_mmio_write32(g5vGpio, kPortA + MSK_OUT, (1u << (kPinPA5 + 8)) | ((on ? 1u : 0u) << kPinPA5));
    (void)switch_mmio_read32(g5vGpio, kPortA + MSK_OUT);
}

extern "C" void switch_5v_rail_vote(unsigned int user_bit, bool need)
{
    if (!user_bit)
        return;
    if (!g5vLock) {
        if (need) {
            __atomic_fetch_or(&g5vMask, user_bit, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_and(&g5vMask, ~user_bit, __ATOMIC_RELEASE);
        }
        return;
    }
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(g5vLock);
    const unsigned next = need ? (g5vMask | user_bit) : (g5vMask & ~user_bit);
    if (next != g5vMask) {
        g5vMask = next;
        drive5vLocked();
    }
    IOSimpleLockUnlockEnableInterrupt(g5vLock, s);
}

// The whole last good reading for thermalmonitord's sensors (switch_thermal_tmp451): written by the work loop only, as
// generation (odd while writing), values, generation.
static uint32_t gReadingGen;
static int gReadingSoc, gReadingPcb;
static uint64_t gReadingAt;  // 0: none

static void storeReading(bool good, int soc, int pcb)
{
    __atomic_store_n(&gReadingGen, gReadingGen + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&gReadingSoc, soc, __ATOMIC_RELAXED);
    __atomic_store_n(&gReadingPcb, pcb, __ATOMIC_RELAXED);
    const uint64_t before = __atomic_load_n(&gReadingAt, __ATOMIC_RELAXED);
    __atomic_store_n(&gReadingAt, good ? mach_absolute_time() : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gReadingGen, gReadingGen + 1, __ATOMIC_RELEASE);
    if ((before == 0u) != !good)
        switch_sensors_note();  // thermalmonitord's sensors gained or lost the TMP451
}

bool SwitchThermal::mapRegisters()
{
    static volatile uint8_t *gCar, *gGpio, *gPinmux, *gPwm, *gPmc;
    car = mapThermalMmio(&gCar, kCarPA, 0x1000);
    gpio = mapThermalMmio(&gGpio, kGpioPA, 0x1000);
    pinmux = mapThermalMmio(&gPinmux, kPinmuxPA, 0x1000);
    pwm = mapThermalMmio(&gPwm, kPwmPA, 0x100);
    pmc = mapThermalMmio(&gPmc, kPmcPA, 0x100);
    return (car != nullptr) && (gpio != nullptr) && (pinmux != nullptr) && (pwm != nullptr) && (pmc != nullptr);
}

void SwitchThermal::gpioMasked(uint32_t port, uint32_t reg, unsigned pin, bool value)
{
    switch_mmio_write32(gpio, port + reg, (1u << (pin + 8)) | ((value ? 1u : 0u) << pin));
    (void)switch_mmio_read32(gpio, port + reg);
}

// hekate fan_set_duty() first-call setup plus regulator_5v_enable(), T210B01 branch.
void SwitchThermal::fanPowerOn()
{
    // The PWM block must be clocked and out of reset before its registers are touched. Left alone
    // if something already runs it (hekate's Nyx enables it and keeps it on after its fan stops).
    // PWM0 is the LCD models' backlight, so a running block changes clock source without a reset.
    const bool running = (switch_mmio_read32(car, CLK_OUT_ENB_L) & kPwmClock) != 0 &&
                         (switch_mmio_read32(car, RST_DEVICES_L) & kPwmClock) == 0;
    if (!running || switch_mmio_read32(car, CLK_SOURCE_PWM) != kPwmSource) {
        if (!running) {
            switch_mmio_write32(car, RST_DEV_L_SET, kPwmClock);
            switch_mmio_write32(car, CLK_ENB_L_CLR, kPwmClock);
        }
        switch_mmio_write32(car, CLK_SOURCE_PWM, kPwmSource);
        switch_mmio_write32(car, CLK_ENB_L_SET, kPwmClock);
        IODelay(2);
        switch_mmio_write32(car, RST_DEV_L_CLR, kPwmClock);
        (void)switch_mmio_read32(car, RST_DEVICES_L);
    }
    switch_mmio_write32(pwm, PWM_CSR_1, kPwmEnable | (256u << 16));  // stopped until the pin is switched over

    switch_mmio_write32(pinmux, PINMUX_SATA_LED_ACTIVE, 1);
    gpioMasked(kPortA, MSK_CNF, kPinPA5, true);
    if (g5vLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(g5vLock);
        g5vGpio = gpio;
        g5vSuspended = false;
        drive5vLocked();
        IOSimpleLockUnlockEnableInterrupt(g5vLock, s);
    } else {
        gpioMasked(kPortA, MSK_OUT, kPinPA5, __atomic_load_n(&g5vMask, __ATOMIC_ACQUIRE) != 0);
    }
    gpioMasked(kPortA, MSK_OE, kPinPA5, true);
    if (switch_mmio_read32(pmc, NO_IOPOWER) & kPmcGpio) {
        switch_pmc_rmw(NO_IOPOWER, kPmcGpio, 0);
        (void)switch_mmio_read32(pmc, NO_IOPOWER);
    }
    if (switch_mmio_read32(pmc, PWR_DET_VAL) & kPmcGpio) {
        switch_pmc_rmw(PWR_DET_VAL, kPmcGpio, 0);
        (void)switch_mmio_read32(pmc, PWR_DET_VAL);
    }

    switch_mmio_write32(pinmux, PINMUX_LCD_GPIO2, 1);
    (void)switch_mmio_read32(pinmux, PINMUX_LCD_GPIO2);
    gpioMasked(kPortV, MSK_CNF, kPinPV4, false);
}

void SwitchThermal::setDrive(unsigned value)
{
    if (value > kFullDrive)
        value = kFullDrive;
    if (value == drive)
        return;
    drive = value;
    if (value > 0)
        switch_5v_rail_vote(SWITCH_5V_FAN, true);
    switch_mmio_write32(pwm, PWM_CSR_1, kPwmEnable | ((kFullDrive - value) << 16));
    (void)switch_mmio_read32(pwm, PWM_CSR_1);
    if (value == 0)
        switch_5v_rail_vote(SWITCH_5V_FAN, false);
}

void SwitchThermal::publish(const char *key, int64_t value)
{
    if (OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(value), 32)) {
        setProperty(key, number);
        number->release();
    }
}

void SwitchThermal::publishCached(const char *key, int64_t value, int64_t &last)
{
    if (last == value)
        return;
    last = value;
    publish(key, value);
}

void SwitchThermal::failSafe(const char *what, int err)
{
    setDrive(kFullDrive);
    publishCached("FanDrive", kFullDrive, pubFan);
    sensorReady = false;
    limits.invalidate();
    storeReading(false, 0, 0);
    scheduleRestoreCpu(what, CpuDown::Again);  // no raised clocks without a working sensor: up again once it reads
    switch_emc_thermal_update(SWITCH_EMC_THERMAL_CAP_MC);
    if (!reportedFailure)
        IOLog("SwitchThermal: %s (%d), fan at full speed\n", what, err);
    reportedFailure = true;
}

void SwitchThermal::tmpI2cCallback(void *ctx, int status)
{
    auto *self = static_cast<SwitchThermal *>(ctx);
    self->i2cFlight.complete(status, self->i2cDone);
}

bool SwitchThermal::submitTmpRead(uint8_t reg, uint8_t *dst)
{
    i2cFlight.begin();
    const int err = tegra_i2c_read_async(kBus, &i2cReq, kSensor, reg, dst, 1, &SwitchThermal::tmpI2cCallback, this);
    if (err) {
        i2cFlight.abort();
        return false;
    }
    return true;
}

bool SwitchThermal::submitTmpWrite(uint8_t reg, uint8_t val)
{
    i2cFlight.begin();
    const int err = tegra_i2c_write_async(kBus, &i2cReq, kSensor, reg, &val, 1, &SwitchThermal::tmpI2cCallback, this);
    if (err) {
        i2cFlight.abort();
        return false;
    }
    return true;
}

void SwitchThermal::drainTmpI2c()
{
    if (!i2cFlight.drainTimeoutMs(500))
        IOLog("SwitchThermal: TMP451 I2C still in flight after 500 ms\n");
}

// The window in which the fan level cannot change: up to the next trip, down to this level's trip
// minus hysteresis (each converted back to the sensor's own temperature), capped at the critical
// temperature for the SoC, and at the CPU's thermal trip while the CPU is raised. False (fan at full
// speed, sensor to be re-initialized) if the limits could not be submitted.
bool SwitchThermal::armAlert(int soc, int pcb)
{
    const bool raised = __atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE);
    const int up = level + 1 < kLevels ? profile->trip[level + 1] : INT32_MAX / 2;
    const int down = level ? profile->trip[level] - profile->hysteresis[level] : -1000000;
    int socUp = up < INT32_MAX / 2 ? sensorFor(profile->soc, up) : 127000;
    const int socCap = soc < kCriticalMilliC ? kCriticalMilliC : SWITCH_THERMAL_SHUTDOWN_DIODE_MILLIC;
    if (socUp > socCap)
        socUp = socCap;
    int socDown = level ? sensorFor(profile->soc, down) : -1000;
    if (raised && dfllMode) {
        // The next DFLL floor/cap boundary either way, so each index change comes by interrupt.
        for (const int boundary : kDiodeBoundaries) {
            if (boundary > soc && socUp > boundary)
                socUp = boundary;
            if (boundary <= soc && socDown < boundary - kPerfHysteresisMilliC)
                socDown = boundary - kPerfHysteresisMilliC;
        }
    } else if (raised && socUp > kPerfTripMilliC) {
        socUp = kPerfTripMilliC;
    }
    if (soc < SWITCH_EMC_THERMAL_CAP_MC && socUp > SWITCH_EMC_THERMAL_CAP_MC)
        socUp = SWITCH_EMC_THERMAL_CAP_MC;
    if (soc >= SWITCH_EMC_THERMAL_CAP_MC && socDown < SWITCH_EMC_THERMAL_CLEAR_MC)
        socDown = SWITCH_EMC_THERMAL_CLEAR_MC;
    if (perfPending() && soc >= kPerfTripMilliC - kPerfHysteresisMilliC &&
        socDown < kPerfTripMilliC - kPerfHysteresisMilliC) {
        socDown = kPerfTripMilliC - kPerfHysteresisMilliC;  // ALERT once the CPU may go up again
    }
    const int pcbUp = up < INT32_MAX / 2 ? sensorFor(profile->pcb, up) : 127000;
    uint8_t socHigh = 0;
    uint8_t socLow = 0;
    uint8_t pcbHigh = 0;
    uint8_t pcbLow = 0;
    window(soc, socUp, socDown, &socHigh, &socLow);
    window(pcb, pcbUp, level ? sensorFor(profile->pcb, down) : -1000, &pcbHigh, &pcbLow);
    if (limits.matches(socHigh, socLow, pcbHigh, pcbLow))
        return true;
    tmpLimitCount = 0;
    if (!limits.valid || socHigh != limits.socHigh) {
        tmpLimitRegs[tmpLimitCount] = RemoteHighWrite;
        tmpLimitVals[tmpLimitCount++] = socHigh;
    }
    if (!limits.valid || socLow != limits.socLow) {
        tmpLimitRegs[tmpLimitCount] = RemoteLowWrite;
        tmpLimitVals[tmpLimitCount++] = socLow;
    }
    if (!limits.valid || pcbHigh != limits.pcbHigh) {
        tmpLimitRegs[tmpLimitCount] = LocalHighWrite;
        tmpLimitVals[tmpLimitCount++] = pcbHigh;
    }
    if (!limits.valid || pcbLow != limits.pcbLow) {
        tmpLimitRegs[tmpLimitCount] = LocalLowWrite;
        tmpLimitVals[tmpLimitCount++] = pcbLow;
    }
    tmpOp = TmpOp::WriteLimits;
    tmpStep = 0;
    if (!submitTmpWrite(tmpLimitRegs[0], tmpLimitVals[0])) {
        tmpOp = TmpOp::Idle;
        failSafe("TMP451 limit write failed", TEGRA_I2C_EIO);
        return false;
    }
    limits.update(socHigh, socLow, pcbHigh, pcbLow);
    return true;
}

// One evaluation of the fan curve over the asynchronously read TMP451 sample; false if the reading is invalid.
bool SwitchThermal::evaluate()
{
    if (tmpConfig & kConfigShutdown) {
        failSafe("TMP451 found in shutdown", tmpConfig);
        return false;
    }
    if (tmpStatus & kStatusOpen) {
        failSafe("TMP451 SoC diode open", tmpStatus);
        return false;
    }
    const int soc = milliC(tmpRemote, tmpRemoteFrac);
    const int pcb = milliC(tmpLocal, tmpLocalFrac);
    if (soc >= SWITCH_THERMAL_SHUTDOWN_DIODE_MILLIC)
        thermalShutdown(SWITCH_THERMAL_SOC_DIODE, soc);
    reportedFailure = false;
    storeReading(true, soc, pcb);
    selectProfile();

    const int socSkin = skin(profile->soc, soc);
    const int pcbSkin = skin(profile->pcb, pcb);
    const int estimate = socSkin > pcbSkin ? socSkin : pcbSkin;
#if DEVELOPMENT || DEBUG
    const unsigned before = level;
#endif
    level = stepFanLevel(*profile, level, estimate);
    unsigned target = profile->pwm[level];
    if (soc >= kCriticalMilliC) {
        target = kFullDrive;
        if (!reportedCritical)
            IOLog("SwitchThermal: SoC at %d mC, fan at full speed\n", soc);
        reportedCritical = true;
    } else {
        reportedCritical = false;
    }
#if DEVELOPMENT || DEBUG
    if (announced && target != drive && !reportedCritical) {
        IOLog("SwitchThermal: fan level %u -> %u (%u/256): skin %d mC, SoC %d mC, PCB %d mC\n", before, level, target,
              estimate, soc, pcb);
    }
#endif
    setDrive(target);
    kickTachCheck();
#if DEVELOPMENT || DEBUG
    lastSocMc = soc;
    lastSkinMc = estimate;
#endif
    applyBudget(soc, pcb, estimate);
    switch_emc_thermal_update(soc);
    const bool raised = __atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE);
    if (raised && dfllMode)
        scheduleDfllThermal(soc);
    if (raised && !dfllMode && soc >= kPerfTripMilliC) {
        char why[48];
        snprintf(why, sizeof(why), "SoC %d.%d C reached the %d C trip", soc / 1000, soc % 1000 / 100,
                 kPerfTripMilliC / 1000);
        scheduleRestoreCpu(why, CpuDown::Hold);
    }
    if (!armAlert(soc, pcb))
        return false;
    if (tmpOp == TmpOp::Idle) {
        if (!alertArmed) {
            alertArmed = true;
            alert->enable();
        } else if (evalFromAlert) {
            alertRelease->setTimeoutMS(kConversionMS);
        }
    }
    if (perfPending() && soc < kPerfTripMilliC - kPerfHysteresisMilliC && !tegra_gm20b_bringup_busy() &&
        !holdRemainingMS()) {
        scheduleRaiseCpu(soc);
    }

    publishCached("SoCTemperature", soc, pubSoc);
    publishCached("PCBTemperature", pcb, pubPcb);
    publishCached("SkinTemperature", estimate, pubSkin);
    publishCached("FanDrive", drive, pubFan);
    if (!announced) {
        announced = true;
        const switchclk::Cpu cpu = switchclk::readCpu(car);
        publishCached("CPUClockMHz", cpu.kHz / 1000, pubCpuMhz);
        publishCached("CPUClockSource", cpu.source, pubCpuSource);
        IOLog("SwitchThermal: started (%s, SoC %d mC, PCB %d mC, fan %u/256, ALERT on GPIO %u, CPU %u MHz%s)\n",
              profile->name, soc, pcb, drive, static_cast<unsigned>(TEGRA_GPIO_TEMP_ALERT), cpu.kHz / 1000,
              perfPending() ? ", CPU raise pending" : "");
    }
    return true;
}

// Reads what the operating point depends on, once per boot (top of the file): the cluster on PLLX as hekate
// leaves it, L4T's CCLKG registers agreeing with the alias, a 38.4 MHz pll_ref, a T210B01 with its CPU speedo
// fused, PLLP_OUT4 running, VDD_CPU's MAX77812 (address, M4_VOUT, M4_CFG, slew, silicon version), and the
// rungs this chip's CVB allows. The clock registers involved go into clockState for the log. Writes nothing but the fuse clock enables (as TegraDFLL and TegraGM20B do). A refusal logs one line
// and settles the operating point for the boot.
bool SwitchThermal::preparePerf()
{
    using namespace switchclk;
    const Cpu cpu = readCpu(car);
    const uint32_t policy = switch_mmio_read32(car, CCLKG_BURST_POLICY);
    const uint32_t divider = switch_mmio_read32(car, SUPER_CCLKG_DIVIDER);
    const uint32_t pllp = switch_mmio_read32(car, PLLP_BASE);
    const uint32_t outb = switch_mmio_read32(car, PLLP_OUTB);
    const uint32_t enbY = switch_mmio_read32(car, CLK_OUT_ENB_Y);
    const char *refusal = nullptr;
    bool fact = false;  // this chip or board rules the raise out; anything else is the clock state now
    int err = 0;
    snprintf(clockState, sizeof(clockState),
             "CCLKG %#x (state %u, run source %u), SUPER_CCLKG_DIVIDER %#x, PLLP_BASE "
             "%#x, PLLP_OUTB %#x (OUT4 %s, %u kHz), CLK_OUT_ENB_Y %#x (PLLP_OUT_CPU %s), RST_DEVICES_Y bit 31 %u",
             policy, policy >> 28, (policy >> 4) & 0xf, divider, pllp, outb,
             (outb & kOut4Running) == kOut4Running ? "on" : "off", kPllpKHz * 2 / ((outb >> 24) + 2), enbY,
             enbY & kPllpOutCpu ? "on" : "off", (switch_mmio_read32(car, RST_DEVICES_Y) >> 31) & 1);
    trace("step 0: %s", clockState);
    static volatile uint8_t *gFuse, *gApbMisc;
    if (!fuse)
        fuse = mapThermalMmio(&gFuse, kFusePA, 0x400);
    if (!apbMisc)
        apbMisc = mapThermalMmio(&gApbMisc, kApbMiscPA, 0x100);
    if (!fuse || !apbMisc) {
        refusal = "FUSE/APB_MISC mapping failed";
    } else {
        switch_car_fuse_readable();
        const uint32_t hidrev = switch_mmio_read32(apbMisc, APB_MISC_HIDREV);
        const uint32_t sku = switch_mmio_read32(fuse, FUSE_CACHE + FUSE_SKU_INFO) & 0xff;
        cpuSpeedo = static_cast<int>(switch_mmio_read32(fuse, FUSE_CACHE + FUSE_CPU_SPEEDO_0));
        cpuSpeedoId = sku == 0x87 ? 3 : 0;
        cpuProcess = cpuSpeedo < static_cast<int>(kB01ProcessSpeedo) ? 0 : 1;
        // An ordered refusal chain: each read runs only once every check before it has passed.
        // NOLINTBEGIN(bugprone-assignment-in-if-condition,bugprone-assignment-in-selection-statement)
        if (policy != cpu.policy || divider != cpu.divider) {
            refusal = "CCLKG_BURST_POLICY/SUPER_CCLKG_DIVIDER differ from the 0x20/0x24 alias";
        } else if ((policy >> 28) != 2) {
            refusal = "the cluster is not in the RUN state";
        } else if (cpu.source != kSourcePllx) {
            refusal = "the CPU does not run from PLLX";
        } else if ((cpu.pllx & (kPllEnable | kPllBypass | kPllLock)) != (kPllEnable | kPllLock)) {
            refusal = "PLLX is not locked";
        } else if ((divider & (1u << 31)) && ((divider >> 8) & 0xff) != (divider & 0xff)) {
            refusal = "the CCLK divider is in use";
        } else if (refKHz(car) != 38400) {
            refusal = "pll_ref is not 38.4 MHz";
            fact = true;
        } else if ((outb & kOut4Running) != kOut4Running) {
            refusal = "PLLP_OUT4, the cluster's backup clock, is off";
        } else if (((hidrev >> 8) & 0xff) != 0x21 || ((hidrev >> 4) & 0xf) != 2) {
            refusal = "not a T210B01 (HIDREV)";
            fact = true;
        } else if (cpuSpeedo <= 0 || cpuSpeedo > 4000) {
            refusal = "the CPU speedo is not fused";
            fact = true;
        } else if ((err = readCpuRail(&cpuRail, &keptVout))) {
            refusal = "VDD_CPU (MAX77812) does not answer on I2C5";
        } else if (voutMilliVolts(keptVout) > kPerfMilliVolts) {
            refusal = "VDD_CPU is already above 1120 mV";
        } else if ((err = tegra_i2c_read(kPmicBus, cpuRail, kMax77812Version, &pmicVersion, 1)) ||
                   (err = tegra_i2c_read(kPmicBus, cpuRail, kMax77812M4Cfg, &m4Cfg, 1)) ||
                   (err = tegra_i2c_read(kPmicBus, cpuRail, kMax77812GlbCfg2, &glbCfg2, 1))) {
            refusal = "MAX77812 configuration read failed on I2C5";
        } else if ((pmicVersion & 7) == kVersionEs2) {
            refusal = "the MAX77812 is ES2 silicon, which L4T trims first";
            fact = true;
        }
        // NOLINTEND(bugprone-assignment-in-if-condition,bugprone-assignment-in-selection-statement)
    }
    if (refusal) {
        perfSettled = fact;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        IOLog("SwitchPerf: CPU raise not applied%s: %s (CCLK %#x, PLLX %#x, CPU speedo %d, I2C5 %d; %s)\n",
              fact ? " for this boot" : ", the next raise checks again", refusal, cpu.policy, cpu.pllx, cpuSpeedo, err,
              clockState);
        return false;
    }
    if (!m4CfgKept) {
        // The limit the PMIC came up with, for the log: after SC7 M4_CFG still holds the one written here.
        m4CfgKept = true;
        m4CfgBoot = m4Cfg;
    }
    perfTop = 0;
    while (perfTop < kRungCount && cvbMilliVolts(kRungs[perfTop], cpuSpeedo, kPllMarginPct) <= kPerfMilliVolts)
        ++perfTop;
    keptPolicy = policy;
    keptPllx = cpu.pllx;
    keptOutb = outb;
    perfKept = true;
    return true;
}

// Step 2: M4's peak current limit to L4T's 7.2 A (max77812_config_init: M4_CFG bits 6:4), read back.
bool SwitchThermal::setCurrentLimit()
{
    using namespace switchclk;
    uint8_t curCfg = m4Cfg;
    int err = tegra_i2c_read(kPmicBus, cpuRail, kMax77812M4Cfg, &curCfg, 1);
    if (err) {
        IOLog("SwitchPerf: CPU raise stopped at step %u: MAX77812 M4_CFG read failed (I2C5 %d)\n", kStepCurrentLimit,
              err);
        return false;
    }
    const uint8_t want = static_cast<uint8_t>((curCfg & ~static_cast<unsigned>(kPeakCurrentMask)) | kPeakCurrent7200mA);
    uint8_t check = 0;
    trace("step %u: MAX77812 0x%02x M4_CFG 0x%02x -> 0x%02x (7.2 A)", kStepCurrentLimit, cpuRail, curCfg, want);
    if (want != curCfg)
        err = tegra_i2c_write(kPmicBus, cpuRail, kMax77812M4Cfg, &want, 1);
    if (!err)
        err = tegra_i2c_read(kPmicBus, cpuRail, kMax77812M4Cfg, &check, 1);
    if (err || check != want) {
        IOLog("SwitchPerf: CPU raise stopped at step %u: MAX77812 M4_CFG write failed (I2C5 %d, reads 0x%02x)\n",
              kStepCurrentLimit, err, check);
        return false;
    }
    m4Cfg = check;
    perfLimited = true;
    return true;
}

// Step 3: VDD_CPU to kPerfMilliVolts at the clock running now, read back, then the slew settle.
bool SwitchThermal::raiseRail()
{
    using namespace switchclk;
    uint8_t check = 0;
    trace("step %u: VDD_CPU %u -> %u mV (M4_VOUT 0x%02x)", kStepRail, voutMilliVolts(keptVout), kPerfMilliVolts,
          kPerfVout);
    int err = tegra_i2c_write(kPmicBus, cpuRail, kM4Vout, &kPerfVout, 1);
    if (!err)
        err = tegra_i2c_read(kPmicBus, cpuRail, kM4Vout, &check, 1);
    if (err || check != kPerfVout) {
        (void)tegra_i2c_write(kPmicBus, cpuRail, kM4Vout, &keptVout, 1);
        IOLog("SwitchPerf: CPU raise stopped at step %u: VDD_CPU write failed (I2C5 %d, reads back %u mV)\n", kStepRail,
              err, voutMilliVolts(check));
        return false;
    }
    IOSleep(kRailSettleMS);
    __atomic_store_n(&perfRaised, true, __ATOMIC_RELEASE);
    return true;
}

uint32_t SwitchThermal::rungBase(unsigned rung) const
{
    const Rung &r = kRungs[rung];
    return (keptPllx & ~switchclk::kPllDividers) | (r.pdivCode << 20) | (r.n << 8) | kPllxM;
}

// Moves the CPU up its ladder (top of the file): steps 1 and 2 once, then VDD_CPU, then one rung after
// another, up to what this chip's CVB allows and perfSteps asks. Runs again after every temporary
// drop. A refusal or a failed step logs one line and settles it for the boot. Work loop only.
bool SwitchThermal::raiseCpu(int soc)
{
    using namespace switchclk;
    if (!perfKept && !preparePerf())
        return false;
    if (pllxLost) {
        const unsigned found = readCpu(car).kHz;
        pllxLost = false;
        // Every relock parks the cluster on PLLP_OUT4, which preparePerf found running at boot.
        const uint32_t outb = switch_mmio_read32(car, PLLP_OUTB);
        if ((outb & kOut4Running) != kOut4Running) {
            switch_mmio_write32(car, PLLP_OUTB, (outb & 0xffffu) | (keptOutb & 0xffff0000u));
            (void)switch_mmio_read32(car, PLLP_OUTB);
            IODelay(2);
        }
        if ((switch_mmio_read32(car, PLLP_OUTB) & kOut4Running) != kOut4Running) {
            IOLog("SwitchPerf: after sleep, PLLP_OUT4 is off (PLLP_OUTB %#x, kept %#x); this raise fails at %u kHz\n",
                  switch_mmio_read32(car, PLLP_OUTB), keptOutb, found);
            pllxLost = true;
            return false;
        }
        // The DFLL enable starts from PLLX at the boot rate (the PLL ladder relocks in its own first step).
        if (dfllMode && !runCpuFromPllx(keptPllx, kStepRelock)) {
            IOLog("SwitchPerf: after sleep, PLLX did not relock (CPU at %u kHz, CCLKG %#x, PLLX_BASE %#x); this raise "
                  "fails\n",
                  found, switch_mmio_read32(car, CCLKG_BURST_POLICY), switch_mmio_read32(car, PLLX_BASE));
            pllxLost = true;
            return false;
        }
        if (dfllMode) {
            perfRelocked = true;
            switch_power_journal("SwitchPerf: after sleep: CPU %u -> %u kHz on PLLX, then the DFLL", found / 1000,
                                 readCpu(car).kHz / 1000);
        }
    }
    if (dfllMode) {
        if (!perfLimited && perfSteps >= kStepCurrentLimit && !setCurrentLimit())
            return false;
        if (raiseDfll(soc)) {
            __atomic_thread_fence(__ATOMIC_RELEASE);
            return true;
        }
        if (dfllMode)
            return false;  // that raise failed (one line); a chip the DFLL does not fit goes on up the ladder
    }
    const unsigned bootKHz = readCpu(car).kHz;
    const unsigned last = kStepFirstRung - 1 + perfTop;
    const unsigned stop = perfSteps < last ? perfSteps : last;
    const char *failed = nullptr;
    if (!perfTop) {
        perfSettled = true;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        IOLog("SwitchPerf: CPU raise not applied for this boot: CPU speedo %d needs %u mV at %u MHz (L4T CVB + %u %%), "
              "above %u mV\n",
              cpuSpeedo, cvbMilliVolts(kRungs[0], cpuSpeedo, kPllMarginPct), kRungs[0].rowMHz, kPllMarginPct,
              kPerfMilliVolts);
        return false;
    }
    for (unsigned step = perfRelocked ? kStepRail : kStepRelock; step <= stop && !failed; ++step) {
        if (step == kStepRelock) {
            trace("step %u: relock PLLX at the boot dividers (%#x) through PLLP_OUT4", step, keptPllx);
            if (runCpuFromPllx(keptPllx, step)) {
                perfRelocked = true;
            } else {
                failed = "the PLLP_OUT_CPU gate or the cluster mux did not read back; CPU left on PLLX";
            }
        } else if (step == kStepCurrentLimit) {
            if (!perfLimited && !setCurrentLimit())
                failed = "";
        } else if (step == kStepRail) {
            if (!raiseRail())
                failed = "";
        } else {
            const unsigned rung = step - kStepFirstRung;
            trace("step %u: rung %u MHz = %u kHz (PLLX M%u N%u P%u, L4T CVB + %u %% = %u mV)", step,
                  kRungs[rung].rowMHz, rungKHz(kRungs[rung]), kPllxM, kRungs[rung].n, kRungs[rung].pdivCode + 1,
                  kPllMarginPct, cvbMilliVolts(kRungs[rung], cpuSpeedo, kPllMarginPct));
            if (runCpuFromPllx(rungBase(rung), step)) {
                perfRung = rung + 1;
            } else {
                failed = "the PLLP_OUT_CPU gate or the cluster mux did not read back; CPU left on PLLX";
            }
        }
        if (failed && *failed) {
            IOLog("SwitchPerf: CPU raise stopped at step %u: %s (CCLKG %#x, CCLK %#x)\n", step, failed,
                  switch_mmio_read32(car, CCLKG_BURST_POLICY), switch_mmio_read32(car, CCLK_BURST_POLICY));
        }
    }
    if (failed) {
        restoreCpu("raise stopped", CpuDown::Again);
        return false;
    }
    if (!__atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE)) {
        // perfSteps stopped it before VDD_CPU: nothing raised, nothing to come back to.
        perfSettled = true;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        // NOLINTBEGIN(clang-analyzer-security.ArrayBound): perfTop is 1 to kRungCount (0 returned above)
        IOLog("SwitchPerf: stopped after step %u of %u as perfSteps asks (CPU speedo %d id %d process %d; "
              "MAX77812 0x%02x v%u M4_CFG 0x%02x -> 0x%02x, ramp up %u uV/us; top %u MHz; %s)\n",
              stop, last, cpuSpeedo, cpuSpeedoId, cpuProcess, cpuRail, pmicVersion & 7, m4CfgBoot, m4Cfg,
              rampUpUvPerUs(glbCfg2), kRungs[perfTop - 1].rowMHz, clockState);
        // NOLINTEND(clang-analyzer-security.ArrayBound)
        return false;
    }
    ++perfRaises;
    // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): perfTop is 1 to kRungCount (0 returned above)
    const Rung &top = kRungs[perfTop - 1];
    const unsigned mhz = readCpu(car).kHz / 1000;
    publish("CPUClockMHz", mhz);
    publish("CPURaises", perfRaises);
    char next[48] = "";
    if (perfTop < kRungCount) {
        snprintf(next, sizeof(next), "; %u MHz would need %u mV", kRungs[perfTop].rowMHz,
                 cvbMilliVolts(kRungs[perfTop], cpuSpeedo, kPllMarginPct));
    }
    IOLog("SwitchPerf: CPU %u -> %u MHz at %u mV (step %u of %u, raise %u; CPU speedo %d id %d process %d, top %u MHz: "
          "L4T CVB %u mV + %u %%%s; MAX77812 0x%02x v%u M4_CFG 0x%02x -> 0x%02x, ramp up %u uV/us); SoC %d.%d C, "
          "down at %d C\n",
          bootKHz / 1000, mhz, kPerfMilliVolts, stop, last, perfRaises, cpuSpeedo, cpuSpeedoId, cpuProcess, top.rowMHz,
          cvbMilliVolts(top, cpuSpeedo, 0), kPllMarginPct, next, cpuRail, pmicVersion & 7, m4CfgBoot, m4Cfg,
          rampUpUvPerUs(glbCfg2), soc / 1000, soc % 1000 / 100, kPerfTripMilliC / 1000);
    return true;
}

// DFLL mode: L4T's floor/cap indices for this SoC temperature (1 C hysteresis on the way down), applied when they
// change. Work loop only.
void SwitchThermal::updateDfllThermal(int soc)
{
    unsigned floorIndex = soc >= kDiodeFloorWarmMilliC ? TEGRA_DFLL_FLOOR_WARM : TEGRA_DFLL_FLOOR_COLD;
    if (dfllFloor == TEGRA_DFLL_FLOOR_WARM && soc >= kDiodeFloorWarmMilliC - kPerfHysteresisMilliC) {
        floorIndex = TEGRA_DFLL_FLOOR_WARM;
    }
    unsigned capIndex = TEGRA_DFLL_CAP_NONE;
    if (soc >= kDiodeCap2MilliC) {
        capIndex = TEGRA_DFLL_CAP_1010MV;
    } else if (soc >= kDiodeCap1MilliC) {
        capIndex = TEGRA_DFLL_CAP_1060MV;
    }
    if (dfllCap == TEGRA_DFLL_CAP_1010MV && soc >= kDiodeCap2MilliC - kPerfHysteresisMilliC)
        capIndex = TEGRA_DFLL_CAP_1010MV;
    if (dfllCap == TEGRA_DFLL_CAP_1060MV && capIndex == TEGRA_DFLL_CAP_NONE &&
        soc >= kDiodeCap1MilliC - kPerfHysteresisMilliC) {
        capIndex = TEGRA_DFLL_CAP_1060MV;
    }
    if (floorIndex == dfllFloor && capIndex == dfllCap)
        return;
    const int err = tegra_dfll_cpu_set_thermal(floorIndex, capIndex);
    if (capIndex != dfllCap) {
        const char *cap = "1010 mV";
        if (capIndex == TEGRA_DFLL_CAP_NONE) {
            cap = "off";
        } else if (capIndex == TEGRA_DFLL_CAP_1060MV) {
            cap = "1060 mV";
        }
        IOLog("SwitchPerf: SoC %d.%d C: DFLL voltage cap %s (%d)\n", soc / 1000, soc % 1000 / 100, cap, err);
    }
    dfllFloor = floorIndex;
    dfllCap = capIndex;
    governorLimits();
}

// The DFLL's floor and cap now in force, as the governor's lowest and highest points. Perf thread only.
void SwitchThermal::governorLimits()
{
    unsigned floorMv = 0;
    unsigned capMv = 0;
    if (switchperf::running() && !tegra_dfll_cpu_thermal_mv(&floorMv, &capMv))
        switchperf::limits(floorMv, capMv);
}

#include "SwitchThermalDfll.h"

#if DEVELOPMENT || DEBUG
#include "SwitchThermalDfllLanding.h"
#endif

// Governed DFLL mode: the governor's points from the DFLL's own OPP table (switch_gov_cpu_table: the CVB Vmin row up to
// 1785 MHz), the clock already at the top (enable's rate). `why` gets the reason on failure, the table on success.
bool SwitchThermal::startGovernor(char *why, size_t len)
{
    uint32_t rowKhz[32];
    uint32_t rowMv[32];
    uint32_t khz[SWITCH_GOV_MAX_OPPS];
    uint32_t mv[SWITCH_GOV_MAX_OPPS];
    const int rows = tegra_dfll_cpu_opps(kDfllRateHz, rowKhz, rowMv, 32);
    if (rows <= 0) {
        snprintf(why, len, "no DFLL operating points (%d)", rows);
        return false;
    }
    // NOLINTNEXTLINE(readability-suspicious-call-argument): rowKhz is the DFLL's rows, khz the table made from them
    const unsigned count = switch_gov_cpu_table(rowKhz, rowMv, static_cast<unsigned>(rows), kDfllRateHz / 1000,
                                                rowMv[0], khz, mv, SWITCH_GOV_MAX_OPPS);
    if (!count || khz[count - 1] != kDfllRateHz / 1000) {
        snprintf(why, len, "the DFLL table ends at %u kHz, not %lu", count ? khz[count - 1] : 0, kDfllRateHz / 1000);
        return false;
    }
    const unsigned top = count - 1;
    if (!govLoop) {
        snprintf(why, len, "no governor work loop");
        return false;
    }
    for (IOInterruptEventSource *&source : governor) {
        if (source)
            continue;
        source = IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::governorFired);
        if (!source || govLoop->addEventSource(source) != kIOReturnSuccess) {
            OSSafeReleaseNULL(source);
            snprintf(why, len, "no work loop source");
            return false;
        }
        source->enable();
    }
    __atomic_store_n(&govActive, true, __ATOMIC_RELEASE);
    if (!switchperf::start(khz, mv, count, top, &SwitchThermal::governorSignal, this, why, len)) {
        __atomic_store_n(&govActive, false, __ATOMIC_RELEASE);
        return false;
    }
    governorLimits();
    size_t n = static_cast<size_t>(snprintf(why, len, "CPU governor: %u points (L4T CVB, MHz@mV):", count));
    for (unsigned i = 0; i < count && n < len; ++i)
        n += static_cast<size_t>(snprintf(why + n, len - n, " %u@%u", khz[i] / 1000, mv[i]));
    if (n < len) {
        snprintf(why + n, len - n, "; %u MHz until System Boot Complete (at the latest %u s of uptime)",
                 khz[top] / 1000, switchperf::kBootFallbackSeconds);
    }
    return true;
}

// From any context (switchperf's decisions: the scheduler's callout, a hint's interrupt or thread), on `cpu` with
// interrupts masked: wake the governor work loop through that CPU's own source, whose producer count it alone increments.
void SwitchThermal::governorSignal(void *ctx, unsigned cpu)
{
    const auto *self = static_cast<SwitchThermal *>(ctx);
    if (cpu >= switchperf::kSignalCpus)
        panic("SwitchPerf: a signal from CPU %u, beyond the %u the governor has sources for", cpu,
              switchperf::kSignalCpus);
    if (self->governor[cpu])
        self->governor[cpu]->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchThermal::signalGovernorHere()
{
    const boolean_t enabled = ml_set_interrupts_enabled(FALSE);
    governorSignal(this, static_cast<unsigned>(cpu_number()));
    ml_set_interrupts_enabled(enabled);
}

// Wait for any in-flight governor action on govLoop to finish; always called from loop (lock order: loop -> govLoop).
void SwitchThermal::syncGovLoop() const
{
    if (!govLoop)
        return;
    govLoop->runAction(
        [](OSObject *, void *, void *, void *, void *) -> IOReturn {
            return kIOReturnSuccess;
        },
        const_cast<SwitchThermal *>(this));  // NOLINT(cppcoreguidelines-pro-type-const-cast)
}

void SwitchThermal::governorRestoreFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (self)
        self->scheduleRestoreCpu("governor off", CpuDown::Again);
}

// Governor work loop: the point switchperf decided, onto the DFLL. A rate it refuses fails that request alone
// (dfllRefused). A DFLL that is no longer enabled (-EPERM) is a state bug: one line, and loop takes the CPU back to
// PLLX so the next raise starts the DFLL and the governor again.
void SwitchThermal::governorFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self || !switchperf::running())
        return;
#if DEVELOPMENT || DEBUG
    if (__atomic_load_n(&self->dfllLandingRuns, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&self->governorPending, true, __ATOMIC_RELEASE);
        return;
    }
#endif
    self->applyGovernor();
}

void SwitchThermal::applyGovernor()
{
    char line[960];
    const unsigned index = switchperf::take(line, sizeof(line));
    const bool onDfll = __atomic_load_n(&govActive, __ATOMIC_ACQUIRE);
#if SWITCH_STATS_POWER
    if (line[0]) {
        os_log(OS_LOG_DEFAULT, "%s", line);  // log only, never the boot console
        switch_power_stats_tick();
    }
#endif
    if (!onDfll)
        return;
    const unsigned long hz = static_cast<unsigned long>(switchperf::khzAt(index)) * 1000;
    if (switch_perf_cpu_khz() * 1000UL != hz) {
        const int err = hz ? tegra_dfll_cpu_set_rate(hz) : -EINVAL;
        if (err == -EPERM) {
            IOLog("SwitchPerf: the DFLL is not enabled under the governor (set_rate %d); the CPU goes back on PLLX\n",
                  err);
            if (govRestore)
                govRestore->interruptOccurred(nullptr, nullptr, 0);
            return;
        }
        if (err) {
            dfllRefused(hz, err);
        } else {
            dfllRefusedHz = 0;
            switchperf::applied(index);
        }
    }
}

void SwitchThermal::selectProfile()
{
    const Profile *want = &kProfiles[switch_power_is_docked() ? 0 : 1];
    if (want == profile)
        return;
    const char *was = profile->name;
    profile = want;
    setProperty("FanProfile", profile->name);
    if (announced)
        IOLog("SwitchThermal: fan profile %s -> %s\n", was, profile->name);
}

void SwitchThermal::disarmTach()
{
    if (tachTimer)
        tachTimer->cancelTimeout();
    if (tachArmed && tachIrq) {
        tachIrq->disable();
        tachArmed = false;
    }
}

void SwitchThermal::kickTachCheck()
{
    if (!tachIrq || !tachTimer)
        return;
    if (drive < kTachMinDrive || __atomic_load_n(&asleep, __ATOMIC_ACQUIRE)) {
        disarmTach();
        return;
    }
    if (tachArmed)
        return;
    const uint64_t nowNs = switch_now_ns();
    if (!fanStalled && tachLastOkNs && nowNs >= tachLastOkNs && nowNs - tachLastOkNs < kTachRecheckNS)
        return;
    tachArmed = true;
    tachIrq->enable();
    tachTimer->setTimeoutMS(kTachTimeoutMS);
}

void SwitchThermal::tachFired(OSObject *owner, IOInterruptEventSource *sender, int)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self)
        return;
    self->tachLastOkNs = switch_now_ns();
    sender->disable();
    self->tachArmed = false;
    if (self->tachTimer)
        self->tachTimer->cancelTimeout();
    if (self->fanStalled) {
        self->fanStalled = false;
        IOLog("SwitchThermal: fan tachometer (PS7) recovered\n");
        if (!__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
            self->kickEval();
    }
}

void SwitchThermal::tachTimedOut(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self || __atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE) || self->drive < kTachMinDrive)
        return;
    if (!self->fanStalled) {
        self->fanStalled = true;
        IOLog("SwitchThermal: fan tachometer (PS7) saw no pulses at drive %u/256; capping sustained power budget\n",
              self->drive);
        self->kickEval();
    }
}

void SwitchThermal::applyBudget(int soc, int pcb, int estimate)
{
    int gpuMc = soc;
    (void)switch_soctherm_read(SWITCH_SOCTHERM_GPU, &gpuMc);
    const switch_power_budget_input in = {
        .soc_mc = soc,
        .pcb_mc = pcb,
        .gpu_mc = gpuMc,
        .skin_mc = estimate,
        .docked = switch_power_is_docked(),
        .game_mode = switch_perf_game_mode(),
        .low_power_mode = switch_perf_low_power_mode(),
        .fan_stalled = fanStalled,
    };
    switch_power_budget budget = {};
    switch_power_budget_step(budgetTier, &in, &budget);
    budgetTier = budget.tier;
    switch_perf_thermal_budget_khz(budget.cpu_max_khz);
    switch_gpu_power_policy(budget.gpu_max_khz, budget.gpu_boost_allowed ? 1 : 0, gpuMc / 1000);
    switch_emc_power_mode(budget.emc_lpm, in.game_mode);
    if (announced && (budget.cpu_max_khz != lastBudgetCpuKhz || budget.gpu_max_khz != lastBudgetGpuKhz ||
                      budget.gpu_boost_allowed != lastBudgetBoost)) {
        os_log(OS_LOG_DEFAULT, "SwitchThermal: budget tier %u (%s%s%s%s): CPU <= %u MHz, GPU <= %u MHz (boost %s)",
               budget.tier, in.docked ? "docked" : "handheld", in.game_mode ? "+game" : "",
               in.low_power_mode ? "+lpm" : "", in.fan_stalled ? "+fan-stall" : "", budget.cpu_max_khz / 1000,
               budget.gpu_max_khz / 1000, budget.gpu_boost_allowed ? "on" : "off");
    }
    lastBudgetCpuKhz = budget.cpu_max_khz;
    lastBudgetGpuKhz = budget.gpu_max_khz;
    lastBudgetBoost = budget.gpu_boost_allowed;
}

void SwitchThermal::dockChanged()
{
    kickEval();
}

void SwitchThermal::gpuReady()
{
    if (perfPending())
        kickEval();
}

void SwitchThermal::quiesceCpu()
{
    if (perfCall)
        thread_call_cancel_wait(perfCall);
    if (!perfLock)
        return;
    IOLockLock(perfLock);
    if (__atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE) && dfllMode)
        restoreCpu("shutting down", CpuDown::ForGood);
    IOLockUnlock(perfLock);
}

void SwitchThermal::quiesce(bool forShutdown)
{
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchThermal *>(owner);
            __atomic_store_n(&self->asleep, true, __ATOMIC_RELEASE);
            if (self->timer)
                self->timer->cancelTimeout();
            if (self->alertRelease)
                self->alertRelease->cancelTimeout();
            self->disarmTach();
            if (self->alertArmed && self->alert) {
                self->alert->disable();
                self->alertArmed = false;
            }
            self->evalDeferred = false;
            self->evalDeferredAlert = false;
            self->releaseDeferred = false;
            return kIOReturnSuccess;
        },
        this);
    drainTmpI2c();
    uint8_t sleepCfg = kConfigAlertMask | kConfigShutdown;
    (void)tegra_i2c_write(kBus, kSensor, ConfigWrite, &sleepCfg, 1);
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchThermal *>(owner);
            self->tmpOp = TmpOp::Idle;
            self->setDrive(0);
            if (g5vLock) {
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(g5vLock);
                g5vSuspended = true;
                IOSimpleLockUnlockEnableInterrupt(g5vLock, s);
            }
            self->gpioMasked(kPortA, MSK_OUT, kPinPA5, false);
            return kIOReturnSuccess;
        },
        this);
    if (perfCall)
        thread_call_cancel_wait(perfCall);
    if (perfLock) {
        IOLockLock(perfLock);
        if (evalLock) {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(evalLock);
            perfRaiseQueued = false;
            perfRestoreQueued = false;
            perfDfllThermalQueued = false;
            IOSimpleLockUnlockEnableInterrupt(evalLock, s);
        }
        if (forShutdown) {
            if (__atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE))
                restoreCpu("shutting down", CpuDown::ForGood);
        } else {
            restoreCpu("system sleep", CpuDown::Hold);
        }
        IOLockUnlock(perfLock);
    }
}

void SwitchThermal::shutdown()
{
    quiesce(true);
}

void SwitchThermal::suspend()
{
    quiesce(false);
}

void SwitchThermal::resume()
{
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchThermal *>(owner);
            self->fanPowerOn();
            self->fanStalled = false;
            self->tachLastOkNs = 0;
            self->selectProfile();
            self->setDrive(0);
            self->sensorReady = false;
            self->tmpOp = TmpOp::Idle;
            self->evalDeferred = false;
            self->evalDeferredAlert = false;
            self->releaseDeferred = false;
            self->limits.invalidate();
            return kIOReturnSuccess;
        },
        this);
    if (perfLock) {
        IOLockLock(perfLock);
        resumeDfll();
        pllxLost = perfKept;
        perfRelocked = perfLimited = false;
        perfRung = 0;
        __atomic_store_n(&perfHoldUntil, 0, __ATOMIC_RELEASE);
        IOLockUnlock(perfLock);
    }
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchThermal *>(owner);
            __atomic_store_n(&self->asleep, false, __ATOMIC_RELEASE);
            self->timer->setTimeoutMS(1);
            return kIOReturnSuccess;
        },
        this);
}

uint32_t SwitchThermal::holdRemainingMS() const
{
    const uint64_t now = mach_absolute_time();
    const uint64_t until = __atomic_load_n(&perfHoldUntil, __ATOMIC_ACQUIRE);
    if (now >= until)
        return 0;
    return static_cast<uint32_t>(switch_abs_to_ms(until - now)) + 1;
}

// The timer's next shot, 0 for none: a sensor being (re)initialized, or the end of a CPU hold-off.
uint32_t SwitchThermal::nextTickMS(bool ok) const
{
    if (!ok)
        return sensorReady ? kConversionMS : kRetryMS;
    return perfPending() ? holdRemainingMS() : 0;
}

// Back to the inherited clocks: the frequency first, then VDD_CPU, with one log line. Up again as `down` says
// (CpuDown). No-op unless raised: a sensor failure before the first raise only delays it (the fan runs at full speed
// meanwhile).
void SwitchThermal::restoreCpu(const char *why, CpuDown down)
{
    using namespace switchclk;
    if (!__atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE))
        return;
    if (down == CpuDown::ForGood)
        perfSettled = true;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    switchperf::stop();  // no more decisions; the DFLL is about to go
    __atomic_store_n(&govActive, false, __ATOMIC_RELEASE);
    syncGovLoop();
    if (dfllMode) {
        char because[160] = "";
        const int err = tegra_dfll_cpu_disable_to_pllx(because, sizeof(because));
        if (!err || readCpu(car).source != kSourceDfll)
            __atomic_store_n(&perfRaised, false, __ATOMIC_RELEASE);
        publish("CPUClockMHz", switchclk::readCpu(car).kHz / 1000);
        IOLog("SwitchPerf: %s: CPU off the DFLL, back on %s%s%s\n", why, err ? "PLLP 408 MHz" : "the inherited PLLX",
              err ? ": " : "", because);
        return;
    }
    __atomic_store_n(&perfRaised, false, __ATOMIC_RELEASE);
    if (down == CpuDown::Hold) {
        uint64_t until = 0;
        clock_interval_to_deadline(kPerfHoldMS, kMillisecondScale, &until);
        __atomic_store_n(&perfHoldUntil, until, __ATOMIC_RELEASE);
    }
    if (perfRung && !runCpuFromPllx(keptPllx, 0)) {
        __atomic_store_n(&perfRaised, true, __ATOMIC_RELEASE);  // still on the rung: the next evaluation asks again
        IOLog("SwitchPerf: %s: the PLLP_OUT_CPU gate or the cluster mux did not read back (CCLKG %#x, CLK_OUT_ENB_Y "
              "%#x); CPU still at %u MHz and %u mV\n",
              why, switch_mmio_read32(car, CCLKG_BURST_POLICY), switch_mmio_read32(car, CLK_OUT_ENB_Y),
              readCpu(car).kHz / 1000, kPerfMilliVolts);
        return;
    }
    perfRung = 0;
    const int err = tegra_i2c_write(kPmicBus, cpuRail, kM4Vout, &keptVout, 1);
    if (!err)
        IOSleep(kRailSettleMS);
    const unsigned mhz = readCpu(car).kHz / 1000;
    publish("CPUClockMHz", mhz);
    char again[64];
    if (down == CpuDown::ForGood) {
        snprintf(again, sizeof(again), "for the rest of this boot");
    } else if (down == CpuDown::Again) {
        snprintf(again, sizeof(again), "up again at the next raise");
    } else {
        snprintf(again, sizeof(again), "up again below %d C, not before %u s",
                 (kPerfTripMilliC - kPerfHysteresisMilliC) / 1000, kPerfHoldMS / 1000);
    }
    IOLog("SwitchPerf: %s: CPU back to %u MHz at %u mV%s, %s\n", why, mhz, voutMilliVolts(err ? kPerfVout : keptVout),
          err ? " (VDD_CPU write failed, it stays raised)" : "", again);
}

// Runs the cluster from PLLP_OUT4 (408 MHz) while PLLX is stopped, given `pllxBase`'s dividers and
// relocked, then from PLLX again with the inherited burst policy. This is how Linux reprograms an enabled
// PLLX whose M or P changes (clk-pll.c _program_pll: disable, dividers, enable, wait for lock), with the
// CPU on its pll_p_out4 backup meanwhile (tegra124-cpufreq.c:63-68; top of the file for the gate). The
// super clock mux switches without glitches. PLLX is never stopped unless the gate, the mux and its 0x20
// alias read back (false otherwise, with the mux and gate as they were). PLLX has no lock interrupt: the
// lock time (L4T pll_x_params lock_delay 300 us) is slept out, then checked once. `step` only labels the
// trace and the panic (0: the way down).
bool SwitchThermal::runCpuFromPllx(uint32_t pllxBase, unsigned step)
{
    using namespace switchclk;
    const uint32_t parked = (keptPolicy & ~0xf0u) | (kSourcePllpOut4 << 4);  // the RUN source only
    const uint32_t gateClose =
        switch_mmio_read32(car, CLK_OUT_ENB_Y) & kPllpOutCpu ? 0 : kPllpOutCpu;  // only if it was shut
    trace("step %u: PLLP_OUT_CPU gate on (CLK_OUT_ENB_Y %#x)", step, switch_mmio_read32(car, CLK_OUT_ENB_Y));
    // clk-periph-gate.c clk_periph_enable: set, 2 us, then out of reset if it is in reset (none on hardware so far).
    switch_mmio_write32(car, CLK_ENB_Y_SET, kPllpOutCpu);
    (void)switch_mmio_read32(car, CLK_OUT_ENB_Y);
    IODelay(2);
    if (switch_mmio_read32(car, RST_DEVICES_Y) & kPllpOutCpu) {
        IODelay(5);
        switch_mmio_write32(car, RST_DEV_Y_CLR, kPllpOutCpu);
        (void)switch_mmio_read32(car, RST_DEVICES_Y);
        IODelay(2);
    }
    if (!(switch_mmio_read32(car, CLK_OUT_ENB_Y) & kPllpOutCpu) ||
        (switch_mmio_read32(car, RST_DEVICES_Y) & kPllpOutCpu)) {
        if (gateClose)
            switch_mmio_write32(car, CLK_ENB_Y_CLR, gateClose);
        return false;
    }
    trace("step %u: cluster mux to PLLP_OUT4 (CCLKG %#x)", step, parked);
    switch_mmio_write32(car, CCLKG_BURST_POLICY, parked);
    IODelay(2);  // clk-super.c clk_super_set_parent: udelay(2) after the mux write
    if (switch_mmio_read32(car, CCLKG_BURST_POLICY) != parked || switch_mmio_read32(car, CCLK_BURST_POLICY) != parked) {
        switch_mmio_write32(car, CCLKG_BURST_POLICY, keptPolicy);
        (void)switch_mmio_read32(car, CCLKG_BURST_POLICY);
        IODelay(2);
        if (gateClose)
            switch_mmio_write32(car, CLK_ENB_Y_CLR, gateClose);
        return false;
    }
    trace("step %u: PLLX off, out of IDDQ, dividers %#x, on", step, pllxBase);

    struct CarRegs {
        volatile uint8_t *car;

        uint32_t read(uint32_t offset) const
        {
            return switch_mmio_read32(car, offset);
        }

        void write(uint32_t offset, uint32_t value) const
        {
            switch_mmio_write32(car, offset, value);
        }
    } regs{car};

    // The lock time slept out (L4T pll_x_params lock_delay 300 us), then the lock read once.
    const uint32_t locked = switchpllx::start(
        regs, pllxBase,
        [](unsigned us) {
            IODelay(us);
        },
        [] {
            IOSleep(1);
        });
    if (!(locked & kPllLock)) {
        panic("SwitchPerf: PLLX did not lock at step %u (PLLX_BASE %#x, PLLX_MISC %#x); the CPU is on PLLP_OUT4 at 408 "
              "MHz",
              step, locked, switch_mmio_read32(car, PLLX_MISC));
    }
    trace("step %u: PLLX locked (%#x), cluster mux back to PLLX, then PLLP_OUT_CPU gate off", step, locked);
    switch_mmio_write32(car, CCLKG_BURST_POLICY, keptPolicy);
    (void)switch_mmio_read32(car, CCLKG_BURST_POLICY);
    IODelay(2);
    if (gateClose)  // the clock framework closes the old parent's chain after it
        switch_mmio_write32(car, CLK_ENB_Y_CLR, gateClose);
    return true;
}

// perfTrace: one line before a sub-step, then kTraceMS for the console to draw it.
void SwitchThermal::trace(const char *format, ...) const
{
    if (!perfTrace)
        return;
    char line[288];
    va_list args;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    IOLog("SwitchPerf trace: %s\n", line);
    IOSleep(kTraceMS);
}

static void armThermalTimer(IOTimerEventSource *timer, uint32_t ms)
{
    const uint32_t leewayMs = ms >= 1000 ? (ms / 5 > 5000 ? 5000 : ms / 5) : (ms >= 4 ? ms / 4 : 1);
    timer->setTimeout(kIOTimeOptionsWithLeeway, switch_abs_from_ms(ms), switch_abs_from_ms(leewayMs));
}

void SwitchThermal::kickEval()
{
    if (__atomic_load_n(&asleep, __ATOMIC_ACQUIRE) || !evalLock || !evalSignal)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(evalLock);
    const bool wake = !evalPending;
    evalPending = true;
    IOSimpleLockUnlockEnableInterrupt(evalLock, s);
    if (wake)
        evalSignal->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchThermal::evalSignalFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self || !self->evalLock)
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->evalLock);
    self->evalPending = false;
    IOSimpleLockUnlockEnableInterrupt(self->evalLock, s);
    if (__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
        return;
    self->startTmpEvaluation(false);
}

void SwitchThermal::failTmpEval()
{
    if (evalFromAlert)
        alertArmed = false;
    evalDeferred = false;
    evalDeferredAlert = false;
    armThermalTimer(timer, nextTickMS(false));
    finishTmpOp();
}

void SwitchThermal::startTmpEvaluation(bool fromAlert)
{
    if (__atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        return;
    if (tmpOp != TmpOp::Idle) {
        evalDeferred = true;
        if (fromAlert)
            evalDeferredAlert = true;
        return;
    }
    evalFromAlert = fromAlert;
    if (!sensorReady) {
        tmpOp = TmpOp::InitId;
        tmpStep = 0;
        if (!submitTmpRead(ManufacturerID, &tmpRx[0])) {
            tmpOp = TmpOp::Idle;
            failSafe("TMP451 ID read failed", TEGRA_I2C_EIO);
            failTmpEval();
        }
        return;
    }
    tmpOp = TmpOp::ReadRegs;
    tmpStep = 0;
    if (!submitTmpRead(kTmp451ReadRegs[0], &tmpRx[0])) {
        tmpOp = TmpOp::Idle;
        failSafe("TMP451 read failed", TEGRA_I2C_EIO);
        failTmpEval();
    }
}

void SwitchThermal::finishTmpOp()
{
    if (__atomic_load_n(&asleep, __ATOMIC_ACQUIRE) || tmpOp != TmpOp::Idle)
        return;
    if (releaseDeferred) {
        releaseDeferred = false;
        if (alertArmed && alert) {
            tmpOp = TmpOp::ReleaseAlert;
            if (!submitTmpRead(Status, &tmpStatus)) {
                tmpOp = TmpOp::Idle;
                alert->enable();
            } else {
                return;
            }
        }
    }
    if (evalDeferred) {
        const bool fromAlert = evalDeferredAlert;
        evalDeferred = false;
        evalDeferredAlert = false;
        startTmpEvaluation(fromAlert);
    }
}

void SwitchThermal::tmpI2cDoneFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self || self->tmpOp == TmpOp::Idle)
        return;
    if (__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE)) {
        self->tmpOp = TmpOp::Idle;
        self->evalDeferred = false;
        self->evalDeferredAlert = false;
        self->releaseDeferred = false;
        return;
    }
    const int status = self->i2cFlight.status();
    switch (self->tmpOp) {
    case TmpOp::InitId:
        if (status != TEGRA_I2C_OK) {
            self->tmpOp = TmpOp::Idle;
            self->failSafe("TMP451 ID read failed", status);
            self->failTmpEval();
            return;
        }
        if (self->tmpRx[0] != kTexasInstruments) {
            self->tmpOp = TmpOp::Idle;
            self->failSafe("unexpected TMP451 ID", self->tmpRx[0]);
            self->failTmpEval();
            return;
        }
        self->tmpOp = TmpOp::InitWrite;
        self->tmpStep = 0;
        if (!self->submitTmpWrite(kTmp451Setup[0][0], kTmp451Setup[0][1])) {
            self->tmpOp = TmpOp::Idle;
            self->failSafe("TMP451 setup failed", TEGRA_I2C_EIO);
            self->failTmpEval();
        }
        return;
    case TmpOp::InitWrite:
        if (status != TEGRA_I2C_OK) {
            self->tmpOp = TmpOp::Idle;
            self->failSafe("TMP451 setup failed", status);
            self->failTmpEval();
            return;
        }
        if (++self->tmpStep < kTmp451SetupCount) {
            if (!self->submitTmpWrite(kTmp451Setup[self->tmpStep][0], kTmp451Setup[self->tmpStep][1])) {
                self->tmpOp = TmpOp::Idle;
                self->failSafe("TMP451 setup failed", TEGRA_I2C_EIO);
                self->failTmpEval();
            }
            return;
        }
        self->sensorReady = true;
        self->limits.invalidate();
        self->tmpOp = TmpOp::Idle;
        if (self->evalFromAlert)
            self->alertArmed = false;
        self->evalDeferred = false;
        self->evalDeferredAlert = false;
        self->releaseDeferred = false;
        armThermalTimer(self->timer, kConversionMS);
        return;
    case TmpOp::ReadRegs:
        if (status != TEGRA_I2C_OK) {
            self->tmpOp = TmpOp::Idle;
            self->failSafe("TMP451 read failed", status);
            self->failTmpEval();
            return;
        }
        if (++self->tmpStep < 6) {
            if (!self->submitTmpRead(kTmp451ReadRegs[self->tmpStep], &self->tmpRx[self->tmpStep])) {
                self->tmpOp = TmpOp::Idle;
                self->failSafe("TMP451 read failed", TEGRA_I2C_EIO);
                self->failTmpEval();
            }
            return;
        }
        self->tmpStatus = self->tmpRx[0];
        self->tmpConfig = self->tmpRx[1];
        self->tmpRemote = self->tmpRx[2];
        self->tmpRemoteFrac = self->tmpRx[3];
        self->tmpLocal = self->tmpRx[4];
        self->tmpLocalFrac = self->tmpRx[5];
        self->tmpOp = TmpOp::Idle;
        if (!self->evaluate()) {
            self->failTmpEval();
            return;
        }
        if (self->tmpOp == TmpOp::Idle) {
            if (const uint32_t ms = self->nextTickMS(true))
                armThermalTimer(self->timer, ms);
            self->finishTmpOp();
        }
        return;
    case TmpOp::WriteLimits:
        if (status != TEGRA_I2C_OK) {
            self->tmpOp = TmpOp::Idle;
            self->limits.invalidate();
            self->failSafe("TMP451 limit write failed", status);
            self->failTmpEval();
            return;
        }
        if (++self->tmpStep < self->tmpLimitCount) {
            if (!self->submitTmpWrite(self->tmpLimitRegs[self->tmpStep], self->tmpLimitVals[self->tmpStep])) {
                self->tmpOp = TmpOp::Idle;
                self->limits.invalidate();
                self->failSafe("TMP451 limit write failed", TEGRA_I2C_EIO);
                self->failTmpEval();
            }
            return;
        }
        self->tmpOp = TmpOp::Idle;
        if (!self->alertArmed) {
            self->alertArmed = true;
            self->alert->enable();
        } else if (self->evalFromAlert) {
            self->alertRelease->setTimeoutMS(kConversionMS);
        }
        if (const uint32_t ms = self->nextTickMS(true))
            armThermalTimer(self->timer, ms);
        self->finishTmpOp();
        return;
    case TmpOp::ReleaseAlert:
        self->tmpOp = TmpOp::Idle;
        if (self->alertArmed && self->alert)
            self->alert->enable();
        self->finishTmpOp();
        return;
    case TmpOp::Idle:
        return;
    }
}

void SwitchThermal::scheduleRaiseCpu(int soc)
{
    if (!evalLock || !perfCall || __atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(evalLock);
    perfRaiseSoc = soc;
    perfRaiseQueued = true;
    IOSimpleLockUnlockEnableInterrupt(evalLock, s);
    thread_call_enter(perfCall);
}

void SwitchThermal::scheduleRestoreCpu(const char *why, CpuDown down)
{
    if (!evalLock || !perfCall)
        return;
    const auto rank = [](CpuDown d) -> unsigned {
        if (d == CpuDown::ForGood)
            return 2;
        return d == CpuDown::Hold ? 1 : 0;
    };
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(evalLock);
    if (!perfRestoreQueued || rank(down) >= rank(restoreDown)) {
        strlcpy(restoreWhy, why ? why : "thermal", sizeof(restoreWhy));
        restoreDown = down;
    }
    perfRestoreQueued = true;
    perfRaiseQueued = false;
    perfDfllThermalQueued = false;
    IOSimpleLockUnlockEnableInterrupt(evalLock, s);
    thread_call_enter(perfCall);
}

void SwitchThermal::scheduleDfllThermal(int soc)
{
    if (!evalLock || !perfCall || __atomic_load_n(&asleep, __ATOMIC_ACQUIRE))
        return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(evalLock);
    if (!perfRestoreQueued) {
        perfThermalSoc = soc;
        perfDfllThermalQueued = true;
    }
    IOSimpleLockUnlockEnableInterrupt(evalLock, s);
    thread_call_enter(perfCall);
}

void SwitchThermal::perfWorker(thread_call_param_t owner, thread_call_param_t)
{
    auto *self = static_cast<SwitchThermal *>(owner);
    if (!self || !self->perfLock || !self->evalLock)
        return;
    bool needReeval = false;
    IOLockLock(self->perfLock);
    for (;;) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->evalLock);
        const bool wantRestore = self->perfRestoreQueued;
        const bool wantRaise = self->perfRaiseQueued;
        const bool wantThermal = self->perfDfllThermalQueued;
        if (!wantRestore && !wantRaise && !wantThermal) {
            IOSimpleLockUnlockEnableInterrupt(self->evalLock, s);
            break;
        }
        char why[64] = "";
        CpuDown down = CpuDown::Again;
        int raiseSoc = 0;
        int thermalSoc = 0;
        if (wantRestore) {
            strlcpy(why, self->restoreWhy, sizeof(why));
            down = self->restoreDown;
            self->perfRestoreQueued = false;
            self->perfRaiseQueued = false;
            self->perfDfllThermalQueued = false;
        } else if (wantRaise) {
            raiseSoc = self->perfRaiseSoc;
            self->perfRaiseQueued = false;
        } else {
            thermalSoc = self->perfThermalSoc;
            self->perfDfllThermalQueued = false;
        }
        IOSimpleLockUnlockEnableInterrupt(self->evalLock, s);

        if (wantRestore) {
            self->restoreCpu(why, down);
            needReeval = true;
        } else if (wantRaise) {
            if (!__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE) && self->perfPending()) {
                const bool wasSettled = __atomic_load_n(&self->perfSettled, __ATOMIC_ACQUIRE);
                if (self->raiseCpu(raiseSoc) || __atomic_load_n(&self->perfSettled, __ATOMIC_ACQUIRE) != wasSettled)
                    needReeval = true;
            }
        } else if (wantThermal) {
            if (!__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&self->perfRaised, __ATOMIC_ACQUIRE) && self->dfllMode) {
                self->updateDfllThermal(thermalSoc);
            }
        }
    }
    IOLockUnlock(self->perfLock);
    if (needReeval && !__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
        self->kickEval();
}

// The staleness re-read (and the sensor's (re)initialization). A pending ALERT that never reached the
// CPU panics here rather than being picked up silently by the re-read.
void SwitchThermal::timerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self)
        return;
    if (__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
        return;
    if (self->alertArmed)
        tegra_gpio_check_delivery(TEGRA_GPIO_TEMP_ALERT, "SwitchThermal TMP451 ALERT");
    self->startTmpEvaluation(false);
}

void SwitchThermal::socThermMoved(void *ctx, enum switch_soctherm_group group, int millic)
{
    auto *self = static_cast<SwitchThermal *>(ctx);
    if (group == SWITCH_SOCTHERM_PLLX && millic >= SWITCH_THERMAL_SHUTDOWN_PLLX_MILLIC)
        thermalShutdown(SWITCH_THERMAL_PLLX, millic);
    if (__atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
        return;
    self->kickEval();
}

namespace {
struct ThermalShutdown {
    enum switch_thermal_sensor sensor;
    int millic;
};

ThermalShutdown gShutdown;
uint32_t gShutdownStarted;

// Its own thread: the record in the RTC first (the next boot files it), then reboot(2)'s own path, as Shut Down takes:
// processes ended, file systems synced and unmounted, the drivers told, the MAX77620 off (SwitchPMIC.cpp).
void shutdownThread(void *, wait_result_t)
{
    const int err = switch_pmic_thermal_record(gShutdown.sensor, gShutdown.millic);
    if (err)
        IOLog("SwitchThermal: thermal shutdown record not written (I2C5 %d); the next boot will not know why\n", err);
    char message[] = "thermal shutdown";
    reboot_kernel(RB_HALT, message);
    IOLog("SwitchThermal: thermal shutdown: a shut down was already under way\n");
}
}  // namespace

// Once per boot, from any thread: past the software shutdown threshold, the console shuts down in order before
// SOC_THERM's hardware trip would reset it.
void SwitchThermal::thermalShutdown(enum switch_thermal_sensor sensor, int millic)
{
    if (__atomic_exchange_n(&gShutdownStarted, 1u, __ATOMIC_ACQ_REL))
        return;
    gShutdown = {sensor, millic};
    const int limit =
        sensor == SWITCH_THERMAL_PLLX ? SWITCH_THERMAL_SHUTDOWN_PLLX_MILLIC : SWITCH_THERMAL_SHUTDOWN_DIODE_MILLIC;
    os_log_error(OS_LOG_DEFAULT,
                 "SwitchThermal: thermal shutdown %s %d.%d C, past its %d.%d C limit (hardware trip PLLX %d.%d C): "
                 "shutting down",
                 switch_thermal_sensor_name(sensor), millic / 1000, millic % 1000 / 100, limit / 1000,
                 limit % 1000 / 100, SWITCH_THERMAL_THERMTRIP_PLLX_MILLIC / 1000,
                 SWITCH_THERMAL_THERMTRIP_PLLX_MILLIC % 1000 / 100);
    thread_t thread = nullptr;
    if (kernel_thread_start(shutdownThread, nullptr, &thread) != KERN_SUCCESS) {
        panic("SwitchThermal: thermal shutdown %s %d mC: no thread to shut down on", switch_thermal_sensor_name(sensor),
              millic);
    }
    thread_deallocate(thread);
}

void SwitchThermal::alertFired(OSObject *owner, IOInterruptEventSource *sender, int)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self || !self->alertArmed || __atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
        return;
    if (switch_burst_window_hit(&self->alertBurst, mach_absolute_time(), 1000000000ULL, kAlertBurst, nullptr)) {
        char state[192];
        tegra_gpio_describe(TEGRA_GPIO_TEMP_ALERT, state, sizeof(state));
        panic("SwitchThermal: TMP451 ALERT fired %u times in 1 s and is not released: %s", self->alertBurst.count,
              state);
    }
    sender->disable();
    self->startTmpEvaluation(true);
}

void SwitchThermal::alertReleased(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchThermal, owner);
    if (!self || !self->alertArmed || __atomic_load_n(&self->asleep, __ATOMIC_ACQUIRE))
        return;
    if (self->tmpOp != TmpOp::Idle) {
        self->releaseDeferred = true;
        return;
    }
    self->tmpOp = TmpOp::ReleaseAlert;
    if (!self->submitTmpRead(Status, &self->tmpStatus)) {
        self->tmpOp = TmpOp::Idle;
        self->alert->enable();
    }
}

bool SwitchThermal::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    if (!mapRegisters()) {
        IOLog("SwitchThermal: register mapping failed\n");
        IOService::stop(provider);
        return false;
    }
    if (!g5vLock)
        g5vLock = IOSimpleLockAlloc();
    fanPowerOn();
    setDrive(kSafeDrive);

    perfWanted = true;
    if (perfTrace) {
        uint64_t until = 0;
        clock_interval_to_deadline(kTraceDelayMS, kMillisecondScale, &until);
        __atomic_store_n(&perfHoldUntil, until, __ATOMIC_RELEASE);
    }
    unsigned noDfll = 0;
    dfllMode = governed = PE_parse_boot_argn("switch-no-dfll", &noDfll, sizeof(noDfll)) == 0 || noDfll == 0u;
    evalLock = IOSimpleLockAlloc();
    perfLock = IOLockAlloc();
    const bool i2cFlightOk = i2cFlight.init();
    perfCall = thread_call_allocate_with_options(&SwitchThermal::perfWorker, this, THREAD_CALL_PRIORITY_KERNEL,
                                                 THREAD_CALL_OPTIONS_ONCE);
    loop = IOWorkLoop::workLoop();
    govLoop = IOWorkLoop::workLoop();
    if (govLoop) {
        if (thread_t govThread = govLoop->getThread()) {
            thread_set_thread_name(govThread, "SwitchPerfGovernor");
            // BASEPRI_KERNEL (81) - 1 = 80: just below NativeLegacyDisplay (81) so DFLL ramps never preempt flips,
            // while staying well above backboardd (55) and user threads.
            thread_precedence_policy_data_t policy = {.importance = -1};
            (void)thread_policy_set(govThread, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                                    THREAD_PRECEDENCE_POLICY_COUNT);
        }
    }
    timer = loop ? IOTimerEventSource::timerEventSource(this, &SwitchThermal::timerFired) : nullptr;
    alertRelease = loop ? IOTimerEventSource::timerEventSource(this, &SwitchThermal::alertReleased) : nullptr;
    govRestore =
        loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::governorRestoreFired) : nullptr;
    evalSignal = loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::evalSignalFired) : nullptr;
    i2cDone = loop ? IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::tmpI2cDoneFired) : nullptr;
    if (!evalLock || !perfLock || !i2cFlightOk || !perfCall || !loop || !govLoop || !timer || !alertRelease ||
        !govRestore || !evalSignal || !i2cDone || loop->addEventSource(timer) != kIOReturnSuccess ||
        loop->addEventSource(alertRelease) != kIOReturnSuccess ||
        loop->addEventSource(govRestore) != kIOReturnSuccess || loop->addEventSource(evalSignal) != kIOReturnSuccess ||
        loop->addEventSource(i2cDone) != kIOReturnSuccess) {
        IOLog("SwitchThermal: work loop setup failed, fan left at %u/256\n", drive);
        IOService::stop(provider);
        return false;
    }
    for (IOInterruptEventSource *&source : governor) {
        source = IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::governorFired);
        if (!source || govLoop->addEventSource(source) != kIOReturnSuccess) {
            OSSafeReleaseNULL(source);
            IOLog("SwitchThermal: governor work loop setup failed, fan left at %u/256\n", drive);
            IOService::stop(provider);
            return false;
        }
        source->enable();
    }
    govRestore->enable();
    evalSignal->enable();
    i2cDone->enable();
    IOService *nub = tegra_gpio_interrupt_nub(TEGRA_GPIO_TEMP_ALERT, TEGRA_GPIO_LEVEL_LOW);
    if (!nub)
        panic("SwitchThermal: no interrupt for the TMP451 ALERT (GPIO %u, level low)", TEGRA_GPIO_TEMP_ALERT);
    alert = IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::alertFired, nub, 0);
    if (!alert || loop->addEventSource(alert) != kIOReturnSuccess) {
        panic("SwitchThermal: cannot attach the TMP451 ALERT interrupt (GPIO %u)", TEGRA_GPIO_TEMP_ALERT);
    }
    if (IOService *tachNub = tegra_gpio_interrupt_nub(TEGRA_GPIO(S, 7), TEGRA_GPIO_EDGE_FALLING)) {
        tachIrq = IOInterruptEventSource::interruptEventSource(this, &SwitchThermal::tachFired, tachNub, 0);
        tachTimer = IOTimerEventSource::timerEventSource(this, &SwitchThermal::tachTimedOut);
        if (!tachIrq || !tachTimer || loop->addEventSource(tachIrq) != kIOReturnSuccess ||
            loop->addEventSource(tachTimer) != kIOReturnSuccess) {
            if (tachIrq) {
                loop->removeEventSource(tachIrq);
                OSSafeReleaseNULL(tachIrq);
            }
            if (tachTimer) {
                loop->removeEventSource(tachTimer);
                OSSafeReleaseNULL(tachTimer);
            }
        }
    }
    (void)tegra_i2c_init(kBus);
    selectProfile();
    setName("SwitchThermal");
    setProperty("FanProfile", profile->name);
    publishCached("FanDrive", drive, pubFan);
    registerService();
    timer->setTimeoutMS(1);
    if (switch_soctherm_listen(&SwitchThermal::socThermMoved, this)) {
        IOLog("SwitchThermal: no SOC_THERM events; the fan curve follows the TMP451 ALERT alone\n");
    } else {
        socThermListening = true;
    }
    return true;
}

void SwitchThermal::stop(IOService *provider)
{
    SwitchThermal *expected = this;
    (void)__atomic_compare_exchange_n(&gThermal, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (socThermListening) {
        switch_soctherm_unlisten(&SwitchThermal::socThermMoved, this);
        socThermListening = false;
    }
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchThermal *>(owner);
                __atomic_store_n(&self->asleep, true, __ATOMIC_RELEASE);
                if (self->timer)
                    self->timer->cancelTimeout();
                if (self->alertRelease)
                    self->alertRelease->cancelTimeout();
                self->disarmTach();
                if (self->alertArmed && self->alert) {
                    self->alert->disable();
                    self->alertArmed = false;
                }
                if (self->evalSignal)
                    self->evalSignal->disable();
                if (self->govRestore)
                    self->govRestore->disable();
                self->evalDeferred = false;
                self->evalDeferredAlert = false;
                self->releaseDeferred = false;
                return kIOReturnSuccess;
            },
            this);
    } else {
        __atomic_store_n(&asleep, true, __ATOMIC_RELEASE);
    }
    drainTmpI2c();
    if (perfCall)
        thread_call_cancel_wait(perfCall);
    if (perfLock) {
        IOLockLock(perfLock);
        if (__atomic_load_n(&perfRaised, __ATOMIC_ACQUIRE))
            restoreCpu("stopping", CpuDown::ForGood);
        IOLockUnlock(perfLock);
    }
    switchperf::stop();
    __atomic_store_n(&govActive, false, __ATOMIC_RELEASE);
    syncGovLoop();
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchThermal *>(owner);
                self->tmpOp = TmpOp::Idle;
                if (self->i2cDone)
                    self->i2cDone->disable();
                if (self->pwm)
                    self->setDrive(0);
                return kIOReturnSuccess;
            },
            this);
    }
    if (g5vLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(g5vLock);
        if (g5vGpio == gpio)
            g5vGpio = nullptr;
        IOSimpleLockUnlockEnableInterrupt(g5vLock, s);
    }
    IOService::stop(provider);
}

void SwitchThermal::free()
{
    SwitchThermal *expected = this;
    (void)__atomic_compare_exchange_n(&gThermal, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (socThermListening) {
        switch_soctherm_unlisten(&SwitchThermal::socThermMoved, this);
        socThermListening = false;
    }
    if (perfCall) {
        thread_call_cancel_wait(perfCall);
        thread_call_free(perfCall);
        perfCall = nullptr;
    }
    switchperf::stop();
    __atomic_store_n(&govActive, false, __ATOMIC_RELEASE);
    syncGovLoop();
    for (IOInterruptEventSource *&source : governor) {
        if (!source)
            continue;
        source->disable();
        if (govLoop)
            govLoop->removeEventSource(source);
        OSSafeReleaseNULL(source);
    }
    IOInterruptEventSource *irqs[] = {govRestore, evalSignal, i2cDone, tachIrq, alert};
    for (IOInterruptEventSource *source : irqs) {
        if (!source)
            continue;
        source->disable();
        if (loop)
            loop->removeEventSource(source);
        source->release();
    }
    govRestore = evalSignal = i2cDone = tachIrq = alert = nullptr;
    IOTimerEventSource *timers[] = {timer, alertRelease, tachTimer};
    for (IOTimerEventSource *source : timers) {
        if (!source)
            continue;
        source->cancelTimeout();
        if (loop)
            loop->removeEventSource(source);
        source->release();
    }
    timer = alertRelease = tachTimer = nullptr;
    OSSafeReleaseNULL(govLoop);
    OSSafeReleaseNULL(loop);
    i2cFlight.destroy();
    if (perfLock) {
        IOLockFree(perfLock);
        perfLock = nullptr;
    }
    if (evalLock) {
        IOSimpleLockFree(evalLock);
        evalLock = nullptr;
    }
    if (g5vLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(g5vLock);
        if (g5vGpio == gpio)
            g5vGpio = nullptr;
        IOSimpleLockUnlockEnableInterrupt(g5vLock, s);
    }
    car = gpio = pinmux = pwm = pmc = fuse = apbMisc = nullptr;
    IOService::free();
}

extern "C" int switch_thermal_start(void)
{
    if (__atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        return 0;
    IOService *resources = IOService::getResourceService();
    SwitchThermal *candidate = OSTypeAlloc(SwitchThermal);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources)) {
        IOLog("SwitchThermal: attach failed\n");
        OSSafeReleaseNULL(candidate);
        return -1;
    }
    if (!candidate->start(resources)) {
        candidate->detach(resources);
        candidate->release();
        return -1;
    }
    __atomic_store_n(&gThermal, candidate, __ATOMIC_RELEASE);
    candidate->release();
#if DEVELOPMENT || DEBUG
    SwitchThermal::dfllLandingRegister();
    switch_power_policy_sysctl_register();
#endif
    return 0;
}

#if DEVELOPMENT || DEBUG
void SwitchThermal::policySnapshot(struct switch_thermal_policy_snapshot *out)
{
    loop->runAction(
        [](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
            const auto *self = static_cast<SwitchThermal *>(owner);
            auto *snap = static_cast<switch_thermal_policy_snapshot *>(arg);
            snap->fan_profile = self->profile ? self->profile->name : "unknown";
            snap->fan_drive = self->drive == ~0u ? 0u : self->drive;
            snap->budget_cpu_khz = self->lastBudgetCpuKhz;
            snap->budget_gpu_khz = self->lastBudgetGpuKhz;
            snap->rail5v_mask = __atomic_load_n(&g5vMask, __ATOMIC_ACQUIRE);
            snap->soc_mc = self->lastSocMc;
            snap->skin_mc = self->lastSkinMc;
            snap->budget_tier = self->budgetTier;
            snap->ready = self->announced;
            snap->fan_stalled = self->fanStalled;
            snap->budget_boost = self->lastBudgetBoost;
            return kIOReturnSuccess;
        },
        this, out);
}

extern "C" bool switch_thermal_policy_snapshot_read(struct switch_thermal_policy_snapshot *out)
{
    SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE);
    if (!thermal || !out)
        return false;
    thermal->policySnapshot(out);
    return true;
}
#endif

// thermalmonitord's TMP451-backed sensors (SwitchSensors.cpp): the last good reading and its time. Any context.
extern "C" int switch_thermal_tmp451(int *soc_millic, int *pcb_millic, unsigned long long *at)
{
    for (unsigned tries = 0; tries < 4; ++tries) {
        const uint32_t g1 = __atomic_load_n(&gReadingGen, __ATOMIC_ACQUIRE);
        const int soc = __atomic_load_n(&gReadingSoc, __ATOMIC_RELAXED);
        const int pcb = __atomic_load_n(&gReadingPcb, __ATOMIC_RELAXED);
        const uint64_t when = __atomic_load_n(&gReadingAt, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if ((g1 & 1) || g1 != __atomic_load_n(&gReadingGen, __ATOMIC_RELAXED))
            continue;
        if (!when)
            return 0;
        *soc_millic = soc;
        *pcb_millic = pcb;
        *at = when;
        return 1;
    }
    return 0;  // the work loop kept writing: this read fails, the next one will not
}

extern "C" void switch_thermal_gpu_ready(void)
{
    if (SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        thermal->gpuReady();
}

extern "C" bool switch_power_is_docked(void)
{
    return switch_power_docked(switch_displayport_connected(), switch_pd_dock_power(), switch_battery_power_in());
}

extern "C" void switch_thermal_dock_changed(void)
{
    if (SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        thermal->dockChanged();
}

static volatile bool gThermalShutdown;

extern "C" void switch_thermal_cpu_quiesce(void)
{
    if (__atomic_load_n(&gThermalShutdown, __ATOMIC_ACQUIRE))
        return;
    if (SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        thermal->quiesceCpu();
}

extern "C" void switch_thermal_shutdown(void)
{
    if (__atomic_exchange_n(&gThermalShutdown, true, __ATOMIC_ACQ_REL))
        return;
    switch_emc_suspend();
    if (SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        thermal->shutdown();
}

extern "C" void switch_thermal_suspend(void)
{
    switch_emc_suspend();
    if (SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        thermal->suspend();
}

extern "C" void switch_thermal_resume(void)
{
    if (SwitchThermal *thermal = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE))
        thermal->resume();
    switch_emc_resume();
}
