// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_READAHEAD_POLICY_H
#define SWITCH_READAHEAD_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Portable mirrors of VM_BEHAVIOR_* constants from mach/vm_behavior.h. */
#define SWITCH_RA_BEHAVIOR_DEFAULT    0
#define SWITCH_RA_BEHAVIOR_RANDOM     1
#define SWITCH_RA_BEHAVIOR_SEQUENTIAL 2
#define SWITCH_RA_BEHAVIOR_RSEQNTL    3

#define SWITCH_RA_RDONLY_DEFAULT_KB 64u
#define SWITCH_RA_RDONLY_MAX_BYTES  (128u * 1024u)

static inline uint32_t switch_readahead_clamp_bytes(uint32_t kb, uint32_t page_size)
{
    if (kb == 0 || page_size == 0) {
        return 0;
    }
    uint64_t bytes = (uint64_t)kb * 1024ULL;
    if (bytes > SWITCH_RA_RDONLY_MAX_BYTES) {
        bytes = SWITCH_RA_RDONLY_MAX_BYTES;
    }
    bytes = (bytes + (uint64_t)page_size - 1ULL) & ~((uint64_t)page_size - 1ULL);
    if (bytes > SWITCH_RA_RDONLY_MAX_BYTES) {
        bytes = SWITCH_RA_RDONLY_MAX_BYTES & ~((uint64_t)page_size - 1ULL);
    }
    return (uint32_t)bytes;
}

/*
 * Computes the desired [out_lo, out_hi) cluster window for an immutable (MNT_RDONLY)
 * external vnode demand fault under SD-card command-latency physics.
 *
 * XNU's default 32 KiB preheat_min_bytes splits 16 KiB look-behind + 0 KiB look-ahead
 * at PAGE_SIZE == 16 KiB, stalling sequential cold faults at 16 KiB/cmd whenever the
 * prior page is resident. Widening MNT_RDONLY faults to 64 KiB (128 KiB once warm or
 * sequential) amortizes the ~600 us SD command overhead without bridging resident pages
 * or violating memory-pressure / throttle limits (enforced by switch_cluster_grow).
 */
static inline bool switch_readahead_rdonly_window(uint64_t orig_start, uint64_t cur_start, uint64_t cur_length,
                                                  int32_t sequential_run, bool sequential_reverse, uint32_t pages_used,
                                                  uint32_t pages_created, int behavior, uint32_t page_size,
                                                  uint32_t base_bytes, uint64_t *out_lo, uint64_t *out_hi)
{
    if (base_bytes <= page_size || page_size == 0 || behavior == SWITCH_RA_BEHAVIOR_RANDOM) {
        return false;
    }

    const bool warm = behavior == SWITCH_RA_BEHAVIOR_SEQUENTIAL || behavior == SWITCH_RA_BEHAVIOR_RSEQNTL ||
                      (uint32_t)(sequential_run > 0 ? sequential_run : 0) >= 2u * page_size ||
                      (pages_created >= 8u && (uint64_t)pages_used * 2ULL >= (uint64_t)pages_created);

    uint64_t target = base_bytes;
    if (warm) {
        target = (uint64_t)base_bytes * 2ULL;
        if (target > SWITCH_RA_RDONLY_MAX_BYTES) {
            target = SWITCH_RA_RDONLY_MAX_BYTES;
        }
    }
    if (cur_length >= target) {
        return false;
    }

    const uint64_t cur_end = cur_start + cur_length;
    uint64_t lo, hi;

    if (behavior == SWITCH_RA_BEHAVIOR_RSEQNTL ||
        (behavior == SWITCH_RA_BEHAVIOR_DEFAULT && sequential_reverse &&
         (uint32_t)(sequential_run > 0 ? sequential_run : 0) >= 2u * page_size)) {
        const uint64_t fault_end = orig_start + page_size;
        hi = (cur_end > fault_end) ? cur_end : fault_end;
        lo = (hi > target) ? (hi - target) : 0ULL;
        if (lo > cur_start) {
            lo = cur_start;
        }
    } else if (behavior == SWITCH_RA_BEHAVIOR_SEQUENTIAL ||
               (sequential_run >= (int32_t)page_size && !sequential_reverse) ||
               (cur_start == orig_start && cur_length == page_size && orig_start > 0)) {
        lo = cur_start;
        const uint64_t forward_end = orig_start + target;
        hi = (cur_end > forward_end) ? cur_end : forward_end;
    } else {
        const uint64_t block_lo = orig_start - (orig_start % target);
        lo = (cur_start < block_lo) ? cur_start : block_lo;
        const uint64_t block_hi = lo + target;
        hi = (cur_end > block_hi) ? cur_end : block_hi;
    }

    if (lo == cur_start && hi == cur_end) {
        return false;
    }
    *out_lo = lo;
    *out_hi = hi;
    return true;
}

static inline int switch_readahead_vfs_initial_pages(bool is_rdonly, int max_prefetch_pages, uint32_t page_size,
                                                     uint32_t base_bytes)
{
    if (!is_rdonly || page_size == 0 || base_bytes <= page_size || max_prefetch_pages <= 1) {
        return 1;
    }
    int pages = (int)(base_bytes / page_size);
    if (pages < 1) {
        pages = 1;
    }
    if (pages > max_prefetch_pages) {
        pages = max_prefetch_pages;
    }
    return pages;
}

#ifdef KERNEL

uint32_t switch_readahead_rdonly_base_bytes(void);

#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_READAHEAD_POLICY_H */
