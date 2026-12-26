// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_PREFETCH_PACE_H
#define SWITCH_PREFETCH_PACE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_PREFETCH_LIST_PAGE     4096u
#define SWITCH_PREFETCH_MAX_RUN_PAGES 128u
#define SWITCH_PREFETCH_MAX_GAP_PAGES 8u

/* The replay's I/O is tier 0 (passive), and the SD driver queues it one class below tier-0 demand reads
 * (NativeSwitchBlock SwitchSdPick.h switchSdClassOf), so a foreground read waits only for the replay chains already on
 * the card or prepared behind it. 3 x 512 KiB (1.5 MiB) keeps the card fed across APFS hash-check completions at boot
 * 2's measured 87.8 MB/s replay throughput (278 KiB commands). */
#define SWITCH_PREFETCH_INFLIGHT_LIMIT (3u * (uint64_t)SWITCH_PREFETCH_MAX_RUN_PAGES * SWITCH_PREFETCH_LIST_PAGE)

/* The replay reads a run once this boot is within this many seconds of the run's first use in the boot that recorded
 * it. Read further ahead, runs arrive long before they are used: boot 2693043C replayed 1,663 MiB by 43 s, 546 MiB of
 * it used, with the card 94-97% busy and its tier-0 page-ins waiting 33-93 ms at p90, and memory pressure reclaimed
 * pages before use so they were read twice (853 in its 33-43 s window). */
#define SWITCH_PREFETCH_LOOKAHEAD_S 15u

/* Cap boot replay lead and reserve real free pages above vm_page_free_target so replay never exhausts free pages
 * (AVAILABLE_NON_COMPRESSED_MEMORY includes speculative/inactive file pages and stays high until pageout wakes). */
#define SWITCH_PREFETCH_MAX_LEAD_BYTES     (256ULL << 20)
#define SWITCH_PREFETCH_FREE_RESERVE_BYTES (128ULL << 20)

static inline uint64_t switch_pace_boot_headroom_pages(uint64_t headroom_pages, uint64_t free_pages,
                                                       uint64_t free_floor_pages, uint64_t max_lead_pages)
{
    if (headroom_pages == 0u || free_pages <= free_floor_pages) {
        return 0u;
    }
    const uint64_t free_headroom = free_pages - free_floor_pages;
    uint64_t bound = headroom_pages < free_headroom ? headroom_pages : free_headroom;
    if (max_lead_pages > 0u && bound > max_lead_pages) {
        bound = max_lead_pages;
    }
    return bound;
}

/* Seconds after the replay began at which a run may be read; `when` is the recording's 1-based second of first use (0:
 * unknown, read at once). */
static inline uint64_t switch_pace_run_due_s(uint16_t when, uint32_t lookahead_s)
{
    return when > lookahead_s + 1u ? (uint64_t)when - 1u - lookahead_s : 0u;
}

/* Shared lock-free pacing state for the single replay thread and its VM / UPL / pressure / shutdown wakers.
 * All counters are updated atomically so VM hooks under pmap_lock_phys_page, vm_page_queues_lock or
 * vm_object_lock take no locks and never block. */
struct switch_prefetch_pace {
    uint64_t inflight_bytes;
    uint64_t inflight_limit;
    uint64_t replayed_pages;
    uint64_t used_pages;
    uint64_t reclaimed_pages;
    uint64_t lead_bound;
    uint32_t active;
    uint32_t first_reclaim;
    uint32_t replay_stop;
    uint32_t boot_stop;
    uint32_t waiting;
};

static inline void switch_pace_init(struct switch_prefetch_pace *p, uint64_t list_vm_pages, uint64_t headroom_pages,
                                    uint64_t inflight_limit)
{
    uint64_t bound = headroom_pages < list_vm_pages ? headroom_pages : list_vm_pages;
    __atomic_store_n(&p->inflight_bytes, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->inflight_limit, inflight_limit, __ATOMIC_RELAXED);
    __atomic_store_n(&p->replayed_pages, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->used_pages, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->reclaimed_pages, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->lead_bound, bound, __ATOMIC_RELAXED);
    __atomic_store_n(&p->first_reclaim, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->waiting, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->active, bound > 0u ? 1u : 0u, __ATOMIC_RELEASE);
}

