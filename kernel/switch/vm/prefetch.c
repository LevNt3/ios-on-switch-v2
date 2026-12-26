// SPDX-License-Identifier: GPL-2.0-only
#define SWITCH_PREFETCH_IMPL 1
#include "prefetch_internal.h"
#include "prefetch_naming.h"
#include "prefetch_pace.h"

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <os/log.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/systm.h>
#include <switch/resident.h>
#include <sys/vnode.h>
#include <vm/vnode_pager.h>
#if XNU_12377_121_6
#include <vm/vm_ubc.h>
#endif

extern kern_return_t thread_terminate(thread_t);

static struct {
    struct switch_prefetch_ready ready;
    fsid_t fsids[SWITCH_PREFETCH_VOLUME_COUNT];
    uint32_t started;
    uint32_t thread_active;
    uint32_t thread_done;
    int done_event;
    uint64_t replay_list_bytes;
    uint64_t replay_skipped_bytes;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    thread_call_t diag_call;
    uint32_t diag_stop;
    uint64_t prev_demand_bytes[SWITCH_PREFETCH_VOLUME_COUNT];
    uint64_t prev_replay_reqs;
    uint64_t prev_replay_gt64k;
    uint64_t prev_demand_reqs;
    uint64_t prev_demand_gt64k;
    uint64_t prev_demand_abs;
    uint64_t prev_replay_abs;
#endif
} g_prefetch;

void switch_prefetch_list_path(char *out, size_t size)
{
    (void)snprintf(out, size, "%s.boot-prefetch", SWITCH_SYSTEM_CRYPTEX_IMAGE);
}

void switch_prefetch_user_list_path(char *out, size_t size)
{
    (void)snprintf(out, size, "%s.user-prefetch", SWITCH_SYSTEM_CRYPTEX_IMAGE);
}

uint64_t switch_prefetch_replay_list_bytes(void)
{
    return g_prefetch.replay_list_bytes;
}

static inline mount_t switch_prefetch_mount_at(unsigned index);

void switch_prefetch_mounts(mount_t *mounts, const fsid_t **fsids)
{
    for (unsigned v = 0; v < SWITCH_PREFETCH_VOLUME_COUNT; ++v) {
        mounts[v] = switch_prefetch_mount_at(v);
    }
    *fsids = g_prefetch.fsids;
}

static inline mount_t switch_prefetch_mount_at(unsigned index)
{
    if (index >= SWITCH_PREFETCH_VOLUME_COUNT) {
        return NULL;
    }
    return (mount_t)__atomic_load_n(&g_prefetch.ready.mounts[index], __ATOMIC_ACQUIRE);
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
static uint64_t switch_abs_to_ms(uint64_t abs_ticks)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(abs_ticks, &ns);
    return ns / NSEC_PER_MSEC;
}

static uint64_t switch_delta(uint64_t cur, uint64_t prev)
{
    return cur >= prev ? cur - prev : 0u;
}

#if CONFIG_IOSCHED
/* XNU's busy-page raises: queued (vm_object.c) and the device's answer to each (vnode_pager.c) */
extern uint64_t switch_reprio_requested, switch_reprio_delivered, switch_reprio_failed;
#endif

