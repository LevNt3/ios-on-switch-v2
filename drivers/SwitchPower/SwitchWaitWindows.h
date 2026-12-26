// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WAIT_WINDOWS_STATE_H
#define SWITCH_WAIT_WINDOWS_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include "../../kernel/switch/include/switch/wait_windows.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Which wait windows XNU's SFI overlay holds other tasks' work back for (kernel/switch/include/switch/sfi_overlay.h).
 * A window that is open holds nothing until the cores are contended: an idle system has no one to hold back and SFI's
 * timers would only cost wake-ups. Once held, the mask stays through a minimum hold and a quiet delay, so parking the
 * background work, which itself drops the load under the entry threshold, does not flap it.
 *
 * A touch's window lasts to its deadline whatever the load. The boot, launch and Game Mode windows have no event that
 * ends them inside the kernel's sight early enough (a launch's first frame is not visible here), so they also end when
 * the cores go quiet.
 */
struct switch_wait_tunables {
    uint32_t enter_busy_permille;
    uint32_t quiet_busy_permille;
    uint32_t enter_windows;
    uint64_t min_hold;
    uint64_t quiet_hold;
};

struct switch_wait_windows {
    struct switch_wait_tunables tunables;
    uint32_t busy_streak;
    uint64_t hold_until;
    uint64_t quiet_until;
    bool quiet;
    uint32_t held; /* SWITCH_WAIT_*, 0: nothing is held */
};

struct switch_wait_open {
    bool boot;             /* SpringBoard has started and the boot is not done */
    uint64_t launch_until; /* a task took the foreground role: the bound on its launch */
    uint64_t touch_until;  /* the last touch's or missed frame's boost */
    bool game_mode;
};

static inline void switch_wait_windows_init(struct switch_wait_windows *s, struct switch_wait_tunables tunables)
{
    s->tunables = tunables;
    s->busy_streak = 0;
    s->hold_until = 0;
    s->quiet_until = 0;
    s->quiet = false;
    s->held = 0;
}

static inline uint32_t switch_wait_open_mask(uint64_t now, const struct switch_wait_open *in)
{
    return (in->boot ? SWITCH_WAIT_BOOT : 0u) | (in->launch_until > now ? SWITCH_WAIT_LAUNCH : 0u) |
           (in->touch_until > now || in->game_mode ? SWITCH_WAIT_TOUCH : 0u);
}

static inline void switch_wait_windows_release(struct switch_wait_windows *s)
{
    s->busy_streak = 0;
    s->hold_until = 0;
    s->quiet_until = 0;
    s->quiet = false;
    s->held = 0;
}

/* One governor window. Returns the mask to hold for: the open windows once the cores are contended, the last such mask
 * through the hold that follows, 0 otherwise. */
static inline uint32_t switch_wait_windows_step(struct switch_wait_windows *s, uint64_t now,
                                                const struct switch_wait_open *in, uint32_t busy_all_permille)
{
    const uint32_t open = switch_wait_open_mask(now, in);
    const uint64_t touch_until = in->touch_until > now ? in->touch_until : 0;

    if (s->held == 0) {
        if (open == 0 || busy_all_permille < s->tunables.enter_busy_permille) {
            s->busy_streak = 0;
            return 0;
        }
        if (s->busy_streak < s->tunables.enter_windows) {
            s->busy_streak++;
        }
        if (s->busy_streak >= s->tunables.enter_windows) {
            s->held = open;
            s->quiet = false;
            s->quiet_until = 0;
            s->hold_until = now + s->tunables.min_hold;
            if (touch_until > s->hold_until) {
                s->hold_until = touch_until;
            }
        }
        return s->held;
    }

    if (touch_until > s->hold_until) {
        s->hold_until = touch_until;
    }
    if (open == 0) {
        if (now >= s->hold_until) {
            switch_wait_windows_release(s);
        }
        return s->held;
    }

    s->held = open;
    if (busy_all_permille < s->tunables.quiet_busy_permille) {
        if (!s->quiet) {
            s->quiet = true;
            s->quiet_until = now + s->tunables.quiet_hold;
        } else if (now >= s->hold_until && now >= s->quiet_until) {
            switch_wait_windows_release(s);
        }
    } else {
        s->quiet = false;
        s->quiet_until = 0;
        if ((open & ~SWITCH_WAIT_TOUCH) != 0 || in->game_mode) {
            if (now + s->tunables.min_hold > s->hold_until) {
                s->hold_until = now + s->tunables.min_hold;
            }
        }
    }
    return s->held;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_WAIT_WINDOWS_STATE_H */
