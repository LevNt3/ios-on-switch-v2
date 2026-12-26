// SPDX-License-Identifier: BSD-2-Clause-Patent
// Waking the Switch OLED from the lock (display power) and the power journal. Sleep, the wake sources and the wake
// guarantee are described in SwitchWakeSources.h (the host-tested half); this is the kernel half (SwitchWake.cpp).
//
// The power journal: every sleep and wake step of SwitchBacklight (display power), SwitchSuspend (system sleep), the
// wake sources and the wake guarantee writes one line: os_log (the unified log; and the kernel log, which a saved panic
// keeps) and a RAM ring of the last 64. The ring is written to /private/var/Switch/power.log on Data (root 0644, the
// whole file, fsynced) after every display off, every wake guarantee and before system sleep, so the last steps before
// a forced power-off survive it: logd keeps minutes of the unified log in RAM (r7t's persisted log ended two minutes
// before the device died). The first write of a boot first copies the last boot's file to power.prev.log. Debug kernels
// only: a release kernel logs what each sleep and wake came to and its errors (switch_power_event), nothing else.
#pragma once
#include <os/log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "SwitchWakeSources.h"

#ifdef __cplusplus
extern "C" {
#endif

#if DEVELOPMENT || DEBUG
// One journal line (printf format, no newline): "<uptime ms> <text>" to os_log and the ring. Thread context or a
// work-loop action; not from a primary interrupt filter.
void switch_power_journal(const char *format, ...) __attribute__((format(printf, 1, 2)));

// Writes the ring to power.log: on a kernel thread call (wait false: returns at once), or now and committed to the card
// (wait true: thread context, may block on the SD for tens of milliseconds; system sleep, before the SD suspends).
// Failures log one line.
void switch_power_journal_flush(bool wait);
void switch_power_journal_suspend(void);
void switch_power_journal_resume(void);
// Flushes once synchronously, cancels pending async journal/stackshot thread calls, and blocks any further VFS writes.
void switch_power_journal_shutdown(void);

// A journal line a release kernel keeps too, as one os_log line (an error, or what a sleep or wake came to).
#define switch_power_event switch_power_journal
#else
// Release kernels keep no journal and write no file. A journal line compiles to nothing: its arguments are type-checked
// in sizeof, never evaluated, and the declaration below is never called. The events go to os_log.
int switch_power_journal_unused(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define switch_power_journal(...)        ((void)sizeof(switch_power_journal_unused(__VA_ARGS__)))
#define switch_power_journal_flush(wait) ((void)sizeof(wait))
#define switch_power_journal_suspend()   ((void)0)
#define switch_power_journal_resume()    ((void)0)
#define switch_power_journal_shutdown()  ((void)0)
#define switch_power_event(format, ...)  os_log(OS_LOG_DEFAULT, "SwitchPower: " format, ##__VA_ARGS__)
#endif

// A wake source fired (SwitchWakeSources.h). With the panel lit it does nothing. With the panel off: one journal line
// and the wake guarantee arms (SwitchBacklight); the source's own button press does the waking (Consumer Menu: the rail
// buttons' device, or for a Bluetooth controller the console buttons, switch_wake_bt_acl). At most one per source per
// 500 ms. Thread context or a work-loop action, never blocks.
void switch_wake_event(unsigned source);

// SwitchBluetooth, for every inbound HCI ACL packet, the panel lit or off: `acl` from its 4-byte header, the first
// `length` bytes (SWITCH_WAKE_BT_PEEK are enough). A Nintendo controller's Home and Capture become clicks of the
// console's Home button and screenshot key (SwitchWakeSources.h "Bluetooth controllers' Home and Capture",
// switch_buttons_bt_click); its Home going down with the panel off is also a SWITCH_WAKE_BT_HOME event. The packet goes
// on to bluetoothd unchanged. Its receive path (thread context, serialized); never blocks.
void switch_wake_bt_acl(const uint8_t *acl, size_t length);

// SwitchBluetooth, from the same receive path: HCI Disconnection Complete for `handle` (its controller's buttons go,
// nothing clicks).
void switch_wake_bt_gone(uint16_t handle);
// SwitchBluetooth, a new or departed client (every connection is gone); any context, never blocks. Taken at the next
// packet.
void switch_wake_bt_reset(void);
// SwitchBluetooth's sleep path, under its work-loop gate (serialized with its receive path): the connection handles of
// the Nintendo controllers that have sent reports, at most `max`; returns how many.
unsigned switch_wake_bt_controllers(uint16_t *handles, unsigned max);
// SwitchSuspend, after a wake by the Bluetooth host wake: the next controller to connect within
// SWITCH_BT_RECONNECT_MS presses the console's Home (SwitchWakeSources.h). Any context.
void switch_wake_bt_slept(void);
// SwitchBluetooth, when an incoming paired gamepad ACL link completes: if the panel is off within the
// post-Bluetooth-wake reconnect window, click console Home immediately rather than waiting for L2CAP HID
// reports (which a seated Joy-Con's rail re-attach can preempt before the first BT report arrives).
void switch_wake_bt_gamepad_connect(uint16_t handle);

// The wake guarantee fired (SwitchBacklight, which lights the panel): a stackshot of every task (kernel and user frames,
// wait info) is written to /private/var/Switch/wake-<UTC>.kcdata and, for `idevicecrashreport`, to mobile's
// CrashReporter as Switch-wake-<UTC>.kcdata. On a kernel thread call; returns at once. At most one per 60 s. Debug
// kernels only.
#if DEVELOPMENT || DEBUG
void switch_wake_stackshot(const char *why);
#else
#define switch_wake_stackshot(why) ((void)0)
#endif

// SwitchButtons (SwitchButtons.cpp): one press and release of the console's Home button (Consumer Menu) for
// SWITCH_BT_HOME, of its screenshot key (Consumer Snapshot) for SWITCH_BT_CAPTURE. Any context, never blocks; nothing
// before the buttons have started.
void switch_buttons_bt_click(uint8_t buttons);

// SwitchBacklight (SwitchBacklight.cpp): a wake source fired with the panel off; arms the wake guarantee. Any thread
// context, never blocks.
void switch_backlight_expect_wake(unsigned source);

#ifdef __cplusplus
}
#endif
