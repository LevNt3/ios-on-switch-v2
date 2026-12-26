// SPDX-License-Identifier: GPL-2.0-only
/*
 * A UI main thread's busy stretches (busy.c, debug kernels). A stretch runs from the wake that ends a wait in its run loop
 * (a mach_msg receive on a port set) to its next such wait; the first runs from the process's exec to its first such
 * wait, so a daemon's whole start is one stretch. The thread's own departures from a core and dispatches onto one split
 * it into on a core, blocked (by wait kind) and waiting for a core, and keep its longest waits. A nested run loop's wait
 * ends a stretch too. Plain data and text, so kernel/tests runs it on the host; the including file declares snprintf.
 * Times are mach ticks.
 */
#ifndef SWITCH_SCHED_BUSY_H
#define SWITCH_SCHED_BUSY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../diag/stall.h"

#define SWITCH_BUSY_LONGEST 3
#define SWITCH_BUSY_HINTS   32u /* block_hint.h's kThreadWait* values below this are counted by kind */
#define SWITCH_BUSY_PCS     4   /* user code sampled at the stretch's preemptions, by 64-byte bucket */
#define SWITCH_BUSY_MIN_MS  250 /* a UI main thread's stretch between two run-loop waits that is logged */

/* One wait: block_hint.h's hint, the user PC and LR the thread trapped from (unslid, switch_stall_user_where), the
 * kernel continuation it parked in (unslid, 0 when it blocked on its stack) and the wait event. */
struct switch_busy_wait {
    uint64_t ticks;
    uint64_t pc, lr, kernel, event;
    uint8_t pc_where, lr_where;
    uint8_t hint;
};

/* Where a running thread was when it was preempted: a sample of where its time went, no timer of its own. */
struct switch_busy_pc {
    uint64_t pc; /* unslid, 64-byte bucket */
    uint32_t n;
    uint8_t where;
};

struct switch_busy_episode {
    uint64_t woke, end; /* made runnable out of its run loop's wait (or exec'd, `launch`); back in it */
    bool launch;
    uint64_t cpu, blocked, runnable;
    uint32_t waits, preemptions;
    uint64_t hint_ticks[SWITCH_BUSY_HINTS];
    uint32_t hint_waits[SWITCH_BUSY_HINTS];
    struct switch_busy_wait longest[SWITCH_BUSY_LONGEST];
    struct switch_busy_pc pcs[SWITCH_BUSY_PCS];
    uint32_t samples;
};

/* One thread's state, written only by its own departures and dispatches (never two at once: a thread is dispatched
 * only after its departure's thread_dispatch). */
struct switch_busy {
    bool seen;
    bool open;
    bool on;          /* on a core: dispatched and not departed since */
    bool off_waiting; /* its last departure was into a wait other than its run loop's */
    bool off_idle;    /* its last departure was into its run loop's wait */
    uint64_t off, off_cpu, cpu0;
    struct switch_busy_wait pending;
    struct switch_busy_episode e;
};

static inline void switch_busy_keep_longest(struct switch_busy_episode *e, const struct switch_busy_wait *w)
{
    for (unsigned int i = 0; i < SWITCH_BUSY_LONGEST; i++) {
        if (w->ticks > e->longest[i].ticks) {
            for (unsigned int j = SWITCH_BUSY_LONGEST - 1; j > i; j--) {
                e->longest[j] = e->longest[j - 1];
            }
            e->longest[i] = *w;
            return;
        }
    }
}

/*
 * The thread leaves a core at `now` with CPU time `cpu`: into a wait (`waiting`), its run loop's in particular (`idle`),
 * or still runnable (preempted or yielding). A stretch of `min` or more ending here is copied to *done (when non-NULL)
 * and true returned.
 */
static inline bool switch_busy_departed(struct switch_busy *b, uint64_t now, uint64_t cpu, bool waiting, bool idle,
                                        const struct switch_busy_wait *wait, uint64_t min,
                                        struct switch_busy_episode *done)
{
    bool ended = false;

    if (b->open && waiting && idle) {
        b->open = false;
        if (now > b->e.woke && now - b->e.woke >= min) {
            if (done != NULL) {
                *done = b->e;
                done->end = now;
                done->cpu = cpu >= b->cpu0 ? cpu - b->cpu0 : 0;
            }
            ended = true;
        }
    }
    b->seen = true;
    b->on = false;
    b->off = now;
    b->off_cpu = cpu;
    b->off_waiting = waiting && !idle;
    b->off_idle = waiting && idle;
    if (b->off_waiting) {
        b->pending = *wait;
    }
    return ended;
}

