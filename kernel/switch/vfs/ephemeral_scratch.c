// SPDX-License-Identifier: GPL-2.0-only
#define SWITCH_EPHEMERAL_SCRATCH_IMPL 1
#include "ephemeral_scratch_internal.h"

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/vnode_internal.h>

static LCK_GRP_DECLARE(g_tmpfs_lck_grp, "switchtmpfs");
static vfstable_t g_tmpfs_vfs_handle;
static struct switch_tmpfs_mount *g_tmpfs_primary;

static void *tmpfs_kalloc_cb(void *ctx __unused, size_t size)
{
    return kalloc_data(size, Z_WAITOK | Z_ZERO);
}

static void tmpfs_kfree_cb(void *ctx __unused, void *ptr, size_t size)
{
    kfree_data(ptr, size);
}

void switch_tmpfs_now(int64_t *sec, int64_t *nsec)
{
    struct timespec ts;
    nanotime(&ts);
    *sec = (int64_t)ts.tv_sec;
    *nsec = (int64_t)ts.tv_nsec;
}

static enum vtype tmpfs_to_vtype(uint8_t type)
{
    switch (type) {
    case SWITCH_TMPFS_DIR:
        return VDIR;
    case SWITCH_TMPFS_REG:
        return VREG;
    case SWITCH_TMPFS_LNK:
        return VLNK;
    case SWITCH_TMPFS_SOCK:
        return VSOCK;
    case SWITCH_TMPFS_FIFO:
        return VFIFO;
    default:
        return VNON;
    }
}

/* Must be called with tm->lock held; may drop and re-acquire tm->lock around vnode creation. */
int switch_tmpfs_get_vnode(struct switch_tmpfs_mount *tm, struct switch_tmpfs_node *node, vnode_t dvp,
                           struct componentname *cnp, vnode_t *vpp)
{
    *vpp = NULLVP;
    switch_tmpfs_node_retain(node);

    for (;;) {
        if (node->vnode != NULL) {
            vnode_t vp = (vnode_t)node->vnode;
            const uint32_t vid = vnode_vid(vp);
            vnode_hold(vp);
            lck_mtx_unlock(&tm->lock);
            const int err = vnode_getwithvid(vp, vid);
            vnode_drop(vp);
            lck_mtx_lock(&tm->lock);
            if (err == 0) {
                switch_tmpfs_node_release(&tm->vol, node);
                *vpp = vp;
                return 0;
            }
            if (err == ENODEV) {
                switch_tmpfs_node_release(&tm->vol, node);
                return ENOENT;
            }
            continue;
        }
        if (node->vnode_creating != 0u) {
            ++node->vnode_waiters;
            (void)msleep(&node->vnode_creating, &tm->lock, PRIBIO, "tmpfs_vn", NULL);
            --node->vnode_waiters;
            continue;
        }

        node->vnode_creating = 1u;
        struct vnode_fsparam vfsp;
        memset(&vfsp, 0, sizeof(vfsp));
        vfsp.vnfs_mp = tm->mp;
        vfsp.vnfs_vtype = tmpfs_to_vtype(node->type);
        vfsp.vnfs_str = SWITCH_EPHEMERAL_FSNAME;
        vfsp.vnfs_dvp = dvp;
        vfsp.vnfs_fsnode = node;
        vfsp.vnfs_cnp = cnp;
        vfsp.vnfs_vops = (node->type == SWITCH_TMPFS_FIFO) ? g_switch_tmpfs_fifo_vnodeop_p : g_switch_tmpfs_vnodeop_p;
        vfsp.vnfs_filesize = (node->type == SWITCH_TMPFS_REG) ? (off_t)node->size : 0;
        vfsp.vnfs_flags = VNFS_ADDFSREF;
        vfsp.vnfs_markroot = (node == tm->vol.root) ? 1 : 0;

        lck_mtx_unlock(&tm->lock);
        vnode_t vp = NULLVP;
        const int err = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &vfsp, &vp);
        if (err == 0) {
            vnode_setneedinactive(vp);
            vnode_settag(vp, VT_OTHER);
        }
        lck_mtx_lock(&tm->lock);

