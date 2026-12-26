// SPDX-License-Identifier: GPL-2.0-only
#include "app_prefetch_internal.h"

#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/param.h>
#include <sys/reboot.h>
#include <sys/vnode.h>

extern int unlink1(vfs_context_t, vnode_t, user_addr_t, enum uio_seg, int);

#define SWITCH_APP_PATH_MAX 96u

static bool g_app_dir_ready;

struct app_vnode_resolve_ctx {
    struct switch_app_raw_event *events;
    uint32_t count;
    uint64_t *file_ids;
    mount_t mount;
    uint32_t *stopping;
    uint8_t vol_idx;
};

static int app_resolve_vnode_cb(vnode_t vp, void *arg)
{
    struct app_vnode_resolve_ctx *r = (struct app_vnode_resolve_ctx *)arg;
    if (get_system_inshutdown() || os_atomic_load(r->stopping, acquire) != 0u) {
        return VNODE_RETURNED_DONE;
    }
    const uint32_t vid = vnode_vid(vp);
    uint64_t fid = 0u;
    bool queried = false;
    for (uint32_t i = 0; i < r->count; ++i) {
        if (r->file_ids[i] != 0u || r->events[i].ready == 0u || r->events[i].vol_idx != r->vol_idx ||
            r->events[i].vp != (const void *)vp || r->events[i].vid != vid) {
            continue;
        }
        if (!queried) {
            queried = true;
            struct switch_prefetch_file_meta meta = {0};
            (void)switch_prefetch_vnode_meta(vp, r->mount, 0u, vfs_context_kernel(), &fid, &meta);
        }
        if (fid == 0u) {
            break;
        }
        r->file_ids[i] = fid;
    }
    return VNODE_RETURNED;
}

uint32_t switch_app_store_resolve_events(struct switch_app_raw_event *events, uint32_t count, mount_t *mounts,
                                         const fsid_t *fsids, uint32_t *stopping, struct switch_app_run *out_runs)
{
    if (count == 0u || get_system_inshutdown() || os_atomic_load(stopping, acquire) != 0u) {
        return 0u;
    }
    uint64_t *fids = (uint64_t *)kalloc_data((size_t)count * sizeof(uint64_t), Z_WAITOK | Z_ZERO);
    if (fids == NULL) {
        return 0u;
    }
    bool touched[SWITCH_APP_PREFETCH_VOLUMES] = {false};
    for (uint32_t i = 0; i < count; ++i) {
        if (events[i].ready != 0u && events[i].vol_idx < SWITCH_APP_PREFETCH_VOLUMES) {
            touched[events[i].vol_idx] = true;
        }
    }
    for (uint32_t v = 0; v < SWITCH_APP_PREFETCH_VOLUMES && !get_system_inshutdown(); ++v) {
        mount_t busy_mp = touched[v] ? switch_prefetch_busy_mount(mounts[v], fsids[v]) : NULL;
        if (busy_mp != NULL) {
            struct app_vnode_resolve_ctx ctx = {events, count, fids, busy_mp, stopping, (uint8_t)v};
            (void)vnode_iterate(busy_mp, 0, app_resolve_vnode_cb, &ctx);
            vfs_unbusy(busy_mp);
        }
    }
    uint32_t resolved = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        if (fids[i] != 0u && switch_app_bytes_to_run(events[i].vol_idx, fids[i], events[i].offset, events[i].length,
                                                     &out_runs[resolved])) {
            ++resolved;
        }
    }
    kfree_data(fids, (size_t)count * sizeof(uint64_t));
    return resolved;
}

static bool app_ensure_dir(vfs_context_t ctx)
{
    if (g_app_dir_ready) {
        return true;
    }
    vnode_t dvp = NULLVP;
    if (vnode_lookup(SWITCH_APP_PROFILE_DIR, VNODE_LOOKUP_NOFOLLOW, &dvp, ctx) == 0) {
        g_app_dir_ready = vnode_isdir(dvp) != 0;
        vnode_put(dvp);
        return g_app_dir_ready;
    }
    struct nameidata nd;
    NDINIT(&nd, CREATE, OP_MKDIR, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(SWITCH_APP_PROFILE_DIR), ctx);
    if (namei(&nd) == 0) {
        if (nd.ni_vp == NULLVP && nd.ni_dvp != NULLVP) {
            struct vnode_attr va;
            VATTR_INIT(&va);
            VATTR_SET(&va, va_type, VDIR);
            VATTR_SET(&va, va_mode, 0755);
            VATTR_SET(&va, va_uid, 0);
            VATTR_SET(&va, va_gid, 0);
            vnode_t created = NULLVP;
            if (VNOP_MKDIR(nd.ni_dvp, &created, &nd.ni_cnd, &va, ctx) == 0 && created != NULLVP) {
                vnode_put(created);
                g_app_dir_ready = true;
            }
        } else if (nd.ni_vp != NULLVP) {
            g_app_dir_ready = vnode_isdir(nd.ni_vp) != 0;
            vnode_put(nd.ni_vp);
        }
        if (nd.ni_dvp != NULLVP) {
            vnode_put(nd.ni_dvp);
        }
        nameidone(&nd);
    }
    return g_app_dir_ready;
}

