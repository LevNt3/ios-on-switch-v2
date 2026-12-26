// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_DMA_CLEAN_H
#define SWITCH_DMA_CLEAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Per-VM-page 2-bit D-cache cleanliness state for non-coherent SD ADMA2 reads.
 *
 * State invariant:
 *   SWITCH_DMA_CLEAN / SWITCH_DMA_UPL_CLEAN implies zero dirty CPU D-cache lines
 *   in [pa, pa + PAGE_SIZE) and zero writable CPU PTEs mapping any subpage.
 *   Only UPL_CLEAN allows prepareDirect to skip pre-DMA dc ivac; finishDirect
 *   always performs post-DMA dc ivac + dsb to discard speculative A57 prefetches
 *   and transitions UPL_PENDING -> CLEAN only under pvh_lock when PVH_TYPE_NULL.
 */
enum {
    SWITCH_DMA_DIRTY = 0u,
    SWITCH_DMA_UPL_PENDING = 1u,
    SWITCH_DMA_CLEAN = 2u,
    SWITCH_DMA_UPL_CLEAN = 3u,
};

#define SWITCH_DMA_STATE_MASK     3ULL
#define SWITCH_DMA_PAGES_PER_WORD 32u

typedef struct switch_dma_clean_map {
    uint64_t *words;
    uint64_t base_pa;
    uint32_t page_count;
    uint32_t page_shift;
} switch_dma_clean_map_t;

static inline bool switch_dma_map_index(const switch_dma_clean_map_t *map, uint64_t pa, uint32_t *word_idx,
                                        uint32_t *bit_shift)
{
    if (map == NULL || map->words == NULL || pa < map->base_pa) {
        return false;
    }
    const uint64_t idx = (pa - map->base_pa) >> map->page_shift;
    if (idx >= map->page_count) {
        return false;
    }
    *word_idx = (uint32_t)(idx >> 5);
    *bit_shift = (uint32_t)((idx & 31u) << 1);
    return true;
}

static inline uint32_t switch_dma_map_load_state(const switch_dma_clean_map_t *map, uint64_t pa)
{
    uint32_t word_idx, bit_shift;
    if (!switch_dma_map_index(map, pa, &word_idx, &bit_shift)) {
        return SWITCH_DMA_DIRTY;
    }
    const uint64_t w = __atomic_load_n(&map->words[word_idx], __ATOMIC_RELAXED);
    return (uint32_t)((w >> bit_shift) & SWITCH_DMA_STATE_MASK);
}

static inline void switch_dma_map_clear(const switch_dma_clean_map_t *map, uint64_t pa)
{
    uint32_t word_idx, bit_shift;
    if (!switch_dma_map_index(map, pa, &word_idx, &bit_shift)) {
        return;
    }
    const uint64_t mask = SWITCH_DMA_STATE_MASK << bit_shift;
    if (__builtin_expect((__atomic_load_n(&map->words[word_idx], __ATOMIC_RELAXED) & mask) == 0ULL, 1)) {
        return;
    }
    __atomic_fetch_and(&map->words[word_idx], ~mask, __ATOMIC_RELEASE);
}

static inline void switch_dma_map_clear_range(const switch_dma_clean_map_t *map, uint64_t pa, uint64_t len)
{
    if (map == NULL || map->words == NULL || len == 0) {
        return;
    }
    const uint64_t page_size = 1ULL << map->page_shift;
    const uint64_t page_mask = page_size - 1ULL;
    uint64_t cur = pa & ~page_mask;
    const uint64_t end = (pa > UINT64_MAX - len) ? UINT64_MAX : (pa + len);
    while (cur < end) {
        switch_dma_map_clear(map, cur);
        if (cur > UINT64_MAX - page_size) {
            break;
        }
        cur += page_size;
    }
}