        node->vnode_creating = 0u;
        if (node->vnode_waiters != 0u) {
            wakeup(&node->vnode_creating);
        }
        if (err != 0) {
            switch_tmpfs_node_release(&tm->vol, node);
            return err;
        }
        /* The active vnode now owns the reference we retained above; released in reclaim. */
        node->vnode = vp;
        *vpp = vp;
        return 0;
    }
}

static int switch_tmpfs_vfs_mount(struct mount *mp, vnode_t devvp __unused, user_addr_t data,
                                  vfs_context_t ctx __unused)
{
    if (vfs_isupdate(mp)) {
        return 0;
    }
    struct switch_tmpfs_mount_args args = {
        .max_bytes = (uint64_t)SWITCH_EPHEMERAL_DEFAULT_MB * 1024ULL * 1024ULL,
        .max_nodes = SWITCH_TMPFS_MAX_NODES,
        .root_mode = SWITCH_EPHEMERAL_ROOT_MODE,
    };
    if (data != USER_ADDR_NULL) {
        if (vfs_iskernelmount(mp)) {
            memcpy(&args, CAST_DOWN(void *, data), sizeof(args));
        } else {
            return EPERM;
        }
    }

    struct switch_tmpfs_mount *tm =
        (struct switch_tmpfs_mount *)kalloc_data(sizeof(struct switch_tmpfs_mount), Z_WAITOK | Z_ZERO);
    if (tm == NULL) {
        return ENOMEM;
    }
    tm->mp = mp;
    lck_mtx_init(&tm->lock, &g_tmpfs_lck_grp, LCK_ATTR_NULL);
    uuid_generate_random(tm->vol_uuid);

    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);
    const struct switch_tmpfs_alloc alloc = {
        .ctx = NULL,
        .alloc = tmpfs_kalloc_cb,
        .free = tmpfs_kfree_cb,
    };
    const int err = switch_tmpfs_vol_init(&tm->vol, alloc, args.max_bytes, args.max_nodes, args.root_mode, sec, nsec);
    if (err != 0) {
        lck_mtx_destroy(&tm->lock, &g_tmpfs_lck_grp);
        kfree_data(tm, sizeof(*tm));
        return err;
    }

    vfs_setlocklocal(mp);
    vfs_setnoswap(mp);
    vfs_setmaxsymlen(mp, SWITCH_TMPFS_MAX_SYMLINK);
    vfs_setfsprivate(mp, tm);
    vfs_getnewfsid(mp);

    struct vfsstatfs *sfs = vfs_statfs(mp);
    sfs->f_bsize = SWITCH_TMPFS_BLOCK_SIZE;
    sfs->f_iosize = 65536u;
    sfs->f_blocks = args.max_bytes / SWITCH_TMPFS_BLOCK_SIZE;
    sfs->f_bfree = sfs->f_blocks;
    sfs->f_bavail = sfs->f_blocks;
    sfs->f_files = args.max_nodes;
    sfs->f_ffree = args.max_nodes > 1u ? args.max_nodes - 1u : 0u;
    strlcpy(sfs->f_mntfromname, SWITCH_EPHEMERAL_FSNAME, sizeof(sfs->f_mntfromname));
    if (g_tmpfs_primary == NULL) {
        g_tmpfs_primary = tm;
    }
    return 0;
}

static int switch_tmpfs_vfs_start(struct mount *mp __unused, int flags __unused, vfs_context_t ctx __unused)
{
    return 0;
}

static int switch_tmpfs_vfs_unmount(struct mount *mp, int mntflags, vfs_context_t ctx __unused)
{
    const int flush_flags = (mntflags & MNT_FORCE) ? FORCECLOSE : 0;
    const int err = vflush(mp, NULLVP, flush_flags);
    if (err != 0) {
        return err;
    }
    struct switch_tmpfs_mount *tm = (struct switch_tmpfs_mount *)vfs_fsprivate(mp);
    if (tm != NULL) {
        if (g_tmpfs_primary == tm) {
            g_tmpfs_primary = NULL;
        }
        lck_mtx_lock(&tm->lock);
        switch_tmpfs_vol_destroy(&tm->vol);
        lck_mtx_unlock(&tm->lock);
        lck_mtx_destroy(&tm->lock, &g_tmpfs_lck_grp);
        vfs_setfsprivate(mp, NULL);
        kfree_data(tm, sizeof(*tm));
    }
    return 0;
}

