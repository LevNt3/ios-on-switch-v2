// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64X_JIT_POOL_H
#define SWITCH_A64X_JIT_POOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define A64X_JIT_SLAB_SIZE  (64u * 1024u)
#define A64X_JIT_SLAB_WORDS (A64X_JIT_SLAB_SIZE / 4u)
#define A64X_JIT_MAX_SLABS  4u
#define A64X_JIT_MAX_REACH  (120ull * 1024ull * 1024ull)
#define A64X_JIT_DEDUP_CAP  256u
#define A64X_JIT_DEDUP_WAYS 4u

struct a64x_jit_slab {
    uint64_t uva;
    uintptr_t kva;
    uint32_t cap_words;
    uint32_t used_words;
};

struct a64x_jit_dedup_entry {
    uint64_t pc;
    uint64_t stub_va;
    uint32_t insn;
    uint32_t nwords;
    bool used;
};

struct a64x_jit_pool_state {
    struct a64x_jit_slab slabs[A64X_JIT_MAX_SLABS];
    uint32_t nslabs;
    bool allocating;
    uint32_t dedup_evict;
    struct a64x_jit_dedup_entry dedup[A64X_JIT_DEDUP_CAP];
};

static inline bool a64x_jit_va_in_range(uint64_t from, uint64_t to)
{
    if (((from | to) & 3ull) != 0) {
        return false;
    }
    int64_t diff = (int64_t)(to - from);
    return diff >= -(int64_t)A64X_JIT_MAX_REACH && diff <= (int64_t)A64X_JIT_MAX_REACH;
}

static inline uint32_t a64x_jit_dedup_bucket(uint64_t pc, uint32_t insn)
{
    uint64_t h = (pc >> 2) ^ ((uint64_t)insn * 0x9E3779B97F4A7C15ull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    return (uint32_t)h & (A64X_JIT_DEDUP_CAP - A64X_JIT_DEDUP_WAYS);
}

static inline bool a64x_jit_pool_find_dedup(const struct a64x_jit_pool_state *st, uint64_t pc, uint32_t insn,
                                            uint64_t *stub_va_out, uint32_t *nwords_out)
{
    uint32_t base = a64x_jit_dedup_bucket(pc, insn);
    for (uint32_t i = 0; i < A64X_JIT_DEDUP_WAYS; i++) {
        const struct a64x_jit_dedup_entry *e = &st->dedup[base + i];
        if (e->used && e->pc == pc && e->insn == insn) {
            if (stub_va_out) {
                *stub_va_out = e->stub_va;
            }
            if (nwords_out) {
                *nwords_out = e->nwords;
            }
            return true;
        }
    }
    return false;
}

static inline void a64x_jit_pool_record_dedup(struct a64x_jit_pool_state *st, uint64_t pc, uint32_t insn,
                                              uint64_t stub_va, uint32_t nwords)
{
    uint32_t base = a64x_jit_dedup_bucket(pc, insn);
    uint32_t slot = base + (st->dedup_evict & (A64X_JIT_DEDUP_WAYS - 1u));
    for (uint32_t i = 0; i < A64X_JIT_DEDUP_WAYS; i++) {
        struct a64x_jit_dedup_entry *e = &st->dedup[base + i];
        if (!e->used || (e->pc == pc && e->insn == insn)) {
            slot = base + i;
            goto store;
        }
    }
    st->dedup_evict++;
store:
    st->dedup[slot].pc = pc;
    st->dedup[slot].stub_va = stub_va;
    st->dedup[slot].insn = insn;
    st->dedup[slot].nwords = nwords;
    st->dedup[slot].used = true;
}

static inline int a64x_jit_pool_find_slab(const struct a64x_jit_pool_state *st, uint64_t pc, uint32_t need_words)
{
    if (need_words == 0) {
        return -1;
    }
    for (uint32_t i = 0; i < st->nslabs; i++) {
        const struct a64x_jit_slab *s = &st->slabs[i];
        if (s->used_words > s->cap_words || need_words > s->cap_words - s->used_words) {
            continue;
        }
        uint64_t stub_va = s->uva + (uint64_t)s->used_words * 4ull;
        uint64_t stub_end = stub_va + (uint64_t)(need_words - 1u) * 4ull;
        if (a64x_jit_va_in_range(pc, stub_va) && a64x_jit_va_in_range(stub_end, pc + 4ull)) {
            return (int)i;
        }
    }
    return -1;
}

static inline bool a64x_jit_pool_add_slab(struct a64x_jit_pool_state *st, uint64_t uva, uintptr_t kva,
                                          uint32_t cap_words)
{
    if (st->nslabs >= A64X_JIT_MAX_SLABS || cap_words == 0) {
        return false;
    }
    struct a64x_jit_slab *s = &st->slabs[st->nslabs++];
    s->uva = uva;
    s->kva = kva;
    s->cap_words = cap_words;
    s->used_words = 0;
    return true;
}

static inline void a64x_jit_pool_search_window(uint64_t pc, uint64_t map_min, uint64_t map_max, uint64_t *lo_out,
                                               uint64_t *hi_out)
{
    uint64_t lo = pc > A64X_JIT_MAX_REACH ? pc - A64X_JIT_MAX_REACH : 0;
    uint64_t hi = (UINT64_MAX - pc) >= A64X_JIT_MAX_REACH ? pc + A64X_JIT_MAX_REACH : UINT64_MAX;
    if (lo < map_min) {
        lo = map_min;
    }
    if (hi > map_max) {
        hi = map_max;
    }
    *lo_out = lo;
    *hi_out = hi;
}

static inline uint64_t a64x_jit_pool_abs_diff(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

static inline bool a64x_jit_pool_gap_candidate(uint64_t pc, uint64_t gap_lo, uint64_t gap_hi, uint64_t win_lo,
                                               uint64_t win_hi, uint64_t size, uint64_t align, uint64_t *va_out)
{
    if (size == 0 || align == 0 || (align & (align - 1u)) != 0) {
        return false;
    }
    uint64_t lo = gap_lo > win_lo ? gap_lo : win_lo;
    uint64_t hi = gap_hi < win_hi ? gap_hi : win_hi;
    if (lo >= hi || hi - lo < size) {
        return false;
    }
    uint64_t mask = align - 1u;
    if (lo > UINT64_MAX - mask) {
        return false;
    }
    uint64_t first = (lo + mask) & ~mask;
    if (first > hi || hi - first < size) {
        return false;
    }
    uint64_t last = (hi - size) & ~mask;
    if (last < first) {
        return false;
    }
    uint64_t cand;
    if (pc <= first) {
        cand = first;
    } else if (pc >= last) {
        cand = last;
    } else {
        cand = (pc + mask) & ~mask;
        if (cand > last) {
            cand = last;
        }
    }
    if (!a64x_jit_va_in_range(pc, cand) || !a64x_jit_va_in_range(cand + size - 4ull, pc + 4ull)) {
        return false;
    }
    *va_out = cand;
    return true;
}

#endif /* SWITCH_A64X_JIT_POOL_H */
