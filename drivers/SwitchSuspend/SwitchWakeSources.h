// SPDX-License-Identifier: BSD-2-Clause-Patent
// What wakes the Switch OLED, as plain C on byte buffers and integers so that test/switch_wake_test drives it on the
// host: the wake sources, the Bluetooth controllers' Home button (an HID input report in an inbound HCI ACL packet), the
// wake guarantee's state machine and the power journal's ring. The kernel half is SwitchWake.cpp (SwitchWake.h); what
// system sleep arms and how its wake is read is SwitchSc7Wake.h.
//
// Sleep, as this port has it (r15):
//   * Display power (the lock): backboardd's render server asks for the panel off (lock button, auto-lock) and on
//     (SwitchBacklight). Until IOPMrootDomain sleeps (SwitchSuspend), every interrupt still reaches the CPU. A wake is
//     SpringBoard turning the panel on again because of an input event: the power key (Consumer Power), or the Home
//     button (Consumer Menu, J120's own Home button: one press wakes and goes home).
//   * The wake sources with the panel off, each of which ends in one of those two events:
//       power key        MAX77620 EN0 -> nIRQ -> INTID 118 (SwitchButtons) -> Consumer Power, as always;
//       rail Home        a seated Joy-Con (R)'s Home -> Consumer Menu on "Joy-Con System Buttons" (SwitchJoyConHID). The
//                        rails keep running with the panel off (r15: they used to pause, so a seated Joy-Con could not
//                        wake the console);
//       Bluetooth Home   a connected Joy-Con (R) or Pro Controller's Home, seen here in its HID input report on the way
//                        to bluetoothd (SwitchBluetooth) -> a Consumer Menu click on the console buttons
//                        (SwitchButtons) the moment it goes down. With the panel lit the same reports click Menu and
//                        Snapshot at their release ("Bluetooth controllers' Home and Capture" below, r17).
//       power in         a charger, dock or host plugged in (SwitchBattery: external power that is not our own boost
//                        appears) -> SpringBoard lights the screen with the charging UI itself (-[SBUIController
//                        updateBatteryState:] -> unlockUIFromSource:withOptions:, from the power-source change), as on
//                        an iPad; the wake guarantee covers it if it does not.
//   * The wake guarantee: any of them with the panel off arms a deadline (kSwitchWakeGuardMS). If the render server has
//     not asked for the panel on by then, the kernel lights it itself (one journal line, and a stackshot of every task
//     in /private/var/Switch/wake-<UTC>.kcdata), so a hung SpringBoard or backboardd shows as a frozen screen, not as
//     a Switch that will not wake, and the stackshot says where they are stuck. Holding POWER 6 s is the PMIC's own
//     power-off (hekate sets ONOFFCNFG1 MRT), whatever the kernel does.
//   * System sleep (SwitchSuspend, SC7) arms the PMC wake events in SwitchSc7Wake.h.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum switch_wake_source {
    SWITCH_WAKE_POWER_KEY = 0,  // MAX77620 EN0 (SwitchButtons)
    SWITCH_WAKE_RAIL_HOME = 1,  // a seated Joy-Con (R)'s Home (SwitchJoyConHID)
    SWITCH_WAKE_BT_HOME = 2,    // a Bluetooth Joy-Con (R) or Pro Controller's Home (SwitchBluetooth)
    SWITCH_WAKE_POWER_IN = 3,   // external power plugged in (SwitchBattery)
    SWITCH_WAKE_SOURCES = 4,
};

static inline const char *switch_wake_source_name(unsigned source)
{
    static const char *const names[SWITCH_WAKE_SOURCES] = {"power key", "rail Joy-Con Home", "Bluetooth Home",
                                                           "power in"};
    return source < SWITCH_WAKE_SOURCES ? names[source] : "unknown";
}

