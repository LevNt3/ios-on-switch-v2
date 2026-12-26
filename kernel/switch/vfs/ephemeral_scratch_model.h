// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_EPHEMERAL_SCRATCH_MODEL_H
#define SWITCH_EPHEMERAL_SCRATCH_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

#ifndef ENOATTR
#define ENOATTR 93
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_TMPFS_BLOCK_SIZE     4096u
#define SWITCH_TMPFS_MAX_NAME       255u
#define SWITCH_TMPFS_MAX_SYMLINK    1024u
#define SWITCH_TMPFS_MAX_NODES      4096u
#define SWITCH_TMPFS_MAX_XATTR_NAME 127u
#define SWITCH_TMPFS_MAX_XATTR_VAL  65536u
#define SWITCH_TMPFS_ROOT_INO       2ULL

enum switch_tmpfs_type {
    SWITCH_TMPFS_DIR = 1,
    SWITCH_TMPFS_REG = 2,
    SWITCH_TMPFS_LNK = 3,
    SWITCH_TMPFS_SOCK = 4,
    SWITCH_TMPFS_FIFO = 5,
};

struct switch_tmpfs_alloc {
    void *ctx;
    void *(*alloc)(void *ctx, size_t size);
    void (*free)(void *ctx, void *ptr, size_t size);
};

struct switch_tmpfs_xattr {
    struct switch_tmpfs_xattr *next;
    char *name;
    uint8_t *val;
    uint32_t val_len;
    uint16_t name_len;
};

struct switch_tmpfs_node;

struct switch_tmpfs_dirent {
    struct switch_tmpfs_dirent *next;
    char *name;
    struct switch_tmpfs_node *node;
    uint16_t name_len;
};

struct switch_tmpfs_node {
    uint64_t ino;
    uint8_t type;
    uint32_t mode, uid, gid, flags, nlink, refcount;
    int64_t atime_sec, atime_nsec, mtime_sec, mtime_nsec;
    int64_t ctime_sec, ctime_nsec, btime_sec, btime_nsec;
    uint64_t size;
    uint8_t **blocks;
    uint32_t block_cap, alloc_blocks;
    char *symlink;
    uint16_t symlink_len;
    struct switch_tmpfs_node *parent;
    struct switch_tmpfs_dirent *children;
    uint32_t child_count;
    struct switch_tmpfs_xattr *xattrs;
    void *vnode;
    uint32_t vnode_creating, vnode_waiters;
    struct switch_tmpfs_node *all_next, *all_prev;
};

struct switch_tmpfs_vol {
    struct switch_tmpfs_alloc mem;
    uint64_t max_bytes, used_bytes, peak_bytes;
    uint32_t max_nodes, node_count;
    uint64_t next_ino;
    struct switch_tmpfs_node *root;
    struct switch_tmpfs_node *all_nodes;
};

static inline bool switch_ephemeral_should_mount(uint32_t enabled_arg, uint32_t disabled_arg)
{
    return enabled_arg != 0u && disabled_arg == 0u;
}

static inline uint64_t switch_ephemeral_clamp_bytes(uint32_t mb_arg, bool has_arg, uint32_t default_mb, uint32_t min_mb,
                                                    uint32_t max_mb)
{
    uint32_t mb = has_arg ? mb_arg : default_mb;
    if (mb < min_mb) {
        mb = min_mb;
    }
    if (mb > max_mb) {
        mb = max_mb;
    }
    return (uint64_t)mb * 1024ULL * 1024ULL;
}

static inline void *switch_tmpfs_alloc_acct(struct switch_tmpfs_vol *vol, size_t size)
{
    if (size == 0u || size > vol->max_bytes || vol->used_bytes > vol->max_bytes - size) {
        return NULL;
    }
    void *p = vol->mem.alloc(vol->mem.ctx, size);
    if (p == NULL) {
        return NULL;
    }
    memset(p, 0, size);
    vol->used_bytes += size;
    if (vol->used_bytes > vol->peak_bytes) {
        vol->peak_bytes = vol->used_bytes;
    }
    return p;
}

static inline void switch_tmpfs_free_acct(struct switch_tmpfs_vol *vol, void *ptr, size_t size)
{
    if (ptr == NULL || size == 0u) {
        return;
    }
    vol->mem.free(vol->mem.ctx, ptr, size);
    vol->used_bytes = vol->used_bytes >= size ? vol->used_bytes - size : 0u;
}