bool switch_app_store_load(uint64_t app_key, const struct switch_prefetch_header *vol_key,
                           struct switch_app_profile *out)
{
    char path[SWITCH_APP_PATH_MAX];
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (!switch_app_profile_path(app_key, path, sizeof(path)) ||
        vnode_open(path, FREAD | O_NOFOLLOW_ANY, 0, 0, &vp, ctx) != 0) {
        return false;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    bool ok = false;
    if (vnode_isreg(vp) && vnode_getattr(vp, &va, ctx) == 0 && VATTR_IS_SUPPORTED(&va, va_data_size) &&
        va.va_data_size >= sizeof(struct switch_app_profile_header) &&
        va.va_data_size <= SWITCH_APP_PROFILE_MAX_BYTES) {
        const size_t flen = (size_t)va.va_data_size;
        uint8_t *buf = (uint8_t *)kalloc_data(flen, Z_WAITOK);
        if (buf != NULL) {
            int resid = (int)flen;
            if (vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)flen, 0, UIO_SYSSPACE, IO_NOAUTH | IO_UNIT,
                        vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) == 0 &&
                resid == 0) {
                ok = switch_app_profile_decode(buf, flen, app_key, vol_key->root_uuid, vol_key->data_uuid, out);
            }
            kfree_data(buf, flen);
        }
    }
    (void)vnode_close(vp, FREAD, ctx);
    return ok;
}

bool switch_app_store_save(const struct switch_app_profile *prof, const struct switch_prefetch_header *vol_key,
                           uint32_t *stopping)
{
    vfs_context_t ctx = vfs_context_kernel();
    char path[SWITCH_APP_PATH_MAX], tmp_path[SWITCH_APP_PATH_MAX + 8];
    if (get_system_inshutdown() || os_atomic_load(stopping, acquire) != 0u || !app_ensure_dir(ctx) ||
        !switch_app_profile_path(prof->app_key, path, sizeof(path))) {
        return false;
    }
    const int tlen = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (tlen <= 0 || (size_t)tlen >= sizeof(tmp_path)) {
        return false;
    }
    uint8_t *wire = (uint8_t *)kalloc_data(SWITCH_APP_PROFILE_MAX_BYTES, Z_WAITOK);
    if (wire == NULL) {
        return false;
    }
    const size_t wlen =
        switch_app_profile_encode(prof, vol_key->root_uuid, vol_key->data_uuid, wire, SWITCH_APP_PROFILE_MAX_BYTES);
    vnode_t vp = NULLVP;
    int err =
        wlen == 0u ? EINVAL : vnode_open(tmp_path, O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW_ANY, 0644, 0, &vp, ctx);
    if (err == 0) {
        int resid = (int)wlen;
        err = vn_rdwr(UIO_WRITE, vp, (caddr_t)wire, (int)wlen, 0, UIO_SYSSPACE, IO_NOAUTH | IO_UNIT,
                      vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (err == 0 && resid != 0) {
            err = EIO;
        }
        if (err == 0) {
            err = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        }
        const int cerr = vnode_close(vp, FWRITE | FWASWRITTEN, ctx);
        if (err == 0) {
            err = cerr;
        }
        if (err == 0 && !get_system_inshutdown()) {
            err = switch_vfs_rename(tmp_path, path);
        }
        if (err != 0) {
            (void)unlink1(ctx, NULLVP, CAST_USER_ADDR_T(tmp_path), UIO_SYSSPACE, VNODE_REMOVE_NOFOLLOW_ANY);
        }
    }
    kfree_data(wire, SWITCH_APP_PROFILE_MAX_BYTES);
    return err == 0;
}
