/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "scheduler.h"
#include "beacon.h"
#include "channel.h"
#include "clock.h"
#include "excursion.h"
#include "timer.h"
#include "tx.h"
#include "ack.h"
#include "diagnostic.h"
#include "control.h"
#include "util.h"
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
#include "awdl_fullmac.h"
#endif

extern uint16_t switch_a3_tx_phy_chanspec(void *pi);
extern void *switch_a3_malloc_zero(uint32_t length);

struct switch_a3_scheduler_state {
    uint8_t installed, running, allowed, stepping, parked, clock_valid, quiescing, beacon_wait, capped, pm_retried;
    uint16_t home, target, reason;
    void *wlc, *context;
    void (*changed)(void *, int);
    int fault;

    union {
        struct switch_a3_owner owner;

        struct {
            uint32_t session, epoch, generation;
        };
    };

    uint64_t until, window_end, observed_tsf;
    struct switch_a3_timer timer;
    struct switch_a3_schedule schedule;
};

static struct switch_a3_scheduler_state *switch_a3_scheduler;

static uint16_t switch_a3_scheduler_channel(void *wlc)
{
    if (!wlc || !*((const uint8_t *)wlc + 25))
        return 0;
    void *band = *(void **)((uint8_t *)wlc + 32);
    void *pi = band ? *(void **)((uint8_t *)band + 16) : 0;
    return pi ? switch_a3_tx_phy_chanspec(pi) : 0;
}

static int switch_a3_scheduler_chan_ok(void *wlc, uint16_t home, uint16_t chanspec)
{
    if (switch_a3_channel_usable(wlc, chanspec))
        return 1;
    void *bsscfg = switch_a3_station_bsscfg(wlc);
    return bsscfg && *((const uint8_t *)bsscfg + 8) && home && chanspec == switch_a3_channel_control(home);
}

static void switch_a3_scheduler_step(void);

static void switch_a3_scheduler_fault(int error, uint16_t reason)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    SWITCH_A3_DIAG_COUNT(SCHED_FAULT);
    s->running = s->allowed = 0;
    s->fault = error;
    s->reason = reason;
    switch_a3_control_record(reason, error, &s->owner, s->timer.fault == reason ? &s->timer : 0,
                             s->timer.fault == reason ? &s->timer.snapshot.actual_tsf : 0,
                             s->target | ((uint32_t)switch_a3_scheduler_channel(s->wlc) << 16));
    switch_a3_timer_cancel_owned(&s->timer, s->wlc);
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_slot_exit(s->wlc);
#endif
    if (s->changed)
        s->changed(s->context, error);
}

static void switch_a3_scheduler_due(void *context, uint64_t requested, uint64_t actual, uint32_t session,
                                    uint32_t epoch)
{
    (void)context;
    (void)requested;
    (void)actual;
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (s->running && session == s->session && epoch == s->epoch) {
        if (s->timer.snapshot.status)
            switch_a3_scheduler_fault(s->timer.snapshot.status, s->timer.fault);
        else
            switch_a3_scheduler_step();
    }
}

static void switch_a3_scheduler_defer(void)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    const int status = switch_a3_timer_defer_owned(&s->timer, s->wlc, s->session, s->epoch, switch_a3_scheduler_due, 0);
    if (status)
        switch_a3_scheduler_fault(status, s->timer.fault);
}

static void switch_a3_scheduler_arm(uint64_t deadline)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    const int result =
        switch_a3_timer_arm_owned(&s->timer, s->wlc, deadline, s->session, s->epoch, switch_a3_scheduler_due, 0);
    if (result == SWITCH_A3_TIMER_ELAPSED) {
        s->allowed = 0;
        switch_a3_scheduler_defer();
    } else if (result) {
        switch_a3_scheduler_fault(result, s->timer.fault);
    }
}

static __attribute__((noinline)) uint32_t switch_a3_scheduler_phase(uint64_t elapsed, uint32_t period)
{
    uint32_t remainder = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        remainder = (remainder << 1) | (uint32_t)(elapsed >> 63);
        elapsed <<= 1;
        if (remainder >= period)
            remainder -= period;
    }
    return remainder;
}

