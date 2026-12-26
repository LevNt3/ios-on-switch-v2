// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_APP_PREFETCH_H
#define SWITCH_APP_PREFETCH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vnode;

#ifdef SWITCH_APP_PREFETCH_IMPL
#define SWITCH_APP_PREFETCH_WEAK
#else
#define SWITCH_APP_PREFETCH_WEAK __attribute__((weak))
#endif

#define SWITCH_APP_PREFETCH_BOOT_ARG "switch-no-app-prefetch"

/* Weak hooks invoked by XNU exec, cluster I/O, boot-complete, and shutdown paths. */
extern uint64_t switch_app_prefetch_exec_classify(const char *path, struct vnode *vp, uint64_t arch_offset,
                                                  uint64_t fsid, uint64_t file_id,
                                                  bool is_app_default) SWITCH_APP_PREFETCH_WEAK;
extern void switch_app_prefetch_on_exec(int pid, uint64_t app_key, bool is_app_default) SWITCH_APP_PREFETCH_WEAK;
extern void switch_app_prefetch_record_vnode(struct vnode *vp, uint32_t vid, uint8_t vol_idx, uint64_t offset,
                                             uint64_t length) SWITCH_APP_PREFETCH_WEAK;
extern bool switch_app_prefetch_is_replay_thread(void *thread) SWITCH_APP_PREFETCH_WEAK;
extern void switch_app_prefetch_boot_complete(void) SWITCH_APP_PREFETCH_WEAK;
extern void switch_app_prefetch_shutdown(void) SWITCH_APP_PREFETCH_WEAK;

/* XNU-side helper in bsd/vfs/vfs_cluster.c toggling the relaxed fast-path gate. */
extern void switch_cluster_set_app_capturing(bool on);

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
struct switch_app_prefetch_stats {
    uint64_t launches_seen;
    uint64_t lru_hits;
    uint64_t disk_hits;
    uint64_t profile_misses;
    uint64_t replay_runs_issued;
    uint64_t replay_pages_issued;
    uint64_t replay_yields_pressure;
    uint64_t replay_preempted;
    uint64_t captures_started;
    uint64_t captures_saved;
    uint64_t capture_events;
};

extern void switch_app_prefetch_stats_snapshot(struct switch_app_prefetch_stats *out) SWITCH_APP_PREFETCH_WEAK;
#endif

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_APP_PREFETCH_H */
