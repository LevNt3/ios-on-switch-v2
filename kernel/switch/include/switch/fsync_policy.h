// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_FSYNC_POLICY_H
#define SWITCH_FSYNC_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Matches THROTTLE_LEVEL_TIER2 (IOPOL_UTILITY) and THROTTLE_LEVEL_TIER3 (IOPOL_THROTTLE). */
#define SWITCH_FSYNC_TIER_UTILITY 2

/* Portable wait flags mirroring MNT_WAIT (1) / MNT_DWAIT (4). */
#define SWITCH_FSYNC_WAIT_FILE 1
#define SWITCH_FSYNC_WAIT_DATA 4

typedef struct switch_fsync_config {
    bool strict_fullfsync;
    bool background_only_barrier;
    bool disable_coalesce;
} switch_fsync_config_t;

static inline bool switch_fsync_should_downgrade(int io_tier, bool darwin_bg, const switch_fsync_config_t *cfg)
{
    if (cfg != NULL) {
        if (cfg->strict_fullfsync) {
            return false;
        }
        if (cfg->background_only_barrier) {
            return io_tier >= SWITCH_FSYNC_TIER_UTILITY || darwin_bg;
        }
    }
    return true;
}

static inline int switch_fsync_merge_wait(int current_wait, int incoming_wait)
{
    if (current_wait == SWITCH_FSYNC_WAIT_FILE || incoming_wait == SWITCH_FSYNC_WAIT_FILE) {
        return SWITCH_FSYNC_WAIT_FILE;
    }
    return incoming_wait != 0 ? incoming_wait : current_wait;
}

/*
 * Per-mount group-commit generation state machine.
 *
 * Durability invariant:
 *   A follower that arrives while generation G is in flight flushes its own
 *   vnode data/metadata (ubc_msync + MNT_NOWAIT) and then joins target_gen = G + 1,
 *   never G. The leader of G + 1 begins committing strictly after every member of
 *   G + 1 finished preparing. If a batch spans multiple vnodes, the leader commits
 *   the mount's transaction via F_BARRIERFSYNC so a clean leader vnode cannot skip
 *   committing a dirty follower's metadata. Any non-zero batch error causes followers
 *   to fall back to a direct VNOP_FSYNC on their own vnode.
 */
typedef struct switch_fsync_group {
    uint64_t mount_id;
    uint64_t running_gen;
    uint64_t completed_gen;
    uint64_t last_error_gen;
    uintptr_t leader_thread;
    uintptr_t next_vnode_tag;
    uint32_t active_refs;
    uint32_t next_waiters;
    int next_waitfor;
    bool in_flight;
    bool next_multi_vnode;
} switch_fsync_group_t;

typedef enum switch_fsync_role {
    SWITCH_FSYNC_ROLE_BYPASS = 0,
    SWITCH_FSYNC_ROLE_LEADER,
    SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN,
} switch_fsync_role_t;

typedef struct switch_fsync_batch {
    uint64_t gen;
    int waitfor;
    bool multi_vnode;
} switch_fsync_batch_t;

static inline switch_fsync_role_t switch_fsync_group_enter(switch_fsync_group_t *g, uintptr_t thread_id,
                                                           uintptr_t vnode_tag, int waitfor,
                                                           switch_fsync_batch_t *out_batch)
{
    if (g->in_flight && g->leader_thread == thread_id) {
        return SWITCH_FSYNC_ROLE_BYPASS;
    }
    g->active_refs++;
    if (!g->in_flight) {
        g->in_flight = true;
        g->running_gen = g->completed_gen + 1ULL;
        g->leader_thread = thread_id;
        out_batch->gen = g->running_gen;
        out_batch->waitfor = switch_fsync_merge_wait(g->next_waitfor, waitfor);
        out_batch->multi_vnode = g->next_multi_vnode || (g->next_vnode_tag != 0 && g->next_vnode_tag != vnode_tag);
        g->next_waitfor = 0;
        g->next_multi_vnode = false;
        g->next_vnode_tag = 0;
        return SWITCH_FSYNC_ROLE_LEADER;
    }
    return SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN;
}