__attribute__((noinline)) static uint16_t switch_a3_scheduler_window(uint64_t now, uint64_t *boundary, int *allowed)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    const struct switch_a3_schedule *schedule = &s->schedule;
    if (now < schedule->anchor_tsf) {
        *boundary = schedule->anchor_tsf;
        *allowed = 0;
        return s->home;
    }
    const uint32_t phase = switch_a3_scheduler_phase(now - schedule->anchor_tsf, schedule->period_us);
    uint32_t end = 0, slot = 0;
    for (; slot < schedule->slot_count; ++slot) {
        end += schedule->slots[slot].dwell_us;
        if (phase < end)
            break;
    }
    const uint16_t requested = schedule->slots[slot].chanspec;
    *allowed = requested != 0;
    uint32_t remaining = end - phase;
    for (unsigned count = 1; count < schedule->slot_count; ++count) {
        slot = (slot + 1u) % schedule->slot_count;
        if (schedule->slots[slot].chanspec != requested)
            break;
        remaining += schedule->slots[slot].dwell_us;
    }
    *boundary = now + remaining;
    return !requested || requested == switch_a3_channel_control(s->home) ? s->home : requested;
}

static __attribute__((noinline)) void switch_a3_scheduler_enter_slot(struct switch_a3_scheduler_state *s)
{
    switch_a3_tx_wake(s->wlc);
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_slot_enter(s->wlc, s->target, s->until, s->session, s->epoch);
#endif
}

static void switch_a3_scheduler_excursion(void *context, uint32_t event,
                                          const struct switch_a3_excursion_result *result)
{
    (void)context;
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (result->session != s->session || result->clock_epoch != s->epoch || result->generation != s->generation)
        return;
    if (event == SWITCH_A3_EXCURSION_ENTERED) {
        const int status = switch_a3_ack_reconcile(s->wlc);
        if (status) {
            switch_a3_scheduler_fault(status, SWITCH_A3_FAULT_ACK);
            return;
        }
        s->allowed = s->running;
        if (s->allowed) {
            SWITCH_A3_DIAG(switch_a3_excursion_rx_ready(s->wlc));
            switch_a3_scheduler_enter_slot(s);
        }
        return;
    }
    s->allowed = 0;
    s->quiescing = 0;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_slot_exit(s->wlc);
#endif
    static const uint8_t fault_reasons[] = {
        [SWITCH_A3_EXCURSION_RETURN_FAILED - SWITCH_A3_EXCURSION_RETURN_FAILED] = SWITCH_A3_FAULT_CHANNEL_RETURN,
        [SWITCH_A3_EXCURSION_OWNERSHIP_LOST - SWITCH_A3_EXCURSION_RETURN_FAILED] = SWITCH_A3_FAULT_EXCURSION_OWNER,
        [SWITCH_A3_EXCURSION_CLOCK_FAILED - SWITCH_A3_EXCURSION_RETURN_FAILED] = SWITCH_A3_FAULT_CLOCK_UNSTABLE,
        [SWITCH_A3_EXCURSION_CLOCK_BACKWARD - SWITCH_A3_EXCURSION_RETURN_FAILED] = SWITCH_A3_FAULT_CLOCK_BACKWARD,
        [SWITCH_A3_EXCURSION_TIMER_FAILED - SWITCH_A3_EXCURSION_RETURN_FAILED] = SWITCH_A3_FAULT_TIMER_EARLY,
    };
    const uint32_t fault_idx = result->reason - SWITCH_A3_EXCURSION_RETURN_FAILED;
    if (fault_idx < sizeof fault_reasons) {
        const uint16_t reason = fault_reasons[fault_idx];
        switch_a3_scheduler_fault(reason == SWITCH_A3_FAULT_CLOCK_BACKWARD ? -35 : -1, reason);
    } else if (s->running && !s->stepping) {
        if (result->reason == SWITCH_A3_EXCURSION_OK && !s->capped && s->until >= s->window_end) {
            switch_a3_scheduler_step();
        } else {
            uint64_t next = s->window_end;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
            const int capped = s->capped;
            const uint32_t dwell_cap = switch_a3_awdl_excursion_cap_us();
            const int retry_pm = dwell_cap == 0u || !s->pm_retried;
            const uint32_t pm_retry = dwell_cap ? 10000u : (switch_a3_awdl_is_data_active() ? 16384u : 5000u);
            const uint32_t pm_min_left = dwell_cap ? 16000u : 2000u;
#else
            const int capped = 0;
            const uint32_t dwell_cap = 0u;
            const int retry_pm = 1;
            const uint32_t pm_retry = 5000u;
            const uint32_t pm_min_left = 2000u;
#endif
            if (!capped && result->reason == SWITCH_A3_EXCURSION_EXPIRED && s->until < next &&
                next - s->until > 10240u + 5000u + 8000u) {
                next = s->until + 10240u + 5000u;
                s->beacon_wait = 1;
            } else if (retry_pm && result->reason == SWITCH_A3_EXCURSION_ENTRY_FAILED &&
                       result->channel_result == SWITCH_A3_CHANNEL_NO_PM_ACK && result->returned_tsf &&
                       next > result->returned_tsf && next - result->returned_tsf > pm_retry + pm_min_left) {
                if (dwell_cap)
                    s->pm_retried = 1;
                next = result->returned_tsf + pm_retry;
            }
            switch_a3_scheduler_arm(next);
        }
    } else if (!s->running && s->changed) {
        s->changed(s->context, 0);
    }
}

