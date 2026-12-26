// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_UI_CRITICAL_TG_H
#define SWITCH_UI_CRITICAL_TG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <switch/str.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline bool switch_ui_critical_tg_name(const char *name)
{
    return switch_streq(name, "backboardd") || switch_streq(name, "com.apple.backboardd") ||
           switch_streq(name, "SpringBoard") || switch_streq(name, "com.apple.SpringBoard");
}

/*
 * The shell and the render server, by where they live on the sealed system volume first. That these are the strings
 * exec is handed is read from one build's crash reports and inferred for the other, so an executable with their name
 * anywhere else is still taken for them, as before the paths were asked: the mark is what keeps both off the wait
 * windows' holds and gives their thread groups strict timers, and a wrong guess at a path must not cost it. A match
 * by name alone is logged once per boot with the path seen (switch_ui_exec_note, thread_group.c).
 */
#define SWITCH_UI_SHELL_PATH         "/System/Library/CoreServices/SpringBoard.app/SpringBoard"
#define SWITCH_UI_RENDER_SERVER_PATH "/usr/libexec/backboardd"

enum switch_ui_exec {
    SWITCH_UI_EXEC_NONE = 0,
    SWITCH_UI_EXEC_RENDER_SERVER = 1,
    SWITCH_UI_EXEC_SHELL = 2,
};

/* What the executable at `path` is; *by_name when its path is not the system one and only its name says so. */
static inline enum switch_ui_exec switch_ui_exec_kind(const char *path, bool *by_name)
{
    *by_name = false;
    if (switch_streq(path, SWITCH_UI_SHELL_PATH)) {
        return SWITCH_UI_EXEC_SHELL;
    }
    if (switch_streq(path, SWITCH_UI_RENDER_SERVER_PATH)) {
        return SWITCH_UI_EXEC_RENDER_SERVER;
    }
    const char *base = switch_path_basename(path);
    *by_name = true;
    if (switch_streq(base, "SpringBoard")) {
        return SWITCH_UI_EXEC_SHELL;
    }
    if (switch_streq(base, "backboardd")) {
        return SWITCH_UI_EXEC_RENDER_SERVER;
    }
    *by_name = false;
    return SWITCH_UI_EXEC_NONE;
}

/* The first match by name of each kind in a boot is the one logged: `noted_before` is the kinds noted so far. */
#define SWITCH_UI_EXEC_BIT(kind) (1u << (kind))

static inline bool switch_ui_exec_first_by_name(uint32_t noted_before, enum switch_ui_exec kind)
{
    return kind != SWITCH_UI_EXEC_NONE && (noted_before & SWITCH_UI_EXEC_BIT(kind)) == 0;
}

/* The shell: its exec opens the boot's wait window (<switch/wait_windows.h>). */
static inline bool switch_ui_shell_exec_path(const char *path)
{
    bool by_name;

    return switch_ui_exec_kind(path, &by_name) == SWITCH_UI_EXEC_SHELL;
}

static inline bool switch_ui_critical_exec_path(const char *path)
{
    bool by_name;

    return switch_ui_exec_kind(path, &by_name) != SWITCH_UI_EXEC_NONE;
}

static inline bool switch_ui_critical_wi_type(uint32_t create_flags, uint32_t type_mask, uint32_t ca_render_server,
                                              uint32_t frame_compositor)
{
    const uint32_t wi_type = create_flags & type_mask;
    return wi_type == ca_render_server || wi_type == frame_compositor;
}

/*
 * Promote a thread group to UI-critical without violating thread_group_valid_flags():
 * CRITICAL is mutually exclusive with APPLICATION/EFFICIENT/BEST_EFFORT, while
 * STRICT_TIMERS is shared and alone suffices for timer_call.c to disable coalescing slop.
 */
static inline uint32_t switch_ui_critical_promote_flags(uint32_t current_flags, uint32_t exclusive_mask,
                                                        uint32_t default_flag, uint32_t critical_flag,
                                                        uint32_t strict_timers_flag)
{
    uint32_t add = strict_timers_flag;
    if ((current_flags & exclusive_mask) == default_flag) {
        add |= critical_flag;
    }
    return add;
}

/*
 * Without CLPC/sched_edge cluster steering on single-pset T210, sched_clutch
 * otherwise ignores THREAD_GROUP_FLAGS_CRITICAL and lets UI-critical coalitions
 * drop to interactivity score 0 behind freshly woken boot daemons.
 */
static inline uint8_t switch_ui_critical_interactivity_floor(uint32_t tg_flags, uint32_t critical_flag, int bucket,
                                                             int fg_bucket, int in_bucket, int df_bucket,
                                                             uint8_t interactive_pri, uint8_t score)
{
    if ((tg_flags & critical_flag) == 0u || bucket > df_bucket) {
        return score;
    }
    uint8_t floor = score;
    if (bucket == fg_bucket || bucket == in_bucket) {
        const uint32_t max_score = (uint32_t)interactive_pri * 2u;
        floor = max_score > UINT8_MAX ? UINT8_MAX : (uint8_t)max_score;
    } else if (bucket == df_bucket) {
        floor = interactive_pri;
    }
    return score < floor ? floor : score;
}

/*
 * Bound the bucket_load term in clutch starvation ageout so dozens of runnable
 * boot buckets on a 4-core CPU cannot stretch each ageout step past ~200 ms.
 */
static inline int switch_sched_clutch_ageout_load(int bucket_load, int cpu_count)
{
    if (bucket_load <= 0) {
        return 0;
    }
    const int max_load = cpu_count > 0 ? cpu_count * 2 : 2;
    return bucket_load > max_load ? max_load : bucket_load;
}

static inline uint64_t switch_sched_clutch_interactivity_delta(uint64_t pending_delta, uint64_t thread_quantum,
                                                               int bucket_load, int cpu_count)
{
    const int effective_load = switch_sched_clutch_ageout_load(bucket_load, cpu_count);
    return pending_delta + ((uint64_t)effective_load * thread_quantum);
}

/*
 * Keep freshly woken foreground bursts at base_pri until continuous on-core work
 * reaches two quanta, so periodic UI threads outrank same-bucket CPU hogs.
 */
static inline bool switch_sched_clutch_fg_interactive_burst(int bucket, int fg_bucket, uint64_t continuous_computation,
                                                            uint64_t fg_quantum)
{
    if (bucket != fg_bucket || fg_quantum == 0u) {
        return false;
    }
    if (fg_quantum > UINT64_MAX / 2u) {
        return true;
    }
    return continuous_computation < (fg_quantum * 2u);
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_UI_CRITICAL_TG_H */
