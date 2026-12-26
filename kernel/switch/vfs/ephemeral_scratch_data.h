// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_EPHEMERAL_SCRATCH_DATA_H
#define SWITCH_EPHEMERAL_SCRATCH_DATA_H

/* Included by ephemeral_scratch_model.h: regular-file page I/O and extended attributes. */

static inline int switch_tmpfs_ensure_block_cap(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n,
                                                uint32_t needed_blocks)
{
    if (needed_blocks <= n->block_cap) {
        return 0;
    }
    uint32_t new_cap = n->block_cap == 0u ? 4u : n->block_cap;
    while (new_cap < needed_blocks) {
        if (new_cap > (UINT32_MAX / 2u)) {
            return ENOSPC;
        }
        new_cap *= 2u;
    }
    uint8_t **arr = (uint8_t **)switch_tmpfs_alloc_acct(vol, (size_t)new_cap * sizeof(uint8_t *));
    if (arr == NULL) {
        return ENOSPC;
    }
    if (n->blocks != NULL) {
        memcpy(arr, n->blocks, (size_t)n->block_cap * sizeof(uint8_t *));
        switch_tmpfs_free_acct(vol, n->blocks, (size_t)n->block_cap * sizeof(uint8_t *));
    }
    n->blocks = arr;
    n->block_cap = new_cap;
    return 0;
}

static inline int switch_tmpfs_truncate(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n, uint64_t new_size,
                                        int64_t sec, int64_t nsec)
{
    if (n == NULL || n->type != SWITCH_TMPFS_REG) {
        return EINVAL;
    }
    if (new_size > vol->max_bytes) {
        return ENOSPC;
    }
    if (new_size < n->size) {
        const uint32_t keep = (uint32_t)((new_size + SWITCH_TMPFS_BLOCK_SIZE - 1u) / SWITCH_TMPFS_BLOCK_SIZE);
        for (uint32_t i = keep; i < n->block_cap; ++i) {
            if (n->blocks[i] != NULL) {
                switch_tmpfs_free_acct(vol, n->blocks[i], SWITCH_TMPFS_BLOCK_SIZE);
                n->blocks[i] = NULL;
                if (n->alloc_blocks > 0u) {
                    --n->alloc_blocks;
                }
            }
        }
        const uint32_t tail = (uint32_t)(new_size % SWITCH_TMPFS_BLOCK_SIZE);
        if (tail != 0u && keep > 0u && keep <= n->block_cap && n->blocks[keep - 1u] != NULL) {
            memset(n->blocks[keep - 1u] + tail, 0, SWITCH_TMPFS_BLOCK_SIZE - tail);
        }
        if (new_size == 0u && n->blocks != NULL) {
            switch_tmpfs_free_acct(vol, n->blocks, (size_t)n->block_cap * sizeof(uint8_t *));
            n->blocks = NULL;
            n->block_cap = 0u;
        }
    }
    n->size = new_size;
    switch_tmpfs_touch_times(n, sec, nsec, true, true, false);
    return 0;
}

static inline int switch_tmpfs_read(const struct switch_tmpfs_node *n, uint64_t offset, uint8_t *dst, size_t len,
                                    size_t *out_read)
{
    if (out_read != NULL) {
        *out_read = 0u;
    }
    if (n == NULL || n->type != SWITCH_TMPFS_REG) {
        return EINVAL;
    }
    if (offset >= n->size || len == 0u) {
        return 0;
    }
    const uint64_t avail = n->size - offset;
    const size_t todo = (uint64_t)len > avail ? (size_t)avail : len;
    size_t done = 0u;
    while (done < todo) {
        const uint64_t pos = offset + done;
        const uint32_t blk = (uint32_t)(pos / SWITCH_TMPFS_BLOCK_SIZE);
        const uint32_t boff = (uint32_t)(pos % SWITCH_TMPFS_BLOCK_SIZE);
        size_t chunk = SWITCH_TMPFS_BLOCK_SIZE - boff;
        if (chunk > todo - done) {
            chunk = todo - done;
        }
        if (blk < n->block_cap && n->blocks[blk] != NULL) {
            memcpy(dst + done, n->blocks[blk] + boff, chunk);
        } else {
            memset(dst + done, 0, chunk);
        }
        done += chunk;
    }
    if (out_read != NULL) {
        *out_read = done;
    }
    return 0;
}

