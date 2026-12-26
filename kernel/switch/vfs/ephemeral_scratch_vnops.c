// SPDX-License-Identifier: GPL-2.0-only
#include "ephemeral_scratch_internal.h"

#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/upl.h>
#include <mach/vm_param.h>
#include <miscfs/fifofs/fifo.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/namei.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/vnode_internal.h>
#include <vfs/vfs_support.h>

#define TMPFS_IO_CHUNK 4096u

static int tmpfs_vnop_lookup(struct vnop_lookup_args *ap)
{
    vnode_t dvp = ap->a_dvp;
    struct componentname *cnp = ap->a_cnp;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(dvp);
    struct switch_tmpfs_node *dnode = switch_tmpfs_vp_to_node(dvp);
    *ap->a_vpp = NULLVP;
    if (dnode == NULL || dnode->type != SWITCH_TMPFS_DIR) {
        return ENOTDIR;
    }
    lck_mtx_lock(&tm->lock);
    struct switch_tmpfs_node *found = switch_tmpfs_lookup(dnode, cnp->cn_nameptr, (size_t)cnp->cn_namelen);
    if (found == NULL) {
        lck_mtx_unlock(&tm->lock);
        if ((cnp->cn_flags & ISLASTCN) && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
            return EJUSTRETURN;
        }
        return ENOENT;
    }
    const int err = switch_tmpfs_get_vnode(tm, found, dvp, cnp, ap->a_vpp);
    lck_mtx_unlock(&tm->lock);
    return err;
}

static int tmpfs_create_common(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap,
                               uint8_t type, const char *symlink_target, vfs_context_t ctx)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(dvp);
    struct switch_tmpfs_node *dnode = switch_tmpfs_vp_to_node(dvp);
    kauth_cred_t cred = vfs_context_ucred(ctx);
    const uint32_t uid = VATTR_IS_ACTIVE(vap, va_uid) ? vap->va_uid : kauth_cred_getuid(cred);
    const uint32_t gid = VATTR_IS_ACTIVE(vap, va_gid) ? vap->va_gid : dnode->gid;
    const uint32_t mode =
        VATTR_IS_ACTIVE(vap, va_mode) ? (uint32_t)vap->va_mode : (type == SWITCH_TMPFS_DIR ? 0755u : 0644u);
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);

    lck_mtx_lock(&tm->lock);
    struct switch_tmpfs_node *node = NULL;
    int err = switch_tmpfs_create(&tm->vol, dnode, cnp->cn_nameptr, (size_t)cnp->cn_namelen, type, mode, uid, gid,
                                  symlink_target, sec, nsec, &node);
    if (err == 0) {
        err = switch_tmpfs_get_vnode(tm, node, dvp, cnp, vpp);
        if (err != 0) {
            (void)switch_tmpfs_unlink(&tm->vol, dnode, cnp->cn_nameptr, (size_t)cnp->cn_namelen,
                                      type == SWITCH_TMPFS_DIR, sec, nsec, NULL);
        }
    } else if (err == ENOSPC) {
        TMPFS_STAT_INC(tm, enospc_hits);
    }
    lck_mtx_unlock(&tm->lock);
    return err;
}

static int tmpfs_vnop_create(struct vnop_create_args *ap)
{
    uint8_t type = SWITCH_TMPFS_REG;
    if (VATTR_IS_ACTIVE(ap->a_vap, va_type)) {
        if (ap->a_vap->va_type == VSOCK) {
            type = SWITCH_TMPFS_SOCK;
        } else if (ap->a_vap->va_type == VFIFO) {
            type = SWITCH_TMPFS_FIFO;
        } else if (ap->a_vap->va_type != VREG) {
            return EINVAL;
        }
    }
    return tmpfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, type, NULL, ap->a_context);
}

static int tmpfs_vnop_mknod(struct vnop_mknod_args *ap)
{
    if (ap->a_vap->va_type != VFIFO && ap->a_vap->va_type != VSOCK) {
        return EINVAL;
    }
    const uint8_t type = ap->a_vap->va_type == VFIFO ? SWITCH_TMPFS_FIFO : SWITCH_TMPFS_SOCK;
    return tmpfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, type, NULL, ap->a_context);
}

static int tmpfs_vnop_mkdir(struct vnop_mkdir_args *ap)
{
    return tmpfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, SWITCH_TMPFS_DIR, NULL, ap->a_context);
}

