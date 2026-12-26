// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * While the user waits on the screen (<switch/wait_windows.h>), the task they wait on gets a core before other tasks'
 * default-and-below work: for a fixed part of every SFI window that work is off the cores, so whatever the waited task
 * has runnable takes them. Outside the windows this is Apple's SFI, untouched.
 *
 * Who is waited on, by Apple's own marks and no list of names beyond the shell and the render server:
 *   - the shell and the render server (SwitchUICritical marks their thread groups at exec), and a task in their
 *     coalitions unless it is DARWIN_BG or has a role Apple calls definitely not focal;
 *   - a focal task: the foreground or control role RunningBoard gave it, or a focal task in its coalition;
 *   - work one of those asked for: a thread running on their thread group, where the request's voucher put it, at
 *     any QoS; and any thread at user-initiated or user-interactive QoS, which is how a request from a user-facing
 *     thread arrives in a daemon. (An SFI-managed task is Apple's exception: its user-initiated threads are in the
 *     managed class with its default ones, and held with them.)
 * Of the rest, what is held is a daemon's own work: utility and background threads in any task, and default-QoS
 * threads except those of a process RunningBoard is holding up and those their owner put above default priority
 * (switch_sfi_default_asked). Plain C, without kernel types, so kernel/tests runs it on the host.
 */
#ifndef SWITCH_SFI_OVERLAY_H
#define SWITCH_SFI_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>

#include <switch/wait_windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Must match osfmk/mach/sfi_class.h (verified by static_assert in sfi.c). */
enum {
    SWITCH_SFI_CLASS_UNSPECIFIED = 0x00,
    SWITCH_SFI_CLASS_DARWIN_BG = 0x01,
    SWITCH_SFI_CLASS_APP_NAP = 0x02,
    SWITCH_SFI_CLASS_MANAGED_FOCAL = 0x03,
    SWITCH_SFI_CLASS_MANAGED_NONFOCAL = 0x04,
    SWITCH_SFI_CLASS_DEFAULT_FOCAL = 0x05,
    SWITCH_SFI_CLASS_DEFAULT_NONFOCAL = 0x06,
    SWITCH_SFI_CLASS_KERNEL = 0x07,
    SWITCH_SFI_CLASS_OPTED_OUT = 0x08,
    SWITCH_SFI_CLASS_UTILITY = 0x09,
    SWITCH_SFI_CLASS_LEGACY_FOCAL = 0x0A,
    SWITCH_SFI_CLASS_LEGACY_NONFOCAL = 0x0B,
    SWITCH_SFI_CLASS_USER_INITIATED_FOCAL = 0x0C,
    SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL = 0x0D,
    SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL = 0x0E,
    SWITCH_SFI_CLASS_USER_INTERACTIVE_NONFOCAL = 0x0F,
    SWITCH_SFI_CLASS_MAINTENANCE = 0x10,
    SWITCH_SFI_CLASS_RUNAWAY_MITIGATION = 0x11,
};

/* Must match osfmk/mach/thread_policy.h's THREAD_QOS_* and osfmk/mach/task_policy.h's roles (static_assert in sfi.c). */
enum {
    SWITCH_SFI_QOS_UNSPECIFIED = 0,
    SWITCH_SFI_QOS_MAINTENANCE = 1,
    SWITCH_SFI_QOS_BACKGROUND = 2,
    SWITCH_SFI_QOS_UTILITY = 3,
    SWITCH_SFI_QOS_LEGACY = 4,
    SWITCH_SFI_QOS_USER_INITIATED = 5,
    SWITCH_SFI_QOS_USER_INTERACTIVE = 6,
};

enum {
    SWITCH_SFI_ROLE_UNSPECIFIED = 0,
    SWITCH_SFI_ROLE_FOREGROUND = 1,
    SWITCH_SFI_ROLE_BACKGROUND = 2, /* on screen, not focal */
    SWITCH_SFI_ROLE_CONTROL = 3,
    SWITCH_SFI_ROLE_GRAPHICS_SERVER = 4,
    SWITCH_SFI_ROLE_THROTTLE = 5,
    SWITCH_SFI_ROLE_NONUI = 6,
    SWITCH_SFI_ROLE_DEFAULT = 7,
    SWITCH_SFI_ROLE_DARWINBG = 8,
};

