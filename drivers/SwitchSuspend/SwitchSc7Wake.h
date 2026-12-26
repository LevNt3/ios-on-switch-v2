// SPDX-License-Identifier: BSD-2-Clause-Patent
// System sleep's half of waking (SwitchSuspend, SwitchSleepDevices), as plain C so test/switch_wake_test drives it on
// the host: the PMC wake events SC7 arms, the wake's reason, type and darkness, the external display across a wake,
// and the time and charge spent asleep. The wake sources with the panel off are SwitchWakeSources.h's.
//
// On arm64 the root domain does not read the wake type (IOPMrootDomain's non-x86 branch), so a full wake here means one
// whose display controller resume is not deferred, and a dark one leaves the panel and the external display down until
// something lights the panel.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// DisplayPort's resume restarts the dock's CEC, which turns the TV on, and the dock's DP wake VDMs go with it, so they
// run once for every wake that lights the panel and never for one that stays dark: on a full wake before the internal
// display (where DisplayPort always resumed), on a dark wake that brought the panel back lit right after it, and
// otherwise at the panel's first lighting. *owed: what that lighting still has to do.
static inline bool switch_external_resume_before_display(bool dark)
{
    return !dark;
}

static inline bool switch_external_resume_after_display(bool *owed, bool dark, bool display_up)
{
    const bool deferred = dark && !display_up;
    __atomic_store_n(owed, deferred, __ATOMIC_RELEASE);
    return dark && display_up;
}

static inline bool switch_external_resume_on_lighting(bool *owed)
{
    return __atomic_exchange_n(owed, false, __ATOMIC_ACQ_REL);
}

// The OLED DTB's nvidia,pmc-wakeup events (switchroot tegra210b01-nx-common.dtsi / -nx-pmic.dtsi). PMC_WAKE_* hold
// events 0-31, PMC_WAKE2_* events 32-63; a LVL bit set is active high. armed: what SwitchSuspend arms for SC7 always.
// Wi-Fi wake (8, PH2 WL_HOST_WAKE) and Bluetooth host wake (52, PH5 BT_HOST_WAKE, active low as the DTB's commented
// host-wakeup-gpios) are commented out there (switchroot powers the chip down in suspend); here each is armed when its
// driver has set the chip up to wake the host for this sleep.
// Not armed: 53, PCC1 hdmi_int_dp_hpd. The BM92T36 drives that HPD line itself from the dock's Attention VDMs
// (SwitchPDAltMode.h), and VDM_RECEIVED is set in its ALERT_ENABLE (0xa406ffff as found), so the ALERT (14) should see
// each one; whether an Attention it handles itself raises the ALERT is still to be seen on a device. The DTB gives PCC1
// no pull and no pmc-wakeup, so outside DisplayPort mode the line floats.
enum {
    SWITCH_WAKE_LOW = 0,
    SWITCH_WAKE_HIGH = 1
};

struct switch_wake_pmc_event {
    uint8_t event, level, armed;
    const char *name;
};
static const struct switch_wake_pmc_event switch_wake_pmc_events[] = {
    {51, SWITCH_WAKE_LOW, 1, "pwrbtn"},  // pwr_int_n: MAX77620 nIRQ: power key EN0 (and RTC ALARM1: switch_rtc_resume)
    {14, SWITCH_WAKE_LOW, 1, "usb-c"},   // gpio_pk4: BM92T36 USB-PD ALERT (armed while SwitchPD services it)
    {27, SWITCH_WAKE_LOW, 1,
     "battery"},  // gpio_py0: MAX17050 ALRT, charge-zone edges and critical low-battery thresholds
                  // (switch_battery_suspend; the DTB's battery-gauge@36 nvidia,pmc-wakeup 27)
                  // (armed only while the line is high)
    {16, SWITCH_WAKE_HIGH, 0, "soc-rtc"},  // rtc_irq: the PMC's own RTC (sub-2 s alarms and debug backstop)
    {35, SWITCH_WAKE_LOW, 0, "sd-cd"},     // gpio_pz1: SD card detect (both edges in the DTB)
    {6, SWITCH_WAKE_LOW, 0,
     "joycon-rail"},                   // uart2_cts (PG3): seated Right Joy-Con rail wake (armed while PG3 reads high)
    {52, SWITCH_WAKE_LOW, 0, "bt"},    // bt_wake_ap (PH5): SwitchBluetooth's sleep mode (switch_bluetooth_suspend)
    {8, SWITCH_WAKE_HIGH, 0, "wifi"},  // WiFi Wake Ap (PH2): SwitchWLAN's wake-on-WLAN
    {39, SWITCH_WAKE_HIGH, 0, "usb"},  // UTMIP port 0: a USB device's remote wake through the PMC's sleepwalk
                                       // (SwitchUSB XusbSleepwalk.h), armed when a device is on the host port;
                                       // after usb-c, so an unplug (its ALERT) is never taken for a key press
    {44, SWITCH_WAKE_HIGH, 0, "usb-ss"},  // wake2pmc_xusb_system_wakeup: a SuperSpeed device's remote wake
                                          // (TRM table 37, p.439; active high, TRM 22.8.5.1 step 2, pp.1355-1356)
};
#define SWITCH_WAKE_PMC_EVENTS (sizeof(switch_wake_pmc_events) / sizeof(switch_wake_pmc_events[0]))