static int tmpfs_vnop_symlink(struct vnop_symlink_args *ap)
{
    return tmpfs_create_common(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, SWITCH_TMPFS_LNK, ap->a_target,
                               ap->a_context);
}

static int tmpfs_vnop_getattr(struct vnop_getattr_args *ap)
{
    vnode_t vp = ap->a_vp;
    struct vnode_attr *vap = ap->a_vap;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    if (n == NULL) {
        return ENOENT;
    }
    lck_mtx_lock(&tm->lock);
    const uint64_t alloc_sz = (uint64_t)n->alloc_blocks * SWITCH_TMPFS_BLOCK_SIZE;
    VATTR_RETURN(vap, va_type, vnode_vtype(vp));
    VATTR_RETURN(vap, va_mode, (mode_t)n->mode);
    VATTR_RETURN(vap, va_nlink, n->nlink);
    VATTR_RETURN(vap, va_uid, n->uid);
    VATTR_RETURN(vap, va_gid, n->gid);
    VATTR_RETURN(vap, va_flags, n->flags);
    VATTR_RETURN(vap, va_rdev, 0);
    VATTR_RETURN(vap, va_data_size, n->size);
    VATTR_RETURN(vap, va_total_size, n->size);
    VATTR_RETURN(vap, va_data_alloc, alloc_sz);
    VATTR_RETURN(vap, va_total_alloc, alloc_sz);
    VATTR_RETURN(vap, va_iosize, SWITCH_TMPFS_BLOCK_SIZE);
    VATTR_RETURN(vap, va_fileid, n->ino);
    VATTR_RETURN(vap, va_linkid, n->ino);
    VATTR_RETURN(vap, va_parentid, n->parent != NULL ? n->parent->ino : SWITCH_TMPFS_ROOT_INO);
    VATTR_RETURN(vap, va_fsid, (uint32_t)vfs_statfs(vnode_mount(vp))->f_fsid.val[0]);
    VATTR_RETURN(vap, va_fsid64, vfs_statfs(vnode_mount(vp))->f_fsid);
    VATTR_RETURN(vap, va_filerev, 0);
    VATTR_RETURN(vap, va_gen, 0);
    const struct timespec btime = {.tv_sec = n->btime_sec, .tv_nsec = n->btime_nsec};
    const struct timespec atime = {.tv_sec = n->atime_sec, .tv_nsec = n->atime_nsec};
    const struct timespec mtime = {.tv_sec = n->mtime_sec, .tv_nsec = n->mtime_nsec};
    const struct timespec ctime = {.tv_sec = n->ctime_sec, .tv_nsec = n->ctime_nsec};
    VATTR_RETURN(vap, va_create_time, btime);
    VATTR_RETURN(vap, va_access_time, atime);
    VATTR_RETURN(vap, va_modify_time, mtime);
    VATTR_RETURN(vap, va_change_time, ctime);
    if (n->type == SWITCH_TMPFS_DIR) {
        VATTR_RETURN(vap, va_nchildren, n->child_count);
        VATTR_RETURN(vap, va_dirlinkcount, n->nlink);
    }
    lck_mtx_unlock(&tm->lock);
    return 0;
}