static void switch_prefetch_diag_tick(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
    if (__atomic_load_n(&g_prefetch.diag_stop, __ATOMIC_SEQ_CST) != 0u) {
        return;
    }
    struct switch_prefetch_pace_snapshot pace = {0};
    struct switch_cluster_io_snapshot io = {0};
    switch_vm_prefetch_pace_snapshot(&pace);
    switch_cluster_prefetch_snapshot(&io);

    const uint64_t cx_bytes =
        switch_delta(io.demand_bytes[SWITCH_PREFETCH_VOL_SYSTEM],
                     g_prefetch.prev_demand_bytes[SWITCH_PREFETCH_VOL_SYSTEM]) +
        switch_delta(io.demand_bytes[SWITCH_PREFETCH_VOL_APP], g_prefetch.prev_demand_bytes[SWITCH_PREFETCH_VOL_APP]);
    const uint64_t root_bytes =
        switch_delta(io.demand_bytes[SWITCH_PREFETCH_VOL_ROOT], g_prefetch.prev_demand_bytes[SWITCH_PREFETCH_VOL_ROOT]);
    const uint64_t data_bytes =
        switch_delta(io.demand_bytes[SWITCH_PREFETCH_VOL_DATA], g_prefetch.prev_demand_bytes[SWITCH_PREFETCH_VOL_DATA]);
    const uint64_t replay_reqs = switch_delta(io.replay_reqs, g_prefetch.prev_replay_reqs);
    const uint64_t replay_gt64k = switch_delta(io.replay_gt64k, g_prefetch.prev_replay_gt64k);
    const uint64_t demand_reqs = switch_delta(io.demand_reqs, g_prefetch.prev_demand_reqs);
    const uint64_t demand_gt64k = switch_delta(io.demand_gt64k, g_prefetch.prev_demand_gt64k);
    const uint64_t demand_abs = io.demand_abs + pace.demand_upl_abs;
    const uint64_t replay_ms = switch_abs_to_ms(switch_delta(pace.replay_abs, g_prefetch.prev_replay_abs));
    const uint64_t demand_ms = switch_abs_to_ms(switch_delta(demand_abs, g_prefetch.prev_demand_abs));

    for (unsigned v = 0; v < SWITCH_PREFETCH_VOLUME_COUNT; ++v) {
        g_prefetch.prev_demand_bytes[v] = io.demand_bytes[v];
    }
    g_prefetch.prev_replay_reqs = io.replay_reqs;
    g_prefetch.prev_replay_gt64k = io.replay_gt64k;
    g_prefetch.prev_demand_reqs = io.demand_reqs;
    g_prefetch.prev_demand_gt64k = io.demand_gt64k;
    g_prefetch.prev_demand_abs = demand_abs;
    g_prefetch.prev_replay_abs = pace.replay_abs;

    const uint64_t shift = PAGE_SHIFT;
    const uint64_t r_mib = (pace.replayed_pages << shift) >> 20;
    const uint64_t u_mib = (pace.used_pages << shift) >> 20;
    const uint64_t x_mib = (pace.reclaimed_pages << shift) >> 20;
    const uint64_t l_mib = (pace.lead_pages << shift) >> 20;
    const uint64_t b_mib = (pace.lead_bound << shift) >> 20;
    const uint64_t d_cx = cx_bytes >> 20;
    const uint64_t d_root = root_bytes >> 20;
    const uint64_t d_data = data_bytes >> 20;

    os_log(
        OS_LOG_DEFAULT,
        "SwitchBootPrefetch: %llu MiB paged in ahead (%llu used, %llu reclaimed unused, lead %llu of bound %llu), "
        "%llu MiB of demand reads by volume (%llu/%llu/%llu), card ms %llu/%llu, requests > 64 KiB replay %llu/%llu, "
        "demand %llu/%llu",
        r_mib, u_mib, x_mib, l_mib, b_mib, d_cx + d_root + d_data, d_cx, d_root, d_data, replay_ms, demand_ms,
        replay_gt64k, replay_reqs, demand_gt64k, demand_reqs);
    os_log(
        OS_LOG_DEFAULT,
        "SwitchBootPrefetch: recorded %llu reads, %llu MiB through cluster_io, %llu MiB through decmpfs, %llu MiB of "
        "first uses; the replay's decmpfs page-ins %llu MiB, %llu MiB of them tagged",
        io.record_entries, io.record_bytes[SWITCH_RECORD_CLUSTER] >> 20, io.record_bytes[SWITCH_RECORD_DECMPFS] >> 20,
        io.record_bytes[SWITCH_RECORD_FIRST_USE] >> 20, pace.replay_decmp_bytes >> 20,
        pace.replay_decmp_tagged_bytes >> 20);
#if CONFIG_IOSCHED
    os_log(OS_LOG_DEFAULT, "SwitchBootPrefetch: busy-page raises requested %llu delivered %llu refused %llu",
           (unsigned long long)__atomic_load_n(&switch_reprio_requested, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&switch_reprio_delivered, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&switch_reprio_failed, __ATOMIC_RELAXED));
#endif

    if (__atomic_load_n(&g_prefetch.diag_stop, __ATOMIC_SEQ_CST) == 0u) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(10u, NSEC_PER_SEC, &deadline);
        thread_call_enter_delayed(g_prefetch.diag_call, deadline);
    }
}
#endif