static int switch_tmpfs_vfs_root(struct mount *mp, struct vnode **vpp, vfs_context_t ctx __unused)
{
    struct switch_tmpfs_mount *tm = (struct switch_tmpfs_mount *)vfs_fsprivate(mp);
    if (tm == NULL) {
        return ENOENT;
    }
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_get_vnode(tm, tm->vol.root, NULLVP, NULL, vpp);
    lck_mtx_unlock(&tm->lock);
    return err;
}

static int switch_tmpfs_vfs_getattr(struct mount *mp, struct vfs_attr *vfa, vfs_context_t ctx __unused)
{
    struct switch_tmpfs_mount *tm = (struct switch_tmpfs_mount *)vfs_fsprivate(mp);
    if (tm == NULL) {
        return ENOENT;
    }
    lck_mtx_lock(&tm->lock);
    const uint64_t total_blocks = tm->vol.max_bytes / SWITCH_TMPFS_BLOCK_SIZE;
    const uint64_t used_blocks = (tm->vol.used_bytes + SWITCH_TMPFS_BLOCK_SIZE - 1u) / SWITCH_TMPFS_BLOCK_SIZE;
    const uint64_t free_blocks = total_blocks > used_blocks ? total_blocks - used_blocks : 0u;
    const uint64_t total_nodes = tm->vol.max_nodes;
    const uint64_t free_nodes = total_nodes > tm->vol.node_count ? total_nodes - tm->vol.node_count : 0u;
    lck_mtx_unlock(&tm->lock);

    VFSATTR_RETURN(vfa, f_objcount, total_nodes - free_nodes);
    VFSATTR_RETURN(vfa, f_filecount, total_nodes - free_nodes);
    VFSATTR_RETURN(vfa, f_dircount, 1u);
    VFSATTR_RETURN(vfa, f_maxobjcount, total_nodes);
    VFSATTR_RETURN(vfa, f_bsize, SWITCH_TMPFS_BLOCK_SIZE);
    VFSATTR_RETURN(vfa, f_iosize, 65536u);
    VFSATTR_RETURN(vfa, f_blocks, total_blocks);
    VFSATTR_RETURN(vfa, f_bfree, free_blocks);
    VFSATTR_RETURN(vfa, f_bavail, free_blocks);
    VFSATTR_RETURN(vfa, f_bused, used_blocks);
    VFSATTR_RETURN(vfa, f_files, total_nodes);
    VFSATTR_RETURN(vfa, f_ffree, free_nodes);
    VFSATTR_RETURN(vfa, f_fsid, vfs_statfs(mp)->f_fsid);

    if (VFSATTR_IS_ACTIVE(vfa, f_capabilities)) {
        vfa->f_capabilities.capabilities[VOL_CAPABILITIES_FORMAT] =
            VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_CASE_SENSITIVE |
            VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE;
        vfa->f_capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_FLOCK;
        vfa->f_capabilities.capabilities[VOL_CAPABILITIES_RESERVED1] = 0u;
        vfa->f_capabilities.capabilities[VOL_CAPABILITIES_RESERVED2] = 0u;
        vfa->f_capabilities.valid[VOL_CAPABILITIES_FORMAT] = VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS |
                                                             VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING |
                                                             VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE;
        vfa->f_capabilities.valid[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_FLOCK;
        vfa->f_capabilities.valid[VOL_CAPABILITIES_RESERVED1] = 0u;
        vfa->f_capabilities.valid[VOL_CAPABILITIES_RESERVED2] = 0u;
        VFSATTR_SET_SUPPORTED(vfa, f_capabilities);
    }
    if (VFSATTR_IS_ACTIVE(vfa, f_attributes)) {
        vfa->f_attributes.validattr.commonattr = ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE |
                                                 ATTR_CMN_OBJID | ATTR_CMN_CRTIME | ATTR_CMN_MODTIME |
                                                 ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID |
                                                 ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS;
        vfa->f_attributes.validattr.volattr = ATTR_VOL_FSTYPE | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE |
                                              ATTR_VOL_SPACEAVAIL | ATTR_VOL_IOBLOCKSIZE | ATTR_VOL_OBJCOUNT |
                                              ATTR_VOL_FILECOUNT | ATTR_VOL_MOUNTPOINT | ATTR_VOL_NAME |
                                              ATTR_VOL_CAPABILITIES | ATTR_VOL_ATTRIBUTES | ATTR_VOL_UUID;
        vfa->f_attributes.validattr.dirattr = ATTR_DIR_LINKCOUNT | ATTR_DIR_ENTRYCOUNT;
        vfa->f_attributes.validattr.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE |
                                               ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DATALENGTH | ATTR_FILE_DATAALLOCSIZE;
        vfa->f_attributes.validattr.forkattr = 0u;
        vfa->f_attributes.nativeattr = vfa->f_attributes.validattr;
        VFSATTR_SET_SUPPORTED(vfa, f_attributes);
    }
    if (VFSATTR_IS_ACTIVE(vfa, f_vol_name)) {
        strlcpy(vfa->f_vol_name, SWITCH_EPHEMERAL_FSNAME, MAXPATHLEN);
        VFSATTR_SET_SUPPORTED(vfa, f_vol_name);
    }
    if (VFSATTR_IS_ACTIVE(vfa, f_uuid)) {
        memcpy(vfa->f_uuid, tm->vol_uuid, sizeof(tm->vol_uuid));
        VFSATTR_SET_SUPPORTED(vfa, f_uuid);
    }
    return 0;
}

static int switch_tmpfs_vfs_sync(struct mount *mp __unused, int waitfor __unused, vfs_context_t ctx __unused)
{
    return 0;
}

static int switch_tmpfs_vfs_vget(struct mount *mp, ino64_t ino, struct vnode **vpp, vfs_context_t ctx __unused)
{
    struct switch_tmpfs_mount *tm = (struct switch_tmpfs_mount *)vfs_fsprivate(mp);
    if (tm == NULL) {
        return ENOENT;
    }
    lck_mtx_lock(&tm->lock);
    struct switch_tmpfs_node *node = switch_tmpfs_find_ino(&tm->vol, (uint64_t)ino);
    const int err = node != NULL ? switch_tmpfs_get_vnode(tm, node, NULLVP, NULL, vpp) : ENOENT;
    lck_mtx_unlock(&tm->lock);
    return err;
}

static struct vfsops g_switch_tmpfs_vfsops = {
    .vfs_mount = switch_tmpfs_vfs_mount,
    .vfs_start = switch_tmpfs_vfs_start,
    .vfs_unmount = switch_tmpfs_vfs_unmount,
    .vfs_root = switch_tmpfs_vfs_root,
    .vfs_getattr = switch_tmpfs_vfs_getattr,
    .vfs_sync = switch_tmpfs_vfs_sync,
    .vfs_vget = switch_tmpfs_vfs_vget,
};

static const struct vnodeopv_desc *g_switch_tmpfs_opv_descs[] = {
    &g_switch_tmpfs_vnodeop_opv_desc,
    &g_switch_tmpfs_fifo_vnodeop_opv_desc,
    NULL,
};

void switch_ephemeral_scratch_mount(void)
{
    uint32_t enabled = 0u;
    uint32_t disabled = 0u;
    (void)PE_parse_boot_argn(SWITCH_EPHEMERAL_BOOT_ARG_ENABLE, &enabled, sizeof(enabled));
    (void)PE_parse_boot_argn(SWITCH_EPHEMERAL_BOOT_ARG_DISABLE, &disabled, sizeof(disabled));
    if (!switch_ephemeral_should_mount(enabled, disabled)) {
        return;
    }

    uint32_t mb_arg = 0u;
    const bool has_mb = PE_parse_boot_argn(SWITCH_EPHEMERAL_BOOT_ARG_MB, &mb_arg, sizeof(mb_arg)) != 0;
    const uint64_t max_bytes = switch_ephemeral_clamp_bytes(mb_arg, has_mb, SWITCH_EPHEMERAL_DEFAULT_MB,
                                                            SWITCH_EPHEMERAL_MIN_MB, SWITCH_EPHEMERAL_MAX_MB);

    vfs_context_t ctx = vfs_context_kernel();
    vnode_t target_vp = NULLVP;
    int err = vnode_lookup(SWITCH_EPHEMERAL_MOUNT_PATH, VNODE_LOOKUP_NOFOLLOW, &target_vp, ctx);
    if (err != 0) {
        os_log(OS_LOG_DEFAULT, "SwitchEphemeralScratch: %s missing (%d), skipping", SWITCH_EPHEMERAL_MOUNT_PATH, err);
        return;
    }
    const bool is_dir = vnode_isdir(target_vp) != 0;
    vnode_put(target_vp);
    if (!is_dir) {
        os_log(OS_LOG_DEFAULT, "SwitchEphemeralScratch: %s is not a directory, skipping", SWITCH_EPHEMERAL_MOUNT_PATH);
        return;
    }

    if (g_tmpfs_vfs_handle == NULL) {
        struct vfs_fsentry vfe;
        memset(&vfe, 0, sizeof(vfe));
        vfe.vfe_vfsops = &g_switch_tmpfs_vfsops;
        vfe.vfe_vopcnt = 2;
        vfe.vfe_opvdescs = (struct vnodeopv_desc **)(uintptr_t)g_switch_tmpfs_opv_descs;
        strlcpy(vfe.vfe_fsname, SWITCH_EPHEMERAL_FSNAME, sizeof(vfe.vfe_fsname));
        /* VFS_TBLGENERICMNTARGS is required alongside VFS_TBLLOCALVOL so kernel_mount passes in-kernel args. */
        vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM | VFS_TBLLOCALVOL |
                        VFS_TBLGENERICMNTARGS | VFS_TBL64BITREADY | VFS_TBLNATIVEXATTR | VFS_TBLREADDIR_EXTENDED |
                        VFS_TBLNOMACLABEL;
        err = vfs_fsadd(&vfe, &g_tmpfs_vfs_handle);
        if (err != 0) {
            os_log(OS_LOG_DEFAULT, "SwitchEphemeralScratch: vfs_fsadd failed (%d)", err);
            return;
        }
    }

    struct switch_tmpfs_mount_args args = {
        .max_bytes = max_bytes,
        .max_nodes = SWITCH_TMPFS_MAX_NODES,
        .root_mode = SWITCH_EPHEMERAL_ROOT_MODE,
    };
    char fsname[] = SWITCH_EPHEMERAL_FSNAME;
    char mntpath[] = SWITCH_EPHEMERAL_MOUNT_PATH;
    err = kernel_mount(fsname, NULLVP, NULLVP, mntpath, &args, sizeof(args),
                       MNT_NOSUID | MNT_NODEV | MNT_NOATIME | MNT_DONTBROWSE, KERNEL_MOUNT_NOAUTH, ctx);
    if (err != 0) {
        os_log(OS_LOG_DEFAULT, "SwitchEphemeralScratch: kernel_mount(%s) failed (%d)", SWITCH_EPHEMERAL_MOUNT_PATH,
               err);
        return;
    }
    os_log(OS_LOG_DEFAULT, "SwitchEphemeralScratch: mounted %llu MiB RAM scratch on %s (mode=0%o, max_nodes=%u)",
           (unsigned long long)(max_bytes >> 20), SWITCH_EPHEMERAL_MOUNT_PATH, SWITCH_EPHEMERAL_ROOT_MODE,
           SWITCH_TMPFS_MAX_NODES);
}

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
void switch_ephemeral_scratch_stats_snapshot(struct switch_ephemeral_scratch_stats *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    struct switch_tmpfs_mount *tm = g_tmpfs_primary;
    if (tm == NULL) {
        return;
    }
    lck_mtx_lock(&tm->lock);
    out->used_bytes = tm->vol.used_bytes;
    out->max_bytes = tm->vol.max_bytes;
    out->peak_bytes = tm->vol.peak_bytes;
    out->node_count = tm->vol.node_count;
    out->max_nodes = tm->vol.max_nodes;
    lck_mtx_unlock(&tm->lock);
    out->read_bytes = __atomic_load_n(&tm->read_bytes, __ATOMIC_RELAXED);
    out->write_bytes = __atomic_load_n(&tm->write_bytes, __ATOMIC_RELAXED);
    out->enospc_hits = __atomic_load_n(&tm->enospc_hits, __ATOMIC_RELAXED);
}
#endif
