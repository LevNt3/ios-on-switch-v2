// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_VM_LAZY_COW_BOUNDS_H
#define SWITCH_VM_LAZY_COW_BOUNDS_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Lockless seqlock-guarded [min_addr, max_addr) bounding box of all active
 * deferred COW ranges (and any in-flight materialization) for a vm_map.
 * Odd or changing seq causes readers to conservatively return true and fall
 * back to the locked path, so lockless checks never produce false negatives.
 */
struct switch_vm_lazy_rw_bounds {
    uint64_t seq;
    uint64_t min_addr;
    uint64_t max_addr;
};

static inline void switch_vm_lazy_rw_bounds_reset(struct switch_vm_lazy_rw_bounds *b)
{
    __atomic_store_n(&b->seq, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&b->min_addr, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&b->max_addr, 0u, __ATOMIC_RELAXED);
}

static inline void switch_vm_lazy_rw_bounds_publish(struct switch_vm_lazy_rw_bounds *b, uint64_t min_addr,
                                                    uint64_t max_addr)
{
    const uint64_t seq = __atomic_load_n(&b->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&b->seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&b->min_addr, min_addr, __ATOMIC_RELAXED);
    __atomic_store_n(&b->max_addr, max_addr, __ATOMIC_RELAXED);
    __atomic_store_n(&b->seq, seq + 2u, __ATOMIC_RELEASE);
}

static inline bool switch_vm_lazy_rw_bounds_is_active(const struct switch_vm_lazy_rw_bounds *b)
{
    const uint64_t s1 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect((s1 & 1u) != 0u, 0)) {
        return true;
    }
    const uint64_t lo = __atomic_load_n(&b->min_addr, __ATOMIC_RELAXED);
    const uint64_t hi = __atomic_load_n(&b->max_addr, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t s2 = __atomic_load_n(&b->seq, __ATOMIC_RELAXED);
    if (__builtin_expect(s1 != s2, 0)) {
        return true;
    }
    return lo < hi;
}

static inline bool switch_vm_lazy_rw_bounds_may_overlap(const struct switch_vm_lazy_rw_bounds *b, uint64_t start,
                                                        uint64_t end)
{
    if (start >= end) {
        return false;
    }
    const uint64_t s1 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect((s1 & 1u) != 0u, 0)) {
        return true;
    }
    const uint64_t lo = __atomic_load_n(&b->min_addr, __ATOMIC_RELAXED);
    const uint64_t hi = __atomic_load_n(&b->max_addr, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t s2 = __atomic_load_n(&b->seq, __ATOMIC_RELAXED);
    if (__builtin_expect(s1 != s2, 0)) {
        return true;
    }
    if (lo >= hi) {
        return false;
    }
    return start < hi && end > lo;
}

static inline bool switch_vm_lazy_rw_bounds_may_contain(const struct switch_vm_lazy_rw_bounds *b, uint64_t addr)
{
    const uint64_t s1 = __atomic_load_n(&b->seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect((s1 & 1u) != 0u, 0)) {
        return true;
    }
    const uint64_t lo = __atomic_load_n(&b->min_addr, __ATOMIC_RELAXED);
    const uint64_t hi = __atomic_load_n(&b->max_addr, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t s2 = __atomic_load_n(&b->seq, __ATOMIC_RELAXED);
    if (__builtin_expect(s1 != s2, 0)) {
        return true;
    }
    return addr >= lo && addr < hi;
}

#endif