// --- Bluetooth controllers' Home and Capture ------------------------------------------------------------------------
// An inbound HCI ACL packet from its 4-byte header (handle and flags, length; no H4 type byte), `length` bytes of it
// (it may be cut short: only the first SWITCH_WAKE_BT_PEEK bytes are looked at). A Nintendo controller's input report
// rides one unfragmented L2CAP frame on the HID interrupt channel (a dynamic CID) behind the HIDP header 0xA1 (DATA |
// INPUT): report 0x30 (full, every 15 ms) and 0x21 (subcommand reply), 49 bytes with the ID, and 0x31 (NFC/IR), 362,
// carry the shared button byte at report offset 4 (Minus 0x01, Plus 0x02, sticks, Home 0x10, Capture 0x20); 0x3F
// (simple HID, on button changes), 12 bytes, its second button byte at offset 2 with the same bits (dekuNukem
// Nintendo_Switch_Reverse_Engineering bluetooth_hid_notes.md; the 0x3F layout is the Joy-Con's own SDP descriptor,
// 16 buttons then the hat; the 49 and 362 bytes are what SwitchJoyConHID.cpp's rail reports and descriptor carry). The
// lengths are exact so that other pads' reports with the same IDs (a DualSense's 0x31 is 78 bytes) never count.
// Returns SWITCH_BT_HOME | SWITCH_BT_CAPTURE as held in this report (0: neither), or -1 (not a Nintendo controller
// input report); *handle and *report (its ID) are set for >= 0. A Joy-Con (L) has only Capture, (R) only Home; a Pro
// Controller both.
#define SWITCH_WAKE_BT_PEEK 16u
#define SWITCH_BT_HOME      0x01u
#define SWITCH_BT_CAPTURE   0x02u

static inline int switch_wake_bt_buttons(const uint8_t *acl, size_t length, uint16_t *handle, uint8_t *report)
{
    if (!acl || length < 4)
        return -1;
    const unsigned flags = (unsigned)(acl[1] >> 4) & 3u;  // packet boundary: 1 = continuation
    const unsigned aclLength = acl[2] | (unsigned)acl[3] << 8;
    if (flags == 1u || length < 4 + 4 + 2 || aclLength < 4 + 2)
        return -1;
    const unsigned l2capLength = acl[4] | (unsigned)acl[5] << 8;
    const unsigned cid = acl[6] | (unsigned)acl[7] << 8;
    if (cid < 0x40u || l2capLength + 4u != aclLength)
        return -1;  // signalling/fixed channels, or a fragmented frame
    const uint8_t *hid = acl + 8;
    const size_t have = length - 8 < l2capLength ? length - 8 : l2capLength;
    if (hid[0] != 0xa1)
        return -1;
    const uint8_t id = hid[1];
    size_t at = 0;
    if (id == 0x30 || id == 0x21) {
        if (l2capLength != 1 + 49)
            return -1;  // HIDP header + the standard 49-byte report
        at = 1 + 4;
    } else if (id == 0x31) {
        if (l2capLength != 1 + 362)
            return -1;  // HIDP header + the NFC/IR report
        at = 1 + 4;
    } else if (id == 0x3f) {
        if (l2capLength != 1 + 12)
            return -1;  // HIDP header + 0x3F's 12 bytes
        at = 1 + 2;
    } else {
        return -1;
    }
    if (have <= at)
        return -1;
    *handle = (uint16_t)((acl[0] | (unsigned)acl[1] << 8) & 0x0fffu);
    *report = id;
    return (int)(((hid[at] & 0x10) ? SWITCH_BT_HOME : 0u) | ((hid[at] & 0x20) ? SWITCH_BT_CAPTURE : 0u));
}

