// SPDX-License-Identifier: GPL-2.0-only
/*
 * The user list. The boot list ends at Boot Complete, and what the user does next (the first unlock, the first app
 * launches, Today View, Control Center, the keyboard) reads the card from a main thread. From Boot Complete until
 * SWITCH_PREFETCH_USER_WINDOW_S after the boot list's save, the recorder keeps what user-facing threads read or first
 * used (switch_vm_resident_records), and the next boot reads that list at Boot Complete into the resident set
 * (switch/resident.h): a replayed page otherwise leaves the speculative queue within seconds, long before a first
 * unlock. The list has the boot list's format, identity key and per-file checks, so it is refused after an OS change
 * and a changed file's runs are skipped.
 */
#include "prefetch_internal.h"
#include "prefetch_naming.h"
#include "prefetch_pace.h"

#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <os/log.h>
#include <string.h>
#include <switch/resident.h>
#include <sys/mount.h>
#include <sys/systm.h>

#define SWITCH_PREFETCH_USER_LOG_ENTRIES (1u << 16) /* 65536 x 32 B = 2 MiB, held for the window */

void switch_prefetch_user_begin(const struct switch_prefetch_header *key, struct switch_prefetch_user *user)
{
    memset(user, 0, sizeof(*user));
    const size_t log_bytes = (size_t)SWITCH_PREFETCH_USER_LOG_ENTRIES * sizeof(*user->log);
    user->log = (struct switch_record_entry *)kalloc_data(log_bytes, Z_WAITOK | Z_ZERO);
    if (user->log == NULL) {
        return;
    }
    switch_cluster_record_set_user_only(true);
    switch_cluster_record_start(user->log, SWITCH_PREFETCH_USER_LOG_ENTRIES);

    char path[192];
    switch_prefetch_user_list_path(path, sizeof(path));
    uint32_t run_count = 0;
    size_t runs_bytes = 0;
    const char *why = NULL;
    struct switch_prefetch_run *runs = switch_prefetch_load_list(path, key, &run_count, &runs_bytes, &why);
    if (runs == NULL) {
        os_log(OS_LOG_DEFAULT, "SwitchBootPrefetch: no user list to replay (%s); this boot records one", why);
        return;
    }
    user->list_loaded = true;
    user->files_bytes = (size_t)run_count * sizeof(*user->files);
    user->files = (struct switch_named_file *)kalloc_data(user->files_bytes, Z_WAITOK);
    const bool pressure = switch_vm_pressure_headroom_pages() == 0u;
    /* On only while this thread's reads are in flight: the replay returns once the last of them has committed. */
    switch_vm_resident_set_replay_marks(true);
    user->file_count = switch_prefetch_replay_runs(runs, run_count, user->files, true);
    switch_vm_resident_set_replay_marks(false);
    user->list_bytes = switch_prefetch_replay_list_bytes();
    kfree_data(runs, runs_bytes);
#if DEVELOPMENT || DEBUG
    uint64_t replayed_pages = 0;
    uint64_t used_pages = 0;
    uint64_t reclaimed_pages = 0;
    if (!pressure) {
        switch_vm_prefetch_counts(&replayed_pages, &used_pages, &reclaimed_pages);
    }
    const uint32_t stop = switch_vm_prefetch_replay_stop_reason();
    const char *end = "the whole list, less what was already in memory";
    if (pressure) {
        end = "none: memory pressure";
    } else if (stop == SWITCH_PREFETCH_STOP_PRESSURE) {
        end = "stopped by memory pressure";
    } else if (stop == SWITCH_PREFETCH_STOP_SHUTDOWN) {
        end = "stopped by shutdown";
    } else if (stop != SWITCH_PREFETCH_STOP_NONE) {
        end = "stopped";
    } else if (!switch_vm_resident_has_room()) {
        end = "the set has no more room";
    }
    os_log(OS_LOG_DEFAULT, "SwitchBootPrefetch: user list replayed: %llu of %llu MiB into the resident set (%s)",
           (replayed_pages << PAGE_SHIFT) >> 20, user->list_bytes >> 20, end);
#else
    (void)pressure;
#endif
}

void switch_prefetch_user_finish(const struct switch_prefetch_header *key, struct switch_prefetch_user *user)
{
    if (user->log == NULL) {
        return;
    }
    const size_t log_bytes = (size_t)SWITCH_PREFETCH_USER_LOG_ENTRIES * sizeof(*user->log);
    const bool whole_window = switch_vm_prefetch_wait_window(SWITCH_PREFETCH_USER_WINDOW_S);
    uint64_t replayed_pages = 0;
    uint64_t used_pages = 0;
    uint64_t reclaimed_pages = 0;
    if (user->list_loaded) {
        switch_vm_prefetch_counts(&replayed_pages, &used_pages, &reclaimed_pages);
    }
    switch_vm_prefetch_finish();
    const uint32_t appended = switch_cluster_record_stop();
    switch_cluster_record_set_user_only(false);

    if (whole_window) {
        const uint32_t entries =
            appended < SWITCH_PREFETCH_USER_LOG_ENTRIES ? appended : SWITCH_PREFETCH_USER_LOG_ENTRIES;
        const struct switch_prefetch_user_coverage coverage = {
            .list_loaded = user->list_loaded,
            .list_bytes = user->list_bytes,
            .replayed_bytes = replayed_pages << PAGE_SHIFT,
            .used_bytes = used_pages << PAGE_SHIFT,
            .logged_bytes = switch_prefetch_logged_bytes(user->log, entries),
        };
        if (switch_prefetch_user_should_save(&coverage)) {
            char path[192];
            switch_prefetch_user_list_path(path, sizeof(path));
            const struct switch_prefetch_save_target target = {path, "user", switch_prefetch_user_cap_pages(max_mem),
                                                               SWITCH_PREFETCH_USER_LOG_ENTRIES};
            mount_t mounts[SWITCH_PREFETCH_VOLUME_COUNT];
            const fsid_t *fsids = NULL;
            switch_prefetch_mounts(mounts, &fsids);
            switch_prefetch_save_next(&user->log, log_bytes, appended, user->files, user->file_count, key, mounts,
                                      fsids, SWITCH_PREFETCH_VOLUME_COUNT, &target);
        }
#if DEVELOPMENT || DEBUG
        else {
            os_log(OS_LOG_DEFAULT,
                   "SwitchBootPrefetch: user list kept (%llu MiB listed, %llu replayed, %llu used, %llu recorded)",
                   coverage.list_bytes >> 20, coverage.replayed_bytes >> 20, coverage.used_bytes >> 20,
                   coverage.logged_bytes >> 20);
        }
#endif
    }
    if (user->log != NULL) {
        kfree_data(user->log, log_bytes);
    }
    if (user->files != NULL) {
        kfree_data(user->files, user->files_bytes);
    }
}