static inline void switch_pace_deactivate(struct switch_prefetch_pace *p)
{
    __atomic_store_n(&p->active, 0u, __ATOMIC_RELEASE);
}

static inline uint64_t switch_pace_inflight_bytes(const struct switch_prefetch_pace *p)
{
    return __atomic_load_n(&p->inflight_bytes, __ATOMIC_RELAXED);
}

static inline uint64_t switch_pace_lead(const struct switch_prefetch_pace *p)
{
    const uint64_t replayed = __atomic_load_n(&p->replayed_pages, __ATOMIC_RELAXED);
    const uint64_t used = __atomic_load_n(&p->used_pages, __ATOMIC_RELAXED);
    const uint64_t reclaimed = __atomic_load_n(&p->reclaimed_pages, __ATOMIC_RELAXED);
    const uint64_t retired = used + reclaimed;
    return replayed > retired ? replayed - retired : 0u;
}

static inline uint32_t switch_pace_replay_stop_reason(const struct switch_prefetch_pace *p)
{
    return __atomic_load_n(&p->replay_stop, __ATOMIC_RELAXED);
}

static inline uint32_t switch_pace_boot_stop_reason(const struct switch_prefetch_pace *p)
{
    return __atomic_load_n(&p->boot_stop, __ATOMIC_ACQUIRE);
}

static inline bool switch_pace_can_issue(const struct switch_prefetch_pace *p)
{
    if (__atomic_load_n(&p->replay_stop, __ATOMIC_RELAXED) != 0u) {
        return false;
    }
    const uint64_t inflight = __atomic_load_n(&p->inflight_bytes, __ATOMIC_RELAXED);
    const uint64_t limit = __atomic_load_n(&p->inflight_limit, __ATOMIC_RELAXED);
    if (inflight >= limit) {
        return false;
    }
    const uint64_t bound = __atomic_load_n(&p->lead_bound, __ATOMIC_RELAXED);
    return switch_pace_lead(p) < bound;
}

static inline bool switch_pace_can_issue_live(const struct switch_prefetch_pace *p, uint64_t free_pages,
                                              uint64_t free_floor_pages, uint64_t headroom_pages)
{
    if (!switch_pace_can_issue(p)) {
        return false;
    }
    return headroom_pages > 0u && free_pages > free_floor_pages;
}

static inline void switch_pace_inflight_add(struct switch_prefetch_pace *p, uint64_t bytes)
{
    (void)__atomic_fetch_add(&p->inflight_bytes, bytes, __ATOMIC_RELAXED);
}

