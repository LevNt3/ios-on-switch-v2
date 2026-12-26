// SPDX-License-Identifier: GPL-2.0-only
/*
 * The resident set: file-backed pages a user-facing thread faulted on (SpringBoard, backboardd, the render server, a
 * foreground app) or that a user-facing replay list read. XNU's page-out scan gives up an unreferenced file page
 * freely because Apple's storage reads it back in a tenth of a millisecond; the card takes 0.6 to 2 ms when free and
 * 50 to 140 ms when busy, and the wait lands on a main thread.
 *
 * The scan passes over an unreferenced page of the set (vmp_switch_hot) while switch_resident_judge says to, in a
 * branch of its own ahead of XNU's "page was referenced" clause: it takes no exemption from XNU's reactivation limit
 * and spends none of it, and it puts the page back on the inactive queue as it came, its reference bit untouched, so
 * a keep never unfolds a 64 KiB mapping. switch_resident_scan bounds the branch itself: it keeps at most 63 pages
 * between one steal and the next, so a stretch of the set at the head of the queue gives up one page in 64.
 *
 * A kept page is still pageable and still file-backed, so memorystatus counts it as available, and jetsam's thresholds
 * assume what they count is there to take. So the set keeps only while available memory less the whole set is above
 * the soft threshold, within a budget that is the smaller of a fixed share of memory and the headroom above the
 * pressure threshold, and never once the pressure level leaves normal, free pages fall below the reserve, or the file
 * cache holds fewer cold pages than kept ones.
 *
 * Plain data, so kernel/tests runs it on the host. The kprof counts and their line are vm/resident_line.h.
 */
#ifndef SWITCH_RESIDENT_H
#define SWITCH_RESIDENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The set's share of memory: 1/8, 512 MiB of 4 GiB, against a file cache of about 1.3 GiB. SpringBoard and backboardd
 * fault on their whole start-up before the first unlock, and a set over its budget protects nothing new, so the cap
 * errs large; the soft-threshold rule below is what keeps it inside what jetsam counts on. */
#define SWITCH_RESIDENT_CAP_DIVISOR 8u

/* Keeps between one steal and the next. XNU's own bound for a referenced shared cache page is one forced steal per
 * 1000 reactivations in a row; a referenced page's reactivation is XNU's and neither counts in this run nor ends it. */
#define SWITCH_RESIDENT_KEEP_RUN 63u

enum switch_resident_verdict {
    SWITCH_RESIDENT_KEEP = 0,
    SWITCH_RESIDENT_PRESSURE,      /* no headroom: the pressure level is not normal, or memory is at its threshold */
    SWITCH_RESIDENT_FREE_RESERVE,  /* free pages below the reserve: the scan must not be turned away */
    SWITCH_RESIDENT_JETSAM_MARGIN, /* without the set, available memory would be under jetsam's soft threshold */
    SWITCH_RESIDENT_OVER_BUDGET,
    SWITCH_RESIDENT_NO_COLD_FILE, /* the file cache holds fewer cold pages than kept ones */
    SWITCH_RESIDENT_SCAN_RUN,     /* the policy would keep; the scan has kept its run and steals this one */
    SWITCH_RESIDENT_VERDICTS,
};

struct switch_resident_state {
    uint64_t hot_pages;
    uint64_t cap_pages;
    uint64_t headroom_pages; /* available memory above the pressure threshold; 0 when the level is not normal */
    uint64_t file_pages;     /* pageable file-backed pages, kept ones included */
    uint64_t free_pages;
    uint64_t free_reserved;
    uint64_t available_pages;      /* memorystatus_available_pages: file-backed plus free, kept ones included */
    uint64_t soft_threshold_pages; /* jetsam's soft (pressure) page-shortage threshold */
};

static inline uint64_t switch_resident_cap_pages(uint64_t memory_pages)
{
    return memory_pages / SWITCH_RESIDENT_CAP_DIVISOR;
}

