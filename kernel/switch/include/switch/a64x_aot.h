// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64X_AOT_H
#define SWITCH_A64X_AOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define A64X_AOT_CDHASH_LEN     20u
#define A64X_AOT_PATH_MAX       1024u
#define A64X_AOT_QUEUE_CAP      128u
#define A64X_AOT_TABLE_CAP      2048u
#define A64X_AOT_RECENT_CAP     256u
#define A64X_AOT_MAX_TEXT_BYTES (256ull * 1024ull * 1024ull)

#define A64X_AOT_REG_UNREGISTER 1u

struct a64x_aot_miss {
    uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN];
    uint32_t reserved;
    uint64_t slice_off;
    char path[A64X_AOT_PATH_MAX];
};

struct a64x_aot_reg_req {
    uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN];
    uint32_t flags;
    uint64_t data_file_id;
    uint64_t text_size;
};

struct a64x_aot_stats {
    uint64_t hits;
    uint64_t misses;
    uint64_t queued;
    uint64_t registered;
    uint64_t invalidations;
};

struct a64x_aot_entry {
    uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN];
    uint32_t pad;
    uint64_t data_file_id;
    uint64_t text_size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint64_t gen;
    bool used;
};

struct a64x_aot_recent {
    uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN];
    bool used;
};

struct a64x_aot_state {
    struct a64x_aot_entry entries[A64X_AOT_TABLE_CAP];
    uint32_t entry_count;
    uint64_t gen_clock;
    struct a64x_aot_miss queue[A64X_AOT_QUEUE_CAP];
    uint32_t q_head;
    uint32_t q_tail;
    uint32_t q_count;
    struct a64x_aot_recent recent[A64X_AOT_RECENT_CAP];
    uint32_t recent_next;
    struct a64x_aot_stats stats;
};

static inline bool a64x_aot_cdhash_eq(const uint8_t a[A64X_AOT_CDHASH_LEN], const uint8_t b[A64X_AOT_CDHASH_LEN])
{
    return memcmp(a, b, A64X_AOT_CDHASH_LEN) == 0;
}

static inline uint32_t a64x_aot_hash_cdhash(const uint8_t cdhash[A64X_AOT_CDHASH_LEN])
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < A64X_AOT_CDHASH_LEN; i++) {
        h ^= cdhash[i];
        h *= 0x100000001B3ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}

static inline struct a64x_aot_entry *a64x_aot_state_find(struct a64x_aot_state *st,
                                                         const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN])
{
    uint32_t mask = A64X_AOT_TABLE_CAP - 1u;
    uint32_t start = a64x_aot_hash_cdhash(orig_cdhash) & mask;
    for (uint32_t step = 0; step < A64X_AOT_TABLE_CAP; step++) {
        struct a64x_aot_entry *e = &st->entries[(start + step) & mask];
        if (e->used && a64x_aot_cdhash_eq(e->orig_cdhash, orig_cdhash)) {
            return e;
        }
    }
    return NULL;
}

static inline struct a64x_aot_entry *a64x_aot_state_lookup(struct a64x_aot_state *st,
                                                           const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN],
                                                           uint64_t expected_text_size)
{
    struct a64x_aot_entry *e = a64x_aot_state_find(st, orig_cdhash);
    if (e == NULL || e->text_size != expected_text_size) {
        return NULL;
    }
    e->gen = ++st->gen_clock;
    return e;
}

static inline void a64x_aot_state_clear_recent(struct a64x_aot_state *st,
                                               const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN])
{
    for (uint32_t i = 0; i < A64X_AOT_RECENT_CAP; i++) {
        if (st->recent[i].used && a64x_aot_cdhash_eq(st->recent[i].orig_cdhash, orig_cdhash)) {
            st->recent[i].used = false;
        }
    }
}

