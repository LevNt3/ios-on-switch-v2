// SPDX-License-Identifier: GPL-2.0-only
#include <kern/misc_protos.h>
#include <mach/vm_param.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>

#include <switch/dma_clean.h>

/* Covers the full 4 GiB Switch DRAM span: 64 KiB BSS at 16 KiB PAGE_SIZE (256 KiB at 4 KiB). */
#define SWITCH_DMA_CLEAN_SPAN_BYTES (4ULL << 30)
#if (defined(SWITCH_VM_16K_PAGES) && SWITCH_VM_16K_PAGES) || (defined(__ARM_16K_PG__) && __ARM_16K_PG__)
#define SWITCH_DMA_CLEAN_MIN_SHIFT 14u
#else
#define SWITCH_DMA_CLEAN_MIN_SHIFT PAGE_MIN_SHIFT
#endif
#define SWITCH_DMA_CLEAN_MAX_PAGES ((uint32_t)(SWITCH_DMA_CLEAN_SPAN_BYTES >> SWITCH_DMA_CLEAN_MIN_SHIFT))
#define SWITCH_DMA_CLEAN_WORDS     (SWITCH_DMA_CLEAN_MAX_PAGES / SWITCH_DMA_PAGES_PER_WORD)

static uint64_t switch_dma_clean_words[SWITCH_DMA_CLEAN_WORDS];
static int32_t switch_dma_clean_mode; /* 0 = uninit, 1 = enabled, -1 = disabled */

#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
uint64_t switch_dma_clean_hits;
uint64_t switch_dma_clean_misses;
uint64_t switch_dma_clean_marked;
uint64_t switch_dma_clean_scrubbed;
#define SWITCH_DMA_CLEAN_STAT_INC(v) os_atomic_inc(&(v), relaxed)
#else
#define SWITCH_DMA_CLEAN_STAT_INC(v) ((void)0)
#endif

static inline bool switch_dma_clean_enabled(void)
{
    int32_t mode = os_atomic_load(&switch_dma_clean_mode, relaxed);
    if (__probable(mode != 0)) {
        return mode > 0;
    }
    if (PE_state.bootArgs == NULL) {
        return false;
    }
    uint32_t off = 0;
    mode = (PE_parse_boot_argn("switch-no-dma-clean", &off, (int)sizeof(off)) && off != 0) ? -1 : 1;
    os_atomic_store(&switch_dma_clean_mode, mode, relaxed);
    return mode > 0;
}

static inline switch_dma_clean_map_t switch_dma_clean_global_map(void)
{
    const uint32_t shift = (uint32_t)PAGE_SHIFT;
    const uint32_t count = (shift >= SWITCH_DMA_CLEAN_MIN_SHIFT) ? (uint32_t)(SWITCH_DMA_CLEAN_SPAN_BYTES >> shift)
                                                                 : SWITCH_DMA_CLEAN_MAX_PAGES;
    switch_dma_clean_map_t map = {
        .words = switch_dma_clean_words,
        .base_pa = (uint64_t)gPhysBase,
        .page_count = count,
        .page_shift = shift,
    };
    return map;
}

void switch_dma_page_clear(uint64_t pa)
{
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    switch_dma_map_clear(&map, pa);
}

void switch_dma_page_clear_range(uint64_t pa, uint64_t len)
{
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    switch_dma_map_clear_range(&map, pa, len);
}

void switch_dma_page_begin_upl_read(uint64_t pa)
{
    if (!switch_dma_clean_enabled()) {
        return;
    }
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    switch_dma_map_begin_upl_read(&map, pa);
}

bool switch_dma_consume_clean_page(uint64_t pa)
{
    if (!switch_dma_clean_enabled()) {
        return false;
    }
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    if (switch_dma_map_consume_clean(&map, pa)) {
        SWITCH_DMA_CLEAN_STAT_INC(switch_dma_clean_hits);
        return true;
    }
    SWITCH_DMA_CLEAN_STAT_INC(switch_dma_clean_misses);
    return false;
}

static bool switch_dma_finish_read_cb(uint64_t pa)
{
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    if (switch_dma_map_finish_read_unmapped(&map, pa)) {
        SWITCH_DMA_CLEAN_STAT_INC(switch_dma_clean_marked);
        return true;
    }
    return false;
}

void switch_dma_finish_read_page(uint64_t pa)
{
    if (!switch_dma_clean_enabled() || (pa & PAGE_MASK) != 0) {
        return;
    }
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    if (switch_dma_map_load_state(&map, pa) != SWITCH_DMA_UPL_PENDING) {
        return;
    }
    (void)switch_pmap_run_if_unmapped(pa, switch_dma_finish_read_cb);
}

static bool switch_dma_mark_scrubbed_cb(uint64_t pa)
{
    const switch_dma_clean_map_t map = switch_dma_clean_global_map();
    if (switch_dma_map_mark_scrubbed_unmapped(&map, pa)) {
        SWITCH_DMA_CLEAN_STAT_INC(switch_dma_clean_scrubbed);
        return true;
    }
    return false;
}

void switch_dma_mark_scrubbed_page(uint64_t pa)
{
    if (!switch_dma_clean_enabled() || (pa & PAGE_MASK) != 0) {
        return;
    }
    (void)switch_pmap_run_if_unmapped(pa, switch_dma_mark_scrubbed_cb);
}