// The registers for a set of events (bit n of `events` = event n): mask[0]/mask[1] = PMC_WAKE_MASK/PMC_WAKE2_MASK,
// highSet/lowClear[0..1] = LVL bits to set (active high) and to clear (active low).
static inline void switch_wake_pmc_registers(uint64_t events, uint32_t mask[2], uint32_t highSet[2],
                                             uint32_t lowClear[2])
{
    mask[0] = mask[1] = highSet[0] = highSet[1] = lowClear[0] = lowClear[1] = 0;
    // NOLINTNEXTLINE(modernize-loop-convert): C (the host harness) reads this header too
    for (size_t i = 0; i < SWITCH_WAKE_PMC_EVENTS; ++i) {
        const unsigned e = switch_wake_pmc_events[i].event;
        if (!(events >> e & 1u))
            continue;
        const unsigned bank = e / 32;
        const unsigned bit = e % 32;
        mask[bank] |= 1u << bit;
        if (switch_wake_pmc_events[i].level == SWITCH_WAKE_HIGH) {
            highSet[bank] |= 1u << bit;
        } else {
            lowClear[bank] |= 1u << bit;
        }
    }
}

// What may wake this sleep. usb_pd: SwitchPD services the USB-PD ALERT (SwitchPDPolicy.h switch_pd_alert_wake: a line
// already low wakes at once); gauge_high: the gauge ALRT line reads high (a level-low line already low would wake at
// once, and it is stuck low when the gauge misbehaves); bt / wifi: the radio was set up to wake the host (a host-wake
// line already asserted is armed anyway: the radio has something for the host, so the console wakes at once);
// usb_device: a USB device on the host port has the PMC's sleepwalk for its remote wake; usb_ss: reserved for
// SuperSpeed remote wake; joycon_rail: PG3 reads high.
struct switch_wake_arming {
    bool usb_pd, gauge_high, bt, wifi, usb_device, usb_ss, joycon_rail;
};

static inline uint64_t switch_wake_pmc_armed(const struct switch_wake_arming *a)
{
    uint64_t events = 0;
    // NOLINTNEXTLINE(modernize-loop-convert): C (the host harness) reads this header too
    for (size_t i = 0; i < SWITCH_WAKE_PMC_EVENTS; ++i) {
        const unsigned e = switch_wake_pmc_events[i].event;
        bool wanted = false;
        if (switch_wake_pmc_events[i].armed) {
            wanted = (e != 14 || a->usb_pd) && (e != 27 || a->gauge_high);
        } else if (e == 52) {
            wanted = a->bt;
        } else if (e == 8) {
            wanted = a->wifi;
        } else if (e == 39) {
            wanted = a->usb_device;
        } else if (e == 44) {
            wanted = a->usb_ss;
        } else if (e == 6) {
            wanted = a->joycon_rail;
        }
        if (wanted)
            events |= (uint64_t)1 << e;
    }
    return events;
}

// The first listed event among those set in the wake status registers (status[0] events 0-31, status[1] 32-63) and
// armed, by table order; "unknown" if none.
static inline const char *switch_wake_pmc_reason(const uint32_t status[2], uint64_t armed)
{
    // NOLINTNEXTLINE(modernize-loop-convert): C (the host harness) reads this header too
    for (size_t i = 0; i < SWITCH_WAKE_PMC_EVENTS; ++i) {
        const unsigned e = switch_wake_pmc_events[i].event;
        if ((armed >> e & 1u) && (status[e / 32] >> (e % 32) & 1u))
            return switch_wake_pmc_events[i].name;
    }
    return "unknown";
}