static inline void switch_tmpfs_touch_times(struct switch_tmpfs_node *n, int64_t sec, int64_t nsec, bool m, bool c,
                                            bool a)
{
    if (m) {
        n->mtime_sec = sec;
        n->mtime_nsec = nsec;
    }
    if (c) {
        n->ctime_sec = sec;
        n->ctime_nsec = nsec;
    }
    if (a) {
        n->atime_sec = sec;
        n->atime_nsec = nsec;
    }
}

static inline void switch_tmpfs_node_free_payload(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n)
{
    if (n->blocks != NULL) {
        for (uint32_t i = 0; i < n->block_cap; ++i) {
            if (n->blocks[i] != NULL) {
                switch_tmpfs_free_acct(vol, n->blocks[i], SWITCH_TMPFS_BLOCK_SIZE);
                n->blocks[i] = NULL;
            }
        }
        switch_tmpfs_free_acct(vol, n->blocks, (size_t)n->block_cap * sizeof(uint8_t *));
        n->blocks = NULL;
        n->block_cap = 0u;
        n->alloc_blocks = 0u;
    }
    if (n->symlink != NULL) {
        switch_tmpfs_free_acct(vol, n->symlink, (size_t)n->symlink_len + 1u);
        n->symlink = NULL;
        n->symlink_len = 0u;
    }
    while (n->xattrs != NULL) {
        struct switch_tmpfs_xattr *xa = n->xattrs;
        n->xattrs = xa->next;
        if (xa->name != NULL) {
            switch_tmpfs_free_acct(vol, xa->name, (size_t)xa->name_len + 1u);
        }
        if (xa->val != NULL) {
            switch_tmpfs_free_acct(vol, xa->val, xa->val_len);
        }
        switch_tmpfs_free_acct(vol, xa, sizeof(*xa));
    }
}

static inline void switch_tmpfs_node_destroy(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n)
{
    if (n->all_prev != NULL) {
        n->all_prev->all_next = n->all_next;
    } else if (vol->all_nodes == n) {
        vol->all_nodes = n->all_next;
    }
    if (n->all_next != NULL) {
        n->all_next->all_prev = n->all_prev;
    }
    switch_tmpfs_node_free_payload(vol, n);
    if (vol->node_count > 0u) {
        --vol->node_count;
    }
    switch_tmpfs_free_acct(vol, n, sizeof(*n));
}

static inline void switch_tmpfs_node_retain(struct switch_tmpfs_node *n)
{
    if (n != NULL) {
        ++n->refcount;
    }
}

static inline void switch_tmpfs_node_release(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n)
{
    if (n == NULL) {
        return;
    }
    if (n->refcount > 0u) {
        --n->refcount;
    }
    if (n->nlink == 0u && n->refcount == 0u) {
        switch_tmpfs_node_destroy(vol, n);
    }
}

static inline struct switch_tmpfs_node *switch_tmpfs_node_alloc(struct switch_tmpfs_vol *vol, uint8_t type,
                                                                uint32_t mode, uint32_t uid, uint32_t gid, int64_t sec,
                                                                int64_t nsec)
{
    if (vol->node_count >= vol->max_nodes) {
        return NULL;
    }
    struct switch_tmpfs_node *n = (struct switch_tmpfs_node *)switch_tmpfs_alloc_acct(vol, sizeof(*n));
    if (n == NULL) {
        return NULL;
    }
    n->ino = vol->next_ino++;
    n->type = type;
    n->mode = mode & 07777u;
    n->uid = uid;
    n->gid = gid;
    n->atime_sec = n->mtime_sec = n->ctime_sec = n->btime_sec = sec;
    n->atime_nsec = n->mtime_nsec = n->ctime_nsec = n->btime_nsec = nsec;
    n->all_next = vol->all_nodes;
    if (vol->all_nodes != NULL) {
        vol->all_nodes->all_prev = n;
    }
    vol->all_nodes = n;
    ++vol->node_count;
    return n;
}

static inline int switch_tmpfs_vol_init(struct switch_tmpfs_vol *vol, struct switch_tmpfs_alloc mem, uint64_t max_bytes,
                                        uint32_t max_nodes, uint32_t root_mode, int64_t now_sec, int64_t now_nsec)
{
    memset(vol, 0, sizeof(*vol));
    vol->mem = mem;
    vol->max_bytes = max_bytes;
    vol->max_nodes = max_nodes;
    vol->next_ino = SWITCH_TMPFS_ROOT_INO;
    struct switch_tmpfs_node *root =
        switch_tmpfs_node_alloc(vol, SWITCH_TMPFS_DIR, root_mode, 0u, 0u, now_sec, now_nsec);
    if (root == NULL) {
        return ENOSPC;
    }
    root->parent = root;
    root->nlink = 2u;
    vol->root = root;
    return 0;
}

