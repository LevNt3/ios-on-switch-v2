// SPDX-License-Identifier: GPL-2.0-only
/* A saved list's identity key (the cryptex images and volumes it was recorded on) and its loader, for the boot list
 * and the user list alike. */
#include "prefetch_internal.h"

#include <kern/kalloc.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>

static const char *const k_cryptex_images[SWITCH_PREFETCH_CRYPTEX_COUNT] = {
    SWITCH_SYSTEM_CRYPTEX_IMAGE,
    SWITCH_APP_CRYPTEX_IMAGE,
};

static bool switch_prefetch_mount_uuid(mount_t mp, fsid_t fsid, const char *pinned_uuid_str, uint8_t out[16],
                                       vfs_context_t ctx)
{
    mount_t busy_mp = switch_prefetch_busy_mount(mp, fsid);
    if (busy_mp != NULL) {
        struct vfs_attr vfa;
        VFSATTR_INIT(&vfa);
        VFSATTR_WANTED(&vfa, f_uuid);
        const bool ok = vfs_getattr(busy_mp, &vfa, ctx) == 0 && VFSATTR_IS_SUPPORTED(&vfa, f_uuid) &&
                        !switch_prefetch_uuid_is_zero(vfa.f_uuid);
        vfs_unbusy(busy_mp);
        if (ok) {
            memcpy(out, vfa.f_uuid, 16u);
            return true;
        }
    }
    return pinned_uuid_str != NULL && switch_prefetch_parse_uuid(pinned_uuid_str, out) &&
           !switch_prefetch_uuid_is_zero(out);
}

bool switch_prefetch_expected_key(struct switch_prefetch_header *key)
{
    memset(key, 0, sizeof(*key));
    memcpy(key->magic, SWITCH_PREFETCH_LIST_V3_MAGIC, 8);
    key->version = SWITCH_PREFETCH_LIST_VERSION;
    key->header_bytes = sizeof(*key);
    vfs_context_t ctx = vfs_context_kernel();
    for (unsigned i = 0; i < SWITCH_PREFETCH_CRYPTEX_COUNT; ++i) {
        vnode_t vp = NULLVP;
        if (vnode_open(k_cryptex_images[i], FREAD | O_NOFOLLOW_ANY, 0, 0, &vp, ctx) != 0) {
            return false;
        }
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_data_size);
        VATTR_WANTED(&va, va_fileid);
        VATTR_WANTED(&va, va_modify_time);
        const bool ok = vnode_isreg(vp) && vnode_getattr(vp, &va, ctx) == 0 && VATTR_IS_SUPPORTED(&va, va_data_size) &&
                        VATTR_IS_SUPPORTED(&va, va_fileid) && VATTR_IS_SUPPORTED(&va, va_modify_time);
        vnode_close(vp, FREAD, ctx);
        if (!ok) {
            return false;
        }
        key->images[i].bytes = va.va_data_size;
        key->images[i].file_id = va.va_fileid;
        key->images[i].mtime_sec = va.va_modify_time.tv_sec;
        key->images[i].mtime_nsec = va.va_modify_time.tv_nsec;
    }
    mount_t mounts[SWITCH_PREFETCH_VOLUME_COUNT];
    const fsid_t *fsids = NULL;
    switch_prefetch_mounts(mounts, &fsids);
    if (!switch_prefetch_mount_uuid(mounts[SWITCH_PREFETCH_VOL_ROOT], fsids[SWITCH_PREFETCH_VOL_ROOT],
                                    SWITCH_OS_VOLUME_UUID, key->root_uuid, ctx)) {
        return false;
    }
    if (!switch_prefetch_mount_uuid(mounts[SWITCH_PREFETCH_VOL_DATA], fsids[SWITCH_PREFETCH_VOL_DATA], NULL,
                                    key->data_uuid, ctx)) {
        return false;
    }
    return true;
}

static int switch_prefetch_read_all(vnode_t vp, void *buf, size_t len, off_t offset, vfs_context_t ctx)
{
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        const size_t remain = len - done;
        const int chunk = remain > (1u << 20) ? (int)(1u << 20) : (int)remain;
        int resid = chunk;
        const int err = vn_rdwr(UIO_READ, vp, (caddr_t)(dst + done), chunk, offset + (off_t)done, UIO_SYSSPACE,
                                IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (err != 0) {
            return err;
        }
        if (resid != 0) {
            return EIO;
        }
        done += (size_t)chunk;
    }
    return 0;
}

struct switch_prefetch_run *switch_prefetch_load_list(const char *path, const struct switch_prefetch_header *expected,
                                                      uint32_t *count_out, size_t *alloc_bytes_out,
                                                      const char **why_out)
{
    *count_out = 0;
    *alloc_bytes_out = 0;
    *why_out = "absent";
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    if (vnode_open(path, FREAD | O_NOFOLLOW_ANY, 0, 0, &vp, ctx) != 0) {
        return NULL;
    }
    struct switch_prefetch_run *runs = NULL;
    size_t body_bytes = 0;
    const char *why = NULL;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    struct switch_prefetch_header header;
    char magic[8];
    if (!vnode_isreg(vp) || vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        why = "not a regular file";
    } else if (va.va_data_size < 8u) {
        why = "too short";
    } else if (switch_prefetch_read_all(vp, magic, sizeof(magic), 0, ctx) != 0) {
        why = "read failed";
    } else if (memcmp(magic, SWITCH_PREFETCH_LIST_V2_MAGIC, 8) == 0) {
        why = "another format";
    } else if (va.va_data_size < sizeof(header)) {
        why = "too short";
    } else if (switch_prefetch_read_all(vp, &header, sizeof(header), 0, ctx) != 0) {
        why = "read failed";
    } else if ((why = switch_prefetch_header_refusal(&header, expected, SWITCH_PREFETCH_MAX_RUNS)) != NULL) {
    } else if (va.va_data_size != sizeof(header) + (size_t)header.runs * sizeof(struct switch_prefetch_run)) {
        why = "torn (short list)";
    } else {
        body_bytes = (size_t)header.runs * sizeof(struct switch_prefetch_run);
        runs = (struct switch_prefetch_run *)kalloc_data(body_bytes, Z_WAITOK);
        if (runs == NULL) {
            why = "no memory";
        } else if (switch_prefetch_read_all(vp, runs, body_bytes, (off_t)sizeof(header), ctx) != 0) {
            why = "read failed";
        }
    }
    vnode_close(vp, FREAD, ctx);
    if (why == NULL) {
        why = switch_prefetch_validate_runs(&header, runs, body_bytes);
    }
    if (why != NULL) {
        if (runs != NULL) {
            kfree_data(runs, body_bytes);
        }
        *why_out = why;
        return NULL;
    }
    *count_out = header.runs;
    *alloc_bytes_out = body_bytes;
    *why_out = NULL;
    return runs;
}