static inline bool switch_wake_str_eq(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

// A USB-PD ALERT wake comes back from SwitchPD (switch_pd_wake_reason) as one of three reasons: "usb-c" (power or a
// dock came in) and "usb-c-display" (a display's HPD went high) are full wakes, as a plug-in wakes an iPad;
// "usb-c-event" (an unplug, a contract change, an Attention VDM, HPD going low, a controller reset) stays dark.
static inline bool switch_wake_usb_c_full(const char *reason)
{
    return switch_wake_str_eq(reason, "usb-c") || switch_wake_str_eq(reason, "usb-c-display");
}

static inline bool switch_wake_usb_remote(const char *reason)
{
    return switch_wake_str_eq(reason, "usb") || switch_wake_str_eq(reason, "usb-ss");
}

// MAX77620 RTC ALARM1 shares PMC wake 51 (pwr_int_n) with the power button; distinct PMC wakes keep their own reason,
// and an active power button press wins over an RTC alarm on the shared line.
static inline bool switch_wake_rtc_overrides(const char *pmc_reason, bool power_key_pending)
{
    if (switch_wake_str_eq(pmc_reason, "pwrbtn"))
        return !power_key_pending;
    return switch_wake_str_eq(pmc_reason, "soc-rtc") || switch_wake_str_eq(pmc_reason, "unknown");
}

// rtc_kind matches switch_rtc_wake_kind (0 none, 1 Alarm, 2 Maintenance, 3 SleepService).
static inline bool switch_wake_is_dark(const char *reason, unsigned rtc_kind)
{
    if (switch_wake_str_eq(reason, "pwrbtn") || switch_wake_usb_c_full(reason) || switch_wake_usb_remote(reason) ||
        switch_wake_str_eq(reason, "joycon-rail"))
        return false;
    if (switch_wake_str_eq(reason, "rtc") || switch_wake_str_eq(reason, "soc-rtc"))
        return rtc_kind != 1u;
    return true;
}

// iOS 27's low-power wake mode (IOPMrootDomain::isLPWMode) keeps user/HID/alarm wakes full and leaves others dark.
static inline bool switch_wake_full_in_lpw(const char *reason, unsigned rtc_kind)
{
    return !switch_wake_is_dark(reason, rtc_kind);
}

// low_battery: the gauge's own critical threshold raised this wake (switch_battery_wake_critical).
static inline const char *switch_wake_type(const char *reason, unsigned rtc_kind, bool low_battery)
{
    if (switch_wake_str_eq(reason, "pwrbtn") || switch_wake_usb_c_full(reason))
        return "User";
    if (switch_wake_usb_remote(reason) || switch_wake_str_eq(reason, "joycon-rail") || switch_wake_str_eq(reason, "bt"))
        return "HID Activity";
    if (switch_wake_str_eq(reason, "wifi"))
        return "Network";
    if (switch_wake_str_eq(reason, "battery"))
        return low_battery ? "LowBattery" : "Maintenance";
    if (switch_wake_str_eq(reason, "rtc") || switch_wake_str_eq(reason, "soc-rtc")) {
        if (rtc_kind == 1u)
            return "Alarm";
        if (rtc_kind == 3u)
            return "SleepService";
        return "Maintenance";
    }
    return "Maintenance";
}

// A USB key press or seated Right Joy-Con's Home woke SC7 while its controller was down: console Home lights the lock
// screen.
static inline bool switch_wake_clicks_home(const char *reason)
{
    return switch_wake_usb_remote(reason) || switch_wake_str_eq(reason, "joycon-rail");
}

// The Tegra RTC (always-on PMC block, 32.768 kHz from the MAX77620) keeps counting through SC7, when the timebase
// mach_absolute_time() reads stops (XNU cpu_timebase_init rebases it at wake). Reading MILLI_SECONDS latches
// SHADOW_SECONDS (Linux rtc-tegra.c tegra_rtc_read_time), so one sample is (shadow seconds, milliseconds).
static inline uint64_t switch_sleep_rtc_ms(uint32_t seconds, uint32_t millis)
{
    return (uint64_t)seconds * 1000u + (millis % 1000u);
}

// Elapsed RTC milliseconds; 0 when the clock went backwards (an RTC write in between).
static inline uint64_t switch_sleep_elapsed_ms(uint64_t before, uint64_t after)
{
    return after > before ? after - before : 0;
}

// The average current over a sleep from the fuel gauge's coulomb counter: `before` and `after` are its 16-bit QH
// register (it wraps; counts down while the battery discharges), each count `lsb_uah` uAh. mA, negative while
// discharging, as the gauge's Current register; 0 for an empty interval.
static inline int32_t switch_sleep_average_ma(uint16_t before, uint16_t after, uint32_t lsb_uah, uint64_t elapsed_ms)
{
    if (!elapsed_ms)
        return 0;
    const int64_t counts = (int16_t)(uint16_t)(after - before);
    return (int32_t)(counts * (int64_t)lsb_uah * 3600 / (int64_t)elapsed_ms);
}

#ifdef __cplusplus
}
#endif
