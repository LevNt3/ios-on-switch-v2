// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_BOOTSTRAP_CACHE_H
#define SWITCH_BOOTSTRAP_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SWITCH_BOOTSTRAP_CACHE_SIZE   2048u
#define SWITCH_BOOTSTRAP_CACHE_SHARDS 16u

#define SWITCH_BS_CACHE_MEMBER_KNOWN 0x01u
#define SWITCH_BS_CACHE_MEMBER       0x02u
#define SWITCH_BS_CACHE_APP_KNOWN    0x04u
#define SWITCH_BS_CACHE_APP          0x08u
#define SWITCH_BS_CACHE_ALIAS_KNOWN  0x10u
#define SWITCH_BS_CACHE_ALIAS        0x20u

struct switch_bootstrap_cache_slot {
    uint32_t seq;
    uint32_t vid;
    uintptr_t vp;
    uint64_t tree_gen;
    uint8_t state;
};

static inline uint32_t switch_bootstrap_cache_index(uintptr_t vp)
{
    return (uint32_t)(((vp >> 8) ^ (vp >> 19)) & (SWITCH_BOOTSTRAP_CACHE_SIZE - 1u));
}

static inline uint32_t switch_bootstrap_cache_shard_index(uint32_t idx)
{
    return idx & (SWITCH_BOOTSTRAP_CACHE_SHARDS - 1u);
}

static inline bool switch_bootstrap_cache_read(const struct switch_bootstrap_cache_slot *slots,
                                               const uint64_t *tree_gen, uintptr_t vp, uint32_t vid, uint8_t *state_out)
{
    const uint64_t cur_tree_gen = __atomic_load_n(tree_gen, __ATOMIC_ACQUIRE);
    const struct switch_bootstrap_cache_slot *slot = &slots[switch_bootstrap_cache_index(vp)];
    const uint32_t seq1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if ((seq1 & 1u) != 0u) {
        return false;
    }
    const uintptr_t cached_vp = __atomic_load_n(&slot->vp, __ATOMIC_RELAXED);
    const uint32_t cached_vid = __atomic_load_n(&slot->vid, __ATOMIC_RELAXED);
    const uint64_t cached_gen = __atomic_load_n(&slot->tree_gen, __ATOMIC_RELAXED);
    const uint8_t state = __atomic_load_n(&slot->state, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&slot->seq, __ATOMIC_RELAXED) != seq1 || cached_vp != vp || cached_vid != vid ||
        cached_gen != cur_tree_gen || state == 0u) {
        return false;
    }
    *state_out = state;
    return true;
}

static inline void switch_bootstrap_cache_write_locked(struct switch_bootstrap_cache_slot *slot, uintptr_t vp,
                                                       uint32_t vid, uint64_t tree_gen, uint8_t state)
{
    uint8_t merged = state;
    if (merged != 0u && slot->vp == vp && slot->vid == vid && slot->tree_gen == tree_gen) {
        merged |= slot->state;
    }
    const uint32_t seq = slot->seq;
    __atomic_store_n(&slot->seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&slot->vp, vp, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->vid, vid, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->tree_gen, tree_gen, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->state, merged, __ATOMIC_RELAXED);
    __atomic_store_n(&slot->seq, seq + 2u, __ATOMIC_RELEASE);
}

static inline void switch_bootstrap_cache_evict_locked(struct switch_bootstrap_cache_slot *slot, uintptr_t vp,
                                                       uint32_t vid)
{
    if (slot->vp == vp && slot->vid == vid) {
        switch_bootstrap_cache_write_locked(slot, 0, 0, 0, 0);
    }
}

#endif
