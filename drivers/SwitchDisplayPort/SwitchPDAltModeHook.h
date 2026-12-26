// SPDX-License-Identifier: GPL-2.0-only
// Between SwitchPD (drivers/SwitchUSB/SwitchPD.cpp, the BM92T36's one owner) and the alternate-mode engine
// (SwitchPDAltMode.cpp), linked when DisplayPort or the dock's USB 3 is built in. Everything runs on SwitchPD's work
// loop; the engine uses the controller's COMMAND and VDM registers only while SwitchPD's own USB-PD request is at rest.
#ifndef SWITCH_PD_ALT_MODE_HOOK_H
#define SWITCH_PD_ALT_MODE_HOOK_H

#include <stdbool.h>
#include <stdint.h>

class IOService;
class IOWorkLoop;

// After SwitchPD has handled an ALERT (or looked at the port), on its work loop: `at_rest(pd)` says whether its USB-PD
// request leaves COMMAND free (settling, published or given up), now or whenever the engine's timer asks;
// `port_session` is an explicit SOP contract in the current attachment; `dock_power` that the contract is with a source
// carrying the Nintendo dock's PDO signature. The first call adds the engine's timer to `loop`.
void switch_pd_alt_alert(IOService *pd, IOWorkLoop *loop, bool (*at_rest)(const void *pd), uint16_t alert,
                         uint16_t status1, bool port_session, bool dock_power, bool is_source);
bool switch_pd_alt_partner_is_usb_host();
void switch_pd_alt_set_usb_host_callback(void (*callback)(IOService *pd));
// Shut Down or Restart, on the same loop: the step timer off, so nothing reaches COMMAND after SwitchPD has put the
// controller back.
void switch_pd_alt_leave();
// Detach the engine's timers from SwitchPD's work loop during SwitchPD teardown.
void switch_pd_alt_stop();
// A wake that lit the panel (SwitchPD's dockWake): the dock's DP sleep/wake pair, now or at the first ALERT that finds
// SwitchPD at rest. SC7 entry (switch_pd_alt_sleep) drops one still pending, so a dark wake never sends it; the next
// lit wake asks again.
void switch_pd_alt_resume();
void switch_pd_alt_sleep();

#endif