static int tmpfs_vnop_setattr(struct vnop_setattr_args *ap)
{
    vnode_t vp = ap->a_vp;
    struct vnode_attr *vap = ap->a_vap;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);

    bool resized = false;
    uint64_t old_size = 0, new_size = 0;

    lck_mtx_lock(&tm->lock);
    if (VATTR_IS_ACTIVE(vap, va_data_size)) {
        old_size = n->size;
        new_size = vap->va_data_size;
        const int err = switch_tmpfs_truncate(&tm->vol, n, new_size, sec, nsec);
        if (err != 0) {
            if (err == ENOSPC) {
                TMPFS_STAT_INC(tm, enospc_hits);
            }
            lck_mtx_unlock(&tm->lock);
            return err;
        }
        resized = true;
        VATTR_SET_SUPPORTED(vap, va_data_size);
    }
    if (VATTR_IS_ACTIVE(vap, va_mode)) {
        n->mode = (uint32_t)(vap->va_mode & 07777u);
        VATTR_SET_SUPPORTED(vap, va_mode);
    }
    if (VATTR_IS_ACTIVE(vap, va_uid)) {
        n->uid = vap->va_uid;
        VATTR_SET_SUPPORTED(vap, va_uid);
    }
    if (VATTR_IS_ACTIVE(vap, va_gid)) {
        n->gid = vap->va_gid;
        VATTR_SET_SUPPORTED(vap, va_gid);
    }
    if (VATTR_IS_ACTIVE(vap, va_flags)) {
        n->flags = vap->va_flags;
        VATTR_SET_SUPPORTED(vap, va_flags);
    }
    if (VATTR_IS_ACTIVE(vap, va_access_time)) {
        n->atime_sec = vap->va_access_time.tv_sec;
        n->atime_nsec = vap->va_access_time.tv_nsec;
        VATTR_SET_SUPPORTED(vap, va_access_time);
    }
    if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
        n->mtime_sec = vap->va_modify_time.tv_sec;
        n->mtime_nsec = vap->va_modify_time.tv_nsec;
        VATTR_SET_SUPPORTED(vap, va_modify_time);
    }
    if (VATTR_IS_ACTIVE(vap, va_create_time)) {
        n->btime_sec = vap->va_create_time.tv_sec;
        n->btime_nsec = vap->va_create_time.tv_nsec;
        VATTR_SET_SUPPORTED(vap, va_create_time);
    }
    switch_tmpfs_touch_times(n, sec, nsec, false, true, false);
    lck_mtx_unlock(&tm->lock);

    if (resized && UBCINFOEXISTS(vp)) {
        (void)ubc_setsize(vp, (off_t)new_size);
        if (new_size < old_size && ubc_is_mapped(vp, NULL)) {
            (void)ubc_msync(vp, (off_t)new_size, (off_t)old_size, NULL, UBC_INVALIDATE | UBC_SYNC);
        }
    }
    return 0;
}

static int tmpfs_vnop_read(struct vnop_read_args *ap)
{
    vnode_t vp = ap->a_vp;
    uio_t uio = ap->a_uio;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    if (n->type == SWITCH_TMPFS_DIR) {
        return EISDIR;
    }
    if (n->type != SWITCH_TMPFS_REG || uio_offset(uio) < 0) {
        return EINVAL;
    }
    if (ubc_is_mapped_writable(vp)) {
        lck_mtx_lock(&tm->lock);
        const off_t cur_sz = (off_t)n->size;
        lck_mtx_unlock(&tm->lock);
        if (cur_sz > 0) {
            (void)ubc_msync(vp, 0, cur_sz, NULL, UBC_PUSHALL | UBC_SYNC);
        }
    }
    uint8_t *buf = (uint8_t *)kalloc_data(TMPFS_IO_CHUNK, Z_WAITOK);
    if (buf == NULL) {
        return ENOMEM;
    }
    int err = 0;
    while (uio_resid(uio) > 0) {
        const size_t want = (size_t)uio_resid(uio) > TMPFS_IO_CHUNK ? TMPFS_IO_CHUNK : (size_t)uio_resid(uio);
        size_t got = 0;
        lck_mtx_lock(&tm->lock);
        err = switch_tmpfs_read(n, (uint64_t)uio_offset(uio), buf, want, &got);
        lck_mtx_unlock(&tm->lock);
        if (err != 0 || got == 0u) {
            break;
        }
        err = uiomove((caddr_t)buf, (int)got, uio);
        if (err != 0) {
            break;
        }
        TMPFS_STAT_ADD(tm, read_bytes, got);
    }
    kfree_data(buf, TMPFS_IO_CHUNK);
    return err;
}