static inline void switch_tmpfs_vol_destroy(struct switch_tmpfs_vol *vol)
{
    for (struct switch_tmpfs_node *cur = vol->all_nodes; cur != NULL; cur = cur->all_next) {
        while (cur->children != NULL) {
            struct switch_tmpfs_dirent *de = cur->children;
            cur->children = de->next;
            switch_tmpfs_free_acct(vol, de->name, (size_t)de->name_len + 1u);
            switch_tmpfs_free_acct(vol, de, sizeof(*de));
        }
        cur->child_count = 0u;
    }
    while (vol->all_nodes != NULL) {
        switch_tmpfs_node_destroy(vol, vol->all_nodes);
    }
    vol->root = NULL;
}

static inline struct switch_tmpfs_node *switch_tmpfs_find_ino(struct switch_tmpfs_vol *vol, uint64_t ino)
{
    for (struct switch_tmpfs_node *n = vol->all_nodes; n != NULL; n = n->all_next) {
        if (n->ino == ino && n->nlink > 0u) {
            return n;
        }
    }
    return NULL;
}

static inline bool switch_tmpfs_name_valid(const char *name, size_t len)
{
    if (name == NULL || len == 0u || len > SWITCH_TMPFS_MAX_NAME || (len == 1u && name[0] == '.') ||
        (len == 2u && name[0] == '.' && name[1] == '.')) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (name[i] == '/' || name[i] == '\0') {
            return false;
        }
    }
    return true;
}

static inline struct switch_tmpfs_dirent *switch_tmpfs_find_dirent(struct switch_tmpfs_node *dir, const char *name,
                                                                   size_t len, struct switch_tmpfs_dirent ***prev_out)
{
    for (struct switch_tmpfs_dirent **pp = &dir->children; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->name_len == len && memcmp((*pp)->name, name, len) == 0) {
            if (prev_out != NULL) {
                *prev_out = pp;
            }
            return *pp;
        }
    }
    return NULL;
}

static inline struct switch_tmpfs_node *switch_tmpfs_lookup(struct switch_tmpfs_node *dir, const char *name, size_t len)
{
    if (dir == NULL || dir->type != SWITCH_TMPFS_DIR || name == NULL || len == 0u) {
        return NULL;
    }
    if (len == 1u && name[0] == '.') {
        return dir;
    }
    if (len == 2u && name[0] == '.' && name[1] == '.') {
        return dir->parent != NULL ? dir->parent : dir;
    }
    struct switch_tmpfs_dirent *de = switch_tmpfs_find_dirent(dir, name, len, NULL);
    return de != NULL ? de->node : NULL;
}

static inline int switch_tmpfs_dir_insert(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *dir, const char *name,
                                          size_t len, struct switch_tmpfs_node *child)
{
    struct switch_tmpfs_dirent *de = (struct switch_tmpfs_dirent *)switch_tmpfs_alloc_acct(vol, sizeof(*de));
    if (de == NULL) {
        return ENOSPC;
    }
    char *copy = (char *)switch_tmpfs_alloc_acct(vol, len + 1u);
    if (copy == NULL) {
        switch_tmpfs_free_acct(vol, de, sizeof(*de));
        return ENOSPC;
    }
    memcpy(copy, name, len);
    copy[len] = '\0';
    de->name = copy;
    de->name_len = (uint16_t)len;
    de->node = child;
    de->next = dir->children;
    dir->children = de;
    ++dir->child_count;
    return 0;
}