uint32_t switch_prefetch_replay_runs(const struct switch_prefetch_run *runs, uint32_t run_count,
                                     struct switch_named_file *files, bool user)
{
    uint64_t list_bytes = 0;
    for (uint32_t i = 0; i < run_count; ++i) {
        list_bytes += (uint64_t)runs[i].pages * SWITCH_PREFETCH_LIST_PAGE;
    }
    g_prefetch.replay_list_bytes = list_bytes;
    g_prefetch.replay_skipped_bytes = 0;
    const uint64_t list_vm_pages = (list_bytes + PAGE_SIZE - 1u) >> PAGE_SHIFT;
    const uint64_t bound = user ? (switch_vm_prefetch_begin_user(current_thread()) ? list_vm_pages : 0u)
                                : switch_vm_prefetch_begin(list_vm_pages, current_thread());
    if (bound == 0u) {
        switch_vm_prefetch_end_replay();
        switch_vm_prefetch_forget_replay_thread();
        return 0u;
    }
    switch_cluster_record_set_skip_thread(current_thread());

    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    uint64_t vp_file_id = 0;
    uint8_t vp_volume = 0xffu;
    struct switch_prefetch_file_meta vp_meta = {0};
    bool vp_valid = false;
    uint32_t file_count = 0;
    uint64_t skipped_bytes = 0;
    uint64_t second_abs = 0;
    nanoseconds_to_absolutetime(NSEC_PER_SEC, &second_abs);
    const uint64_t start_abs = mach_absolute_time();

