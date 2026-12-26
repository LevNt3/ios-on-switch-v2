// SPDX-License-Identifier: GPL-2.0-only
#include <kern/misc_protos.h>
#include <switch/prefetch_vm.h>
#include <switch/resident.h>
#if SWITCH_RESIDENT_COUNTS
#include "resident_line.h"
#endif

#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_group.h>
#include <mach/task_policy.h>
#include <mach/vm_param.h>
#include <os/atomic_private.h>
#if XNU_12377_121_6
#include <vm/vm_page_internal.h>
#include <vm/vm_phantom_cache_internal.h>
#else
#include <vm/vm_page.h>
#include <vm/vm_phantom_cache.h>
#endif

static uint64_t g_hot_pages;
static uint32_t g_replay_marks;
/* The page-out scan thread's, under the page queues lock. */
static struct switch_resident_scan g_scan;
#if SWITCH_RESIDENT_COUNTS
static struct switch_resident_counts g_counts;
extern uint32_t vm_phantom_cache_num_entries;
#endif

/* SpringBoard's and backboardd's thread groups and the render server's work interval carry the UI-critical flags
 * (switch/ui_critical_tg.h); RunningBoard gives the apps on screen the foreground role. */
bool switch_vm_resident_thread(void)
{
    const thread_t thread = current_thread();
    const task_t task = get_threadtask(thread);

    if (task == kernel_task) {
        return false;
    }
    if (task->effective_policy.tep_role == TASK_FOREGROUND_APPLICATION) {
        return true;
    }
#if CONFIG_THREAD_GROUPS
    return (thread_group_get_flags(thread_group_get(thread)) &
            (THREAD_GROUP_FLAGS_CRITICAL | THREAD_GROUP_FLAGS_STRICT_TIMERS)) != 0u;
#else
    return false;
#endif
}

bool switch_vm_resident_records(void)
{
    const task_t task = current_task();

    return switch_vm_resident_thread() ||
           (task != kernel_task && task->requested_policy.trp_apptype == TASK_APPTYPE_APP_DEFAULT);
}

void switch_vm_resident_marked(void)
{
    os_atomic_inc(&g_hot_pages, relaxed);
#if SWITCH_RESIDENT_COUNTS
    os_atomic_inc(&g_counts.marked, relaxed);
#endif
}

void switch_vm_resident_unmarked(void)
{
    os_atomic_dec(&g_hot_pages, relaxed);
}

static struct switch_resident_state switch_vm_resident_state(void)
{
    struct switch_resident_state s = {
        .hot_pages = os_atomic_load(&g_hot_pages, relaxed),
        .cap_pages = switch_resident_cap_pages(atop_64(max_mem)),
        .headroom_pages = switch_vm_pressure_headroom_pages(),
        .file_pages = vm_page_pageable_external_count,
        .free_pages = vm_page_free_count,
        .free_reserved = vm_page_free_reserved,
    };
    switch_vm_jetsam_pages(&s.available_pages, &s.soft_threshold_pages);
    return s;
}

bool switch_vm_resident_keep(void)
{
    const struct switch_resident_state s = switch_vm_resident_state();
    enum switch_resident_verdict verdict = switch_resident_judge(&s);

    if (verdict == SWITCH_RESIDENT_KEEP && !switch_resident_scan_keep(&g_scan)) {
        verdict = SWITCH_RESIDENT_SCAN_RUN;
    }
#if SWITCH_RESIDENT_COUNTS
    os_atomic_inc(&g_counts.verdict[verdict], relaxed);
#endif
    return verdict == SWITCH_RESIDENT_KEEP;
}

void switch_vm_resident_stole(void)
{
    switch_resident_scan_stole(&g_scan);
}

bool switch_vm_resident_has_room(void)
{
    const struct switch_resident_state s = switch_vm_resident_state();

    return switch_resident_judge(&s) == SWITCH_RESIDENT_KEEP;
}

bool switch_vm_resident_replay_marks(void)
{
    return os_atomic_load(&g_replay_marks, relaxed) != 0u;
}

void switch_vm_resident_set_replay_marks(bool on)
{
    os_atomic_store(&g_replay_marks, on ? 1u : 0u, relaxed);
}

#if SWITCH_RESIDENT_COUNTS
void switch_vm_resident_count_reclaim(bool shared_cache, bool hot, bool with_file)
{
    if (shared_cache) {
        os_atomic_inc(&g_counts.shared_cache_reclaimed, relaxed);
    }
    if (hot) {
        os_atomic_inc(with_file ? &g_counts.hot_evicted_with_file : &g_counts.hot_reclaimed, relaxed);
    }
}

void switch_vm_resident_count_read_back(bool shared_cache)
{
    if (shared_cache) {
        os_atomic_inc(&g_counts.shared_cache_read_back, relaxed);
    }
}

void switch_vm_resident_count_pagein(bool evicted_before)
{
    os_atomic_inc(&g_counts.pageins, relaxed);
    if (evicted_before) {
        os_atomic_inc(&g_counts.pageins_evicted_before, relaxed);
    }
}

void switch_vm_resident_count_request(uint64_t pages)
{
    os_atomic_add(&g_counts.pagein_pages, pages, relaxed);
    if (pages <= 2u) {
        os_atomic_inc(&g_counts.pageins_small, relaxed);
    }
}

size_t switch_vm_resident_line(char *out, size_t size)
{
    const struct switch_resident_state s = switch_vm_resident_state();
    struct switch_resident_counts c;

    c.marked = os_atomic_load(&g_counts.marked, relaxed);
    for (unsigned v = 0; v < SWITCH_RESIDENT_VERDICTS; ++v) {
        c.verdict[v] = os_atomic_load(&g_counts.verdict[v], relaxed);
    }
    c.hot_reclaimed = os_atomic_load(&g_counts.hot_reclaimed, relaxed);
    c.hot_evicted_with_file = os_atomic_load(&g_counts.hot_evicted_with_file, relaxed);
    c.shared_cache_reclaimed = os_atomic_load(&g_counts.shared_cache_reclaimed, relaxed);
    c.shared_cache_read_back = os_atomic_load(&g_counts.shared_cache_read_back, relaxed);
    c.pageins = os_atomic_load(&g_counts.pageins, relaxed);
    c.pageins_evicted_before = os_atomic_load(&g_counts.pageins_evicted_before, relaxed);
    c.pagein_pages = os_atomic_load(&g_counts.pagein_pages, relaxed);
    c.pageins_small = os_atomic_load(&g_counts.pageins_small, relaxed);
    return switch_resident_format(out, size, &c, &s, PAGE_SHIFT,
                                  (uint64_t)vm_phantom_cache_num_entries * VM_GHOST_PAGES_PER_ENTRY);
}
#endif
