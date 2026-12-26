// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_PMAP_TLB_BATCH_MAX_ASIDS 16u

typedef enum switch_pmap_tlb_action {
    SWITCH_TLB_SKIP = 0,
    SWITCH_TLB_VA = 1,
    SWITCH_TLB_ASID = 2,
    SWITCH_TLB_ALL = 3,
} switch_pmap_tlb_action_t;

struct switch_pmap_tlb_batch {
    uint16_t asids[SWITCH_PMAP_TLB_BATCH_MAX_ASIDS];
    uint16_t counts[SWITCH_PMAP_TLB_BATCH_MAX_ASIDS];
    uint8_t nasids;
    uint16_t global_pages;
    uint16_t overflow_pages;
    bool flushed_all;
};

static inline void switch_pmap_tlb_batch_init(struct switch_pmap_tlb_batch *batch)
{
    batch->nasids = 0u;
    batch->global_pages = 0u;
    batch->overflow_pages = 0u;
    batch->flushed_all = false;
}

static inline switch_pmap_tlb_action_t switch_pmap_tlb_batch_record(struct switch_pmap_tlb_batch *batch,
                                                                    uint16_t hw_asid, bool is_global, uint32_t hw_pages,
                                                                    uint32_t user_threshold, uint32_t global_threshold)
{
    if (batch->flushed_all || hw_pages == 0u) {
        return SWITCH_TLB_SKIP;
    }

    if (is_global || hw_asid == 0u) {
        const uint64_t total = (uint64_t)batch->global_pages + (uint64_t)hw_pages;
        if (total > (uint64_t)global_threshold) {
            batch->global_pages = UINT16_MAX;
            batch->flushed_all = true;
            return SWITCH_TLB_ALL;
        }
        batch->global_pages = (total < UINT16_MAX) ? (uint16_t)total : (uint16_t)(UINT16_MAX - 1u);
        return SWITCH_TLB_VA;
    }

    for (uint8_t i = 0u; i < batch->nasids; ++i) {
        if (batch->asids[i] != hw_asid) {
            continue;
        }
        if (batch->counts[i] == UINT16_MAX) {
            return SWITCH_TLB_SKIP;
        }
        const uint64_t total = (uint64_t)batch->counts[i] + (uint64_t)hw_pages;
        if (total > (uint64_t)user_threshold) {
            batch->counts[i] = UINT16_MAX;
            return SWITCH_TLB_ASID;
        }
        batch->counts[i] = (total < UINT16_MAX) ? (uint16_t)total : (uint16_t)(UINT16_MAX - 1u);
        return SWITCH_TLB_VA;
    }

    if (batch->nasids < SWITCH_PMAP_TLB_BATCH_MAX_ASIDS) {
        const uint8_t slot = batch->nasids++;
        batch->asids[slot] = hw_asid;
        if ((uint64_t)hw_pages > (uint64_t)user_threshold) {
            batch->counts[slot] = UINT16_MAX;
            return SWITCH_TLB_ASID;
        }
        batch->counts[slot] = (hw_pages < UINT16_MAX) ? (uint16_t)hw_pages : (uint16_t)(UINT16_MAX - 1u);
        return SWITCH_TLB_VA;
    }

    const uint64_t total = (uint64_t)batch->overflow_pages + (uint64_t)hw_pages;
    if (total > (uint64_t)global_threshold) {
        batch->overflow_pages = UINT16_MAX;
        batch->flushed_all = true;
        return SWITCH_TLB_ALL;
    }
    batch->overflow_pages = (total < UINT16_MAX) ? (uint16_t)total : (uint16_t)(UINT16_MAX - 1u);
    return SWITCH_TLB_VA;
}

#ifdef __cplusplus
}
#endif
