// SPDX-License-Identifier: GPL-2.0-only
#include "ephemeral_scratch_internal.h"

#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <string.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/xattr.h>

static uint8_t tmpfs_to_dtype(uint8_t type)
{
    switch (type) {
    case SWITCH_TMPFS_DIR:
        return DT_DIR;
    case SWITCH_TMPFS_REG:
        return DT_REG;
    case SWITCH_TMPFS_LNK:
        return DT_LNK;
    case SWITCH_TMPFS_SOCK:
        return DT_SOCK;
    case SWITCH_TMPFS_FIFO:
        return DT_FIFO;
    default:
        return DT_UNKNOWN;
    }
}

int switch_tmpfs_vnop_readdir(struct vnop_readdir_args *ap)
{
    vnode_t vp = ap->a_vp;
    uio_t uio = ap->a_uio;
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(vp);
    struct switch_tmpfs_node *d = switch_tmpfs_vp_to_node(vp);
    if (d == NULL || d->type != SWITCH_TMPFS_DIR) {
        return ENOTDIR;
    }
    const bool extended = (ap->a_flags & VNODE_READDIR_EXTENDED) != 0;
    int64_t idx = uio_offset(uio);
    if (idx < 0) {
        return EINVAL;
    }
    /* Names are capped at SWITCH_TMPFS_MAX_NAME (255), keeping the stack record buffer <= 304 bytes. */
    uint8_t rec_buf[offsetof(struct direntry, d_name) + SWITCH_TMPFS_MAX_NAME + 8u];
    int num = 0, eof = 0, err = 0;

    lck_mtx_lock(&tm->lock);
    while (uio_resid(uio) > 0) {
        uint64_t ino = 0;
        uint8_t dtype = DT_DIR;
        const char *name = NULL;
        uint16_t namlen = 0;

        if (idx == 0) {
            ino = d->ino;
            name = ".";
            namlen = 1u;
        } else if (idx == 1) {
            ino = d->parent != NULL ? d->parent->ino : d->ino;
            name = "..";
            namlen = 2u;
        } else {
            int64_t cur = 2;
            struct switch_tmpfs_dirent *de = d->children;
            while (de != NULL && cur < idx) {
                de = de->next;
                ++cur;
            }
            if (de == NULL) {
                eof = 1;
                break;
            }
            ino = de->node->ino;
            dtype = tmpfs_to_dtype(de->node->type);
            name = de->name;
            namlen = de->name_len;
        }

        uint16_t reclen = 0;
        if (extended) {
            reclen = (uint16_t)((offsetof(struct direntry, d_name) + (size_t)namlen + 1u + 7u) & ~(size_t)7u);
            if ((size_t)uio_resid(uio) < reclen) {
                break;
            }
            memset(rec_buf, 0, reclen);
            struct direntry *de64 = (struct direntry *)rec_buf;
            de64->d_ino = ino;
            de64->d_seekoff = (uint64_t)(idx + 1);
            de64->d_reclen = reclen;
            de64->d_namlen = namlen;
            de64->d_type = dtype;
            memcpy(de64->d_name, name, namlen);
        } else {
            reclen = (uint16_t)((offsetof(struct dirent, d_name) + (size_t)namlen + 1u + 3u) & ~(size_t)3u);
            if ((size_t)uio_resid(uio) < reclen) {
                break;
            }
            memset(rec_buf, 0, reclen);
            struct dirent *de32 = (struct dirent *)rec_buf;
            de32->d_ino = (ino_t)ino;
            de32->d_reclen = reclen;
            de32->d_type = dtype;
            de32->d_namlen = (uint8_t)namlen;
            memcpy(de32->d_name, name, namlen);
        }
        lck_mtx_unlock(&tm->lock);
        err = uiomove((caddr_t)rec_buf, reclen, uio);
        lck_mtx_lock(&tm->lock);
        if (err != 0) {
            break;
        }
        ++idx;
        ++num;
    }
    lck_mtx_unlock(&tm->lock);

    uio_setoffset(uio, idx);
    if (ap->a_eofflag != NULL) {
        *ap->a_eofflag = eof;
    }
    if (ap->a_numdirent != NULL) {
        *ap->a_numdirent = num;
    }
    return err;
}

int switch_tmpfs_vnop_readlink(struct vnop_readlink_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(ap->a_vp);
    lck_mtx_lock(&tm->lock);
    if (n->type != SWITCH_TMPFS_LNK || n->symlink == NULL) {
        lck_mtx_unlock(&tm->lock);
        return EINVAL;
    }
    const uint16_t len = n->symlink_len;
    lck_mtx_unlock(&tm->lock);

    char *copy = (char *)kalloc_data((size_t)len + 1u, Z_WAITOK);
    if (copy == NULL) {
        return ENOMEM;
    }
    lck_mtx_lock(&tm->lock);
    memcpy(copy, n->symlink, len);
    lck_mtx_unlock(&tm->lock);
    const int err = uiomove(copy, (int)len, ap->a_uio);
    kfree_data(copy, (size_t)len + 1u);
    return err;
}

