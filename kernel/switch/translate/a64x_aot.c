// SPDX-License-Identifier: GPL-2.0-only
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc_internal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <switch/a64x.h>
#include <switch/a64x_aot.h>
#include <switch/pretranslated.h>

#if CONFIG_A64X

extern lck_grp_t a64x_lck_grp;
static LCK_MTX_DECLARE(a64x_aot_lock, &a64x_lck_grp);
static struct a64x_aot_state *a64x_aot_st;
static int a64x_aot_waitq;

static struct a64x_aot_state *a64x_aot_state_ensure_locked(void)
{
    if (a64x_aot_st != NULL) {
        return a64x_aot_st;
    }
    lck_mtx_unlock(&a64x_aot_lock);
    struct a64x_aot_state *alloc = kalloc_data(sizeof(struct a64x_aot_state), Z_WAITOK | Z_ZERO);
    lck_mtx_lock(&a64x_aot_lock);
    if (a64x_aot_st == NULL) {
        a64x_aot_st = alloc;
    } else if (alloc != NULL) {
        kfree_data(alloc, sizeof(struct a64x_aot_state));
    }
    return a64x_aot_st;
}

static bool a64x_aot_vnode_attrs(struct vnode *vp, uint64_t expected_size, int64_t *mtime_sec, int64_t *mtime_nsec)
{
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_modify_time);
    if (vnode_getattr(vp, &va, vfs_context_kernel()) != 0 || !VATTR_ALL_SUPPORTED(&va)) {
        return false;
    }
    if (va.va_uid != 0 || (va.va_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return false;
    }
    if (va.va_data_size != expected_size) {
        return false;
    }
    *mtime_sec = (int64_t)va.va_modify_time.tv_sec;
    *mtime_nsec = (int64_t)va.va_modify_time.tv_nsec;
    return true;
}

struct vnode *a64x_aot_lookup_vnode(const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN], uint64_t expected_text_size)
{
    if (expected_text_size == 0 || expected_text_size > A64X_AOT_MAX_TEXT_BYTES) {
        return NULLVP;
    }
    uint64_t file_id = 0;
    int64_t want_sec = 0, want_nsec = 0;
    lck_mtx_lock(&a64x_aot_lock);
    if (a64x_aot_st != NULL) {
        struct a64x_aot_entry *e = a64x_aot_state_lookup(a64x_aot_st, orig_cdhash, expected_text_size);
        if (e != NULL) {
            file_id = e->data_file_id;
            want_sec = e->mtime_sec;
            want_nsec = e->mtime_nsec;
        }
    }
    lck_mtx_unlock(&a64x_aot_lock);
    if (file_id == 0) {
        return NULLVP;
    }

    struct vnode *aot_vp = NULLVP;
    int error = switch_pretranslated_data_vget(file_id, &aot_vp);
    if (error != 0 || aot_vp == NULLVP) {
        goto invalidate;
    }
    int64_t got_sec = 0, got_nsec = 0;
    if (!a64x_aot_vnode_attrs(aot_vp, expected_text_size, &got_sec, &got_nsec) || got_sec != want_sec ||
        got_nsec != want_nsec) {
        vnode_put(aot_vp);
        goto invalidate;
    }

    lck_mtx_lock(&a64x_aot_lock);
    if (a64x_aot_st != NULL) {
        a64x_aot_st->stats.hits++;
    }
    lck_mtx_unlock(&a64x_aot_lock);
    return aot_vp;

invalidate:
    lck_mtx_lock(&a64x_aot_lock);
    if (a64x_aot_st != NULL) {
        (void)a64x_aot_state_unregister(a64x_aot_st, orig_cdhash);
        a64x_aot_st->stats.invalidations++;
    }
    lck_mtx_unlock(&a64x_aot_lock);
    return NULLVP;
}

void a64x_aot_note_miss(struct vnode *vp, off_t slice_off)
{
    if (vp == NULLVP || slice_off < 0) {
        return;
    }
    const struct cs_blob *blob = ubc_cs_blob_get(vp, CPU_TYPE_ANY, CPU_SUBTYPE_ANY, slice_off);
    if (blob == NULL) {
        return;
    }
    uint8_t cdhash[A64X_AOT_CDHASH_LEN];
    memcpy(cdhash, blob->csb_cdhash, A64X_AOT_CDHASH_LEN);

    char *path = kalloc_data(A64X_AOT_PATH_MAX, Z_WAITOK);
    if (path == NULL) {
        return;
    }
    int path_len = (int)A64X_AOT_PATH_MAX;
    if (vn_getpath(vp, path, &path_len) != 0 || path[0] != '/') {
        kfree_data(path, A64X_AOT_PATH_MAX);
        return;
    }
    if (strncmp(path, "/private/var/Switch/aot-cache/", 30) == 0) {
        kfree_data(path, A64X_AOT_PATH_MAX);
        return;
    }

    bool wake = false;
    lck_mtx_lock(&a64x_aot_lock);
    struct a64x_aot_state *st = a64x_aot_state_ensure_locked();
    if (st != NULL) {
        st->stats.misses++;
        wake = a64x_aot_state_enqueue(st, cdhash, (uint64_t)slice_off, path);
    }
    if (wake) {
        wakeup(&a64x_aot_waitq);
    }
    lck_mtx_unlock(&a64x_aot_lock);
    kfree_data(path, A64X_AOT_PATH_MAX);
}

