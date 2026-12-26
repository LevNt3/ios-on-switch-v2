// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The stretches in which the user is waiting on the screen, as one mask. SwitchPower's governor decides which are open
 * and whether the cores are busy enough for it to matter (SwitchWaitWindows.h), XNU's SFI overlay holds other tasks'
 * work back while the mask is set (<switch/sfi_overlay.h>), and the flight recorder traces the mask as its SFI clock
 * (<switch/recorder_clock.h>).
 */
#ifndef SWITCH_WAIT_WINDOWS_H
#define SWITCH_WAIT_WINDOWS_H

#define SWITCH_WAIT_BOOT   (1u << 0) /* SpringBoard's exec to System Boot Complete */
#define SWITCH_WAIT_LAUNCH (1u << 1) /* a task taking the foreground role, until the cores go quiet or a bound passes */
#define SWITCH_WAIT_TOUCH  (1u << 2) /* a touch and the motion after it, or Game Mode */
#define SWITCH_WAIT_ALL    (SWITCH_WAIT_BOOT | SWITCH_WAIT_LAUNCH | SWITCH_WAIT_TOUCH)

/* Set beside the windows in the flight recorder's SFI clock, which was 1 for "on" before it was this mask: a reader
 * tells the two by it. */
#define SWITCH_WAIT_RECORDED (1u << 3)

#endif /* SWITCH_WAIT_WINDOWS_H */