static inline bool switch_pace_inflight_done(struct switch_prefetch_pace *p, uint64_t bytes)
{
    uint64_t cur = __atomic_load_n(&p->inflight_bytes, __ATOMIC_RELAXED);
    uint64_t next = 0;
    for (;;) {
        next = cur > bytes ? cur - bytes : 0u;
        if (__atomic_compare_exchange_n(&p->inflight_bytes, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
    }
    return __atomic_load_n(&p->waiting, __ATOMIC_ACQUIRE) != 0u &&
           (next == 0u || __atomic_load_n(&p->replay_stop, __ATOMIC_RELAXED) != 0u || switch_pace_can_issue(p));
}

static inline void switch_pace_committed(struct switch_prefetch_pace *p, uint64_t pages)
{
    (void)__atomic_fetch_add(&p->replayed_pages, pages, __ATOMIC_RELAXED);
}

static inline bool switch_pace_on_used(struct switch_prefetch_pace *p)
{
    if (__builtin_expect(__atomic_load_n(&p->active, __ATOMIC_RELAXED) == 0u, 1)) {
        return false;
    }
    (void)__atomic_fetch_add(&p->used_pages, 1u, __ATOMIC_ACQ_REL);
    return __atomic_load_n(&p->waiting, __ATOMIC_ACQUIRE) != 0u && switch_pace_can_issue(p);
}

static inline bool switch_pace_on_reclaimed(struct switch_prefetch_pace *p)
{
    if (__builtin_expect(__atomic_load_n(&p->active, __ATOMIC_RELAXED) == 0u, 1)) {
        return false;
    }
    (void)__atomic_fetch_add(&p->reclaimed_pages, 1u, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&p->replayed_pages, __ATOMIC_RELAXED) > 0u &&
        __atomic_load_n(&p->first_reclaim, __ATOMIC_RELAXED) == 0u) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&p->first_reclaim, &expected, 1u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            const uint64_t lead = switch_pace_lead(p);
            const uint64_t clamped = lead > 0u ? lead : 1u;
            uint64_t cur = __atomic_load_n(&p->lead_bound, __ATOMIC_RELAXED);
            while (clamped < cur) {
                if (__atomic_compare_exchange_n(&p->lead_bound, &cur, clamped, true, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED)) {
                    break;
                }
            }
        }
    }
    return __atomic_load_n(&p->waiting, __ATOMIC_ACQUIRE) != 0u && switch_pace_can_issue(p);
}

static inline bool switch_pace_stop_replay(struct switch_prefetch_pace *p, uint32_t reason, uint32_t *first_out)
{
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&p->replay_stop, &expected, reason, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        if (first_out) {
            *first_out = reason;
        }
    } else if (first_out) {
        *first_out = expected;
    }
    return __atomic_load_n(&p->waiting, __ATOMIC_ACQUIRE) != 0u;
}

/* Post-boot list save deferral: wait at least min_delay_s, then wait until disk/VM demand activity stays below
 * idle_delta_max for quiet_checks consecutive polls, or until max_delay_s elapses. */
static inline bool switch_pace_save_ready(uint32_t elapsed_s, uint32_t min_delay_s, uint32_t max_delay_s,
                                          uint32_t quiet_streak, uint32_t quiet_needed)
{
    if (elapsed_s < min_delay_s) {
        return false;
    }
    return quiet_streak >= quiet_needed || elapsed_s >= max_delay_s;
}

struct switch_prefetch_coverage {
    bool list_loaded;
    bool replay_stopped_by_pressure;
    uint64_t list_bytes;
    uint64_t skipped_bytes;
    uint64_t replayed_bytes;
    uint64_t used_bytes;
    uint64_t reclaimed_bytes;
    uint64_t logged_bytes;
    uint32_t appended;
    uint32_t log_capacity;
};

/* Skip post-boot list rebuild/write when the loaded list matched volume identity and covered this boot cleanly. */
static inline bool switch_prefetch_should_save(const struct switch_prefetch_coverage *c)
{
    if (!c->list_loaded || c->list_bytes == 0u || c->replay_stopped_by_pressure || c->replayed_bytes == 0u) {
        return true;
    }
    if (c->appended > c->log_capacity) {
        return true;
    }
    if (c->skipped_bytes > c->list_bytes / 10u) {
        return true;
    }
    if (c->reclaimed_bytes > c->replayed_bytes / 10u) {
        return true;
    }
    if (c->used_bytes < c->replayed_bytes / 2u) {
        return true;
    }
    const uint64_t demand_bytes = c->logged_bytes > c->used_bytes ? c->logged_bytes - c->used_bytes : 0u;
    if (demand_bytes > c->logged_bytes / 10u) {
        return true;
    }
    return false;
}

/* The user list's window (prefetch_user.c). Its record starts at Boot Complete; this many seconds are counted from the
 * end of the user replay and the boot list's save (up to a minute later), on mach_absolute_time, which stands still
 * while the device sleeps: ten minutes awake. */
