// SPDX-License-Identifier: GPL-2.0-only
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount_internal.h>
#include <sys/proc_internal.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>

#include <kern/locks.h>
#include <kern/policy_internal.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include <switch/fsync_policy.h>

_Static_assert(SWITCH_FSYNC_TIER_UTILITY == THROTTLE_LEVEL_TIER2, "utility tier mismatch");
_Static_assert(SWITCH_FSYNC_WAIT_FILE == MNT_WAIT, "MNT_WAIT mismatch");
_Static_assert(SWITCH_FSYNC_WAIT_DATA == MNT_DWAIT, "MNT_DWAIT mismatch");

#define SWITCH_FSYNC_BUCKETS 64u
#define SWITCH_FSYNC_PROBE   4u

typedef struct switch_fsync_slot {
    lck_mtx_t mtx;
    switch_fsync_group_t group;
} switch_fsync_slot_t;

static LCK_GRP_DECLARE(switch_fsync_lck_grp, "switch_fsync_gc") static LCK_MTX_DECLARE(switch_fsync_init_mtx,
                                                                                       &switch_fsync_lck_grp);
static switch_fsync_slot_t switch_fsync_slots[SWITCH_FSYNC_BUCKETS];
static int32_t switch_fsync_ready;
static switch_fsync_config_t switch_fsync_cfg;

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
uint64_t switch_fsync_full_downgraded;
uint64_t switch_fsync_gc_leaders;
uint64_t switch_fsync_gc_coalesced;
uint64_t switch_fsync_gc_fallbacks;
#define SWITCH_FSYNC_STAT_INC(v) os_atomic_inc(&(v), relaxed)
#else
#define SWITCH_FSYNC_STAT_INC(v) ((void)0)
#endif

static bool switch_fsync_ensure_init(void)
{
    if (__probable(os_atomic_load(&switch_fsync_ready, acquire) != 0)) {
        return true;
    }
    if (PE_state.bootArgs == NULL) {
        return false;
    }
    lck_mtx_lock(&switch_fsync_init_mtx);
    if (os_atomic_load(&switch_fsync_ready, relaxed) == 0) {
        uint32_t val = 0;
        switch_fsync_config_t cfg = {};
        if (PE_parse_boot_argn("switch-strict-fullfsync", &val, (int)sizeof(val)) && val != 0) {
            cfg.strict_fullfsync = true;
        }
        val = 1;
        if (PE_parse_boot_argn("switch-fsync-barrier", &val, (int)sizeof(val)) && val == 0) {
            cfg.background_only_barrier = true;
        }
        val = 0;
        if (PE_parse_boot_argn("switch-no-fsync-coalesce", &val, (int)sizeof(val)) && val != 0) {
            cfg.disable_coalesce = true;
        }
        switch_fsync_cfg = cfg;
        for (uint32_t i = 0; i < SWITCH_FSYNC_BUCKETS; ++i) {
            lck_mtx_init(&switch_fsync_slots[i].mtx, &switch_fsync_lck_grp, LCK_ATTR_NULL);
        }
        os_atomic_store(&switch_fsync_ready, 1, release);
    }
    lck_mtx_unlock(&switch_fsync_init_mtx);
    return true;
}

int switch_fsync_effective_fcntl_cmd(int cmd)
{
    if (cmd != F_FULLFSYNC || !switch_fsync_ensure_init()) {
        return cmd;
    }
    const int io_tier = proc_get_effective_thread_policy(current_thread(), TASK_POLICY_IO);
    const bool darwin_bg = proc_get_effective_thread_policy(current_thread(), TASK_POLICY_DARWIN_BG) != 0 ||
                           proc_get_effective_task_policy(current_task(), TASK_POLICY_DARWIN_BG) != 0;

    if (switch_fsync_should_downgrade(io_tier, darwin_bg, &switch_fsync_cfg)) {
        SWITCH_FSYNC_STAT_INC(switch_fsync_full_downgraded);
        return F_BARRIERFSYNC;
    }
    return F_FULLFSYNC;
}

static bool switch_fsync_vnode_eligible(vnode_t vp, int waitfor)
{
    if (vp == NULLVP || (waitfor != MNT_WAIT && waitfor != MNT_DWAIT)) {
        return false;
    }
    if (vp->v_type != VREG && vp->v_type != VDIR) {
        return false;
    }
    if ((vp->v_flag & (VSYSTEM | VISNAMEDSTREAM)) != 0 || vnode_isswap(vp)) {
        return false;
    }
    mount_t mp = vp->v_mount;
    if (mp == NULL || (mp->mnt_flag & MNT_RDONLY) != 0) {
        return false;
    }
    if ((mp->mnt_supl_kern_flag & MNTK_SUPL_USE_FULLSYNC) != 0) {
        return false;
    }
    return strncmp(mp->mnt_vfsstat.f_fstypename, "apfs", 5) == 0;
}