static void switch_a3_scheduler_step(void)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!s->running || s->stepping || s->parked)
        return;
    s->beacon_wait = 0;
    s->capped = 0;
    uint64_t now, boundary;
    if (switch_a3_clock_read(s->wlc, &now)) {
        switch_a3_scheduler_fault(-1, SWITCH_A3_FAULT_CLOCK_UNSTABLE);
        return;
    }
    if (s->clock_valid && now < s->observed_tsf) {
        s->timer.fault = SWITCH_A3_FAULT_CLOCK_BACKWARD;
        s->timer.snapshot.actual_tsf = now;
        switch_a3_scheduler_fault(-35, SWITCH_A3_FAULT_CLOCK_BACKWARD);
        return;
    }
    s->observed_tsf = now;
    s->clock_valid = 1;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    s->stepping = 1;
    switch_a3_awdl_poll_load(s->wlc, now);
    s->stepping = 0;
#endif
    int allowed;
    const uint16_t target = switch_a3_scheduler_window(now, &boundary, &allowed);
    s->allowed = 0;
    if (boundary <= now) {
        switch_a3_scheduler_fault(-29, SWITCH_A3_FAULT_TIMER_ARM);
        return;
    }
    if (switch_a3_excursion_pending())
        return;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_slot_exit(s->wlc);
