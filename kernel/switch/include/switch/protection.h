// SPDX-License-Identifier: GPL-2.0-only
/*
 * Content protection classes on iOS 27's Data volume (kernel/switch/vfs/protection.c), for the XNU 12377 hooks.
 */
#ifndef SWITCH_PROTECTION_H
#define SWITCH_PROTECTION_H

#include <sys/cdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct mount;
struct uio;
struct vnode;
struct vnode_attr;
struct vfs_context;

__BEGIN_DECLS

/* Before launchd, once Data is mounted at /private/var. */
void switch_protection_capture(void);

/* MNT_CPROTECT for the Data volume, else 0: or-ed into the f_flags statfs and getfsstat copy out. */
uint32_t switch_protection_mount_flags(struct mount *mp);

bool switch_protection_volume(struct vnode *vp);

/* F_GETPROTECTIONCLASS on the Data volume. */
int switch_protection_get(struct vnode *vp, int32_t *pclass, struct vfs_context *ctx);

/* F_SETPROTECTIONCLASS on a local writable volume without MNT_CPROTECT, after its authorization and MAC check. */
int switch_protection_set(struct vnode *vp, int32_t pclass, struct vfs_context *ctx);

/*
 * setattrlist on a volume without MNT_CPROTECT, between authorization and vnode_setattr: begin takes the class off vap
 * once the caller may write the file (F_SETPROTECTIONCLASS's right), end labels the vnode after vnode_setattr.
 */
int switch_protection_setattr_begin(struct vnode *vp, struct vnode_attr *vap, int32_t *pclass, struct vfs_context *ctx);
int switch_protection_setattr_end(struct vnode *vp, int32_t pclass, struct vfs_context *ctx);

/* ATTR_CMN_DATA_PROTECT_FLAGS on a local writable volume without MNT_CPROTECT, whatever the filesystem said. */
void switch_protection_getattr(struct mount *mp, struct vnode *vp, uint32_t commonattr, struct vnode_attr *vap,
                               struct vfs_context *ctx);

#define SWITCH_PROTECTION_BULK_INLINE 16u

struct switch_protection_bulk_fixup {
    uint64_t fileid;
    uint32_t offset;
    uint8_t isdir;
    uint8_t provisional;
};

struct switch_protection_bulk_pending {
    uint64_t fileid;
    uint32_t dp_offset;
    uint8_t isdir;
    uint8_t provisional;
    uint8_t state;
};

struct switch_protection_bulk_state {
    struct uio *auio;
    size_t initial_resid;
    size_t packed_bytes;
    struct switch_protection_bulk_fixup *overflow;
    uint32_t overflow_cap;
    uint32_t count;
    int slot;
    bool need_fallback;
    bool saw_indirect_uio;
    struct switch_protection_bulk_fixup inline_fixups[SWITCH_PROTECTION_BULK_INLINE];
};

/*
 * Native VNOP_GETATTRLISTBULK support for ATTR_CMN_DATA_PROTECT_FLAGS on Data: resolves unlabelled entries via
 * EF_NO_XATTRS and the inode class cache in-place, and patches uncached xattr-bearing entries post-VNOP.
 */
int switch_protection_bulk_begin(struct vnode *dvp, uint32_t commonattr, struct vnode_attr *vap, struct uio *auio,
                                 struct switch_protection_bulk_state *state);
void switch_protection_getattr_bulk(struct mount *mp, struct vnode *vp, int vtype, uint32_t commonattr,
                                    struct vnode_attr *vap, struct switch_protection_bulk_pending *pending);
void switch_protection_bulk_packed(struct uio *auio, size_t resid_before, size_t copy_size,
                                   const struct switch_protection_bulk_pending *pending);
int switch_protection_bulk_end(struct switch_protection_bulk_state *state, struct vnode *dvp, struct uio *auio,
                               uint64_t user_buf, size_t buffer_size, int error, int count, struct vfs_context *ctx);

/* vn_create: take the class a create asks for off vap before the filesystem sees it, then label the new vnode. */
int switch_protection_create_begin(struct vnode *dvp, struct vnode_attr *vap, int32_t *pclass);
int switch_protection_create_end(struct vnode *dvp, struct vnode *vp, int32_t pclass, struct vfs_context *ctx);

/* listxattr and flistxattr: vn_listxattr without the label. */
int switch_protection_listxattr(struct vnode *vp, struct uio *uio, size_t *size, int options, struct vfs_context *ctx);

/* O_DP_GETRAWENCRYPTED on the Data volume: clear FENCRYPTED since there are no per-file keys on disk. */
int switch_protection_open_mode(struct vnode *vp, int fmode);

#define SWITCH_APFSIOC_VOLUME_CLASSKB_OP        0x80284a5au
#define SWITCH_APFSIOC_CLASSKB_OP_WAIT_LOCKED   4u
#define SWITCH_APFSIOC_CLASSKB_OP_WAIT_UNLOCKED 5u

static inline bool switch_protection_fsctl_decide(bool on_data, unsigned long cmd, bool has_data, uint32_t op,
                                                  int enotsup, int einval, int *error)
{
    if (!on_data || cmd != SWITCH_APFSIOC_VOLUME_CLASSKB_OP) {
        return false;
    }
    if (!has_data) {
        *error = einval;
        return true;
    }
    *error = op == SWITCH_APFSIOC_CLASSKB_OP_WAIT_UNLOCKED ? 0 : enotsup;
    return true;
}

static inline bool switch_protection_bg_access_decide(bool on_data, int *error)
{
    if (!on_data) {
        return false;
    }
    *error = 0;
    return true;
}

/* APFSIOC_VOLUME_CLASSKB_OP ('J' 90) on the Data volume: unlocked immediately, lock waits unsupported. */
bool switch_protection_fsctl(struct vnode *vp, unsigned long cmd, const void *data, int *error);

/* F_ASSERT_BG_ACCESS / F_RELEASE_BG_ACCESS on the Data volume after platform-binary, regular-file and read checks. */
bool switch_protection_bg_access(struct vnode *vp, int *error);

__END_DECLS

#endif /* SWITCH_PROTECTION_H */
