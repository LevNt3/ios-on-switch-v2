/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "excursion.h"
#include "channel.h"
#include "clock.h"
#include "timer.h"
#include "diagnostic.h"
#include "control.h"
#include "util.h"
#include <stddef.h>

extern int switch_a3_excursion_scan_request(void *, int, const uint8_t *, int, void *, int, int, int, int, int,
                                            const uint16_t *, int, int, int, void (*)(void *, uint32_t, void *), void *,
                                            int, int, void *, void (*)(void *, void *, uint32_t *), void *);
extern void *switch_a3_malloc_zero(uint32_t length);

struct switch_a3_excursion_state {
    uint8_t active, submitting, completed, entered;
    switch_a3_excursion_callback callback;
    void *context;
    uint32_t token, serial;
    uint64_t station_return_tsf;
    struct switch_a3_excursion_result result;
    struct switch_a3_timer timer;
};

static struct switch_a3_excursion_state *switch_a3_excursion;

static uint16_t switch_a3_excursion_channel(void *wlc)
{
    return *(uint16_t *)((uint8_t *)wlc + 0x468);
}

static int switch_a3_excursion_matches(const struct switch_a3_excursion_state *s, void *token)
{
    return s && s->active && (uintptr_t)token == s->token;
}

static void switch_a3_excursion_notify(const struct switch_a3_excursion_state *s, uint32_t event)
{
    struct switch_a3_excursion_result result = s->result;
    s->callback(s->context, event, &result);
}

static void switch_a3_excursion_finish(struct switch_a3_excursion_state *s)
{
    if (s->submitting || !s->completed)
        return;
    s->active = 0;
    switch_a3_excursion_notify(s, SWITCH_A3_EXCURSION_COMPLETED);
}

static void switch_a3_excursion_completed(void *token, uint32_t status, void *bsscfg)
{
    struct switch_a3_excursion_state *const s = switch_a3_excursion;
    if (!switch_a3_excursion_matches(s, token) || s->completed)
        return;
    const struct switch_a3_channel_binding *request = switch_a3_channel_current();
    struct switch_a3_excursion_result *result = &s->result;
    const int timer_status = switch_a3_timer_cancel_owned(&s->timer, request->wlc);
    uint16_t actual = 0;
    result->native_status = (int32_t)status;
    result->channel_result = switch_a3_channel_complete();
    if (timer_status || bsscfg != request->bsscfg || result->reason == SWITCH_A3_EXCURSION_OWNERSHIP_LOST ||
        result->channel_result == SWITCH_A3_CHANNEL_OWNERSHIP_LOST)
        result->reason = SWITCH_A3_EXCURSION_OWNERSHIP_LOST;
    else if (result->channel_result == SWITCH_A3_CHANNEL_CLOCK_FAILED)
        result->reason = SWITCH_A3_EXCURSION_CLOCK_FAILED;
    else if (result->channel_result == SWITCH_A3_CHANNEL_STATION_CHANGED)
        result->reason = SWITCH_A3_EXCURSION_RETURN_FAILED;
    else if (switch_a3_clock_read(request->wlc, &result->returned_tsf))
        result->reason = SWITCH_A3_EXCURSION_CLOCK_FAILED;
    else if ((actual = switch_a3_excursion_channel(request->wlc)) != request->home_chanspec)
        result->reason = SWITCH_A3_EXCURSION_RETURN_FAILED;
    else if (!result->reason && s->station_return_tsf && result->returned_tsf > s->station_return_tsf)
        result->reason = SWITCH_A3_EXCURSION_EXPIRED;
    else if (!result->reason && (status || !s->entered))
        result->reason = status ? SWITCH_A3_EXCURSION_NATIVE_FAILED : SWITCH_A3_EXCURSION_ENTRY_FAILED;
    SWITCH_A3_DIAG_COUNT(EXCURSION_RETURN);
    if (result->reason == SWITCH_A3_EXCURSION_RETURN_FAILED || result->reason == SWITCH_A3_EXCURSION_OWNERSHIP_LOST)
        switch_a3_control_record(result->reason == SWITCH_A3_EXCURSION_RETURN_FAILED ? SWITCH_A3_FAULT_CHANNEL_RETURN
                                                                                     : SWITCH_A3_FAULT_EXCURSION_OWNER,
                                 result->native_status, &result->owner, &s->timer, &result->returned_tsf,
                                 request->home_chanspec | ((uint32_t)actual << 16));
    s->completed = 1;
    switch_a3_excursion_finish(s);
}

#if DEVELOPMENT || DEBUG
void switch_a3_excursion_rx_ready(void *wlc)
{
    if (switch_a3_excursion)
        switch_a3_clock_read(wlc, &switch_a3_excursion->result.rx_ready_tsf);
}