static inline bool a64x_aot_state_register(struct a64x_aot_state *st, const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN],
                                           uint64_t data_file_id, uint64_t text_size, int64_t mtime_sec,
                                           int64_t mtime_nsec)
{
    if (data_file_id == 0 || text_size == 0 || text_size > A64X_AOT_MAX_TEXT_BYTES) {
        return false;
    }
    struct a64x_aot_entry *slot = a64x_aot_state_find(st, orig_cdhash);
    if (slot == NULL) {
        uint32_t mask = A64X_AOT_TABLE_CAP - 1u;
        uint32_t start = a64x_aot_hash_cdhash(orig_cdhash) & mask;
        struct a64x_aot_entry *oldest = NULL;
        for (uint32_t step = 0; step < A64X_AOT_TABLE_CAP; step++) {
            struct a64x_aot_entry *cand = &st->entries[(start + step) & mask];
            if (!cand->used) {
                slot = cand;
                st->entry_count++;
                break;
            }
            if (oldest == NULL || cand->gen < oldest->gen) {
                oldest = cand;
            }
        }
        if (slot == NULL) {
            slot = oldest;
        }
    }
    memcpy(slot->orig_cdhash, orig_cdhash, A64X_AOT_CDHASH_LEN);
    slot->data_file_id = data_file_id;
    slot->text_size = text_size;
    slot->mtime_sec = mtime_sec;
    slot->mtime_nsec = mtime_nsec;
    slot->gen = ++st->gen_clock;
    slot->used = true;
    st->stats.registered = st->entry_count;
    a64x_aot_state_clear_recent(st, orig_cdhash);
    return true;
}

static inline bool a64x_aot_state_unregister(struct a64x_aot_state *st, const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN])
{
    struct a64x_aot_entry *slot = a64x_aot_state_find(st, orig_cdhash);
    if (slot == NULL) {
        return false;
    }
    slot->used = false;
    if (st->entry_count > 0) {
        st->entry_count--;
    }
    st->stats.registered = st->entry_count;
    a64x_aot_state_clear_recent(st, orig_cdhash);
    return true;
}

static inline bool a64x_aot_state_enqueue(struct a64x_aot_state *st, const uint8_t orig_cdhash[A64X_AOT_CDHASH_LEN],
                                          uint64_t slice_off, const char *path)
{
    if (path == NULL || path[0] != '/') {
        return false;
    }
    size_t len = strlen(path);
    if (len == 0 || len >= A64X_AOT_PATH_MAX) {
        return false;
    }
    if (a64x_aot_state_find(st, orig_cdhash) != NULL) {
        return false;
    }
    for (uint32_t i = 0; i < A64X_AOT_RECENT_CAP; i++) {
        if (st->recent[i].used && a64x_aot_cdhash_eq(st->recent[i].orig_cdhash, orig_cdhash)) {
            return false;
        }
    }
    if (st->q_count >= A64X_AOT_QUEUE_CAP) {
        return false;
    }
    struct a64x_aot_miss *dst = &st->queue[st->q_tail];
    memcpy(dst->orig_cdhash, orig_cdhash, A64X_AOT_CDHASH_LEN);
    dst->reserved = 0;
    dst->slice_off = slice_off;
    memcpy(dst->path, path, len + 1u);
    st->q_tail = (st->q_tail + 1u) & (A64X_AOT_QUEUE_CAP - 1u);
    st->q_count++;
    st->stats.queued = st->q_count;

    uint32_t ridx = st->recent_next++ & (A64X_AOT_RECENT_CAP - 1u);
    memcpy(st->recent[ridx].orig_cdhash, orig_cdhash, A64X_AOT_CDHASH_LEN);
    st->recent[ridx].used = true;
    return true;
}

static inline bool a64x_aot_state_dequeue(struct a64x_aot_state *st, struct a64x_aot_miss *out)
{
    if (st->q_count == 0) {
        return false;
    }
    if (out != NULL) {
        *out = st->queue[st->q_head];
    }
    st->q_head = (st->q_head + 1u) & (A64X_AOT_QUEUE_CAP - 1u);
    st->q_count--;
    st->stats.queued = st->q_count;
    return true;
}

#endif /* SWITCH_A64X_AOT_H */