/* The process's new main thread at `now`, before it first runs: its start is the stretch's first part. */
static inline void switch_busy_exec(struct switch_busy *b, uint64_t now)
{
    __builtin_memset(b, 0, sizeof(*b));
    b->open = true;
    b->e.launch = true;
    b->e.woke = now;
    b->off = now;
}

/* The thread is put on a core at `now`, made runnable at `made` (0: not known). */
static inline void switch_busy_dispatched(struct switch_busy *b, uint64_t now, uint64_t made)
{
    const uint64_t ready = made != 0 && made >= b->off && made <= now ? made : now;

    b->on = true;
    if (!b->seen) {
        if (b->open) {
            b->e.runnable += now - ready;
        }
        return;
    }
    if (b->off_idle) {
        __builtin_memset(&b->e, 0, sizeof(b->e));
        b->open = true;
        b->e.woke = ready;
        b->cpu0 = b->off_cpu;
    } else if (b->open && b->off_waiting) {
        struct switch_busy_wait w = b->pending;

        w.ticks = ready - b->off;
        b->e.blocked += w.ticks;
        b->e.waits++;
        if (w.hint < SWITCH_BUSY_HINTS) {
            b->e.hint_ticks[w.hint] += w.ticks;
            b->e.hint_waits[w.hint]++;
        }
        switch_busy_keep_longest(&b->e, &w);
    } else if (b->open) {
        b->e.preemptions++;
    }
    if (b->open) {
        b->e.runnable += now - ready;
    }
    b->off_waiting = b->off_idle = false;
}

/*
 * The open stretch's split as of `now`, for a capture while it lasts (zeros when none is open): its CPU time so far, from
 * the thread's CPU time `cpu`, and its blocked and run-queue time counting the segment it is in. `made`: when the thread
 * was last made runnable (0: it is not runnable). The split is otherwise counted at departures and dispatches only, so
 * a thread 64 s on a run queue would read 0.
 */
static inline void switch_busy_split_now(const struct switch_busy *b, uint64_t now, uint64_t cpu, uint64_t made,
                                         uint64_t *on, uint64_t *blocked, uint64_t *runnable)
{
    *on = *blocked = *runnable = 0;
    if (!b->open) {
        return;
    }
    *on = cpu >= b->cpu0 ? cpu - b->cpu0 : 0;
    *blocked = b->e.blocked;
    *runnable = b->e.runnable;
    if (b->on || now <= b->off) {
        return;
    }
    if (b->off_waiting) {
        const uint64_t woke = made != 0 && made >= b->off && made <= now ? made : now;

        *blocked += woke - b->off;
        *runnable += now - woke;
    } else {
        *runnable += now - b->off;
    }
}

/* The thread leaves a core still runnable with its user code at `pc` (switch_stall_user_where's `where` and value):
 * counted in the open stretch's buckets, a full table giving its least-counted bucket to a new one. */
static inline void switch_busy_sampled(struct switch_busy *b, uint8_t where, uint64_t pc)
{
    struct switch_busy_pc *least = &b->e.pcs[0];

    if (!b->open) {
        return;
    }
    b->e.samples++;
    pc &= ~63ull;
    for (unsigned int i = 0; i < SWITCH_BUSY_PCS; i++) {
        struct switch_busy_pc *p = &b->e.pcs[i];

        if (p->n != 0 && p->pc == pc && p->where == where) {
            p->n++;
            return;
        }
        if (p->n < least->n) {
            least = p;
        }
    }
    least->pc = pc;
    least->where = where;
    least->n = 1;
}

static inline uint64_t switch_busy_us(uint64_t ticks, uint32_t numer, uint32_t denom)
{
    return ticks * numer / denom / 1000u;
}

static inline size_t switch_busy_put(size_t size, size_t at, int n)
{
    if (n < 0 || at >= size) {
        return at;
    }
    return at + (size_t)n < size ? at + (size_t)n : size - 1;
}

static inline void switch_busy_where(char *out, size_t size, uint8_t where, uint64_t value)
{
    if (where == SWITCH_STALL_DSC) {
        snprintf(out, size, "dsc 0x%llx", (unsigned long long)value);
    } else if (where == SWITCH_STALL_MAIN) {
        snprintf(out, size, "main+0x%llx", (unsigned long long)value);
    } else {
        snprintf(out, size, "0x%llx", (unsigned long long)value);
    }
}