static int sysctl_a64x_aot_dequeue(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
                                   struct sysctl_req *req)
{
    if (kauth_cred_getuid(kauth_cred_get()) != 0) {
        return EPERM;
    }
    if (req->oldptr == USER_ADDR_NULL) {
        return SYSCTL_OUT(req, NULL, sizeof(struct a64x_aot_miss));
    }
    if (req->oldlen < sizeof(struct a64x_aot_miss)) {
        return ENOMEM;
    }
    struct a64x_aot_miss *miss = kalloc_type(struct a64x_aot_miss, Z_WAITOK | Z_ZERO);
    if (miss == NULL) {
        return ENOMEM;
    }

    lck_mtx_lock(&a64x_aot_lock);
    struct a64x_aot_state *st = a64x_aot_state_ensure_locked();
    if (st == NULL) {
        lck_mtx_unlock(&a64x_aot_lock);
        kfree_type(struct a64x_aot_miss, miss);
        return ENOMEM;
    }
    int error = 0;
    while (!a64x_aot_state_dequeue(st, miss)) {
        error = msleep(&a64x_aot_waitq, &a64x_aot_lock, PVFS | PCATCH, "a64x_aot", 0);
        if (error != 0) {
            break;
        }
    }
    lck_mtx_unlock(&a64x_aot_lock);

    if (error == 0) {
        error = SYSCTL_OUT(req, miss, sizeof(*miss));
    }
    kfree_type(struct a64x_aot_miss, miss);
    return error;
}

static int sysctl_a64x_aot_register(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
                                    struct sysctl_req *req)
{
    if (kauth_cred_getuid(kauth_cred_get()) != 0) {
        return EPERM;
    }
    if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(struct a64x_aot_reg_req)) {
        return EINVAL;
    }
    struct a64x_aot_reg_req reg_req;
    int error = SYSCTL_IN(req, &reg_req, sizeof(reg_req));
    if (error != 0) {
        return error;
    }

    if ((reg_req.flags & A64X_AOT_REG_UNREGISTER) != 0 || reg_req.data_file_id == 0) {
        lck_mtx_lock(&a64x_aot_lock);
        if (a64x_aot_st != NULL) {
            (void)a64x_aot_state_unregister(a64x_aot_st, reg_req.orig_cdhash);
        }
        lck_mtx_unlock(&a64x_aot_lock);
        return 0;
    }

    if (reg_req.text_size == 0 || reg_req.text_size > A64X_AOT_MAX_TEXT_BYTES) {
        return EINVAL;
    }
    struct vnode *aot_vp = NULLVP;
    error = switch_pretranslated_data_vget(reg_req.data_file_id, &aot_vp);
    if (error != 0 || aot_vp == NULLVP) {
        return error ? error : ENOENT;
    }
    int64_t mtime_sec = 0, mtime_nsec = 0;
    bool ok = a64x_aot_vnode_attrs(aot_vp, reg_req.text_size, &mtime_sec, &mtime_nsec);
    vnode_put(aot_vp);
    if (!ok) {
        return EPERM;
    }

    lck_mtx_lock(&a64x_aot_lock);
    struct a64x_aot_state *st = a64x_aot_state_ensure_locked();
    if (st == NULL) {
        lck_mtx_unlock(&a64x_aot_lock);
        return ENOMEM;
    }
    bool added = a64x_aot_state_register(st, reg_req.orig_cdhash, reg_req.data_file_id, reg_req.text_size, mtime_sec,
                                         mtime_nsec);
    lck_mtx_unlock(&a64x_aot_lock);
    return added ? 0 : EINVAL;
}

#if DEVELOPMENT || DEBUG
static int sysctl_a64x_aot_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
                                 struct sysctl_req *req)
{
    struct a64x_aot_stats snap = {0};
    lck_mtx_lock(&a64x_aot_lock);
    if (a64x_aot_st != NULL) {
        snap = a64x_aot_st->stats;
    }
    lck_mtx_unlock(&a64x_aot_lock);
    return SYSCTL_OUT(req, &snap, sizeof(snap));
}
#endif

SYSCTL_DECL(_kern_a64x);
SYSCTL_PROC(_kern_a64x, OID_AUTO, aot_dequeue, CTLTYPE_STRUCT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, 0, 0,
            sysctl_a64x_aot_dequeue, "S,a64x_aot_miss", "");
SYSCTL_PROC(_kern_a64x, OID_AUTO, aot_register, CTLTYPE_STRUCT | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_KERN, 0, 0,
            sysctl_a64x_aot_register, "S,a64x_aot_reg_req", "");
#if DEVELOPMENT || DEBUG
SYSCTL_PROC(_kern_a64x, OID_AUTO, aot_stats, CTLTYPE_STRUCT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, 0, 0,
            sysctl_a64x_aot_stats, "S,a64x_aot_stats", "");
#endif

#endif /* CONFIG_A64X */