static void switch_a3_excursion_rx_end(const struct switch_a3_excursion_state *s,
                                       const struct switch_a3_channel_binding *request)
{
    const struct switch_a3_excursion_result *result = &s->result;
    uint64_t now;
    if (result->rx_ready_tsf && switch_a3_channel_owned() &&
        switch_a3_excursion_channel(request->wlc) == request->target_chanspec &&
        !switch_a3_clock_read(request->wlc, &now) && now > result->rx_ready_tsf) {
        switch_a3_diagnostic.dwell_entered = result->rx_ready_tsf;
        switch_a3_diagnostic.dwell_returned = now;
        switch_a3_diagnostic.dwell_owner = result->owner;
        switch_a3_diagnostic.dwell_channel = request->target_chanspec;
    }
}
#endif

static int switch_a3_excursion_stop(struct switch_a3_excursion_state *s, uint32_t reason)
{
    const struct switch_a3_channel_binding *request = switch_a3_channel_current();
    SWITCH_A3_DIAG(if (!s->result.reason) switch_a3_excursion_rx_end(s, request));
    s->result.reason = reason;
    switch_a3_timer_cancel_owned(&s->timer, request->wlc);
    int status = switch_a3_channel_abort();
    if (status && s->active) {
        s->result.reason = SWITCH_A3_EXCURSION_OWNERSHIP_LOST;
        switch_a3_excursion_completed((void *)(uintptr_t)s->token, 4, switch_a3_channel_current()->bsscfg);
    }
    return status;
}

static void switch_a3_excursion_expired(void *token, uint64_t requested, uint64_t actual, uint32_t session,
                                        uint32_t epoch)
{
    (void)actual;
    struct switch_a3_excursion_state *const s = switch_a3_excursion;
    const struct switch_a3_channel_binding *request = switch_a3_channel_current();
    if (!switch_a3_excursion_matches(s, token) || s->completed || requested != request->expiry_tsf ||
        session != request->session || epoch != request->clock_epoch)
        return;
    const int status = s->timer.snapshot.status;
    uint32_t reason = SWITCH_A3_EXCURSION_EXPIRED;
    if (status == -1)
        reason = SWITCH_A3_EXCURSION_OWNERSHIP_LOST;
    else if (s->timer.fault == SWITCH_A3_FAULT_CLOCK_BACKWARD)
        reason = SWITCH_A3_EXCURSION_CLOCK_BACKWARD;
    else if (s->timer.fault == SWITCH_A3_FAULT_TIMER_EARLY || s->timer.fault == SWITCH_A3_FAULT_TIMER_ARM)
        reason = SWITCH_A3_EXCURSION_TIMER_FAILED;
    else if (status)
        reason = SWITCH_A3_EXCURSION_CLOCK_FAILED;
    switch_a3_excursion_stop(s, reason);
}

static void switch_a3_excursion_entered(void *wlc, void *token, uint32_t *dwell)
{
    struct switch_a3_excursion_state *const s = switch_a3_excursion;
    if (!switch_a3_excursion_matches(s, token) || s->completed || !dwell)
        return;
    const struct switch_a3_channel_binding *request = switch_a3_channel_current();
    uint64_t now;
    uint16_t actual;
    if (wlc != request->wlc || s->entered || !switch_a3_channel_owned() || switch_a3_clock_read(wlc, &now) ||
        now >= request->expiry_tsf || (actual = switch_a3_excursion_channel(wlc)) != request->target_chanspec) {
        *dwell = 0;
        switch_a3_excursion_stop(s, SWITCH_A3_EXCURSION_ENTRY_FAILED);
        return;
    }
    *dwell = ((uint32_t)(request->expiry_tsf - now) + 999u) / 1000u;
    s->entered = 1;
    SWITCH_A3_DIAG_COUNT(EXCURSION_ENTER);
    switch_a3_excursion_notify(s, SWITCH_A3_EXCURSION_ENTERED);
}