/* What sfi_thread_classify reads of a user thread that holds no promotion. */
struct switch_sfi_thread {
    int role;             /* the task's effective role */
    int qos;              /* the thread's effective QoS */
    int latency_qos;      /* the task's, as TASK_POLICY_LATENCY_QOS returns it */
    bool darwinbg;        /* the thread's effective DARWIN_BG */
    bool runaway;         /* the task is under runaway mitigation */
    bool managed;         /* the task is SFI-managed */
    bool fixed;           /* realtime or fixed priority */
    bool coalition_focal; /* a focal task shares the task's coalition */
    bool task_darwinbg;   /* the task's effective DARWIN_BG */
    bool supervised;      /* RunningBoard manages the task (memorystatus's P_MEMSTAT_MANAGED) */
    bool above_default;   /* the thread's base priority is above default's */
    bool shell;           /* the task's own thread group is the shell's or the render server's */
    bool adopted;         /* the thread runs on another thread group: the shell's, the render server's or a focal one */
};

/* Apple's rule, as sfi_thread_classify has it. */
static inline bool switch_sfi_focal(const struct switch_sfi_thread *t)
{
    switch (t->role) {
    case SWITCH_SFI_ROLE_CONTROL:
    case SWITCH_SFI_ROLE_FOREGROUND:
        return true;
    case SWITCH_SFI_ROLE_BACKGROUND:
    case SWITCH_SFI_ROLE_DEFAULT:
    case SWITCH_SFI_ROLE_UNSPECIFIED:
        return t->coalition_focal;
    default:
        return false;
    }
}

/* The shell's and the render server's groups are their coalitions': a member RunningBoard has put in the background,
 * throttled or called off screen is not the shell (the wallpaper extension is darwinbg most of the time). */
static inline bool switch_sfi_shell(const struct switch_sfi_thread *t)
{
    return t->shell && !t->task_darwinbg && t->role != SWITCH_SFI_ROLE_THROTTLE && t->role != SWITCH_SFI_ROLE_NONUI &&
           t->role != SWITCH_SFI_ROLE_DARWINBG;
}

static inline bool switch_sfi_waited(const struct switch_sfi_thread *t, uint32_t windows)
{
    return windows != 0 &&
           (switch_sfi_shell(t) || t->adopted || t->role == SWITCH_SFI_ROLE_GRAPHICS_SERVER || switch_sfi_focal(t));
}

/*
 * Default-QoS work of a task that is not waited on, which is still not that task's own housekeeping:
 *   - A process RunningBoard manages and has not put in the background is one it is holding up: launching it under a
 *     check-in deadline, or keeping it running for an assertion. Its QoS cannot say so. RunningBoard's role for an
 *     off-screen process caps it at default QoS, and the kernel refuses any role for a process that is not an app type
 *     (ENOTSUP from setpriority(PRIO_DARWIN_ROLE)), where RunningBoard's fallback is DARWIN_BG or nothing. These are
 *     the processes Apple's watchdogs time: speech and widget extensions, the poster service, Spotlight's scenes.
 *   - A thread with no QoS class that its owner placed above default priority, as backboardd's attention server is
 *     (priority 47). On the build that held every non-focal default thread it fell 27 s behind the touch stream, in
 *     stalls one off-time long.
 */
static inline bool switch_sfi_default_asked(const struct switch_sfi_thread *t)
{
    return (t->supervised && !t->task_darwinbg) || (t->qos == SWITCH_SFI_QOS_UNSPECIFIED && t->above_default);
}

/* The classes Apple returns before it asks whether the thread is focal; SWITCH_SFI_CLASS_UNSPECIFIED when none fits. */
static inline uint32_t switch_sfi_low_class(const struct switch_sfi_thread *t)
{
    if (t->qos == SWITCH_SFI_QOS_MAINTENANCE) {
        return t->runaway ? SWITCH_SFI_CLASS_RUNAWAY_MITIGATION : SWITCH_SFI_CLASS_MAINTENANCE;
    }
    if (t->darwinbg || t->qos == SWITCH_SFI_QOS_BACKGROUND) {
        return t->runaway ? SWITCH_SFI_CLASS_RUNAWAY_MITIGATION : SWITCH_SFI_CLASS_DARWIN_BG;
    }
    if (t->latency_qos != 0 && t->latency_qos - 1 >= 4 && t->latency_qos - 1 <= 5) {
        return SWITCH_SFI_CLASS_APP_NAP;
    }
    return SWITCH_SFI_CLASS_UNSPECIFIED;
}

