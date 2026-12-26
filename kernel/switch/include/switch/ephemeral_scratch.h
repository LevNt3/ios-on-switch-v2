// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_EPHEMERAL_SCRATCH_H
#define SWITCH_EPHEMERAL_SCRATCH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef SWITCH_EPHEMERAL_SCRATCH_IMPL
#define SWITCH_EPHEMERAL_WEAK
#else
#define SWITCH_EPHEMERAL_WEAK __attribute__((weak))
#endif

#define SWITCH_EPHEMERAL_FSNAME           "switchtmpfs"
#define SWITCH_EPHEMERAL_MOUNT_PATH       "/private/var/tmp"
#define SWITCH_EPHEMERAL_BOOT_ARG_ENABLE  "switch-ephemeral-tmp"
#define SWITCH_EPHEMERAL_BOOT_ARG_DISABLE "switch-no-ephemeral-tmp"
#define SWITCH_EPHEMERAL_BOOT_ARG_MB      "switch-ephemeral-tmp-mb"
#define SWITCH_EPHEMERAL_DEFAULT_MB       32u
#define SWITCH_EPHEMERAL_MIN_MB           4u
#define SWITCH_EPHEMERAL_MAX_MB           64u
#define SWITCH_EPHEMERAL_ROOT_MODE        01777u

/* Called from load_init_program() after Data is mounted and before launchd exec. */
extern void switch_ephemeral_scratch_mount(void) SWITCH_EPHEMERAL_WEAK;

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
struct switch_ephemeral_scratch_stats {
    uint64_t used_bytes;
    uint64_t max_bytes;
    uint64_t peak_bytes;
    uint64_t node_count;
    uint64_t max_nodes;
    uint64_t read_bytes;
    uint64_t write_bytes;
    uint64_t enospc_hits;
};

extern void switch_ephemeral_scratch_stats_snapshot(struct switch_ephemeral_scratch_stats *out) SWITCH_EPHEMERAL_WEAK;
#endif

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_EPHEMERAL_SCRATCH_H */
