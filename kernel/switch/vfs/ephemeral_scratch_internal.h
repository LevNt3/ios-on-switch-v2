// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_EPHEMERAL_SCRATCH_INTERNAL_H
#define SWITCH_EPHEMERAL_SCRATCH_INTERNAL_H

#include <kern/locks.h>
#include <sys/mount.h>
#include <sys/time.h>
#include <sys/vnode.h>
#include <uuid/uuid.h>
#include <switch/ephemeral_scratch.h>
#include "ephemeral_scratch_model.h"

struct switch_tmpfs_mount_args {
    uint64_t max_bytes;
    uint32_t max_nodes;
    uint32_t root_mode;
};

struct switch_tmpfs_mount {
    mount_t mp;
    lck_mtx_t lock;
    uuid_t vol_uuid;
    struct switch_tmpfs_vol vol;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    uint64_t read_bytes;
    uint64_t write_bytes;
    uint64_t enospc_hits;
#endif
};

extern int (**g_switch_tmpfs_vnodeop_p)(void *);
extern int (**g_switch_tmpfs_fifo_vnodeop_p)(void *);
extern const struct vnodeopv_desc g_switch_tmpfs_vnodeop_opv_desc;
extern const struct vnodeopv_desc g_switch_tmpfs_fifo_vnodeop_opv_desc;

int switch_tmpfs_get_vnode(struct switch_tmpfs_mount *tm, struct switch_tmpfs_node *node, vnode_t dvp,
                           struct componentname *cnp, vnode_t *vpp);
void switch_tmpfs_now(int64_t *sec, int64_t *nsec);

/* Implemented in ephemeral_scratch_xattr.c. */
int switch_tmpfs_vnop_readdir(struct vnop_readdir_args *ap);
int switch_tmpfs_vnop_readlink(struct vnop_readlink_args *ap);
int switch_tmpfs_vnop_getxattr(struct vnop_getxattr_args *ap);
int switch_tmpfs_vnop_setxattr(struct vnop_setxattr_args *ap);
int switch_tmpfs_vnop_removexattr(struct vnop_removexattr_args *ap);
int switch_tmpfs_vnop_listxattr(struct vnop_listxattr_args *ap);
int switch_tmpfs_vnop_pathconf(struct vnop_pathconf_args *ap);

static inline struct switch_tmpfs_mount *switch_tmpfs_vp_to_tm(vnode_t vp)
{
    return (struct switch_tmpfs_mount *)vfs_fsprivate(vnode_mount(vp));
}

static inline struct switch_tmpfs_node *switch_tmpfs_vp_to_node(vnode_t vp)
{
    return (struct switch_tmpfs_node *)vnode_fsnode(vp);
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
#define TMPFS_STAT_ADD(tm, field, n) __atomic_add_fetch(&(tm)->field, (uint64_t)(n), __ATOMIC_RELAXED)
#define TMPFS_STAT_INC(tm, field)    __atomic_add_fetch(&(tm)->field, 1ULL, __ATOMIC_RELAXED)
#else
#define TMPFS_STAT_ADD(tm, field, n) ((void)0)
#define TMPFS_STAT_INC(tm, field)    ((void)0)
#endif

#endif /* SWITCH_EPHEMERAL_SCRATCH_INTERNAL_H */