/* block_hint.h's name for a hint, or its number past the ones stall.h names. */
static inline void switch_busy_kind(char *out, size_t size, unsigned int hint)
{
    if (hint < SWITCH_STALL_WAIT_NAMES) {
        snprintf(out, size, "%s", switch_stall_wait_name(hint));
    } else {
        snprintf(out, size, "wait kind 0x%x", hint);
    }
}

/*
 * A finished stretch, after the caller's head (thread and length): on a core, blocked by kind (largest first, at most
 * `kinds` of them), waiting for a core, then the longest waits. Times in the timebase numer/denom. Returns the length
 * written, at most size - 1.
 */
static inline size_t switch_busy_format(char *out, size_t size, const struct switch_busy_episode *e, uint32_t numer,
                                        uint32_t denom, unsigned int kinds)
{
    bool used[SWITCH_BUSY_HINTS] = {false};
    char kind[40];
    size_t at = 0;

    if (size == 0) {
        return 0;
    }
    out[0] = '\0';
    at = switch_busy_put(size, at,
                         snprintf(out, size, "on core %llu us, blocked %llu us in %u waits (",
                                  (unsigned long long)switch_busy_us(e->cpu, numer, denom),
                                  (unsigned long long)switch_busy_us(e->blocked, numer, denom), e->waits));
    for (unsigned int k = 0; k < kinds; k++) {
        unsigned int best = SWITCH_BUSY_HINTS;

        for (unsigned int h = 0; h < SWITCH_BUSY_HINTS; h++) {
            if (!used[h] && e->hint_waits[h] != 0 &&
                (best == SWITCH_BUSY_HINTS || e->hint_ticks[h] > e->hint_ticks[best])) {
                best = h;
            }
        }
        if (best == SWITCH_BUSY_HINTS) {
            break;
        }
        used[best] = true;
        switch_busy_kind(kind, sizeof(kind), best);
        at = switch_busy_put(size, at,
                             snprintf(out + at, size - at, "%s%s %llu us/%u", k ? ", " : "", kind,
                                      (unsigned long long)switch_busy_us(e->hint_ticks[best], numer, denom),
                                      e->hint_waits[best]));
    }
    at = switch_busy_put(size, at,
                         snprintf(out + at, size - at, "), waiting for a core %llu us, %u preemptions; longest waits:",
                                  (unsigned long long)switch_busy_us(e->runnable, numer, denom), e->preemptions));
    for (unsigned int i = 0; i < SWITCH_BUSY_LONGEST && e->longest[i].ticks != 0; i++) {
        const struct switch_busy_wait *w = &e->longest[i];
        char pc[32], lr[32];

        switch_busy_where(pc, sizeof(pc), w->pc_where, w->pc);
        switch_busy_where(lr, sizeof(lr), w->lr_where, w->lr);
        switch_busy_kind(kind, sizeof(kind), w->hint);
        at =
            switch_busy_put(size, at,
                            snprintf(out + at, size - at, " %llu us %s, user pc %s lr %s, kernel 0x%llx, event 0x%llx;",
                                     (unsigned long long)switch_busy_us(w->ticks, numer, denom), kind, pc, lr,
                                     (unsigned long long)w->kernel, (unsigned long long)w->event));
    }
    if (e->samples == 0) {
        return at;
    }
    at = switch_busy_put(size, at,
                         snprintf(out + at, size - at,
                                  " user pc at its %u preemptions (the trap site when in the kernel):", e->samples));
    bool shown[SWITCH_BUSY_PCS] = {false};
    for (unsigned int k = 0; k < SWITCH_BUSY_PCS; k++) {
        unsigned int top = SWITCH_BUSY_PCS;
        char where[32];

        for (unsigned int i = 0; i < SWITCH_BUSY_PCS; i++) {
            if (!shown[i] && e->pcs[i].n != 0 && (top == SWITCH_BUSY_PCS || e->pcs[i].n > e->pcs[top].n)) {
                top = i;
            }
        }
        if (top == SWITCH_BUSY_PCS) {
            break;
        }
        shown[top] = true;
        switch_busy_where(where, sizeof(where), e->pcs[top].where, e->pcs[top].pc);
        at = switch_busy_put(size, at, snprintf(out + at, size - at, " %s x%u;", where, e->pcs[top].n));
    }
    return at;
}

#endif /* SWITCH_SCHED_BUSY_H */
