// SPDX-License-Identifier: GPL-2.0-only
/*
 * The decisions behind iOS 27's content protection labels (kernel/switch/vfs/protection.c). Plain C, without kernel
 * types, so kernel/tests runs them on the host.
 */
#ifndef SWITCH_PROTECTION_RULES_H
#define SWITCH_PROTECTION_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* sys/content_protection.h's values; protection.c checks that they agree. */
#define SWITCH_PROTECTION_DEFAULT  (-1)
#define SWITCH_PROTECTION_DIR_NONE 0
#define SWITCH_PROTECTION_C        3
#define SWITCH_PROTECTION_D        4

/* xattr_protected's namespace: userland can neither read, set, remove nor (listxattr hides it) see the label. */
#define SWITCH_PROTECTION_XATTR "com.apple.system.switch.protection-class"

/*
 * The class of a vnode without a label. One older than the epoch was made before labelling began and reads as every
 * vnode did then, D. APFS gives each new inode the volume's next object id (apfs_next_obj_id, never reused; a hard link
 * keeps its inode's), so a vnode at or after the epoch was made since, and reads as a new one does on an iPad.
 */
static inline int32_t switch_protection_unlabelled(bool isdir, bool known_id, uint64_t fileid, uint64_t epoch)
{
    if (known_id && fileid < epoch) {
        return SWITCH_PROTECTION_D;
    }
    return isdir ? SWITCH_PROTECTION_DIR_NONE : SWITCH_PROTECTION_C;
}

/*
 * The label a new vnode needs: the class its create asked for, else its labelled directory's (a directory without a
 * class gives a file none). SWITCH_PROTECTION_DEFAULT when it reads right unlabelled.
 */
static inline int32_t switch_protection_created_label(bool isdir, int32_t requested, bool parent_labelled,
                                                      int32_t parent)
{
    int32_t pclass = requested;
    if (pclass == SWITCH_PROTECTION_DEFAULT && parent_labelled && (isdir || parent != SWITCH_PROTECTION_DIR_NONE)) {
        pclass = parent;
    }
    if (pclass == switch_protection_unlabelled(isdir, false, 0, 0)) {
        return SWITCH_PROTECTION_DEFAULT;
    }
    return pclass;
}

/* Takes name out of a listxattr buffer of NUL-terminated names; the buffer's new length. */
static inline size_t switch_protection_hide(char *names, size_t length, const char *name)
{
    const size_t size = strlen(name) + 1;
    for (size_t at = 0; at < length;) {
        const char *end = (const char *)memchr(names + at, '\0', length - at);
        const size_t entry = end != NULL ? (size_t)(end - (names + at)) + 1 : length - at;
        if (entry == size && memcmp(names + at, name, size) == 0) {
            memmove(names + at, names + at + entry, length - at - entry);
            return length - entry;
        }
        at += entry;
    }
    return length;
}

#define SWITCH_PROTECTION_INO_CACHE_SIZE   2048u
#define SWITCH_PROTECTION_INO_CACHE_SHARDS 16u
#define SWITCH_PROT_CLASS_MASK             0x07u
#define SWITCH_PROT_CLASS_KNOWN            0x20u
#define SWITCH_PROT_LABELLED               0x40u
#define SWITCH_PROT_LABEL_KNOWN            0x80u

struct switch_protection_ino_slot {
    uint32_t seq;
    uint8_t state;
    uint64_t fileid;
};

static inline uint32_t switch_protection_ino_index(uint64_t fileid)
{
    return (uint32_t)((fileid ^ (fileid >> 11) ^ (fileid >> 22)) & (SWITCH_PROTECTION_INO_CACHE_SIZE - 1u));
}

static inline uint32_t switch_protection_ino_shard_index(uint32_t idx)
{
    return idx & (SWITCH_PROTECTION_INO_CACHE_SHARDS - 1u);
}

static inline bool switch_protection_ino_read(const struct switch_protection_ino_slot *slots, uint64_t fileid,
                                              uint8_t *state_out)
{
    const struct switch_protection_ino_slot *slot = &slots[switch_protection_ino_index(fileid)];
    const uint32_t seq1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if ((seq1 & 1u) != 0u) {
        return false;
    }
    const uint64_t cached_id = __atomic_load_n(&slot->fileid, __ATOMIC_RELAXED);
    const uint8_t state = __atomic_load_n(&slot->state, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&slot->seq, __ATOMIC_RELAXED) != seq1 || cached_id != fileid ||
        (state & SWITCH_PROT_CLASS_KNOWN) == 0u) {
        return false;
    }
    *state_out = state;
    return true;
}

static inline void switch_protection_ino_write_locked(struct switch_protection_ino_slot *slot, uint64_t fileid,
                                                      uint8_t state)
{
    const uint32_t seq = slot->seq;
    __atomic_store_n(&slot->seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&slot->fileid, fileid, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->state, state, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->seq, seq + 2u, __ATOMIC_RELEASE);
}

enum switch_protection_bulk_action {
    SWITCH_PROTECTION_BULK_RESOLVED = 0,
    SWITCH_PROTECTION_BULK_FIXUP = 1,
    SWITCH_PROTECTION_BULK_FALLBACK = 2,
};

static inline enum switch_protection_bulk_action
switch_protection_bulk_decide(bool on_data, bool isreg, bool isdir, bool has_fileid, uint64_t fileid, uint64_t epoch,
                              bool has_no_xattrs, bool cache_hit, int32_t cached_class, int32_t *pclass_out)
{
    if (!on_data || (!isreg && !isdir)) {
        *pclass_out = SWITCH_PROTECTION_D;
        return SWITCH_PROTECTION_BULK_RESOLVED;
    }
    if (has_no_xattrs) {
        if (!has_fileid) {
            return SWITCH_PROTECTION_BULK_FALLBACK;
        }
        *pclass_out = switch_protection_unlabelled(isdir, true, fileid, epoch);
        return SWITCH_PROTECTION_BULK_RESOLVED;
    }
    if (cache_hit) {
        *pclass_out = cached_class;
        return SWITCH_PROTECTION_BULK_RESOLVED;
    }
    if (!has_fileid) {
        return SWITCH_PROTECTION_BULK_FALLBACK;
    }
    *pclass_out = switch_protection_unlabelled(isdir, true, fileid, epoch);
    return SWITCH_PROTECTION_BULK_FIXUP;
}

#endif /* SWITCH_PROTECTION_RULES_H */