    for (uint32_t i = 0; i < run_count; ++i) {
        const uint64_t due_abs =
            user ? start_abs
                 : start_abs + switch_pace_run_due_s(runs[i].when, SWITCH_PREFETCH_LOOKAHEAD_S) * second_abs;
        if (mach_absolute_time() < due_abs) {
            if (vp != NULLVP) {
                vnode_put(vp);
                vp = NULLVP;
            }
            vp_volume = 0xffu;
            vp_valid = false;
            if (!switch_vm_prefetch_wait_until(due_abs)) {
                break;
            }
        }
        /* The user list's pages are only worth reading while the resident set would keep them. */
        if (user && !switch_vm_resident_has_room()) {
            break;
        }
        if (!switch_vm_prefetch_can_issue_now()) {
            /* Release any vnode iocount before blocking so unmount never waits on the replay thread. */
            if (vp != NULLVP) {
                vnode_put(vp);
                vp = NULLVP;
            }
            vp_volume = 0xffu;
            vp_valid = false;
            if (!switch_vm_prefetch_wait_can_issue()) {
                break;
            }
        }
        const struct switch_prefetch_run *run = &runs[i];
        const uint64_t run_bytes = (uint64_t)run->pages * SWITCH_PREFETCH_LIST_PAGE;
        mount_t mp = switch_prefetch_mount_at(run->volume);
        if (mp == NULL) {
            skipped_bytes += run_bytes;
            continue;
        }
        if (run->file_id != vp_file_id || run->volume != vp_volume) {
            if (vp != NULLVP) {
                vnode_put(vp);
                vp = NULLVP;
            }
            vp_file_id = run->file_id;
            vp_volume = run->volume;
            vp_valid =
                switch_prefetch_vget_regular(mp, g_prefetch.fsids[run->volume], run->file_id, ctx, &vp, &vp_meta);
            if (vp_valid && files != NULL && file_count < run_count) {
                const struct switch_named_file file = {vp,
                                                       vnode_vid(vp),
                                                       run->volume,
                                                       run->file_id,
                                                       vp_meta.file_size,
                                                       vp_meta.mtime_sec,
                                                       vp_meta.mtime_nsec};
                files[file_count++] = file;
            }
        } else if (vp_valid && (run->volume == SWITCH_PREFETCH_VOL_DATA || vnode_isrecycled(vp))) {
            /* Re-validate writable Data vnodes across consecutive runs so truncation or unlink skips cleanly. */
            if (!switch_prefetch_vnode_meta(vp, mp, run->file_id, ctx, NULL, &vp_meta)) {
                vnode_put(vp);
                vp = NULLVP;
                vp_valid = false;
            }
        }
        if (!vp_valid ||
            !switch_prefetch_run_matches_file(run, vp_meta.file_size, vp_meta.mtime_sec, vp_meta.mtime_nsec)) {
            skipped_bytes += run_bytes;
            continue;
        }
        struct switch_prefetch_pagein in;
        if (!switch_prefetch_run_pagein(run, SWITCH_PREFETCH_LIST_PAGE, PAGE_SIZE, vp_meta.file_size, &in)) {
            skipped_bytes += run_bytes;
            continue;
        }
        int err = 0;
        (void)vnode_pagein(vp, NULL, 0, in.offset, (upl_size_t)in.length, 0, &err);
    }
    if (vp != NULLVP) {
        vnode_put(vp);
    }
    g_prefetch.replay_skipped_bytes = skipped_bytes;
    switch_cluster_record_set_skip_thread(NULL);
    switch_vm_prefetch_end_replay();
    switch_vm_prefetch_wait_inflight_drain();
    switch_vm_prefetch_forget_replay_thread();
    return file_count;
}

static void switch_prefetch_thread(void *parameter, wait_result_t w __unused)
{
    struct switch_record_entry *log = (struct switch_record_entry *)parameter;
    const size_t log_bytes = (size_t)SWITCH_PREFETCH_LOG_ENTRIES * sizeof(*log);
    /* Passive: the replay's reads go to the card in tier 0 but must not open XNU's throttle windows. Its 1.6 GB of
     * speculative reads held every lower-tier thread in throttle_lowpri_io for the whole replay (17-117 threads in each
     * boot stackshot), and processes that waited on those daemons waited with them. */
    throttle_set_thread_io_policy(IOPOL_PASSIVE);
    struct switch_prefetch_header key;
    struct switch_prefetch_run *runs = NULL;
    struct switch_named_file *files = NULL;
    size_t files_bytes = 0;
    uint32_t run_count = 0;
    size_t runs_bytes = 0;
    uint32_t file_count = 0;
    bool have_key = false;
    bool list_loaded = false;

    if (switch_vm_prefetch_boot_stop_reason() == SWITCH_PREFETCH_STOP_NONE) {
        have_key = switch_prefetch_expected_key(&key);
        if (!have_key) {
            os_log(OS_LOG_DEFAULT, "SwitchBootPrefetch: off this boot (volume identity unavailable)");
        } else if (switch_vm_prefetch_boot_stop_reason() == SWITCH_PREFETCH_STOP_NONE) {
            const char *why = NULL;
            char path[192];
            switch_prefetch_list_path(path, sizeof(path));
            runs = switch_prefetch_load_list(path, &key, &run_count, &runs_bytes, &why);
            if (runs == NULL) {
                os_log(OS_LOG_DEFAULT, "SwitchBootPrefetch: no list to replay (%s); this boot records one", why);
            } else if (run_count != 0u) {
                list_loaded = true;
                files_bytes = (size_t)run_count * sizeof(*files);
                files = (struct switch_named_file *)kalloc_data(files_bytes, Z_WAITOK);
            }
        }
    }

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    if (have_key && switch_vm_prefetch_boot_stop_reason() == SWITCH_PREFETCH_STOP_NONE) {
        g_prefetch.diag_call = thread_call_allocate_with_options(switch_prefetch_diag_tick, NULL,
                                                                 THREAD_CALL_PRIORITY_LOW, THREAD_CALL_OPTIONS_ONCE);
        if (g_prefetch.diag_call != NULL) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(10u, NSEC_PER_SEC, &deadline);
            thread_call_enter_delayed(g_prefetch.diag_call, deadline);
        }
    }
