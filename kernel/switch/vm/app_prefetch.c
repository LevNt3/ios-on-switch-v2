// SPDX-License-Identifier: GPL-2.0-only
#define SWITCH_APP_PREFETCH_IMPL 1
#include <switch/app_prefetch.h>
#include <switch/prefetch_vm.h>
#include <switch/resident.h>
#include "app_prefetch_internal.h"

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <os/atomic_private.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/ubc.h>
#include <sys/ubc_internal.h>
#include <sys/vnode.h>
#include <vm/vnode_pager.h>
#if XNU_12377_121_6
#include <vm/vm_ubc.h>
#endif

extern void throttle_set_thread_io_policy(int policy);
extern kern_return_t thread_terminate(thread_t thread);

#define SWITCH_APP_WORK_CAP     16u
#define SWITCH_APP_SHUTDOWN_S   10u
#define SWITCH_APP_SLOT_FREE    0u
#define SWITCH_APP_SLOT_CAPTURE 1u
#define SWITCH_APP_SLOT_DRAIN   2u
#define SWITCH_APP_SLOT_READY   3u

enum switch_app_work_kind {
    SWITCH_APP_WORK_LAUNCH = 1,
    SWITCH_APP_WORK_SAVE = 2
};

struct switch_app_work_item {
    uint8_t kind, slot_idx;
    int pid;
    uint64_t app_key, generation;
};

struct switch_app_kslot {
    uint32_t state, writers, count;
    int pid, drain_event;
    uint64_t app_key;
    thread_call_t timer;
    struct switch_app_raw_event *events;
};

static LCK_GRP_DECLARE(g_app_lck_grp, "switch_app_prefetch");
static LCK_SPIN_DECLARE(g_app_lock, &g_app_lck_grp);

static struct {
    uint32_t enabled, armed, stopping, thread_active, thread_done, active_captures;
    uint64_t launch_gen;
    thread_t worker_thread;
    int wake_event, done_event;
    struct switch_prefetch_header vol_key;
    mount_t mounts[SWITCH_APP_PREFETCH_VOLUMES];
    fsid_t fsids[SWITCH_APP_PREFETCH_VOLUMES];
    struct switch_app_work_item queue[SWITCH_APP_WORK_CAP];
    uint32_t q_head, q_tail;
    struct switch_app_kslot slots[SWITCH_APP_PREFETCH_SLOTS];
    struct switch_app_lru *lru;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    struct switch_app_prefetch_stats stats;
#endif
} g_app;

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
#define APP_STAT_INC(f)    os_atomic_inc(&g_app.stats.f, relaxed)
#define APP_STAT_ADD(f, n) os_atomic_add(&g_app.stats.f, (uint64_t)(n), relaxed)
#else
#define APP_STAT_INC(f)    ((void)0)
#define APP_STAT_ADD(f, n) ((void)0)
#endif

static bool app_enqueue_locked(const struct switch_app_work_item *item)
{
    const uint32_t next_tail = (g_app.q_tail + 1u) % SWITCH_APP_WORK_CAP;
    if (next_tail == g_app.q_head) {
        return false;
    }
    g_app.queue[g_app.q_tail] = *item;
    g_app.q_tail = next_tail;
    return true;
}

static bool app_dequeue_locked(struct switch_app_work_item *out)
{
    if (g_app.q_head == g_app.q_tail) {
        return false;
    }
    *out = g_app.queue[g_app.q_head];
    g_app.q_head = (g_app.q_head + 1u) % SWITCH_APP_WORK_CAP;
    return true;
}

static void app_capture_timer_fired(thread_call_param_t p0, thread_call_param_t p1 __unused)
{
    const uint32_t idx = (uint32_t)(uintptr_t)p0;
    if (idx >= SWITCH_APP_PREFETCH_SLOTS) {
        return;
    }
    struct switch_app_kslot *slot = &g_app.slots[idx];
    if (!os_atomic_cmpxchg(&slot->state, SWITCH_APP_SLOT_CAPTURE, SWITCH_APP_SLOT_DRAIN, acq_rel)) {
        return;
    }
    os_atomic_store(&slot->pid, 0, release);
    if (os_atomic_dec(&g_app.active_captures, acq_rel) == 0u) {
        switch_cluster_set_app_capturing(false);
    }
    struct switch_app_work_item item = {
        .kind = SWITCH_APP_WORK_SAVE, .slot_idx = (uint8_t)idx, .app_key = slot->app_key};
    lck_spin_lock(&g_app_lock);
    const bool queued = os_atomic_load(&g_app.stopping, acquire) == 0u && app_enqueue_locked(&item);
    lck_spin_unlock(&g_app_lock);
    if (queued) {
        thread_wakeup((event_t)&g_app.wake_event);
    } else {
        os_atomic_store(&slot->state, SWITCH_APP_SLOT_FREE, release);
    }
}