static inline bool switch_dma_map_cas_state(const switch_dma_clean_map_t *map, uint64_t pa, uint32_t expected_state,
                                            uint32_t new_state)
{
    uint32_t word_idx, bit_shift;
    if (!switch_dma_map_index(map, pa, &word_idx, &bit_shift)) {
        return false;
    }
    const uint64_t mask = SWITCH_DMA_STATE_MASK << bit_shift;
    const uint64_t want = (uint64_t)(expected_state & 3u) << bit_shift;
    const uint64_t next = (uint64_t)(new_state & 3u) << bit_shift;
    uint64_t cur = __atomic_load_n(&map->words[word_idx], __ATOMIC_RELAXED);
    for (;;) {
        if ((cur & mask) != want) {
            return false;
        }
        const uint64_t desired = (cur & ~mask) | next;
        if (__atomic_compare_exchange_n(&map->words[word_idx], &cur, desired, true, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return true;
        }
    }
}

static inline void switch_dma_map_begin_upl_read(const switch_dma_clean_map_t *map, uint64_t pa)
{
    uint32_t word_idx, bit_shift;
    if (!switch_dma_map_index(map, pa, &word_idx, &bit_shift)) {
        return;
    }
    const uint64_t mask = SWITCH_DMA_STATE_MASK << bit_shift;
    uint64_t cur = __atomic_load_n(&map->words[word_idx], __ATOMIC_RELAXED);
    for (;;) {
        const uint32_t st = (uint32_t)((cur >> bit_shift) & SWITCH_DMA_STATE_MASK);
        const uint32_t dst = (st == SWITCH_DMA_CLEAN) ? SWITCH_DMA_UPL_CLEAN : SWITCH_DMA_UPL_PENDING;
        if (st == dst) {
            return;
        }
        const uint64_t desired = (cur & ~mask) | ((uint64_t)dst << bit_shift);
        if (__atomic_compare_exchange_n(&map->words[word_idx], &cur, desired, true, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            return;
        }
    }
}

static inline bool switch_dma_map_consume_clean(const switch_dma_clean_map_t *map, uint64_t pa)
{
    return switch_dma_map_cas_state(map, pa, SWITCH_DMA_UPL_CLEAN, SWITCH_DMA_UPL_PENDING);
}

static inline bool switch_dma_map_finish_read_unmapped(const switch_dma_clean_map_t *map, uint64_t pa)
{
    return switch_dma_map_cas_state(map, pa, SWITCH_DMA_UPL_PENDING, SWITCH_DMA_CLEAN);
}

static inline bool switch_dma_map_mark_scrubbed_unmapped(const switch_dma_clean_map_t *map, uint64_t pa)
{
    return switch_dma_map_cas_state(map, pa, SWITCH_DMA_DIRTY, SWITCH_DMA_CLEAN);
}

/*
 * Accumulator for NativeSwitchBlock::finishDirect: only marks a VM page clean
 * when a contiguous run of invalidated DMA bytes covers the entire [p, p + page_size).
 */
typedef struct switch_dma_inval_run {
    uint64_t start;
    uint64_t end;
} switch_dma_inval_run_t;

static inline void switch_dma_inval_run_flush(switch_dma_inval_run_t *run, uint64_t page_size,
                                              void (*mark_fn)(uint64_t, void *), void *ctx)
{
    if (run->end <= run->start || page_size == 0) {
        run->start = 0;
        run->end = 0;
        return;
    }
    const uint64_t mask = page_size - 1ULL;
    const uint64_t rem = run->start & mask;
    uint64_t p = rem ? (run->start + (page_size - rem)) : run->start;
    while (p >= run->start && p <= run->end && (run->end - p) >= page_size) {
        mark_fn(p, ctx);
        p += page_size;
    }
    run->start = 0;
    run->end = 0;
}

static inline void switch_dma_inval_run_add(switch_dma_inval_run_t *run, uint64_t pa, uint64_t len, uint64_t page_size,
                                            void (*mark_fn)(uint64_t, void *), void *ctx)
{
    if (len == 0) {
        return;
    }
    if (run->end != 0 && pa == run->end) {
        run->end += len;
        return;
    }
    switch_dma_inval_run_flush(run, page_size, mark_fn, ctx);
    run->start = pa;
    run->end = pa + len;
}

#ifdef KERNEL

void switch_dma_page_clear(uint64_t pa);
void switch_dma_page_clear_range(uint64_t pa, uint64_t len);
void switch_dma_page_begin_upl_read(uint64_t pa);
bool switch_dma_consume_clean_page(uint64_t pa);
void switch_dma_finish_read_page(uint64_t pa);
void switch_dma_mark_scrubbed_page(uint64_t pa);

/* Implemented in osfmk/arm/pmap/pmap.c under pvh_lock(pai). */
bool switch_pmap_run_if_unmapped(uint64_t pa, bool (*fn)(uint64_t));

#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_DMA_CLEAN_H */