static inline bool switch_fsync_group_join_after_prepare(switch_fsync_group_t *g, uintptr_t thread_id,
                                                         uintptr_t vnode_tag, int waitfor, uint64_t *out_target_gen,
                                                         switch_fsync_batch_t *out_batch)
{
    if (!g->in_flight) {
        g->in_flight = true;
        g->running_gen = g->completed_gen + 1ULL;
        g->leader_thread = thread_id;
        out_batch->gen = g->running_gen;
        out_batch->waitfor = switch_fsync_merge_wait(g->next_waitfor, waitfor);
        out_batch->multi_vnode = g->next_multi_vnode || (g->next_vnode_tag != 0 && g->next_vnode_tag != vnode_tag);
        g->next_waitfor = 0;
        g->next_multi_vnode = false;
        g->next_vnode_tag = 0;
        return true;
    }
    const uint64_t target = g->running_gen + 1ULL;
    g->next_waiters++;
    g->next_waitfor = switch_fsync_merge_wait(g->next_waitfor, waitfor);
    if (g->next_vnode_tag == 0) {
        g->next_vnode_tag = vnode_tag;
    } else if (g->next_vnode_tag != vnode_tag) {
        g->next_multi_vnode = true;
    }
    *out_target_gen = target;
    return false;
}

typedef enum switch_fsync_wait_poll {
    SWITCH_FSYNC_WAIT_SLEEP = 0,
    SWITCH_FSYNC_WAIT_BECOME_LEADER,
    SWITCH_FSYNC_WAIT_COMPLETED_OK,
    SWITCH_FSYNC_WAIT_FALLBACK_DIRECT,
} switch_fsync_wait_poll_t;

static inline switch_fsync_wait_poll_t switch_fsync_group_poll_waiter(switch_fsync_group_t *g, uint64_t target_gen,
                                                                      uintptr_t thread_id, uintptr_t vnode_tag,
                                                                      int waitfor, switch_fsync_batch_t *out_batch)
{
    if (g->completed_gen >= target_gen) {
        if (g->next_waiters > 0) {
            g->next_waiters--;
        }
        g->active_refs--;
        return (g->last_error_gen < target_gen) ? SWITCH_FSYNC_WAIT_COMPLETED_OK : SWITCH_FSYNC_WAIT_FALLBACK_DIRECT;
    }
    if (!g->in_flight && (g->completed_gen + 1ULL == target_gen)) {
        if (g->next_waiters > 0) {
            g->next_waiters--;
        }
        g->in_flight = true;
        g->running_gen = target_gen;
        g->leader_thread = thread_id;
        out_batch->gen = target_gen;
        out_batch->waitfor = switch_fsync_merge_wait(g->next_waitfor, waitfor);
        out_batch->multi_vnode = g->next_multi_vnode || (g->next_vnode_tag != 0 && g->next_vnode_tag != vnode_tag);
        g->next_waitfor = 0;
        g->next_multi_vnode = false;
        g->next_vnode_tag = 0;
        return SWITCH_FSYNC_WAIT_BECOME_LEADER;
    }
    return SWITCH_FSYNC_WAIT_SLEEP;
}

static inline bool switch_fsync_group_complete_leader(switch_fsync_group_t *g, uint64_t gen, int error)
{
    g->completed_gen = gen;
    if (error != 0) {
        g->last_error_gen = gen;
    }
    g->in_flight = false;
    g->leader_thread = 0;
    g->active_refs--;
    return g->next_waiters > 0;
}

static inline void switch_fsync_group_abort_prepare(switch_fsync_group_t *g)
{
    g->active_refs--;
}

#ifdef KERNEL

struct vnode;
struct vfs_context;

int switch_fsync_effective_fcntl_cmd(int cmd);
int switch_vfs_fsync_coalesced(struct vnode *vp, int waitfor, struct vfs_context *ctx);

#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_FSYNC_POLICY_H */