static int tmpfs_vnop_write(struct vnop_write_args *ap)
{
    vnode_t vp = ap->a_vp;
    uio_t uio = ap->a_uio;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    if (n->type == SWITCH_TMPFS_DIR) {
        return EISDIR;
    }
    if (n->type != SWITCH_TMPFS_REG || (uio_offset(uio) < 0 && !(ap->a_ioflag & IO_APPEND))) {
        return EINVAL;
    }
    if (ap->a_ioflag & IO_APPEND) {
        lck_mtx_lock(&tm->lock);
        uio_setoffset(uio, (off_t)n->size);
        lck_mtx_unlock(&tm->lock);
    }
    if (ubc_is_mapped_writable(vp) && uio_resid(uio) > 0) {
        const off_t start = trunc_page_64(uio_offset(uio));
        const off_t end = round_page_64(uio_offset(uio) + uio_resid(uio));
        (void)ubc_msync(vp, start, end, NULL, UBC_PUSHALL | UBC_SYNC);
    }
    uint8_t *buf = (uint8_t *)kalloc_data(TMPFS_IO_CHUNK, Z_WAITOK);
    if (buf == NULL) {
        return ENOMEM;
    }
    int err = 0;
    size_t total_written = 0;
    off_t inv_start = -1, inv_end = 0;
    uint64_t max_size = 0;
    bool grew = false;

    while (uio_resid(uio) > 0) {
        const off_t off = uio_offset(uio);
        const size_t want = (size_t)uio_resid(uio) > TMPFS_IO_CHUNK ? TMPFS_IO_CHUNK : (size_t)uio_resid(uio);
        err = uiomove((caddr_t)buf, (int)want, uio);
        if (err != 0) {
            break;
        }
        int64_t sec = 0, nsec = 0;
        switch_tmpfs_now(&sec, &nsec);
        size_t written = 0;
        lck_mtx_lock(&tm->lock);
        const uint64_t old_sz = n->size;
        err = switch_tmpfs_write(&tm->vol, n, (uint64_t)off, buf, want, sec, nsec, &written);
        if (n->size > old_sz) {
            grew = true;
            max_size = n->size;
        }
        lck_mtx_unlock(&tm->lock);
        if (written > 0u) {
            if (inv_start < 0) {
                inv_start = off;
            }
            inv_end = off + (off_t)written;
            total_written += written;
            TMPFS_STAT_ADD(tm, write_bytes, written);
        }
        if (written < want) {
            const size_t unread = want - written;
            uio_setoffset(uio, off + (off_t)written);
            uio_setresid(uio, uio_resid(uio) + (user_ssize_t)unread);
        }
        if (err != 0) {
            if (err == ENOSPC) {
                TMPFS_STAT_INC(tm, enospc_hits);
            }
            break;
        }
    }
    kfree_data(buf, TMPFS_IO_CHUNK);

    if (grew && UBCINFOEXISTS(vp)) {
        (void)ubc_setsize(vp, (off_t)max_size);
    }
    if (inv_start >= 0 && inv_end > inv_start && ubc_is_mapped(vp, NULL)) {
        (void)ubc_msync(vp, inv_start, inv_end, NULL, UBC_INVALIDATE | UBC_SYNC);
    }
    return total_written > 0u ? 0 : err;
}

static int tmpfs_vnop_pagein(struct vnop_pagein_args *ap)
{
    vnode_t vp = ap->a_vp;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    const bool nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;

    vm_offset_t va = 0;
    if (ubc_upl_map(ap->a_pl, &va) != KERN_SUCCESS) {
        if (!nocommit) {
            ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size,
                                UPL_ABORT_FREE_ON_EMPTY | UPL_ABORT_ERROR);
        }
        return EIO;
    }
    uint8_t *dst = (uint8_t *)va + ap->a_pl_offset;
    size_t got = 0;
    lck_mtx_lock(&tm->lock);
    (void)switch_tmpfs_read(n, (uint64_t)ap->a_f_offset, dst, ap->a_size, &got);
    lck_mtx_unlock(&tm->lock);
    if (got < ap->a_size) {
        memset(dst + got, 0, ap->a_size - got);
    }
    (void)ubc_upl_unmap(ap->a_pl);
    if (!nocommit) {
        ubc_upl_commit_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size,
                             UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY);
    }
    return 0;
}

static int tmpfs_vnop_pageout(struct vnop_pageout_args *ap)
{
    vnode_t vp = ap->a_vp;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    const bool nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;

    vm_offset_t va = 0;
    if (ubc_upl_map(ap->a_pl, &va) != KERN_SUCCESS) {
        if (!nocommit) {
            ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_FREE_ON_EMPTY);
        }
        return EIO;
    }
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);
    int err = 0;
    lck_mtx_lock(&tm->lock);
    if ((uint64_t)ap->a_f_offset < n->size) {
        const uint64_t remain = n->size - (uint64_t)ap->a_f_offset;
        const size_t todo = (uint64_t)ap->a_size > remain ? (size_t)remain : ap->a_size;
        err = switch_tmpfs_write(&tm->vol, n, (uint64_t)ap->a_f_offset, (const uint8_t *)va + ap->a_pl_offset, todo,
                                 sec, nsec, NULL);
        if (err == ENOSPC) {
            TMPFS_STAT_INC(tm, enospc_hits);
        }
    }
    lck_mtx_unlock(&tm->lock);
    (void)ubc_upl_unmap(ap->a_pl);

    if (!nocommit) {
        if (err != 0) {
            ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_FREE_ON_EMPTY);
        } else {
            ubc_upl_commit_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size,
                                 UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY);
        }
    }
    return err;
}