#endif
    const uint16_t cur_ch = switch_a3_scheduler_channel(s->wlc);
    if (cur_ch != s->home) {
        s->parked = 2;
        s->reason = SWITCH_A3_FAULT_HOME_CHANGED;
        switch_a3_timer_cancel_owned(&s->timer, s->wlc);
        switch_a3_control_record(SWITCH_A3_FAULT_HOME_CHANGED, -25, &s->owner, 0, &now,
                                 s->home | ((uint32_t)cur_ch << 16));
        if (s->changed)
            s->changed(s->context, 0);
        return;
    }
    uint64_t block_next = boundary;
    if (allowed && !switch_a3_scheduler_chan_ok(s->wlc, s->home, switch_a3_channel_control(target)))
        goto blocked;
    if (boundary != s->window_end || target == s->home)
        s->pm_retried = 0;
    s->target = target;
    s->window_end = boundary;
    s->until = boundary;
    if (target == s->home) {
        const int status = switch_a3_ack_reconcile(s->wlc);
        if (status) {
            switch_a3_scheduler_fault(status, SWITCH_A3_FAULT_ACK);
            return;
        }
        s->allowed = allowed;
        uint64_t wake = boundary;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
        if (!allowed) {
            const uint32_t poll_us = switch_a3_awdl_home_poll_us();
            if (poll_us && boundary - now > poll_us)
                wake = now + poll_us;
        }
#endif
        switch_a3_scheduler_arm(wake);
        if (s->running && allowed)
            switch_a3_scheduler_enter_slot(s);
        return;
    }
    void *bsscfg = switch_a3_station_bsscfg(s->wlc);
    uint64_t station_return = 0;
    if (!bsscfg) {
        switch_a3_scheduler_fault(-25, SWITCH_A3_FAULT_HOME_CHANGED);
        return;
    }
    if (*((const uint8_t *)bsscfg + 8)) {
        const int bound_err = switch_a3_beacon_bound(s->wlc, s->home, now, &bsscfg, &station_return);
        if (bound_err) {
            s->beacon_wait = 1;
            if (bound_err == -11 && now + 8192u + 8000u < boundary)
                block_next = now + 8192u;
            goto blocked;
        }
        /* Keep the ten-TU TBTT guard and skip sub-8 ms pre-TBTT slivers to avoid double PM-null thrashing. */
        if (station_return <= now || station_return - now <= 10240u + 8000u) {
            const uint64_t retry = station_return + 5000u;
            if (station_return > now && retry + 8000u < boundary) {
                s->beacon_wait = 1;
                block_next = retry;
            }
            goto blocked;
        }
        const uint64_t guarded = station_return - 10240u;
        if (guarded < s->until)
            s->until = guarded;
    }
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    const uint32_t dwell_cap = switch_a3_awdl_excursion_cap_us();
    if (dwell_cap && now + dwell_cap < s->until) {
        s->until = now + dwell_cap;
        s->capped = 1;
    }
#endif
    if (s->until <= now || s->until - now < 8000u)
        goto blocked;
    const struct switch_a3_excursion_request request = {
        .wlc = s->wlc,
        .bsscfg = bsscfg,
        .expiry_tsf = s->until,
        .station_return_tsf = station_return,
        .session = s->session,
        .clock_epoch = s->epoch,
        .generation = s->generation,
        .home_chanspec = s->home,
        .target_chanspec = target,
        .station_bound_verified = station_return != 0,
    };
    s->stepping = 1;
    const int status = switch_a3_excursion_start(&request, switch_a3_scheduler_excursion, 0);
    s->stepping = 0;
    if (!switch_a3_excursion_pending()) {
        s->allowed = 0;
        if (!s->running)
            return;
        if (!status || status == -16 || status == -29) {
            switch_a3_scheduler_arm(boundary);
            return;
        }
    }
    if (status)
        switch_a3_scheduler_fault(status, SWITCH_A3_FAULT_EXCURSION_OWNER);
    return;
blocked:
    SWITCH_A3_DIAG_COUNT(SCHED_BLOCK);
    switch_a3_scheduler_arm(block_next);
}

int switch_a3_scheduler_validate(void *wlc, const struct switch_a3_schedule *schedule, int allow_empty)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!schedule || !schedule->slot_count || schedule->slot_count > SWITCH_A3_MAX_SLOTS || !schedule->period_us ||
        schedule->period_us > 0x7fffffffu || schedule->anchor_tsf > UINT64_MAX - schedule->period_us)
        return -2;
    const uint16_t current =
        s && s->installed && s->wlc == wlc && s->parked != 1 ? s->home : switch_a3_channel_home(wlc);
    if (!current || !switch_a3_station_bsscfg(wlc))
        return -25;
    const uint16_t home_control = switch_a3_channel_control(current);
    if (schedule->infra_chanspec && schedule->infra_chanspec != home_control)
        return SWITCH_A3_CHANNEL_CONTEXT_CHANGED;
    uint64_t total = 0;
    int active = 0;
    for (uint32_t index = 0; index < SWITCH_A3_MAX_SLOTS; ++index) {
        const struct switch_a3_slot *slot = &schedule->slots[index];
        if (slot->reserved || (index >= schedule->slot_count && (slot->chanspec || slot->dwell_us)))
            return -2;
        if (index >= schedule->slot_count)
            continue;
        if (!slot->dwell_us)
            return -2;
        if (slot->chanspec && !switch_a3_scheduler_chan_ok(wlc, current, slot->chanspec))
            return -23;
        active |= slot->chanspec != 0;
        total += slot->dwell_us;
    }
    if (total != schedule->period_us)
        return -2;
    if (!active && !allow_empty)
        return -23;
    return 0;
}