#define SWITCH_PREFETCH_USER_WINDOW_S 600u
/* Its runs cover at most 1/32 of memory (128 MiB of 4 GiB): a quarter of the resident set's cap (switch/resident.h),
 * so pages marked by faults keep the rest. */
#define SWITCH_PREFETCH_USER_CAP_DIVISOR 32u

static inline uint64_t switch_prefetch_user_cap_pages(uint64_t memory_bytes)
{
    return memory_bytes / SWITCH_PREFETCH_USER_CAP_DIVISOR / SWITCH_PREFETCH_LIST_PAGE;
}

struct switch_prefetch_user_coverage {
    bool list_loaded;
    uint64_t list_bytes;
    uint64_t replayed_bytes;
    uint64_t used_bytes; /* of the replay, first used in the window by any thread */
    uint64_t logged_bytes;
};

/* The window's record becomes the next list when there was none, when it covers at least half of the one replayed, or
 * when under a quarter of the replay was used and the record is an eighth of the list: a list the user's habits left
 * behind. Otherwise the list stays, so a boot the user barely touched does not replace what a busier one recorded. */
static inline bool switch_prefetch_user_should_save(const struct switch_prefetch_user_coverage *c)
{
    if (c->logged_bytes == 0u) {
        return false;
    }
    if (!c->list_loaded || c->list_bytes == 0u || c->logged_bytes >= c->list_bytes / 2u) {
        return true;
    }
    return c->replayed_bytes != 0u && c->used_bytes < c->replayed_bytes / 4u && c->logged_bytes >= c->list_bytes / 8u;
}

/* A second replay after Boot Complete stopped the first. The caller fences (sequentially consistent: a store, then a
 * load of something else), then reads the shutdown request: a shutdown's stop either finds replay_stop clear or is
 * seen by that read. */
static inline void switch_pace_rearm_replay(struct switch_prefetch_pace *p)
{
    __atomic_store_n(&p->replay_stop, 0u, __ATOMIC_RELEASE);
}

/* A replay whose pages wait for the user. The lead bound and the first-reclaim clamp pace a replay against a boot that
 * is using its pages; here nothing uses them for minutes, and a page the boot's replay left behind can be reclaimed at
 * any moment, so either would cut this replay short or park it. Only what is in flight bounds it. */
static inline void switch_pace_init_user(struct switch_prefetch_pace *p, uint64_t inflight_limit)
{
    __atomic_store_n(&p->inflight_bytes, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->inflight_limit, inflight_limit, __ATOMIC_RELAXED);
    __atomic_store_n(&p->replayed_pages, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->used_pages, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->reclaimed_pages, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->lead_bound, UINT64_MAX, __ATOMIC_RELAXED);
    __atomic_store_n(&p->first_reclaim, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->waiting, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->active, 1u, __ATOMIC_RELEASE);
}

static inline bool switch_pace_stop_boot(struct switch_prefetch_pace *p, uint32_t reason, uint32_t *first_out)
{
    uint32_t boot_expected = 0u;
    const bool first =
        __atomic_compare_exchange_n(&p->boot_stop, &boot_expected, reason, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    /* Boot Complete arrives twice on a slow boot (SwitchPerfGovernor.cpp: its 120 s fallback, then the real hint), and
     * by the second the user replay runs on a re-armed replay_stop: only the boot's first stop, or a stop for another
     * reason, reaches a replay. */
    if (first || reason != boot_expected) {
        uint32_t replay_expected = 0u;
        (void)__atomic_compare_exchange_n(&p->replay_stop, &replay_expected, reason, false, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED);
    }
    if (first_out) {
        *first_out = first ? reason : boot_expected;
    }
    return __atomic_load_n(&p->waiting, __ATOMIC_ACQUIRE) != 0u;
}

#ifdef __cplusplus
}
#endif

#endif