#endif

    if (runs != NULL && switch_vm_prefetch_replay_stop_reason() == SWITCH_PREFETCH_STOP_NONE) {
        file_count = switch_prefetch_replay_runs(runs, run_count, files, false);
    }
    if (runs != NULL) {
        kfree_data(runs, runs_bytes);
        runs = NULL;
    }

    const uint32_t stop_reason = switch_vm_prefetch_wait_stop();

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    if (g_prefetch.diag_call != NULL) {
        thread_call_t call = g_prefetch.diag_call;
        __atomic_store_n(&g_prefetch.diag_stop, 1u, __ATOMIC_SEQ_CST);
        do {
            thread_call_cancel_wait(call);
        } while (!thread_call_free(call));
        g_prefetch.diag_call = NULL;
    }
#endif

    switch_vm_prefetch_finish();

    const uint32_t appended = switch_cluster_record_stop();
    const bool boot_complete = stop_reason == SWITCH_PREFETCH_STOP_BOOT_COMPLETE && have_key;
    struct switch_prefetch_coverage coverage = {0};
    bool save_boot = false;
    if (boot_complete && log != NULL) {
        uint64_t replayed_pages = 0;
        uint64_t used_pages = 0;
        uint64_t reclaimed_pages = 0;
        switch_vm_prefetch_counts(&replayed_pages, &used_pages, &reclaimed_pages);
        const uint32_t entries = appended < SWITCH_PREFETCH_LOG_ENTRIES ? appended : SWITCH_PREFETCH_LOG_ENTRIES;
        coverage.list_loaded = list_loaded;
        coverage.replay_stopped_by_pressure = switch_vm_prefetch_replay_stop_reason() == SWITCH_PREFETCH_STOP_PRESSURE;
        coverage.list_bytes = g_prefetch.replay_list_bytes;
        coverage.skipped_bytes = g_prefetch.replay_skipped_bytes;
        coverage.replayed_bytes = replayed_pages << PAGE_SHIFT;
        coverage.used_bytes = used_pages << PAGE_SHIFT;
        coverage.reclaimed_bytes = reclaimed_pages << PAGE_SHIFT;
        coverage.logged_bytes = switch_prefetch_logged_bytes(log, entries);
        coverage.appended = appended;
        coverage.log_capacity = SWITCH_PREFETCH_LOG_ENTRIES;
        save_boot = switch_prefetch_should_save(&coverage);
    }

    /* The window's record starts before the boot list's save, which waits up to a minute for the system to go quiet:
     * the first unlock falls in that minute. The coverage above is read first, as the user replay restarts the pace. */
    struct switch_prefetch_user user = {0};
    if (boot_complete) {
        switch_prefetch_user_begin(&key, &user);
    }

    if (save_boot) {
        char path[192];
        switch_prefetch_list_path(path, sizeof(path));
        const struct switch_prefetch_save_target target = {path, "boot", SWITCH_PREFETCH_CAP_PAGES,
                                                           SWITCH_PREFETCH_LOG_ENTRIES};
        mount_t mounts[SWITCH_PREFETCH_VOLUME_COUNT];
        const fsid_t *fsids = NULL;
        switch_prefetch_mounts(mounts, &fsids);
        switch_prefetch_save_next(&log, log_bytes, appended, files, file_count, &key, mounts, fsids,
                                  SWITCH_PREFETCH_VOLUME_COUNT, &target);
    }