static switch_fsync_slot_t *switch_fsync_lock_slot(uint64_t mount_id)
{
    const uint32_t base = (uint32_t)((mount_id * 11400714819323198485ULL) >> 58);
    for (uint32_t probe = 0; probe < SWITCH_FSYNC_PROBE; ++probe) {
        switch_fsync_slot_t *slot = &switch_fsync_slots[(base + probe) & (SWITCH_FSYNC_BUCKETS - 1u)];
        lck_mtx_lock(&slot->mtx);
        if (slot->group.mount_id == mount_id) {
            return slot;
        }
        if (slot->group.active_refs == 0 && !slot->group.in_flight) {
            slot->group.mount_id = mount_id;
            slot->group.running_gen = 0;
            slot->group.completed_gen = 0;
            slot->group.last_error_gen = 0;
            slot->group.next_waiters = 0;
            slot->group.next_waitfor = 0;
            slot->group.next_multi_vnode = false;
            slot->group.next_vnode_tag = 0;
            slot->group.leader_thread = 0;
            return slot;
        }
        lck_mtx_unlock(&slot->mtx);
    }
    return NULL;
}

static int switch_fsync_run_leader_commit(vnode_t vp, const switch_fsync_batch_t *batch, vfs_context_t ctx)
{
    if (!batch->multi_vnode) {
        return VNOP_FSYNC(vp, batch->waitfor, ctx);
    }
    /*
	 * Followers already flushed dirty UBC pages and issued MNT_NOWAIT metadata syncs.
	 * F_BARRIERFSYNC commits the APFS volume transaction unconditionally even if this
	 * leader vnode has no dirty changes of its own.
	 */
    const int err = VNOP_IOCTL(vp, F_BARRIERFSYNC, (caddr_t)NULL, 0, ctx);
    if (err == ENOTTY || err == ENOTSUP || err == EINVAL) {
        os_atomic_or(&vp->v_mount->mnt_supl_kern_flag, MNTK_SUPL_USE_FULLSYNC, relaxed);
        return EAGAIN;
    }
    return err;
}

int switch_vfs_fsync_coalesced(vnode_t vp, int waitfor, vfs_context_t ctx)
{
    if (!switch_fsync_ensure_init() || switch_fsync_cfg.disable_coalesce || !switch_fsync_vnode_eligible(vp, waitfor)) {
        return VNOP_FSYNC(vp, waitfor, ctx);
    }

    const uint64_t mount_id = vp->v_mount->mnt_mount_id;
    const uintptr_t tid = (uintptr_t)current_thread();
    const uintptr_t vtag = (uintptr_t)vp;
    switch_fsync_slot_t *slot = switch_fsync_lock_slot(mount_id);
    if (slot == NULL) {
        return VNOP_FSYNC(vp, waitfor, ctx);
    }

    switch_fsync_batch_t batch = {};
    const switch_fsync_role_t role = switch_fsync_group_enter(&slot->group, tid, vtag, waitfor, &batch);
    if (role == SWITCH_FSYNC_ROLE_BYPASS) {
        lck_mtx_unlock(&slot->mtx);
        return VNOP_FSYNC(vp, waitfor, ctx);
    }

    if (role == SWITCH_FSYNC_ROLE_PREPARE_AND_JOIN) {
        lck_mtx_unlock(&slot->mtx);

        int prep_err = 0;
        if (vp->v_type == VREG && UBCINFOEXISTS(vp)) {
            prep_err = ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
        }
        if (prep_err == 0) {
            prep_err = VNOP_FSYNC(vp, MNT_NOWAIT, ctx);
        }

        lck_mtx_lock(&slot->mtx);
        if (prep_err != 0) {
            switch_fsync_group_abort_prepare(&slot->group);
            lck_mtx_unlock(&slot->mtx);
            SWITCH_FSYNC_STAT_INC(switch_fsync_gc_fallbacks);
            return VNOP_FSYNC(vp, waitfor, ctx);
        }

        uint64_t target_gen = 0;
        const bool became_leader =
            switch_fsync_group_join_after_prepare(&slot->group, tid, vtag, waitfor, &target_gen, &batch);
        if (!became_leader) {
            for (;;) {
                const switch_fsync_wait_poll_t poll =
                    switch_fsync_group_poll_waiter(&slot->group, target_gen, tid, vtag, waitfor, &batch);
                if (poll == SWITCH_FSYNC_WAIT_COMPLETED_OK) {
                    lck_mtx_unlock(&slot->mtx);
                    SWITCH_FSYNC_STAT_INC(switch_fsync_gc_coalesced);
                    return 0;
                }
                if (poll == SWITCH_FSYNC_WAIT_FALLBACK_DIRECT) {
                    lck_mtx_unlock(&slot->mtx);
                    SWITCH_FSYNC_STAT_INC(switch_fsync_gc_fallbacks);
                    return VNOP_FSYNC(vp, waitfor, ctx);
                }
                if (poll == SWITCH_FSYNC_WAIT_BECOME_LEADER) {
                    break;
                }
                msleep(&slot->group, &slot->mtx, PVFS, "switch_fsync_gc", NULL);
            }
        }
    }

    lck_mtx_unlock(&slot->mtx);
    SWITCH_FSYNC_STAT_INC(switch_fsync_gc_leaders);
    const int err = switch_fsync_run_leader_commit(vp, &batch, ctx);

    lck_mtx_lock(&slot->mtx);
    const bool need_wake = switch_fsync_group_complete_leader(&slot->group, batch.gen, err);
    lck_mtx_unlock(&slot->mtx);
    if (need_wake) {
        wakeup(&slot->group);
    }
    if (err == EAGAIN && batch.multi_vnode) {
        return VNOP_FSYNC(vp, waitfor, ctx);
    }
    return err;
}