// Home and Capture of every connected Nintendo controller as the console's Home button (Consumer Menu) and screenshot
// key (Consumer Snapshot), as a rail Joy-Con's are (SwitchJoyConHID.cpp), with the panel lit or off. iPadOS's own
// handling does nothing system-wide for them: JoyConHIDServicePlugin turns either into an AC Home click that
// SpringBoard gives the focused app, and 21H461's GameController gives Nintendo devices (_GCNintendoJoyConDevice) no
// game-intent component, so GamepadHIDServiceFilter's Home gesture reaches nobody (it does for _GCDefaultPhysicalDevice
// pads). The reports still go to bluetoothd unchanged, so games keep both buttons. A press clicks the system button
// when it is released (press and release together), not while held:
//   * Home and Capture held together (any controllers) is GameController's gesture that combines two Joy-Cons, so
//     neither clicks;
//   * a press held SWITCH_BT_CLICK_LIMIT_NS or longer clicks nothing (holds belong to the controller's own gestures);
//   * with the panel off, Home clicks at once when it goes down (it wakes the console, as on Horizon) and not again at
//     its release.
// Per connection, the buttons its last report held; a table full of other handles takes the oldest entry's slot. A
// disconnection drops a connection's buttons without a click.
#define SWITCH_BT_BUTTON_LINKS   8u
#define SWITCH_BT_CLICK_LIMIT_NS 1000000000ull

struct switch_bt_buttons {
    uint16_t handle[SWITCH_BT_BUTTON_LINKS];
    uint8_t held[SWITCH_BT_BUTTON_LINKS];
    uint8_t used[SWITCH_BT_BUTTON_LINKS];
    uint32_t age[SWITCH_BT_BUTTON_LINKS];
    uint32_t clock;
    uint8_t down;     // the buttons any connection holds
    uint8_t spoiled;  // of those, the ones whose release clicks nothing
    uint64_t since[2];
};

struct switch_bt_buttons_step {
    uint8_t click;    // the system buttons to click now
    uint8_t pressed;  // the buttons that went down (any connection's first)
    bool fresh;       // the report was its connection's first
};

static inline void switch_bt_buttons_settle(struct switch_bt_buttons *b, uint64_t now, bool dark,
                                            struct switch_bt_buttons_step *step)
{
    uint8_t down = 0;
    for (unsigned i = 0; i < SWITCH_BT_BUTTON_LINKS; ++i) {
        if (b->used[i])
            down = (uint8_t)(down | b->held[i]);
    }
    const uint8_t pressed = (uint8_t)(down & ~(unsigned)b->down);
    const uint8_t released = (uint8_t)(b->down & ~(unsigned)down);
    for (unsigned k = 0; k < 2; ++k) {
        const uint8_t bit = (uint8_t)(1u << k);
        if (released & bit) {
            if (!(b->spoiled & bit) && now - b->since[k] < SWITCH_BT_CLICK_LIMIT_NS)
                step->click |= bit;
            b->spoiled = (uint8_t)(b->spoiled & ~(unsigned)bit);
        }
        if (pressed & bit) {
            b->since[k] = now;
            b->spoiled = (uint8_t)(b->spoiled & ~(unsigned)bit);
            if (bit == SWITCH_BT_HOME && dark) {
                step->click |= bit;
                b->spoiled |= bit;
            }
        }
    }
    if ((down & (SWITCH_BT_HOME | SWITCH_BT_CAPTURE)) == (SWITCH_BT_HOME | SWITCH_BT_CAPTURE))
        b->spoiled |= SWITCH_BT_HOME | SWITCH_BT_CAPTURE;
    step->pressed |= pressed;
    b->down = down;
}