static inline int switch_tmpfs_create(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *dir, const char *name,
                                      size_t len, uint8_t type, uint32_t mode, uint32_t uid, uint32_t gid,
                                      const char *symlink_target, int64_t sec, int64_t nsec,
                                      struct switch_tmpfs_node **out_node)
{
    if (dir == NULL || dir->type != SWITCH_TMPFS_DIR) {
        return ENOTDIR;
    }
    if (len > SWITCH_TMPFS_MAX_NAME) {
        return ENAMETOOLONG;
    }
    if (!switch_tmpfs_name_valid(name, len)) {
        return EINVAL;
    }
    if (switch_tmpfs_find_dirent(dir, name, len, NULL) != NULL) {
        return EEXIST;
    }
    size_t slen = 0u;
    if (type == SWITCH_TMPFS_LNK) {
        if (symlink_target == NULL) {
            return EINVAL;
        }
        slen = strlen(symlink_target);
        if (slen == 0u || slen > SWITCH_TMPFS_MAX_SYMLINK) {
            return ENAMETOOLONG;
        }
    }
    struct switch_tmpfs_node *n = switch_tmpfs_node_alloc(vol, type, mode, uid, gid, sec, nsec);
    if (n == NULL) {
        return ENOSPC;
    }
    if (type == SWITCH_TMPFS_LNK) {
        n->symlink = (char *)switch_tmpfs_alloc_acct(vol, slen + 1u);
        if (n->symlink == NULL) {
            switch_tmpfs_node_destroy(vol, n);
            return ENOSPC;
        }
        memcpy(n->symlink, symlink_target, slen + 1u);
        n->symlink_len = (uint16_t)slen;
        n->size = slen;
    }
    const int err = switch_tmpfs_dir_insert(vol, dir, name, len, n);
    if (err != 0) {
        switch_tmpfs_node_destroy(vol, n);
        return err;
    }
    if (type == SWITCH_TMPFS_DIR) {
        n->parent = dir;
        n->nlink = 2u;
        ++dir->nlink;
    } else {
        n->nlink = 1u;
    }
    switch_tmpfs_touch_times(dir, sec, nsec, true, true, false);
    if (out_node != NULL) {
        *out_node = n;
    }
    return 0;
}

static inline int switch_tmpfs_link(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *dir, const char *name,
                                    size_t len, struct switch_tmpfs_node *target, int64_t sec, int64_t nsec)
{
    if (dir == NULL || dir->type != SWITCH_TMPFS_DIR) {
        return ENOTDIR;
    }
    if (target == NULL || target->type == SWITCH_TMPFS_DIR) {
        return EPERM;
    }
    if (len > SWITCH_TMPFS_MAX_NAME) {
        return ENAMETOOLONG;
    }
    if (!switch_tmpfs_name_valid(name, len)) {
        return EINVAL;
    }
    if (switch_tmpfs_find_dirent(dir, name, len, NULL) != NULL) {
        return EEXIST;
    }
    const int err = switch_tmpfs_dir_insert(vol, dir, name, len, target);
    if (err != 0) {
        return err;
    }
    ++target->nlink;
    switch_tmpfs_touch_times(target, sec, nsec, false, true, false);
    switch_tmpfs_touch_times(dir, sec, nsec, true, true, false);
    return 0;
}

static inline int switch_tmpfs_unlink(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *dir, const char *name,
                                      size_t len, bool is_rmdir, int64_t sec, int64_t nsec,
                                      struct switch_tmpfs_node **removed_out)
{
    if (removed_out != NULL) {
        *removed_out = NULL;
    }
    if (dir == NULL || dir->type != SWITCH_TMPFS_DIR) {
        return ENOTDIR;
    }
    if (!switch_tmpfs_name_valid(name, len)) {
        return EINVAL;
    }
    struct switch_tmpfs_dirent **prev = NULL;
    struct switch_tmpfs_dirent *de = switch_tmpfs_find_dirent(dir, name, len, &prev);
    if (de == NULL) {
        return ENOENT;
    }
    struct switch_tmpfs_node *n = de->node;
    if (is_rmdir) {
        if (n->type != SWITCH_TMPFS_DIR) {
            return ENOTDIR;
        }
        if (n->child_count != 0u) {
            return ENOTEMPTY;
        }
        if (n == vol->root) {
            return EBUSY;
        }
    } else if (n->type == SWITCH_TMPFS_DIR) {
        return EPERM;
    }
    *prev = de->next;
    --dir->child_count;
    switch_tmpfs_free_acct(vol, de->name, (size_t)de->name_len + 1u);
    switch_tmpfs_free_acct(vol, de, sizeof(*de));
    if (n->type == SWITCH_TMPFS_DIR) {
        n->nlink = 0u;
        if (dir->nlink > 2u) {
            --dir->nlink;
        }
    } else if (n->nlink > 0u) {
        --n->nlink;
    }
    switch_tmpfs_touch_times(dir, sec, nsec, true, true, false);
    switch_tmpfs_touch_times(n, sec, nsec, false, true, false);
    if (n->nlink == 0u && n->refcount == 0u) {
        switch_tmpfs_node_destroy(vol, n);
    } else if (removed_out != NULL) {
        *removed_out = n;
    }
    return 0;
}