static int tmpfs_vnop_remove(struct vnop_remove_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_dvp);
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_unlink(&tm->vol, switch_tmpfs_vp_to_node(ap->a_dvp), ap->a_cnp->cn_nameptr,
                                        (size_t)ap->a_cnp->cn_namelen, false, sec, nsec, NULL);
    lck_mtx_unlock(&tm->lock);
    if (err == 0 && ap->a_vp != NULLVP) {
        cache_purge(ap->a_vp);
    }
    return err;
}

static int tmpfs_vnop_rmdir(struct vnop_rmdir_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_dvp);
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_unlink(&tm->vol, switch_tmpfs_vp_to_node(ap->a_dvp), ap->a_cnp->cn_nameptr,
                                        (size_t)ap->a_cnp->cn_namelen, true, sec, nsec, NULL);
    lck_mtx_unlock(&tm->lock);
    if (err == 0 && ap->a_vp != NULLVP) {
        cache_purge(ap->a_vp);
    }
    return err;
}

static int tmpfs_vnop_link(struct vnop_link_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_tdvp);
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_link(&tm->vol, switch_tmpfs_vp_to_node(ap->a_tdvp), ap->a_cnp->cn_nameptr,
                                      (size_t)ap->a_cnp->cn_namelen, switch_tmpfs_vp_to_node(ap->a_vp), sec, nsec);
    lck_mtx_unlock(&tm->lock);
    return err;
}

static int tmpfs_vnop_rename(struct vnop_rename_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_fdvp);
    int64_t sec = 0, nsec = 0;
    switch_tmpfs_now(&sec, &nsec);
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_rename(&tm->vol, switch_tmpfs_vp_to_node(ap->a_fdvp), ap->a_fcnp->cn_nameptr,
                                        (size_t)ap->a_fcnp->cn_namelen, switch_tmpfs_vp_to_node(ap->a_tdvp),
                                        ap->a_tcnp->cn_nameptr, (size_t)ap->a_tcnp->cn_namelen, sec, nsec, NULL);
    lck_mtx_unlock(&tm->lock);
    if (err == 0) {
        if (ap->a_fvp != NULLVP) {
            cache_purge(ap->a_fvp);
        }
        if (ap->a_tvp != NULLVP) {
            cache_purge(ap->a_tvp);
        }
    }
    return err;
}

static int tmpfs_vnop_inactive(struct vnop_inactive_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(ap->a_vp);
    if (n == NULL) {
        return 0;
    }
    lck_mtx_lock(&tm->lock);
    const bool unlinked = (n->nlink == 0u);
    lck_mtx_unlock(&tm->lock);
    if (unlinked) {
        (void)vnode_recycle(ap->a_vp);
    }
    return 0;
}

static int tmpfs_vnop_reclaim(struct vnop_reclaim_args *ap)
{
    vnode_t vp = ap->a_vp;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(vp);
    if (n != NULL) {
        lck_mtx_lock(&tm->lock);
        if (n->vnode == vp) {
            n->vnode = NULL;
        }
        vnode_clearfsnode(vp);
        vnode_removefsref(vp);
        switch_tmpfs_node_release(&tm->vol, n);
        lck_mtx_unlock(&tm->lock);
    }
    return 0;
}

static int tmpfs_vnop_mnomap(struct vnop_mnomap_args *ap)
{
    (void)ap;
    return 0;
}

#define VOPFUNC int (*)(void *)