int switch_tmpfs_vnop_getxattr(struct vnop_getxattr_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(ap->a_vp);
    size_t len = 0;
    lck_mtx_lock(&tm->lock);
    int err = switch_tmpfs_xattr_get(n, ap->a_name, NULL, 0u, &len);
    lck_mtx_unlock(&tm->lock);
    if (err != 0) {
        return err;
    }
    *ap->a_size = len;
    if (ap->a_uio == NULL || len == 0u) {
        return 0;
    }
    if ((size_t)uio_resid(ap->a_uio) < len) {
        return ERANGE;
    }
    uint8_t *buf = (uint8_t *)kalloc_data(len, Z_WAITOK);
    if (buf == NULL) {
        return ENOMEM;
    }
    lck_mtx_lock(&tm->lock);
    err = switch_tmpfs_xattr_get(n, ap->a_name, buf, len, &len);
    lck_mtx_unlock(&tm->lock);
    if (err == 0) {
        err = uiomove((caddr_t)buf, (int)len, ap->a_uio);
    }
    kfree_data(buf, len);
    return err;
}

int switch_tmpfs_vnop_setxattr(struct vnop_setxattr_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(ap->a_vp);
    const size_t len = ap->a_uio != NULL ? (size_t)uio_resid(ap->a_uio) : 0u;
    if (len > SWITCH_TMPFS_MAX_XATTR_VAL) {
        return E2BIG;
    }
    uint8_t *buf = NULL;
    if (len > 0u) {
        buf = (uint8_t *)kalloc_data(len, Z_WAITOK);
        if (buf == NULL) {
            return ENOMEM;
        }
        const int uerr = uiomove((caddr_t)buf, (int)len, ap->a_uio);
        if (uerr != 0) {
            kfree_data(buf, len);
            return uerr;
        }
    }
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_xattr_set(&tm->vol, n, ap->a_name, buf, len, (ap->a_options & XATTR_CREATE) != 0,
                                           (ap->a_options & XATTR_REPLACE) != 0);
    if (err == ENOSPC) {
        TMPFS_STAT_INC(tm, enospc_hits);
    }
    lck_mtx_unlock(&tm->lock);
    if (buf != NULL) {
        kfree_data(buf, len);
    }
    return err;
}

int switch_tmpfs_vnop_removexattr(struct vnop_removexattr_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_vp);
    lck_mtx_lock(&tm->lock);
    const int err = switch_tmpfs_xattr_remove(&tm->vol, switch_tmpfs_vp_to_node(ap->a_vp), ap->a_name);
    lck_mtx_unlock(&tm->lock);
    return err;
}

int switch_tmpfs_vnop_listxattr(struct vnop_listxattr_args *ap)
{
    struct switch_tmpfs_mount *tm = switch_tmpfs_vp_to_tm(ap->a_vp);
    struct switch_tmpfs_node *n = switch_tmpfs_vp_to_node(ap->a_vp);
    size_t len = 0;
    lck_mtx_lock(&tm->lock);
    int err = switch_tmpfs_xattr_list(n, NULL, 0u, &len);
    lck_mtx_unlock(&tm->lock);
    if (err != 0) {
        return err;
    }
    *ap->a_size = len;
    if (ap->a_uio == NULL || len == 0u) {
        return 0;
    }
    if ((size_t)uio_resid(ap->a_uio) < len) {
        return ERANGE;
    }
    char *buf = (char *)kalloc_data(len, Z_WAITOK);
    if (buf == NULL) {
        return ENOMEM;
    }
    lck_mtx_lock(&tm->lock);
    err = switch_tmpfs_xattr_list(n, buf, len, &len);
    lck_mtx_unlock(&tm->lock);
    if (err == 0) {
        err = uiomove(buf, (int)len, ap->a_uio);
    }
    kfree_data(buf, len);
    return err;
}

int switch_tmpfs_vnop_pathconf(struct vnop_pathconf_args *ap)
{
    switch (ap->a_name) {
    case _PC_LINK_MAX:
        *ap->a_retval = 32767;
        return 0;
    case _PC_NAME_MAX:
        *ap->a_retval = SWITCH_TMPFS_MAX_NAME;
        return 0;
    case _PC_PATH_MAX:
        *ap->a_retval = MAXPATHLEN;
        return 0;
    case _PC_NO_TRUNC:
    case _PC_CASE_SENSITIVE:
    case _PC_CASE_PRESERVING:
        *ap->a_retval = 1;
        return 0;
    default:
        return EINVAL;
    }
}