int switch_a3_excursion_start(const struct switch_a3_excursion_request *request, switch_a3_excursion_callback callback,
                              void *context)
{
    if (!request || !request->wlc || !request->bsscfg || !callback || !request->session || !request->clock_epoch ||
        !request->generation || !request->home_chanspec || !request->target_chanspec ||
        !*((uint8_t *)request->wlc + 25) || switch_a3_excursion_channel(request->wlc) != request->home_chanspec)
        return -2;
    struct switch_a3_excursion_state *s = switch_a3_excursion;
    if (s && s->active)
        return -16;
    if (s && s->serial == UINT32_MAX)
        return -27;
    uint64_t now;
    int status = switch_a3_clock_read(request->wlc, &now);
    if (status)
        return status;
    if (request->expiry_tsf <= now || request->expiry_tsf - now > 65535u * 1000u)
        return -29;
    if (*((uint8_t *)request->bsscfg + 8) && request->target_chanspec != request->home_chanspec &&
        (!request->station_bound_verified || !request->station_return_tsf ||
         request->expiry_tsf > request->station_return_tsf))
        return -23;
    if (s && s->timer.snapshot.armed)
        return -16;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return -27;
        switch_a3_excursion = s;
    }
    status = switch_a3_timer_initialize_owned(&s->timer, request->wlc);
    if (status)
        return status;
    void *token = (void *)(uintptr_t)++s->serial;
    struct switch_a3_channel_binding binding = {
        .wlc = request->wlc,
        .bsscfg = request->bsscfg,
        .completion = (uintptr_t)switch_a3_excursion_completed,
        .entered = (uintptr_t)switch_a3_excursion_entered,
        .completion_context = token,
        .entered_context = token,
        .expiry_tsf = request->expiry_tsf,
        .session = request->session,
        .clock_epoch = request->clock_epoch,
        .generation = request->generation,
        .home_chanspec = request->home_chanspec,
        .target_chanspec = request->target_chanspec,
    };
    status = switch_a3_channel_claim(&binding);
    if (status)
        return status;
    s->station_return_tsf = request->station_return_tsf;
    const struct switch_a3_channel_binding *bound = switch_a3_channel_current();
#if defined(SWITCH_A3_ROM_LIBC) && SWITCH_A3_ROM_LIBC
    switch_a3_memzero(&s->result, sizeof s->result);
#else
    for (size_t index = 0; index < sizeof s->result; ++index)
        ((uint8_t *)&s->result)[index] = 0;
#endif
    s->result.session = bound->session;
    s->result.clock_epoch = bound->clock_epoch;
    s->result.generation = bound->generation;
    s->callback = callback;
    s->context = context;
    s->token = (uintptr_t)token;
    s->active = s->submitting = 1;
    s->completed = s->entered = 0;
    static const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    uint32_t ssid[9];
#if defined(SWITCH_A3_ROM_LIBC) && SWITCH_A3_ROM_LIBC
    switch_a3_memzero(ssid, sizeof ssid);
#else
    for (size_t index = 0; index < 9; ++index)
        ssid[index] = 0;
#endif
    status = switch_a3_timer_arm_owned(&s->timer, bound->wlc, bound->expiry_tsf, bound->session, bound->clock_epoch,
                                       switch_a3_excursion_expired, token);
    if (!status) {
        status = switch_a3_clock_read(bound->wlc, &now);
        if (!status && now >= bound->expiry_tsf)
            status = SWITCH_A3_TIMER_ELAPSED;
        if (status) {
            const int cancelled = switch_a3_timer_cancel_owned(&s->timer, bound->wlc);
            if (cancelled)
                status = cancelled;
        }
    }
    if (status) {
        switch_a3_channel_complete();
        s->active = s->submitting = 0;
        return status == SWITCH_A3_TIMER_ELAPSED ? -29 : status;
    }
    const uint32_t dwell = ((uint32_t)(bound->expiry_tsf - now) + 999u) / 1000u;
    SWITCH_A3_DIAG_COUNT(EXCURSION_START);
    status = switch_a3_excursion_scan_request(bound->wlc, 2, broadcast, 1, ssid, 1, 0, dwell, dwell, -1,
                                              &bound->target_chanspec, 1, 0, 0, switch_a3_excursion_completed, token,
                                              11, 0, bound->bsscfg, switch_a3_excursion_entered, token);
    if (status && !s->completed)
        switch_a3_excursion_completed(token, (uint32_t)status, bound->bsscfg);
    const int retired = s->completed;
    s->submitting = 0;
    switch_a3_excursion_finish(s);
    return status && retired ? -16 : status;
}

int switch_a3_excursion_cancel(void *wlc, uint32_t session, uint32_t epoch, uint32_t generation)
{
    struct switch_a3_excursion_state *const s = switch_a3_excursion;
    if (!s || !s->active)
        return 0;
    const struct switch_a3_channel_binding *request = switch_a3_channel_current();
    if (wlc != request->wlc || session != request->session || epoch != request->clock_epoch ||
        generation != request->generation)
        return -25;
    return switch_a3_excursion_stop(s, SWITCH_A3_EXCURSION_CANCELLED);
}

uint32_t switch_a3_excursion_pending(void)
{
    return switch_a3_excursion ? switch_a3_excursion->active : 0;
}