static inline uint32_t switch_sfi_qos_class(int qos, bool focal)
{
    switch (qos) {
    case SWITCH_SFI_QOS_USER_INTERACTIVE:
        return focal ? SWITCH_SFI_CLASS_USER_INTERACTIVE_FOCAL : SWITCH_SFI_CLASS_USER_INTERACTIVE_NONFOCAL;
    case SWITCH_SFI_QOS_USER_INITIATED:
        return focal ? SWITCH_SFI_CLASS_USER_INITIATED_FOCAL : SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL;
    case SWITCH_SFI_QOS_LEGACY:
        return focal ? SWITCH_SFI_CLASS_LEGACY_FOCAL : SWITCH_SFI_CLASS_LEGACY_NONFOCAL;
    default:
        return focal ? SWITCH_SFI_CLASS_DEFAULT_FOCAL : SWITCH_SFI_CLASS_DEFAULT_NONFOCAL;
    }
}

/*
 * The thread's SFI class. With no window open this is sfi_thread_classify's own order, case for case. With one open, a
 * waited thread is classed before its QoS is looked at, as a focal thread of at least default QoS: Apple's order
 * returns maintenance, background and utility threads first, focal or not, and those are the classes held. Default
 * work that was asked for (switch_sfi_default_asked) is classed with the user-initiated work of non-focal tasks, which
 * nothing holds.
 */
static inline uint32_t switch_sfi_class(const struct switch_sfi_thread *t, uint32_t windows)
{
    const bool waited = switch_sfi_waited(t, windows);
    const bool focal = waited || switch_sfi_focal(t);
    const uint32_t low = waited ? (uint32_t)SWITCH_SFI_CLASS_UNSPECIFIED : switch_sfi_low_class(t);
    const bool managed_qos = t->qos == SWITCH_SFI_QOS_UNSPECIFIED || t->qos == SWITCH_SFI_QOS_LEGACY ||
                             t->qos == SWITCH_SFI_QOS_USER_INITIATED;

    if (low != SWITCH_SFI_CLASS_UNSPECIFIED) {
        return low;
    }
    if (t->fixed || t->role == SWITCH_SFI_ROLE_GRAPHICS_SERVER) {
        return SWITCH_SFI_CLASS_OPTED_OUT;
    }
    if (t->managed && managed_qos) {
        return focal ? SWITCH_SFI_CLASS_MANAGED_FOCAL : SWITCH_SFI_CLASS_MANAGED_NONFOCAL;
    }
    if (!waited && t->qos == SWITCH_SFI_QOS_UTILITY) {
        return SWITCH_SFI_CLASS_UTILITY;
    }
    if (windows != 0 && !waited && (t->qos == SWITCH_SFI_QOS_UNSPECIFIED || t->qos == SWITCH_SFI_QOS_LEGACY) &&
        switch_sfi_default_asked(t)) {
        return SWITCH_SFI_CLASS_USER_INITIATED_NONFOCAL;
    }
    return switch_sfi_qos_class(t->qos, focal);
}

/*
 * Every class goes off together at the start of a window and comes back after its off-time, so for the first
 * SWITCH_SFI_OFFTIME_DEFAULT_USECS of each window no held class is on a core. Every off-time stays under one 60 Hz
 * refresh period. That bounds one park and not a wait: a held thread still running at the next window's start is
 * parked again, so W ms of held default work takes about W / 0.62 and up to one off-time more, and along a chain of
 * waits that promote nobody (semaphores, condition variables) a park is added wherever a link crosses a window's
 * start. Each class keeps the rest of the window: 62% (a daemon's default and legacy threads, SFI-managed ones), 50%
 * (utility), 38% (background, maintenance, App Nap, runaway).
 */
#define SWITCH_SFI_REFRESH_USECS         16666ULL
#define SWITCH_SFI_WINDOW_USECS          52000ULL
#define SWITCH_SFI_OFFTIME_BG_USECS      16000ULL
#define SWITCH_SFI_OFFTIME_UTILITY_USECS 13000ULL
#define SWITCH_SFI_OFFTIME_DEFAULT_USECS 10000ULL

static inline uint64_t switch_sfi_wait_offtime(uint32_t class_id)
{
    switch (class_id) {
    case SWITCH_SFI_CLASS_MAINTENANCE:
    case SWITCH_SFI_CLASS_DARWIN_BG:
    case SWITCH_SFI_CLASS_APP_NAP:
    case SWITCH_SFI_CLASS_RUNAWAY_MITIGATION:
        return SWITCH_SFI_OFFTIME_BG_USECS;
    case SWITCH_SFI_CLASS_UTILITY:
        return SWITCH_SFI_OFFTIME_UTILITY_USECS;
    case SWITCH_SFI_CLASS_MANAGED_NONFOCAL:
    case SWITCH_SFI_CLASS_DEFAULT_NONFOCAL:
    case SWITCH_SFI_CLASS_LEGACY_NONFOCAL:
        return SWITCH_SFI_OFFTIME_DEFAULT_USECS;
    default:
        return 0;
    }
}