static void app_begin_capture(int pid, uint64_t app_key)
{
    if (pid <= 0 || app_key == 0u || os_atomic_load(&g_app.stopping, acquire) != 0u) {
        return;
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        if (os_atomic_load(&g_app.slots[i].state, acquire) == SWITCH_APP_SLOT_CAPTURE &&
            os_atomic_load(&g_app.slots[i].pid, relaxed) == pid) {
            return;
        }
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        struct switch_app_kslot *s = &g_app.slots[i];
        if (s->events == NULL || s->timer == NULL ||
            !os_atomic_cmpxchg(&s->state, SWITCH_APP_SLOT_FREE, SWITCH_APP_SLOT_READY, acq_rel)) {
            continue;
        }
        s->app_key = app_key;
        os_atomic_store(&s->count, 0u, relaxed);
        os_atomic_store(&s->pid, pid, release);
        os_atomic_store(&s->state, SWITCH_APP_SLOT_CAPTURE, release);
        if (os_atomic_inc(&g_app.active_captures, acq_rel) == 1u) {
            switch_cluster_set_app_capturing(true);
        }
        uint64_t deadline = 0;
        clock_interval_to_deadline(SWITCH_APP_PREFETCH_CAPTURE_MS, NSEC_PER_MSEC, &deadline);
        (void)thread_call_enter_delayed(s->timer, deadline);
        APP_STAT_INC(captures_started);
        return;
    }
}

static void app_replay_profile(const struct switch_app_profile *prof, uint64_t gen)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t open_vp = NULLVP;
    uint8_t open_vol = SWITCH_APP_PREFETCH_VOLUMES;
    uint64_t open_fid = 0u, open_size = 0u;

    for (uint32_t i = 0; i < prof->run_count; ++i) {
        if (get_system_inshutdown() || os_atomic_load(&g_app.stopping, acquire) != 0u) {
            break;
        }
        if (os_atomic_load(&g_app.launch_gen, acquire) != gen) {
            APP_STAT_INC(replay_preempted);
            break;
        }
        if (!switch_vm_resident_has_room()) {
            APP_STAT_INC(replay_yields_pressure);
            break;
        }
        const struct switch_app_run *r = &prof->runs[i];
        if (r->vol_idx >= SWITCH_APP_PREFETCH_VOLUMES || g_app.mounts[r->vol_idx] == NULL) {
            continue;
        }
        struct switch_prefetch_file_meta meta = {0};
        if (open_vp == NULLVP || open_vol != r->vol_idx || open_fid != r->file_id) {
            if (open_vp != NULLVP) {
                vnode_put(open_vp);
                open_vp = NULLVP;
            }
            if (!switch_prefetch_vget_regular(g_app.mounts[r->vol_idx], g_app.fsids[r->vol_idx], r->file_id, ctx,
                                              &open_vp, &meta)) {
                open_vol = SWITCH_APP_PREFETCH_VOLUMES;
                open_fid = 0u;
                continue;
            }
            open_vol = r->vol_idx;
            open_fid = r->file_id;
            open_size = meta.file_size;
        } else if (open_vol == SWITCH_PREFETCH_VOL_DATA || vnode_isrecycled(open_vp)) {
            if (!switch_prefetch_vnode_meta(open_vp, g_app.mounts[open_vol], open_fid, ctx, NULL, &meta)) {
                vnode_put(open_vp);
                open_vp = NULLVP;
                open_vol = SWITCH_APP_PREFETCH_VOLUMES;
                open_fid = 0u;
                continue;
            }
            open_size = meta.file_size;
        }
        const uint64_t raw_off = (uint64_t)r->offset_pages * SWITCH_APP_PREFETCH_PAGE_BYTES;
        if (raw_off >= open_size) {
            continue;
        }
        const uint64_t off = raw_off & ~(uint64_t)PAGE_MASK;
        uint64_t end = raw_off + (uint64_t)r->page_count * SWITCH_APP_PREFETCH_PAGE_BYTES;
        if (end > open_size) {
            end = open_size;
        }
        const uint64_t len = (end - off + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
        int pgin_err = 0;
        if (len != 0u && len <= UINT32_MAX &&
            vnode_pagein(open_vp, NULL, 0, (vm_object_offset_t)off, (upl_size_t)len, 0, &pgin_err) == KERN_SUCCESS &&
            pgin_err == 0) {
            APP_STAT_INC(replay_runs_issued);
            APP_STAT_ADD(replay_pages_issued, len / PAGE_SIZE);
        }
    }
    if (open_vp != NULLVP) {
        vnode_put(open_vp);
    }
}