/* Writes up to `len` bytes; sets *out_written to bytes actually written and returns ENOSPC if capped mid-write. */
static inline int switch_tmpfs_write(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n, uint64_t offset,
                                     const uint8_t *src, size_t len, int64_t sec, int64_t nsec, size_t *out_written)
{
    if (out_written != NULL) {
        *out_written = 0u;
    }
    if (n == NULL || n->type != SWITCH_TMPFS_REG) {
        return EINVAL;
    }
    if (len == 0u) {
        return 0;
    }
    if (offset > vol->max_bytes || len > vol->max_bytes - offset) {
        return ENOSPC;
    }
    const uint32_t needed = (uint32_t)((offset + len + SWITCH_TMPFS_BLOCK_SIZE - 1u) / SWITCH_TMPFS_BLOCK_SIZE);
    const int cap_err = switch_tmpfs_ensure_block_cap(vol, n, needed);
    if (cap_err != 0) {
        return cap_err;
    }
    size_t done = 0u;
    int err = 0;
    while (done < len) {
        const uint64_t pos = offset + done;
        const uint32_t blk = (uint32_t)(pos / SWITCH_TMPFS_BLOCK_SIZE);
        const uint32_t boff = (uint32_t)(pos % SWITCH_TMPFS_BLOCK_SIZE);
        size_t chunk = SWITCH_TMPFS_BLOCK_SIZE - boff;
        if (chunk > len - done) {
            chunk = len - done;
        }
        if (n->blocks[blk] == NULL) {
            uint8_t *page = (uint8_t *)switch_tmpfs_alloc_acct(vol, SWITCH_TMPFS_BLOCK_SIZE);
            if (page == NULL) {
                err = ENOSPC;
                break;
            }
            n->blocks[blk] = page;
            ++n->alloc_blocks;
        }
        memcpy(n->blocks[blk] + boff, src + done, chunk);
        done += chunk;
    }
    if (done > 0u) {
        if (offset + done > n->size) {
            n->size = offset + done;
        }
        switch_tmpfs_touch_times(n, sec, nsec, true, true, false);
    }
    if (out_written != NULL) {
        *out_written = done;
    }
    return err;
}

static inline int switch_tmpfs_xattr_get(const struct switch_tmpfs_node *n, const char *name, uint8_t *dst, size_t cap,
                                         size_t *out_len)
{
    if (n == NULL || name == NULL) {
        return EINVAL;
    }
    const size_t nlen = strlen(name);
    for (const struct switch_tmpfs_xattr *xa = n->xattrs; xa != NULL; xa = xa->next) {
        if (xa->name_len == nlen && memcmp(xa->name, name, nlen) == 0) {
            if (out_len != NULL) {
                *out_len = xa->val_len;
            }
            if (dst == NULL) {
                return 0;
            }
            if (cap < xa->val_len) {
                return ERANGE;
            }
            if (xa->val_len > 0u) {
                memcpy(dst, xa->val, xa->val_len);
            }
            return 0;
        }
    }
    return ENOATTR;
}