int switch_a3_scheduler_home_ready(void *wlc)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    const uint16_t native = switch_a3_channel_home(wlc);
    const uint16_t home = s && s->installed && s->wlc == wlc && s->parked != 1 ? s->home : native;
    return !switch_a3_excursion_pending() && home && native == home && switch_a3_scheduler_channel(wlc) == home;
}

int switch_a3_scheduler_quiesce(void)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!s)
        return 0;
    s->running = s->allowed = s->beacon_wait = s->pm_retried = 0;
    s->quiescing = 1;
    const int status = switch_a3_timer_cancel_owned(&s->timer, s->wlc);
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_slot_exit(s->wlc);
#endif
    if (switch_a3_excursion_pending()) {
        const int result = switch_a3_excursion_cancel(s->wlc, s->session, s->epoch, s->generation);
        if (result)
            return result;
    }
    return switch_a3_excursion_pending() ? -16 : status;
}

uint16_t switch_a3_scheduler_fault_reason(void)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    return s ? s->reason : 0;
}

const struct switch_a3_owner *switch_a3_scheduler_owner(void)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    return s ? &s->owner : 0;
}

int switch_a3_scheduler_install(void *wlc, const struct switch_a3_schedule *schedule)
{
    struct switch_a3_scheduler_state *s = switch_a3_scheduler;
    const int status = switch_a3_scheduler_validate(wlc, schedule, s ? s->installed : 0);
    if (status)
        return status;
    if (!switch_a3_scheduler_home_ready(wlc))
        return -16;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return -27;
        switch_a3_scheduler = s;
    }
    switch_a3_memcpy(&s->schedule, schedule, sizeof *schedule);
    s->wlc = wlc;
    if (!s->installed || s->parked == 1) {
        s->home = switch_a3_channel_home(wlc);
        switch_a3_beacon_reset(wlc);
    }
    s->installed = 1;
    s->fault = 0;
    s->reason = SWITCH_A3_FAULT_NONE;
    s->parked = s->clock_valid = s->quiescing = s->beacon_wait = s->pm_retried = 0;
    unsigned active = 0;
    for (unsigned index = 0; index < schedule->slot_count; ++index)
        active |= schedule->slots[index].chanspec;
    s->parked = !active;
    return 0;
}

int switch_a3_scheduler_start(void *wlc, uint16_t *chanspec)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!chanspec || !s || !s->installed || s->wlc != wlc)
        return -25;
    if (switch_a3_scheduler_channel(wlc) != s->home)
        return SWITCH_A3_CHANNEL_CONTEXT_CHANGED;
    const int status = switch_a3_timer_initialize_owned(&s->timer, wlc);
    if (status)
        return status;
    *chanspec = s->home;
    return 0;
}

int switch_a3_scheduler_run(void *wlc, uint32_t session, uint32_t epoch, uint32_t generation,
                            void (*changed)(void *, int), void *context)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!s || !s->installed || s->wlc != wlc || !session || !epoch || !generation)
        return -2;
    s->session = session;
    s->epoch = epoch;
    s->generation = generation;
    s->changed = changed;
    s->context = context;
    s->running = 1;
    switch_a3_scheduler_step();
    return s->fault;
}

int switch_a3_scheduler_stop(void)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!s)
        return 0;
    s->installed = 0;
    return switch_a3_scheduler_quiesce();
}