static void app_handle_launch(const struct switch_app_work_item *item)
{
    if (g_app.lru == NULL) {
        return;
    }
    struct switch_app_profile *cached = switch_app_lru_lookup(g_app.lru, item->app_key);
    struct switch_app_profile local_prof;
    bool have = false;
    if (cached != NULL) {
        APP_STAT_INC(lru_hits);
        cached->launch_count++;
        local_prof = *cached;
        have = true;
    } else if (switch_app_store_load(item->app_key, &g_app.vol_key, &local_prof)) {
        APP_STAT_INC(disk_hits);
        local_prof.launch_count++;
        (void)switch_app_lru_upsert(g_app.lru, &local_prof);
        have = true;
    } else {
        APP_STAT_INC(profile_misses);
    }
    if (switch_app_should_capture(have, have ? local_prof.launch_count : 1u)) {
        app_begin_capture(item->pid, item->app_key);
    }
    if (have) {
        app_replay_profile(&local_prof, item->generation);
    }
}

static void app_handle_save(const struct switch_app_work_item *item)
{
    if (item->slot_idx >= SWITCH_APP_PREFETCH_SLOTS || g_app.lru == NULL) {
        return;
    }
    struct switch_app_kslot *slot = &g_app.slots[item->slot_idx];
    while (os_atomic_load(&slot->writers, acquire) != 0u) {
        assert_wait((event_t)&slot->drain_event, THREAD_UNINT);
        if (os_atomic_load(&slot->writers, acquire) == 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }
    const uint32_t raw_n = os_atomic_load(&slot->count, acquire);
    const uint32_t n = raw_n < SWITCH_APP_PREFETCH_RAW_CAP ? raw_n : SWITCH_APP_PREFETCH_RAW_CAP;
    if (n > 0u) {
        struct switch_app_run *raw = (struct switch_app_run *)kalloc_data((size_t)n * sizeof(*raw), Z_WAITOK);
        if (raw != NULL) {
            const uint32_t resolved =
                switch_app_store_resolve_events(slot->events, n, g_app.mounts, g_app.fsids, &g_app.stopping, raw);
            if (resolved > 0u) {
                struct switch_app_profile prof = {0};
                struct switch_app_profile *prev = switch_app_lru_lookup(g_app.lru, slot->app_key);
                prof.app_key = slot->app_key;
                prof.launch_count = prev != NULL ? prev->launch_count : 1u;
                prof.run_count = switch_app_coalesce_and_sort(raw, resolved, prof.runs, SWITCH_APP_PREFETCH_MAX_RUNS);
                if (prof.run_count > 0u) {
                    (void)switch_app_lru_upsert(g_app.lru, &prof);
                    if (switch_app_store_save(&prof, &g_app.vol_key, &g_app.stopping)) {
                        APP_STAT_INC(captures_saved);
                    }
                }
            }
            kfree_data(raw, (size_t)n * sizeof(*raw));
        }
    }
    os_atomic_store(&slot->state, SWITCH_APP_SLOT_FREE, release);
}

static void app_worker_main(void *arg __unused, int wr __unused)
{
    thread_set_thread_name(current_thread(), "SwitchAppPrefetch");
    os_atomic_store(&g_app.worker_thread, current_thread(), release);
    throttle_set_thread_io_policy(IOPOL_PASSIVE);
    for (;;) {
        struct switch_app_work_item item;
        lck_spin_lock(&g_app_lock);
        if (os_atomic_load(&g_app.stopping, acquire) != 0u) {
            lck_spin_unlock(&g_app_lock);
            break;
        }
        if (!app_dequeue_locked(&item)) {
            assert_wait((event_t)&g_app.wake_event, THREAD_UNINT);
            lck_spin_unlock(&g_app_lock);
            thread_block(THREAD_CONTINUE_NULL);
            continue;
        }
        lck_spin_unlock(&g_app_lock);
        if (item.kind == SWITCH_APP_WORK_LAUNCH) {
            app_handle_launch(&item);
        } else if (item.kind == SWITCH_APP_WORK_SAVE) {
            app_handle_save(&item);
        }
    }
    os_atomic_store(&g_app.worker_thread, THREAD_NULL, release);
    os_atomic_store(&g_app.thread_done, 1u, seq_cst);
    thread_wakeup((event_t)&g_app.done_event);
    thread_terminate(current_thread());
}

uint64_t switch_app_prefetch_exec_classify(const char *path, struct vnode *vp, uint64_t arch_offset, uint64_t fsid,
                                           uint64_t file_id, bool is_app_default)
{
    if (os_atomic_load(&g_app.armed, acquire) == 0u || !switch_app_should_classify(path, is_app_default)) {
        return 0u;
    }
    if (vp != NULLVP) {
        struct cs_blob *blob = ubc_cs_blob_get(vp, CPU_TYPE_ANY, CPU_SUBTYPE_ANY, (off_t)arch_offset);
        if (blob != NULL) {
            const uint64_t key = switch_app_key_from_cdhash(blob->csb_cdhash, CS_CDHASH_LEN);
            if (key != 0u) {
                return key;
            }
        }
    }
    return switch_app_key_from_fsid_fileid(fsid, file_id);
}

void switch_app_prefetch_on_exec(int pid, uint64_t app_key, bool is_app_default __unused)
{
    if (pid <= 0 || app_key == 0u || os_atomic_load(&g_app.armed, acquire) == 0u ||
        os_atomic_load(&g_app.stopping, acquire) != 0u) {
        return;
    }
    APP_STAT_INC(launches_seen);
    struct switch_app_work_item item = {
        .kind = SWITCH_APP_WORK_LAUNCH,
        .pid = pid,
        .app_key = app_key,
        .generation = os_atomic_inc(&g_app.launch_gen, acq_rel),
    };
    lck_spin_lock(&g_app_lock);
    const bool ok = app_enqueue_locked(&item);
    lck_spin_unlock(&g_app_lock);
    if (ok) {
        thread_wakeup((event_t)&g_app.wake_event);
    }
}

/* Lock-free capture hook safe from cluster_io and under VM object locks. */
void switch_app_prefetch_record_vnode(struct vnode *vp, uint32_t vid, uint8_t vol_idx, uint64_t offset, uint64_t length)
{
    if (vp == NULLVP || vol_idx >= SWITCH_APP_PREFETCH_VOLUMES || length == 0u || length > UINT32_MAX ||
        vnode_vtype(vp) != VREG) {
        return;
    }
    const int pid = proc_selfpid();
    if (pid <= 0) {
        return;
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        struct switch_app_kslot *s = &g_app.slots[i];
        if (os_atomic_load(&s->pid, relaxed) != pid) {
            continue;
        }
        os_atomic_inc(&s->writers, acq_rel);
        if (os_atomic_load(&s->state, acquire) == SWITCH_APP_SLOT_CAPTURE && os_atomic_load(&s->pid, acquire) == pid) {
            const uint32_t idx = os_atomic_inc_orig(&s->count, relaxed);
            if (idx < SWITCH_APP_PREFETCH_RAW_CAP) {
                s->events[idx] = (struct switch_app_raw_event){
                    .vp = vp, .offset = offset, .length = (uint32_t)length, .vid = vid, .vol_idx = vol_idx};
                os_atomic_store(&s->events[idx].ready, 1u, release);
                APP_STAT_INC(capture_events);
            }
        }
        if (os_atomic_dec(&s->writers, acq_rel) == 0u &&
            os_atomic_load(&s->state, acquire) != SWITCH_APP_SLOT_CAPTURE) {
            thread_wakeup((event_t)&s->drain_event);
        }
        return;
    }
}

bool switch_app_prefetch_is_replay_thread(void *thread)
{
    return thread != NULL && (thread_t)thread == os_atomic_load(&g_app.worker_thread, relaxed);
}

void switch_app_prefetch_boot_complete(void)
{
    uint32_t disabled = 0u;
    if ((PE_parse_boot_argn(SWITCH_APP_PREFETCH_BOOT_ARG, &disabled, sizeof(disabled)) && disabled != 0u) ||
        !os_atomic_cmpxchg(&g_app.enabled, 0u, 1u, acq_rel) || !switch_prefetch_expected_key(&g_app.vol_key)) {
        return;
    }
    const fsid_t *fsids_ptr = NULL;
    switch_prefetch_mounts(g_app.mounts, &fsids_ptr);
    if (fsids_ptr == NULL) {
        return;
    }
    memcpy(g_app.fsids, fsids_ptr, sizeof(g_app.fsids));
    g_app.lru = (struct switch_app_lru *)kalloc_data(sizeof(*g_app.lru), Z_WAITOK | Z_ZERO);
    if (g_app.lru == NULL) {
        return;
    }
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        g_app.slots[i].events = (struct switch_app_raw_event *)kalloc_data(
            sizeof(struct switch_app_raw_event) * SWITCH_APP_PREFETCH_RAW_CAP, Z_WAITOK | Z_ZERO);
        g_app.slots[i].timer =
            thread_call_allocate_with_options(app_capture_timer_fired, (thread_call_param_t)(uintptr_t)i,
                                              THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    }
    lck_spin_lock(&g_app_lock);
    const bool stopping = os_atomic_load(&g_app.stopping, acquire) != 0u;
    if (!stopping) {
        os_atomic_store(&g_app.thread_active, 1u, seq_cst);
    }
    lck_spin_unlock(&g_app_lock);
    if (stopping) {
        return;
    }
    if (!switch_vm_prefetch_start_thread(app_worker_main, NULL)) {
        os_atomic_store(&g_app.thread_active, 0u, seq_cst);
        os_atomic_store(&g_app.thread_done, 1u, seq_cst);
        thread_wakeup((event_t)&g_app.done_event);
        return;
    }
    os_atomic_store(&g_app.armed, 1u, release);
    os_log(OS_LOG_DEFAULT, "SwitchAppPrefetch: armed (lru=%u max_runs=%u capture_ms=%u)", SWITCH_APP_PREFETCH_LRU_CAP,
           SWITCH_APP_PREFETCH_MAX_RUNS, SWITCH_APP_PREFETCH_CAPTURE_MS);
}

void switch_app_prefetch_shutdown(void)
{
    os_atomic_store(&g_app.armed, 0u, release);
    lck_spin_lock(&g_app_lock);
    os_atomic_store(&g_app.stopping, 1u, seq_cst);
    lck_spin_unlock(&g_app_lock);
    switch_cluster_set_app_capturing(false);
    for (uint32_t i = 0; i < SWITCH_APP_PREFETCH_SLOTS; ++i) {
        os_atomic_store(&g_app.slots[i].pid, 0, release);
        if (g_app.slots[i].timer != NULL) {
            (void)thread_call_cancel_wait(g_app.slots[i].timer);
        }
    }
    thread_wakeup((event_t)&g_app.wake_event);
    if (os_atomic_load(&g_app.thread_active, seq_cst) == 0u) {
        return;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(SWITCH_APP_SHUTDOWN_S, NSEC_PER_SEC, &deadline);
    while (os_atomic_load(&g_app.thread_done, seq_cst) == 0u) {
        assert_wait_deadline((event_t)&g_app.done_event, THREAD_UNINT, deadline);
        if (os_atomic_load(&g_app.thread_done, seq_cst) != 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) {
            break;
        }
    }
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
void switch_app_prefetch_stats_snapshot(struct switch_app_prefetch_stats *out)
{
    if (out == NULL) {
        return;
    }
    out->launches_seen = os_atomic_load(&g_app.stats.launches_seen, relaxed);
    out->lru_hits = os_atomic_load(&g_app.stats.lru_hits, relaxed);
    out->disk_hits = os_atomic_load(&g_app.stats.disk_hits, relaxed);
    out->profile_misses = os_atomic_load(&g_app.stats.profile_misses, relaxed);
    out->replay_runs_issued = os_atomic_load(&g_app.stats.replay_runs_issued, relaxed);
    out->replay_pages_issued = os_atomic_load(&g_app.stats.replay_pages_issued, relaxed);
    out->replay_yields_pressure = os_atomic_load(&g_app.stats.replay_yields_pressure, relaxed);
    out->replay_preempted = os_atomic_load(&g_app.stats.replay_preempted, relaxed);
    out->captures_started = os_atomic_load(&g_app.stats.captures_started, relaxed);
    out->captures_saved = os_atomic_load(&g_app.stats.captures_saved, relaxed);
    out->capture_events = os_atomic_load(&g_app.stats.capture_events, relaxed);
}
#endif