#if DEVELOPMENT || DEBUG
    else if (boot_complete && log != NULL) {
        const uint64_t miss_bytes =
            coverage.logged_bytes > coverage.used_bytes ? coverage.logged_bytes - coverage.used_bytes : 0u;
        os_log(OS_LOG_DEFAULT,
               "SwitchBootPrefetch: list kept (warm: %llu MiB replayed, %llu used, %llu miss, %llu skipped)",
               coverage.replayed_bytes >> 20, coverage.used_bytes >> 20, miss_bytes >> 20,
               coverage.skipped_bytes >> 20);
    }
#endif

    if (log != NULL) {
        kfree_data(log, log_bytes);
    }
    if (files != NULL) {
        kfree_data(files, files_bytes);
    }
    switch_prefetch_user_finish(&key, &user);

    __atomic_store_n(&g_prefetch.thread_done, 1u, __ATOMIC_SEQ_CST);
    thread_wakeup((event_t)&g_prefetch.done_event);
    thread_terminate(current_thread());
}

static void switch_prefetch_start(void)
{
    if (__atomic_exchange_n(&g_prefetch.started, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }
    /* Publish thread_active before reading boot_stop (seq_cst Dekker pair with switch_prefetch_shutdown). */
    __atomic_store_n(&g_prefetch.thread_active, 1u, __ATOMIC_SEQ_CST);
    if (switch_vm_prefetch_boot_stop_reason() != SWITCH_PREFETCH_STOP_NONE) {
        __atomic_store_n(&g_prefetch.thread_done, 1u, __ATOMIC_SEQ_CST);
        thread_wakeup((event_t)&g_prefetch.done_event);
        return;
    }
    const size_t log_bytes = (size_t)SWITCH_PREFETCH_LOG_ENTRIES * sizeof(struct switch_record_entry);
    struct switch_record_entry *log = (struct switch_record_entry *)kalloc_data(log_bytes, Z_WAITOK | Z_ZERO);
    if (log == NULL) {
        os_log(OS_LOG_DEFAULT, "SwitchBootPrefetch: off this boot (no memory for recording log)");
        __atomic_store_n(&g_prefetch.thread_done, 1u, __ATOMIC_SEQ_CST);
        thread_wakeup((event_t)&g_prefetch.done_event);
        return;
    }
    if (switch_vm_prefetch_boot_stop_reason() != SWITCH_PREFETCH_STOP_NONE) {
        kfree_data(log, log_bytes);
        __atomic_store_n(&g_prefetch.thread_done, 1u, __ATOMIC_SEQ_CST);
        thread_wakeup((event_t)&g_prefetch.done_event);
        return;
    }
    switch_cluster_record_start(log, SWITCH_PREFETCH_LOG_ENTRIES);
    if (!switch_vm_prefetch_start_thread(switch_prefetch_thread, log)) {
        (void)switch_cluster_record_stop();
        kfree_data(log, log_bytes);
        __atomic_store_n(&g_prefetch.thread_done, 1u, __ATOMIC_SEQ_CST);
        thread_wakeup((event_t)&g_prefetch.done_event);
    }
}

void switch_cryptex_mounted(unsigned index, mount_t mount)
{
    if (index >= SWITCH_PREFETCH_CRYPTEX_COUNT || mount == NULL || switch_prefetch_mount_at(index) != NULL ||
        switch_prefetch_ready_has_mount(&g_prefetch.ready, mount)) {
        return;
    }
    g_prefetch.fsids[index] = vfs_statfs(mount)->f_fsid;
    switch_cluster_register_cryptex_mount(index, mount);
    if (switch_prefetch_ready_add(&g_prefetch.ready, index, mount)) {
        switch_prefetch_start();
    }
}

void switch_prefetch_volumes_mounted(mount_t root_mount, mount_t data_mount)
{
    if (root_mount == NULL || data_mount == NULL || root_mount == data_mount) {
        return;
    }
    if ((vfs_flags(root_mount) & MNT_RDONLY) == 0 || (vfs_flags(data_mount) & MNT_RDONLY) != 0) {
        return;
    }
    if (strcmp(vfs_statfs(root_mount)->f_fstypename, "apfs") != 0 ||
        strcmp(vfs_statfs(data_mount)->f_fstypename, "apfs") != 0) {
        return;
    }
    if (switch_prefetch_mount_at(SWITCH_PREFETCH_VOL_ROOT) != NULL ||
        switch_prefetch_mount_at(SWITCH_PREFETCH_VOL_DATA) != NULL ||
        switch_prefetch_ready_has_mount(&g_prefetch.ready, root_mount) ||
        switch_prefetch_ready_has_mount(&g_prefetch.ready, data_mount)) {
        return;
    }
    g_prefetch.fsids[SWITCH_PREFETCH_VOL_ROOT] = vfs_statfs(root_mount)->f_fsid;
    g_prefetch.fsids[SWITCH_PREFETCH_VOL_DATA] = vfs_statfs(data_mount)->f_fsid;
    switch_cluster_register_mount(SWITCH_PREFETCH_VOL_ROOT, root_mount);
    switch_cluster_register_mount(SWITCH_PREFETCH_VOL_DATA, data_mount);
    const bool root_ready = switch_prefetch_ready_add(&g_prefetch.ready, SWITCH_PREFETCH_VOL_ROOT, root_mount);
    const bool data_ready = switch_prefetch_ready_add(&g_prefetch.ready, SWITCH_PREFETCH_VOL_DATA, data_mount);
    if (root_ready || data_ready) {
        switch_prefetch_start();
    }
}

void switch_boot_io_report(void)
{}

extern void switch_app_prefetch_boot_complete(void) __attribute__((weak));

void switch_boot_io_complete(void)
{
    (void)switch_vm_prefetch_stop(SWITCH_PREFETCH_STOP_BOOT_COMPLETE);
    if (switch_app_prefetch_boot_complete != NULL) {
        switch_app_prefetch_boot_complete();
    }
}

/* The replay thread's exit after a stop waits for its in-flight reads (at most 1.5 MiB at the card) and, after Boot
 * Complete, for the list save, which stops at its next file once shutdown has begun. One still running this long into
 * shutdown means a read or a save step that never completed; shutdown would hang on it with nothing logged, and
 * release kernels have no other shutdown watchdog. */
#define SWITCH_PREFETCH_SHUTDOWN_S 20u

void switch_prefetch_shutdown(void)
{
    (void)switch_vm_prefetch_stop(SWITCH_PREFETCH_STOP_SHUTDOWN);
    if (__atomic_load_n(&g_prefetch.thread_active, __ATOMIC_SEQ_CST) == 0u) {
        return;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(SWITCH_PREFETCH_SHUTDOWN_S, NSEC_PER_SEC, &deadline);
    while (__atomic_load_n(&g_prefetch.thread_done, __ATOMIC_SEQ_CST) == 0u) {
        assert_wait_deadline((event_t)&g_prefetch.done_event, THREAD_UNINT, deadline);
        if (__atomic_load_n(&g_prefetch.thread_done, __ATOMIC_SEQ_CST) != 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT &&
            __atomic_load_n(&g_prefetch.thread_done, __ATOMIC_SEQ_CST) == 0u) {
            panic("SwitchBootPrefetch: the replay thread is still running %u s into shutdown: a replay read or a list "
                  "save step never completed",
                  SWITCH_PREFETCH_SHUTDOWN_S);
        }
    }
}