// One controller report (switch_wake_bt_buttons >= 0) at `now` (nanoseconds, monotonic); dark: the panel is off.
static inline struct switch_bt_buttons_step switch_bt_buttons_report(struct switch_bt_buttons *b, uint16_t handle,
                                                                     uint8_t held, uint64_t now, bool dark)
{
    struct switch_bt_buttons_step step = {0, 0, false};
    unsigned slot = SWITCH_BT_BUTTON_LINKS;
    for (unsigned i = 0; i < SWITCH_BT_BUTTON_LINKS && slot == SWITCH_BT_BUTTON_LINKS; ++i) {
        if (b->used[i] && b->handle[i] == handle)
            slot = i;
    }
    if (slot == SWITCH_BT_BUTTON_LINKS) {
        for (unsigned i = 0; i < SWITCH_BT_BUTTON_LINKS && slot == SWITCH_BT_BUTTON_LINKS; ++i) {
            if (!b->used[i])
                slot = i;
        }
        if (slot == SWITCH_BT_BUTTON_LINKS) {
            slot = 0;
            for (unsigned i = 1; i < SWITCH_BT_BUTTON_LINKS; ++i) {
                if (b->age[i] < b->age[slot])
                    slot = i;
            }
            b->used[slot] = 0;  // the oldest connection's buttons go, without a click
            struct switch_bt_buttons_step none = {0, 0, false};
            switch_bt_buttons_settle(b, now, dark, &none);
        }
        b->used[slot] = 1;
        b->handle[slot] = handle;
        step.fresh = true;
    }
    b->age[slot] = ++b->clock;
    b->held[slot] = (uint8_t)(held & (SWITCH_BT_HOME | SWITCH_BT_CAPTURE));
    switch_bt_buttons_settle(b, now, dark, &step);
    return step;
}

// HCI Disconnection Complete for `handle`: its buttons go without a click.
static inline void switch_bt_buttons_gone(struct switch_bt_buttons *b, uint16_t handle)
{
    for (unsigned i = 0; i < SWITCH_BT_BUTTON_LINKS; ++i) {
        if (!b->used[i] || b->handle[i] != handle)
            continue;
        b->used[i] = 0;
        b->held[i] = 0;
    }
    uint8_t down = 0;
    for (unsigned i = 0; i < SWITCH_BT_BUTTON_LINKS; ++i) {
        if (b->used[i])
            down = (uint8_t)(down | b->held[i]);
    }
    b->spoiled = (uint8_t)(b->spoiled & down);
    b->down = down;
}

// --- The wake guarantee --------------------------------------------------------------------------------------------
// Armed by a wake source while the panel is off; disarmed by a display-on request; fires when its deadline passes with
// the panel still off and no display-on asked for. Times in any monotonic unit.
#define SWITCH_WAKE_GUARD_MS 2500u

struct switch_wake_guard {
    uint64_t deadline;
    uint8_t source;
    bool armed;
};

// A wake source with the panel off (panelOn false): arms, keeping an earlier deadline. True when newly armed.
static inline bool switch_wake_guard_arm(struct switch_wake_guard *g, unsigned source, uint64_t now, uint64_t timeout,
                                         bool panelOn)
{
    if (panelOn || g->armed)
        return false;
    g->armed = true;
    g->source = (uint8_t)source;
    g->deadline = now + timeout;
    return true;
}

// A display-on request (the render server's, or the guard's own).
static inline void switch_wake_guard_display_on(struct switch_wake_guard *g)
{
    g->armed = false;
}

// At or after the deadline: 1 fire (the guard disarms; light the panel), 0 nothing to do (disarmed: the panel came on,
// or on was asked for), -1 not yet (still armed: look again at the deadline).
static inline int switch_wake_guard_check(struct switch_wake_guard *g, uint64_t now, bool panelOn, bool onRequested)
{
    if (!g->armed)
        return 0;
    if (panelOn || onRequested) {
        g->armed = false;
        return 0;
    }
    if (now < g->deadline)
        return -1;
    g->armed = false;
    return 1;
}

// --- The power journal's ring --------------------------------------------------------------------------------------
// The last SWITCH_POWER_LINES lines (each cut at SWITCH_POWER_LINE - 1 bytes), oldest first when rendered.
#define SWITCH_POWER_LINES 64u
#define SWITCH_POWER_LINE  256u

struct switch_power_ring {
    char line[SWITCH_POWER_LINES][SWITCH_POWER_LINE];
    uint32_t next;   // the slot the next line goes to
    uint32_t total;  // lines ever appended
};