static inline uint64_t switch_resident_budget(const struct switch_resident_state *s)
{
    return s->headroom_pages < s->cap_pages ? s->headroom_pages : s->cap_pages;
}

/* Whether the policy lets the scan pass over an unreferenced page of the set. A verdict other than KEEP frees it as
 * any other page, which is also how the set shrinks to a smaller budget. */
static inline enum switch_resident_verdict switch_resident_judge(const struct switch_resident_state *s)
{
    if (s->headroom_pages == 0u) {
        return SWITCH_RESIDENT_PRESSURE;
    }
    if (s->free_pages < s->free_reserved) {
        return SWITCH_RESIDENT_FREE_RESERVE;
    }
    if (s->available_pages < s->hot_pages || s->available_pages - s->hot_pages < s->soft_threshold_pages) {
        return SWITCH_RESIDENT_JETSAM_MARGIN;
    }
    if (s->hot_pages > switch_resident_budget(s)) {
        return SWITCH_RESIDENT_OVER_BUDGET;
    }
    if (s->file_pages / 2u < s->hot_pages) {
        return SWITCH_RESIDENT_NO_COLD_FILE;
    }
    return SWITCH_RESIDENT_KEEP;
}

/* The scan's own bound, whatever the policy says. Owned by the page-out scan thread, across its calls. */
struct switch_resident_scan {
    uint32_t keep_run; /* keeps since the scan last stole a page */
};

/* Whether the scan may keep one more page before it steals one. */
static inline bool switch_resident_scan_keep(struct switch_resident_scan *scan)
{
    if (scan->keep_run >= SWITCH_RESIDENT_KEEP_RUN) {
        return false;
    }
    scan->keep_run++;
    return true;
}

static inline void switch_resident_scan_stole(struct switch_resident_scan *scan)
{
    scan->keep_run = 0;
}

/*
 * XNU's side (kernel/switch/vm/resident.c). switch_vm_resident_thread: whether the current thread is user-facing.
 * marked/unmarked: vmp_switch_hot set or cleared on one page. keep: whether the scan passes over a page, called by
 * the scan thread with the page queues and the page's object locked; stole: the scan took a page (XNU's
 * inactive_reclaim_run reset). replay_marks: whether the replay's pages join the set.
 */
extern bool switch_vm_resident_thread(void);
/* What the user list records: those threads, and an app's from its exec, before RunningBoard gives it a role. */
extern bool switch_vm_resident_records(void);
extern void switch_vm_resident_marked(void);
extern void switch_vm_resident_unmarked(void);
extern bool switch_vm_resident_keep(void);
extern void switch_vm_resident_stole(void);
/* The policy's verdict for a reader about to add pages to the set; counts nothing. */
extern bool switch_vm_resident_has_room(void);
extern bool switch_vm_resident_replay_marks(void);
extern void switch_vm_resident_set_replay_marks(bool on);
/* osfmk/vm/vm_pageout.c, each tree: what jetsam counts as available, and its soft threshold. */
extern void switch_vm_jetsam_pages(uint64_t *available, uint64_t *soft_threshold);

/* The counts behind the kprof report's SwitchResident line: compiled only into kprof kernels (--//kernel:kprof). */
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_KPROF) && SWITCH_KPROF
#define SWITCH_RESIDENT_COUNTS 1
extern void switch_vm_resident_count_reclaim(bool shared_cache, bool hot, bool with_file);
extern void switch_vm_resident_count_read_back(bool shared_cache);
extern void switch_vm_resident_count_pagein(bool evicted_before);
extern void switch_vm_resident_count_request(uint64_t pages);
extern size_t switch_vm_resident_line(char *out, size_t size);
#else
#define SWITCH_RESIDENT_COUNTS 0
#endif

#ifdef __cplusplus
}
#endif

#endif /* SWITCH_RESIDENT_H */