/* What switch_thread_group_waited reads of a thread's current group (struct switch_sfi_thread's `adopted`). */
static inline bool switch_sfi_group_adopted(bool home_group, bool marked, bool focal_group)
{
    return !home_group && (marked || focal_group);
}

/*
 * Disk I/O of a thread whose CPU is held goes to tier 2 as well, in the launch and touch windows only and never for
 * the default classes. Apple's I/O throttle has no share to state: a tier 2 request waits as long as higher tiers keep
 * the card busy, which is why the boot window, tens of seconds long, leaves I/O alone.
 */
#define SWITCH_SFI_IO_WINDOWS (SWITCH_WAIT_LAUNCH | SWITCH_WAIT_TOUCH)

static inline bool switch_sfi_demotes_io(uint32_t windows, uint32_t class_id)
{
    if ((windows & SWITCH_SFI_IO_WINDOWS) == 0) {
        return false;
    }
    switch (class_id) {
    case SWITCH_SFI_CLASS_MAINTENANCE:
    case SWITCH_SFI_CLASS_DARWIN_BG:
    case SWITCH_SFI_CLASS_APP_NAP:
    case SWITCH_SFI_CLASS_RUNAWAY_MITIGATION:
    case SWITCH_SFI_CLASS_UTILITY:
    case SWITCH_SFI_CLASS_MANAGED_NONFOCAL:
        return true;
    default:
        return false;
    }
}

/* What switch_sfi_should_demote_io reads of the thread asking. */
struct switch_sfi_io {
    uint32_t class_id; /* of the thread's last dispatch */
    bool fixed;        /* realtime or fixed priority */
    bool promoted;     /* a kernel or turnstile promotion, which may have landed since that dispatch */
    bool terminated;   /* the thread or its task is on its way out */
    bool tier_raised;  /* a waiter raised the thread's disk tier (iotier_override) */
};

/*
 * The whole rule, for both callers. Apple's (proc_get_effective_thread_policy) looks at the tier override itself
 * before asking; the SD driver's queue asks directly, so the override is part of the answer.
 */
static inline bool switch_sfi_demote_io(uint32_t windows, const struct switch_sfi_io *io)
{
    if (io->fixed || io->promoted || io->terminated || io->tier_raised) {
        return false;
    }
    return switch_sfi_demotes_io(windows, io->class_id);
}

/*
 * SD queue-only demotion: demotes SwitchBootBand tasks (task_lowpri_cpu) during boot without invoking XNU's starving
 * throttle_lowpri_io() software throttle, in addition to launch/touch SFI I/O demotion.
 */
static inline bool switch_sd_demote_io(uint32_t windows, bool task_lowpri_cpu, const struct switch_sfi_io *io)
{
    if (io->fixed || io->promoted || io->terminated || io->tier_raised) {
        return false;
    }
    return task_lowpri_cpu || switch_sfi_demotes_io(windows, io->class_id);
}

/*
 * Composes external (sfi_ctl / thermalmonitord) SFI settings with the wait windows' holds. External class offtimes
 * only apply once ext_window_usecs > 0, matching stock SFI where a missing window leaves SFI disabled. When both are
 * active, the holds scale proportionally into ext_window_usecs and stay strictly below it so threads always make
 * forward progress.
 */
static inline void switch_sfi_compose(const uint64_t *ext_offtime, uint32_t max_class, uint64_t ext_window_usecs,
                                      bool waiting, uint64_t min_window_usecs, uint64_t *eff_window_usecs,
                                      uint64_t *eff_offtime)
{
    const uint64_t window = ext_window_usecs != 0 ? ext_window_usecs : (waiting ? SWITCH_SFI_WINDOW_USECS : 0);
    *eff_window_usecs = window;

    for (uint32_t i = 0; i < max_class; i++) {
        if (!waiting) {
            eff_offtime[i] = ext_offtime[i];
            continue;
        }
        uint64_t eff = ext_window_usecs != 0 ? ext_offtime[i] : 0;
        const uint64_t base = switch_sfi_wait_offtime(i);
        if (base != 0 && window > min_window_usecs) {
            uint64_t scaled = (base * window) / SWITCH_SFI_WINDOW_USECS;
            if (scaled < min_window_usecs) {
                scaled = min_window_usecs;
            }
            if (scaled > window - min_window_usecs) {
                scaled = window - min_window_usecs;
            }
            if (scaled > eff) {
                eff = scaled;
            }
        }
        eff_offtime[i] = eff;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_SFI_OVERLAY_H */