int (**g_switch_tmpfs_vnodeop_p)(void *);
static const struct vnodeopv_entry_desc g_switch_tmpfs_vnodeop_entries[] = {
    {.opve_op = &vnop_default_desc, .opve_impl = (VOPFUNC)(void (*)(void))vn_default_error},
    {.opve_op = &vnop_lookup_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_lookup},
    {.opve_op = &vnop_create_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_create},
    {.opve_op = &vnop_mknod_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_mknod},
    {.opve_op = &vnop_open_desc, .opve_impl = (VOPFUNC)nop_open},
    {.opve_op = &vnop_close_desc, .opve_impl = (VOPFUNC)nop_close},
    {.opve_op = &vnop_getattr_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_getattr},
    {.opve_op = &vnop_setattr_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_setattr},
    {.opve_op = &vnop_read_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_read},
    {.opve_op = &vnop_write_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_write},
    {.opve_op = &vnop_mmap_desc, .opve_impl = (VOPFUNC)nop_mmap},
    {.opve_op = &vnop_mnomap_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_mnomap},
    {.opve_op = &vnop_fsync_desc, .opve_impl = (VOPFUNC)nop_fsync},
    {.opve_op = &vnop_remove_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_remove},
    {.opve_op = &vnop_link_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_link},
    {.opve_op = &vnop_rename_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_rename},
    {.opve_op = &vnop_mkdir_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_mkdir},
    {.opve_op = &vnop_rmdir_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_rmdir},
    {.opve_op = &vnop_symlink_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_symlink},
    {.opve_op = &vnop_readdir_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_readdir},
    {.opve_op = &vnop_readlink_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_readlink},
    {.opve_op = &vnop_inactive_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_inactive},
    {.opve_op = &vnop_reclaim_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_reclaim},
    {.opve_op = &vnop_pathconf_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_pathconf},
    {.opve_op = &vnop_pagein_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_pagein},
    {.opve_op = &vnop_pageout_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_pageout},
    {.opve_op = &vnop_getxattr_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_getxattr},
    {.opve_op = &vnop_setxattr_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_setxattr},
    {.opve_op = &vnop_removexattr_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_removexattr},
    {.opve_op = &vnop_listxattr_desc, .opve_impl = (VOPFUNC)switch_tmpfs_vnop_listxattr},
    {.opve_op = NULL, .opve_impl = NULL},
};

const struct vnodeopv_desc g_switch_tmpfs_vnodeop_opv_desc = {
    .opv_desc_vector_p = &g_switch_tmpfs_vnodeop_p,
    .opv_desc_ops = g_switch_tmpfs_vnodeop_entries,
};

int (**g_switch_tmpfs_fifo_vnodeop_p)(void *);
static const struct vnodeopv_entry_desc g_switch_tmpfs_fifo_vnodeop_entries[] = {
    {.opve_op = &vnop_default_desc, .opve_impl = (VOPFUNC)(void (*)(void))vn_default_error},
    {.opve_op = &vnop_open_desc, .opve_impl = (VOPFUNC)fifo_open},
    {.opve_op = &vnop_close_desc, .opve_impl = (VOPFUNC)fifo_close},
    {.opve_op = &vnop_getattr_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_getattr},
    {.opve_op = &vnop_setattr_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_setattr},
    {.opve_op = &vnop_read_desc, .opve_impl = (VOPFUNC)fifo_read},
    {.opve_op = &vnop_write_desc, .opve_impl = (VOPFUNC)fifo_write},
    {.opve_op = &vnop_ioctl_desc, .opve_impl = (VOPFUNC)fifo_ioctl},
    {.opve_op = &vnop_select_desc, .opve_impl = (VOPFUNC)fifo_select},
    {.opve_op = &vnop_fsync_desc, .opve_impl = (VOPFUNC)nop_fsync},
    {.opve_op = &vnop_inactive_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_inactive},
    {.opve_op = &vnop_reclaim_desc, .opve_impl = (VOPFUNC)tmpfs_vnop_reclaim},
    {.opve_op = &vnop_pathconf_desc, .opve_impl = (VOPFUNC)fifo_pathconf},
    {.opve_op = &vnop_advlock_desc, .opve_impl = (VOPFUNC)fifo_advlock},
    {.opve_op = NULL, .opve_impl = NULL},
};

const struct vnodeopv_desc g_switch_tmpfs_fifo_vnodeop_opv_desc = {
    .opv_desc_vector_p = &g_switch_tmpfs_fifo_vnodeop_p,
    .opv_desc_ops = g_switch_tmpfs_fifo_vnodeop_entries,
};