static inline int switch_tmpfs_xattr_set(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n, const char *name,
                                         const uint8_t *val, size_t val_len, bool create_only, bool replace_only)
{
    if (n == NULL || name == NULL) {
        return EINVAL;
    }
    const size_t nlen = strlen(name);
    if (nlen == 0u || nlen > SWITCH_TMPFS_MAX_XATTR_NAME) {
        return EINVAL;
    }
    if (val_len > SWITCH_TMPFS_MAX_XATTR_VAL) {
        return E2BIG;
    }
    struct switch_tmpfs_xattr *found = NULL;
    for (struct switch_tmpfs_xattr *xa = n->xattrs; xa != NULL; xa = xa->next) {
        if (xa->name_len == nlen && memcmp(xa->name, name, nlen) == 0) {
            found = xa;
            break;
        }
    }
    if (found != NULL && create_only) {
        return EEXIST;
    }
    if (found == NULL && replace_only) {
        return ENOATTR;
    }
    uint8_t *val_copy = NULL;
    if (val_len > 0u) {
        val_copy = (uint8_t *)switch_tmpfs_alloc_acct(vol, val_len);
        if (val_copy == NULL) {
            return ENOSPC;
        }
        memcpy(val_copy, val, val_len);
    }
    if (found != NULL) {
        if (found->val != NULL) {
            switch_tmpfs_free_acct(vol, found->val, found->val_len);
        }
        found->val = val_copy;
        found->val_len = (uint32_t)val_len;
        return 0;
    }
    struct switch_tmpfs_xattr *xa = (struct switch_tmpfs_xattr *)switch_tmpfs_alloc_acct(vol, sizeof(*xa));
    if (xa == NULL) {
        switch_tmpfs_free_acct(vol, val_copy, val_len);
        return ENOSPC;
    }
    char *name_copy = (char *)switch_tmpfs_alloc_acct(vol, nlen + 1u);
    if (name_copy == NULL) {
        switch_tmpfs_free_acct(vol, xa, sizeof(*xa));
        switch_tmpfs_free_acct(vol, val_copy, val_len);
        return ENOSPC;
    }
    memcpy(name_copy, name, nlen + 1u);
    xa->name = name_copy;
    xa->name_len = (uint16_t)nlen;
    xa->val = val_copy;
    xa->val_len = (uint32_t)val_len;
    xa->next = n->xattrs;
    n->xattrs = xa;
    return 0;
}

static inline int switch_tmpfs_xattr_remove(struct switch_tmpfs_vol *vol, struct switch_tmpfs_node *n, const char *name)
{
    if (n == NULL || name == NULL) {
        return EINVAL;
    }
    const size_t nlen = strlen(name);
    for (struct switch_tmpfs_xattr **pp = &n->xattrs; *pp != NULL; pp = &(*pp)->next) {
        struct switch_tmpfs_xattr *xa = *pp;
        if (xa->name_len == nlen && memcmp(xa->name, name, nlen) == 0) {
            *pp = xa->next;
            switch_tmpfs_free_acct(vol, xa->name, (size_t)xa->name_len + 1u);
            if (xa->val != NULL) {
                switch_tmpfs_free_acct(vol, xa->val, xa->val_len);
            }
            switch_tmpfs_free_acct(vol, xa, sizeof(*xa));
            return 0;
        }
    }
    return ENOATTR;
}

static inline int switch_tmpfs_xattr_list(const struct switch_tmpfs_node *n, char *dst, size_t cap, size_t *out_len)
{
    if (n == NULL) {
        return EINVAL;
    }
    size_t list_bytes = 0u;
    for (const struct switch_tmpfs_xattr *xa = n->xattrs; xa != NULL; xa = xa->next) {
        list_bytes += (size_t)xa->name_len + 1u;
    }
    if (out_len != NULL) {
        *out_len = list_bytes;
    }
    if (dst == NULL) {
        return 0;
    }
    if (cap < list_bytes) {
        return ERANGE;
    }
    size_t off = 0u;
    for (const struct switch_tmpfs_xattr *xa = n->xattrs; xa != NULL; xa = xa->next) {
        memcpy(dst + off, xa->name, (size_t)xa->name_len + 1u);
        off += (size_t)xa->name_len + 1u;
    }
    return 0;
}

#endif /* SWITCH_EPHEMERAL_SCRATCH_DATA_H */