static inline bool switch_tmpfs_is_ancestor(const struct switch_tmpfs_node *anc, const struct switch_tmpfs_node *cur)
{
    while (cur != NULL) {
        if (cur == anc) {
            return true;
        }
        if (cur->parent == cur) {
            break;
        }
        cur = cur->parent;
    }
    return false;
}

static inline int switch_tmpfs_rename(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *fdir, const char *fname,
                                      size_t flen, struct switch_tmpfs_node *tdir, const char *tname, size_t tlen,
                                      int64_t sec, int64_t nsec, struct switch_tmpfs_node **replaced_out)
{
    if (replaced_out != NULL) {
        *replaced_out = NULL;
    }
    if (fdir == NULL || tdir == NULL || fdir->type != SWITCH_TMPFS_DIR || tdir->type != SWITCH_TMPFS_DIR) {
        return ENOTDIR;
    }
    if (flen > SWITCH_TMPFS_MAX_NAME || tlen > SWITCH_TMPFS_MAX_NAME) {
        return ENAMETOOLONG;
    }
    if (!switch_tmpfs_name_valid(fname, flen) || !switch_tmpfs_name_valid(tname, tlen)) {
        return EINVAL;
    }
    struct switch_tmpfs_dirent **fprev = NULL, **tprev = NULL;
    struct switch_tmpfs_dirent *fde = switch_tmpfs_find_dirent(fdir, fname, flen, &fprev);
    if (fde == NULL) {
        return ENOENT;
    }
    struct switch_tmpfs_node *fnode = fde->node;
    struct switch_tmpfs_dirent *tde = switch_tmpfs_find_dirent(tdir, tname, tlen, &tprev);
    if (tde != NULL && tde->node == fnode) {
        return 0;
    }
    if (fnode->type == SWITCH_TMPFS_DIR && fdir != tdir && switch_tmpfs_is_ancestor(fnode, tdir)) {
        return EINVAL;
    }
    if (tde != NULL) {
        if (fnode->type == SWITCH_TMPFS_DIR && tde->node->type != SWITCH_TMPFS_DIR) {
            return ENOTDIR;
        }
        if (fnode->type != SWITCH_TMPFS_DIR && tde->node->type == SWITCH_TMPFS_DIR) {
            return EISDIR;
        }
        if (tde->node->type == SWITCH_TMPFS_DIR && tde->node->child_count != 0u) {
            return ENOTEMPTY;
        }
    }
    char *new_name = (char *)switch_tmpfs_alloc_acct(vol, tlen + 1u);
    if (new_name == NULL) {
        return ENOSPC;
    }
    memcpy(new_name, tname, tlen);
    new_name[tlen] = '\0';

    if (tde != NULL) {
        struct switch_tmpfs_node *tnode = tde->node;
        *tprev = tde->next;
        --tdir->child_count;
        switch_tmpfs_free_acct(vol, tde->name, (size_t)tde->name_len + 1u);
        switch_tmpfs_free_acct(vol, tde, sizeof(*tde));
        if (tnode->type == SWITCH_TMPFS_DIR) {
            tnode->nlink = 0u;
            if (tdir->nlink > 2u) {
                --tdir->nlink;
            }
        } else if (tnode->nlink > 0u) {
            --tnode->nlink;
        }
        if (tnode->nlink == 0u && tnode->refcount == 0u) {
            switch_tmpfs_node_destroy(vol, tnode);
        } else if (replaced_out != NULL) {
            *replaced_out = tnode;
        }
        fde = switch_tmpfs_find_dirent(fdir, fname, flen, &fprev);
    }
    *fprev = fde->next;
    --fdir->child_count;
    switch_tmpfs_free_acct(vol, fde->name, (size_t)fde->name_len + 1u);
    fde->name = new_name;
    fde->name_len = (uint16_t)tlen;
    fde->next = tdir->children;
    tdir->children = fde;
    ++tdir->child_count;
    if (fnode->type == SWITCH_TMPFS_DIR && fdir != tdir) {
        fnode->parent = tdir;
        if (fdir->nlink > 2u) {
            --fdir->nlink;
        }
        ++tdir->nlink;
    }
    switch_tmpfs_touch_times(fdir, sec, nsec, true, true, false);
    if (tdir != fdir) {
        switch_tmpfs_touch_times(tdir, sec, nsec, true, true, false);
    }
    switch_tmpfs_touch_times(fnode, sec, nsec, false, true, false);
    return 0;
}

#include "ephemeral_scratch_data.h"

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_EPHEMERAL_SCRATCH_MODEL_H */
