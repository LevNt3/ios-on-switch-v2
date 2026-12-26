// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64X_CACHE_H
#define SWITCH_A64X_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A64X_CACHE_CAP       64u
#define A64X_CACHE_MAX_BYTES (16u * 1024u * 1024u)

struct a64x_cache_key {
    uintptr_t vnode_tag;
    uint32_t vid;
    uint32_t map_flags;
    int64_t slice_off;
    uint64_t text_off;
    uint64_t text_size;
    int64_t stub_delta;
    uint64_t file_size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t ctime_sec;
    int64_t ctime_nsec;
};

struct a64x_cache_slot {
    bool used;
    struct a64x_cache_key key;
    void *value;
    size_t bytes;
    uint64_t lru;
};

struct a64x_cache_table {
    uint64_t clock;
    uint32_t count;
    size_t total_bytes;
    struct a64x_cache_slot slots[A64X_CACHE_CAP];
};

static inline bool a64x_cache_key_equal(const struct a64x_cache_key *a, const struct a64x_cache_key *b)
{
    return a->vnode_tag == b->vnode_tag && a->vid == b->vid && a->map_flags == b->map_flags &&
           a->slice_off == b->slice_off && a->text_off == b->text_off && a->text_size == b->text_size &&
           a->stub_delta == b->stub_delta && a->file_size == b->file_size && a->mtime_sec == b->mtime_sec &&
           a->mtime_nsec == b->mtime_nsec && a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec;
}

static inline void *a64x_cache_lookup(struct a64x_cache_table *c, const struct a64x_cache_key *key)
{
    for (uint32_t i = 0; i < A64X_CACHE_CAP; i++) {
        if (c->slots[i].used && a64x_cache_key_equal(&c->slots[i].key, key)) {
            c->slots[i].lru = ++c->clock;
            return c->slots[i].value;
        }
    }
    return NULL;
}

/*
 * Inserts (key, value, bytes) into the bounded LRU cache.
 * - If key already exists (race), returns the existing value and does not store `value`.
 * - If bytes > max_bytes, does not cache and returns `value`.
 * - Otherwise evicts LRU entries into evicted_out[0..*evicted_count) until count < A64X_CACHE_CAP
 *   and total_bytes + bytes <= max_bytes, stores `value`, sets *inserted = true, and returns `value`.
 * Callers release evicted entries outside the cache lock.
 */
static inline void *a64x_cache_insert(struct a64x_cache_table *c, const struct a64x_cache_key *key, void *value,
                                      size_t bytes, size_t max_bytes, void **evicted_out, uint32_t *evicted_count,
                                      bool *inserted)
{
    *evicted_count = 0;
    *inserted = false;

    void *existing = a64x_cache_lookup(c, key);
    if (existing != NULL) {
        return existing;
    }
    if (bytes > max_bytes) {
        return value;
    }

    while (c->count >= A64X_CACHE_CAP || c->total_bytes + bytes > max_bytes) {
        uint32_t victim = A64X_CACHE_CAP;
        for (uint32_t i = 0; i < A64X_CACHE_CAP; i++) {
            if (!c->slots[i].used) {
                continue;
            }
            if (victim == A64X_CACHE_CAP || c->slots[i].lru < c->slots[victim].lru) {
                victim = i;
            }
        }
        if (victim == A64X_CACHE_CAP) {
            break;
        }
        if (evicted_out != NULL) {
            evicted_out[*evicted_count] = c->slots[victim].value;
        }
        (*evicted_count)++;
        c->total_bytes -= c->slots[victim].bytes;
        c->count--;
        c->slots[victim].used = false;
        c->slots[victim].value = NULL;
        c->slots[victim].bytes = 0;
    }

    for (uint32_t i = 0; i < A64X_CACHE_CAP; i++) {
        if (!c->slots[i].used) {
            c->slots[i].used = true;
            c->slots[i].key = *key;
            c->slots[i].value = value;
            c->slots[i].bytes = bytes;
            c->slots[i].lru = ++c->clock;
            c->count++;
            c->total_bytes += bytes;
            *inserted = true;
            return value;
        }
    }
    return value;
}

#ifdef __cplusplus
}
#endif

#endif