static __attribute__((noinline)) int switch_a3_scheduler_admit_impl(void *wlc, uint16_t expected, uint16_t *out,
                                                                    uint64_t *until)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    uint64_t now;
    if (!until || !s || !s->running || !s->allowed || s->wlc != wlc)
        return -35;
    const uint16_t ctrl = switch_a3_channel_control(switch_a3_scheduler_channel(wlc));
    if ((out ? !ctrl : ctrl != expected) || switch_a3_clock_read(wlc, &now) || now >= s->until ||
        !switch_a3_scheduler_chan_ok(wlc, s->home, ctrl))
        return -35;
    if (out)
        *out = ctrl;
    *until = s->until;
    return 0;
}

int switch_a3_scheduler_admit(void *wlc, uint16_t chanspec, uint64_t *until)
{
    return switch_a3_scheduler_admit_impl(wlc, chanspec, 0, until);
}

int switch_a3_scheduler_admit_current(void *wlc, uint16_t *chanspec, uint64_t *until)
{
    return chanspec ? switch_a3_scheduler_admit_impl(wlc, 0, chanspec, until) : -35;
}

int switch_a3_scheduler_update_slots(void *wlc, const uint16_t chanspecs[SWITCH_A3_MAX_SLOTS])
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!chanspecs || !s || !s->installed || !s->running || s->parked || s->wlc != wlc ||
        s->schedule.slot_count != SWITCH_A3_MAX_SLOTS)
        return -16;
    int active = 0, changed = 0;
    for (unsigned i = 0; i < SWITCH_A3_MAX_SLOTS; ++i) {
        if (chanspecs[i] && !switch_a3_scheduler_chan_ok(wlc, s->home, chanspecs[i]))
            return -23;
        active |= chanspecs[i] != 0;
        changed |= s->schedule.slots[i].chanspec != chanspecs[i];
    }
    if (!active)
        return -23;
    if (!changed)
        return 0;
    for (unsigned i = 0; i < SWITCH_A3_MAX_SLOTS; ++i)
        s->schedule.slots[i].chanspec = chanspecs[i];
    /* Recalculate a coalesced home window immediately so newly-activated away slots are not skipped. */
    if (!switch_a3_excursion_pending() && !s->stepping)
        switch_a3_scheduler_defer();
    return 0;
}

__attribute__((noinline)) void switch_a3_scheduler_observed(void *wlc)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!s || s->wlc != wlc || switch_a3_excursion_pending())
        return;
    if (!s->running) {
        if (s->installed && s->quiescing && switch_a3_scheduler_home_ready(wlc)) {
            s->quiescing = 0;
            if (s->changed)
                s->changed(s->context, 0);
        }
        return;
    }
    if (s->parked) {
        const int active = s->parked != 1;
        const uint16_t home = switch_a3_channel_home(wlc);
        if (active && home && home != s->home) {
            switch_a3_scheduler_fault(-25, SWITCH_A3_FAULT_HOME_CHANGED);
            return;
        }
        if (!switch_a3_scheduler_home_ready(wlc) || (!active && switch_a3_tx_pending()))
            return;
        if (home != s->home && s->changed) {
            s->home = home;
            s->changed(s->context, 0);
        }
        if (!active)
            return;
        s->home = home;
        s->parked = 0;
        if (s->changed)
            s->changed(s->context, 0);
        switch_a3_scheduler_defer();
        return;
    }
    if (s->beacon_wait) {
        s->beacon_wait = 0;
        s->capped = 0;
        switch_a3_scheduler_defer();
    }
}

uint64_t switch_a3_scheduler_anchor(void)
{
    const struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    return s && s->installed ? s->schedule.anchor_tsf : 0;
}

void switch_a3_scheduler_adjust_anchor(uint64_t anchor_tsf)
{
    struct switch_a3_scheduler_state *const s = switch_a3_scheduler;
    if (!s || !s->installed || !s->running || anchor_tsf > UINT64_MAX - s->schedule.period_us)
        return;
    if (s->schedule.anchor_tsf == anchor_tsf)
        return;
    s->schedule.anchor_tsf = anchor_tsf;
    if (!s->parked && !s->quiescing && !s->stepping && !switch_a3_excursion_pending())
        switch_a3_scheduler_defer();
}
