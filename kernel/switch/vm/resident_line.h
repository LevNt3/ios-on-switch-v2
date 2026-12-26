// SPDX-License-Identifier: GPL-2.0-only
/* The resident set's counts and the line the kprof report prints them in (resident.c, kprof kernels). Plain data and
 * text, so kernel/tests runs it on the host; the including file declares snprintf. */
#ifndef SWITCH_RESIDENT_LINE_H
#define SWITCH_RESIDENT_LINE_H

#include <switch/resident.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Counts since boot, in pages unless named otherwise. */
struct switch_resident_counts {
    uint64_t marked;
    uint64_t verdict[SWITCH_RESIDENT_VERDICTS]; /* the scan's questions, by answer; KEEP: pages it passed over */
    uint64_t hot_reclaimed;                     /* by the scan, after any answer but KEEP */
    uint64_t hot_evicted_with_file;             /* with a file nothing had open or mapped any more */
    uint64_t shared_cache_reclaimed;
    uint64_t shared_cache_read_back; /* read again while XNU's phantom cache still held their eviction */
    uint64_t pageins;                /* user-facing threads' requests to a file pager */
    uint64_t pageins_evicted_before; /* of them, for a page the phantom cache still held as evicted */
    uint64_t pagein_pages;           /* pages those requests' clusters asked for */
    uint64_t pageins_small;          /* requests of one or two pages */
};

static inline uint64_t switch_resident_mib(uint64_t pages, uint32_t page_shift)
{
    return (pages << page_shift) >> 20;
}

/* `snprintf` is the including file's. `ghost_pages`: the phantom cache's reach, the last this many evictions; 0: off,
 * and then the read-back counts say nothing. */
static inline size_t switch_resident_format(char *out, size_t size, const struct switch_resident_counts *c,
                                            const struct switch_resident_state *s, uint32_t page_shift,
                                            uint64_t ghost_pages)
{
    if (size == 0u) {
        return 0u;
    }
    const int n = snprintf(
        out, size,
        "SwitchResident: %llu MiB kept of budget %llu MiB (cap %llu, file cache %llu MiB); since boot %llu pages "
        "marked, scan kept %llu, gave up %llu over budget, %llu under pressure, %llu inside jetsam's soft threshold, "
        "%llu without cold file pages, %llu at the free reserve, %llu to end a run of keeps; %llu kept pages "
        "reclaimed, %llu evicted with their file; shared cache %llu reclaimed, %llu read back; user-facing page-ins "
        "%llu, %llu of pages evicted before, %llu pages asked, %llu of one or two pages; evictions remembered %llu",
        (unsigned long long)switch_resident_mib(s->hot_pages, page_shift),
        (unsigned long long)switch_resident_mib(switch_resident_budget(s), page_shift),
        (unsigned long long)switch_resident_mib(s->cap_pages, page_shift),
        (unsigned long long)switch_resident_mib(s->file_pages, page_shift), (unsigned long long)c->marked,
        (unsigned long long)c->verdict[SWITCH_RESIDENT_KEEP],
        (unsigned long long)c->verdict[SWITCH_RESIDENT_OVER_BUDGET],
        (unsigned long long)c->verdict[SWITCH_RESIDENT_PRESSURE],
        (unsigned long long)c->verdict[SWITCH_RESIDENT_JETSAM_MARGIN],
        (unsigned long long)c->verdict[SWITCH_RESIDENT_NO_COLD_FILE],
        (unsigned long long)c->verdict[SWITCH_RESIDENT_FREE_RESERVE],
        (unsigned long long)c->verdict[SWITCH_RESIDENT_SCAN_RUN], (unsigned long long)c->hot_reclaimed,
        (unsigned long long)c->hot_evicted_with_file, (unsigned long long)c->shared_cache_reclaimed,
        (unsigned long long)c->shared_cache_read_back, (unsigned long long)c->pageins,
        (unsigned long long)c->pageins_evicted_before, (unsigned long long)c->pagein_pages,
        (unsigned long long)c->pageins_small, (unsigned long long)ghost_pages);
    if (n < 0) {
        out[0] = '\0';
        return 0u;
    }
    return (size_t)n < size ? (size_t)n : size - 1u;
}

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_RESIDENT_LINE_H */