static inline void switch_power_ring_append(struct switch_power_ring *r, const char *text)
{
    char *slot = r->line[r->next % SWITCH_POWER_LINES];
    size_t i = 0;
    for (; text[i] && text[i] != '\n' && i < SWITCH_POWER_LINE - 1; ++i)
        slot[i] = text[i];
    slot[i] = 0;
    r->next = (r->next + 1) % SWITCH_POWER_LINES;
    ++r->total;
}

// Every kept line, oldest first, one per '\n', into out (NUL-terminated, cut at capacity). Returns the length.
static inline size_t switch_power_ring_render(const struct switch_power_ring *r, char *out, size_t capacity)
{
    if (!capacity)
        return 0;
    size_t used = 0;
    const uint32_t kept = r->total < SWITCH_POWER_LINES ? r->total : SWITCH_POWER_LINES;
    const uint32_t first = (r->next + SWITCH_POWER_LINES - kept) % SWITCH_POWER_LINES;
    for (uint32_t n = 0; n < kept; ++n) {
        const char *line = r->line[(first + n) % SWITCH_POWER_LINES];
        for (size_t i = 0; line[i] && used + 1 < capacity; ++i)
            out[used++] = line[i];
        if (used + 1 < capacity)
            out[used++] = '\n';
    }
    out[used] = 0;
    return used;
}

// --- Bluetooth across SC7 -------------------------------------------------------------------------------------------
// Broadcom HCI_VS 0xFC27 Set Sleep Mode (Linux hci_bcm.c struct bcm_set_sleep_mode): sleep_mode, idle_host, idle_dev
// (x 300 ms), bt_wake_active, host_wake_active (1 high, 0 low), allow_host_sleep (during SCO), combine_modes (sleep and
// LPM), tristate_control, usb_auto_sleep, usb_resume_timeout, break_to_host, pulsed_host_wake. On: UART sleep with
// both lines active low as the OLED wires them (device-wakeup PH3 and host-wakeup PH5, GPIO_ACTIVE_LOW), and a level
// host wake rather than hci_bcm's pulse, which the PMC's level-low wake event 52 needs held. Off: twelve zeros, as at
// bring-up (BT_WAKE stays asserted, host wake unused).
#define SWITCH_BT_SLEEP_PARAMS 12u

static inline void switch_bt_sleep_mode_params(uint8_t out[SWITCH_BT_SLEEP_PARAMS], bool on)
{
    for (unsigned i = 0; i < SWITCH_BT_SLEEP_PARAMS; ++i)
        out[i] = 0;
    if (!on)
        return;
    out[0] = 1;  // UART
    out[1] = 2;  // idle_host
    out[2] = 2;  // idle_dev
    out[5] = 1;  // allow_host_sleep
    out[6] = 1;  // combine_modes
}

// Horizon drops its controllers' links when it sleeps and a Joy-Con's button press pages the console back: a
// controller left connected would stream reports and wake it at once. After a wake by the Bluetooth host wake, the
// first report of a controller that connects within SWITCH_BT_RECONNECT_MS is the console's Home press (it lights
// the panel), as Horizon wakes on a reconnecting controller. Times in nanoseconds; *until 0 is closed.
#define SWITCH_BT_RECONNECT_MS 15000u

static inline void switch_bt_reconnect_open(uint64_t *until, uint64_t now)
{
    *until = now + (uint64_t)SWITCH_BT_RECONNECT_MS * 1000000u;
}

// A controller report: true when it is the reconnect the window waits for (the window closes); a window past its end
// closes without one.
static inline bool switch_bt_reconnect_take(uint64_t *until, uint64_t now, bool fresh, bool dark)
{
    if (!*until)
        return false;
    if (now >= *until) {
        *until = 0;
        return false;
    }
    if (!fresh || !dark)
        return false;
    *until = 0;
    return true;
}

#ifdef __cplusplus
}
#endif
