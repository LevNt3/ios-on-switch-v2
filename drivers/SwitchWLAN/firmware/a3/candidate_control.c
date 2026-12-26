/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "control.h"
#include "ack.h"
#include "channel.h"
#include "clock.h"
#include "rx.h"
#include "timer.h"
#include "wire.h"
#include "scheduler.h"
#include "tx.h"
#include "beacon.h"
#include "excursion.h"
#include "diagnostic.h"
#include "util.h"
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
#include "awdl_fullmac.h"
#endif

extern void *switch_a3_malloc_zero(uint32_t length);

struct switch_a3_control_state_data {
    uint8_t clock_valid, stopping, quiescing, native_up;
    void *wlc;

    union {
        struct switch_a3_owner owner;

        struct {
            uint32_t session, clock_epoch, state_generation;
        };
    };

    uint32_t applied_generation, state;
    uint32_t address_generation, schedule_generation, bound_generation;
    uint32_t state_revision;
    int32_t stop_status, fault_status;
    uint64_t last_tsf;
    struct switch_a3_configuration configuration;
    struct switch_a3_ring_binding rings;
};

static struct switch_a3_control_state_data *switch_a3_control_state;

#define switch_a3_control_copy switch_a3_memcpy
#define switch_a3_control_zero switch_a3_memzero

#if DEVELOPMENT || DEBUG
__attribute__((noinline, noclone)) void switch_a3_control_record(uint16_t reason, int error,
                                                                 const struct switch_a3_owner *owner,
                                                                 const struct switch_a3_timer *timer,
                                                                 const uint64_t *actual, uint32_t channels)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!reason || !s)
        return;
    struct switch_a3_fault_record *record = &switch_a3_diagnostic.latest_fault;
    if (!owner)
        owner = &s->owner;
    const int timed = timer && timer->snapshot.session_generation == owner->session &&
                      timer->snapshot.clock_generation == owner->epoch && reason != SWITCH_A3_FAULT_CLOCK_UNSTABLE;
    record->observed_tsf = timer ? (timed ? timer->observed_tsf : 0) : s->last_tsf;
    record->deadline_tsf = timed ? timer->snapshot.requested_tsf : 0;
    record->actual_tsf = (timer && !timed) || !actual ? 0 : *actual;
    if (!++record->sequence)
        record->sequence = 1;
    switch_a3_control_copy(&record->session, owner, sizeof *owner);
    record->reason = reason;
    record->native_error = (int16_t)__builtin_arm_ssat(error, 16);
    record->target_chanspec = (uint16_t)channels;
    record->actual_chanspec = (uint16_t)(channels >> 16);
    if (!switch_a3_diagnostic.first_fault.sequence)
        switch_a3_control_copy(&switch_a3_diagnostic.first_fault, record, sizeof *record);
}
#endif

uint32_t switch_a3_control_features(void)
{
    return SWITCH_A3_FEATURE_RX | SWITCH_A3_FEATURE_ACK | SWITCH_A3_FEATURE_TX | SWITCH_A3_FEATURE_SCHEDULE |
           SWITCH_A3_FEATURE_COEX | SWITCH_A3_FEATURE_CLOCK
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
           | SWITCH_A3_FEATURE_FULLMAC_AWDL | SWITCH_A3_FEATURE_FULLMAC_DATA
#endif
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
           | SWITCH_A3_FEATURE_EN0_OFFLOAD
#endif
        ;
}

__attribute__((noinline)) static void switch_a3_control_report(struct switch_a3_reply *reply)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    reply->clock_epoch = s->clock_epoch;
    reply->applied_generation = s->applied_generation;
    reply->state = s->state;
    reply->features = switch_a3_control_features();
    reply->tx_credits = reply->state == SWITCH_A3_RUNNING ? switch_a3_tx_credits() : 0;
    reply->pending_rx = switch_a3_rx_pending();
    if (!++s->state_revision)
        ++s->state_revision;
    reply->state_generation = s->state_generation;
    reply->state_revision = s->state_revision;
    reply->fault_status = s->fault_status ? s->fault_status : s->stop_status;
    reply->legal_social_channels = switch_a3_channel_socials(s->wlc);
    reply->home_chanspec = switch_a3_channel_home(s->wlc);
}

static __attribute__((noinline)) void switch_a3_reply_init(struct switch_a3_reply *reply, uint32_t magic)
{
    switch_a3_control_zero(reply, sizeof *reply);
    reply->magic = magic;
    reply->version = SWITCH_A3_WIRE_VERSION;
    reply->header_bytes = reply->total_bytes = sizeof *reply;
    reply->firmware_generation = 1;
}

static void switch_a3_control_notice(void)
{
    const struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s->session)
        return;
    struct switch_a3_reply reply;
    switch_a3_reply_init(&reply, SWITCH_A3_STATE_MAGIC);
    reply.session = s->session;
    switch_a3_control_report(&reply);
    if (s->native_up)
        switch_a3_clock_read(s->wlc, &reply.tsf);
    switch_a3_rx_event(s->wlc, &reply, sizeof reply);
}

SWITCH_A3_INIT_TEXT void switch_a3_control_initialize(void *wlc)
{
    struct switch_a3_control_state_data *s = switch_a3_control_state;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return;
        switch_a3_control_state = s;
    } else {
        switch_a3_control_zero(s, sizeof *s);
    }
    s->wlc = wlc;
    s->clock_epoch = 1;
    s->native_up = wlc && *((const uint8_t *)wlc + 25);
    SWITCH_A3_DIAG(switch_a3_control_zero(
        &switch_a3_diagnostic.session, sizeof switch_a3_diagnostic - offsetof(struct switch_a3_diagnostic, session)));
    switch_a3_scheduler_stop();
    switch_a3_beacon_reset(wlc);
    switch_a3_ack_detached();
}

static int32_t switch_a3_control_stop(void)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    void *wlc = s->wlc;
    s->stopping = 1;
    s->quiescing = 0;
    const int32_t tx_status = switch_a3_tx_cancel(wlc);
    const int32_t scheduler_status = switch_a3_scheduler_stop();
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    switch_a3_awdl_pause();
#endif
    s->applied_generation = 0;
    s->address_generation = 0;
    s->schedule_generation = 0;
    s->bound_generation = 0;
    switch_a3_rx_configure(wlc, 0, 0, 0, 0, 0);
    /* wlc_down suspends the D11 core before calling switch_a3_control_down while wlc+25 is still set. */
    int32_t ack_status = 0;
    if (s->native_up)
        ack_status = switch_a3_ack_configure(wlc, 0, 0);
    else
        switch_a3_ack_disable();
    switch_a3_beacon_reset(wlc);
    int32_t result = scheduler_status;
    if (ack_status && ack_status != -11)
        result = ack_status;
    else if (tx_status)
        result = tx_status;
    if (!result && switch_a3_tx_pending())
        result = -16;
    s->state = result ? SWITCH_A3_FAULTED : SWITCH_A3_STOPPED;
    s->stop_status = result;
    if (result && result != -16 && !s->fault_status)
        s->fault_status = result;
    s->stopping = 0;
    return result;
}

static __attribute__((noinline, noclone)) void switch_a3_control_failed(int error, uint16_t reason,
                                                                        const struct switch_a3_owner *owner)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s->fault_status)
        s->fault_status = error;
    switch_a3_control_stop();
    s->state = SWITCH_A3_FAULTED;
    if (reason == SWITCH_A3_FAULT_CLOCK_BACKWARD && s->clock_valid &&
        (!owner || (owner->session == s->session && owner->epoch == s->clock_epoch))) {
        if (!++s->clock_epoch)
            ++s->clock_epoch;
        s->clock_valid = 0;
    }
}

static void switch_a3_control_scheduler_changed(void *context, int error)
{
    (void)context;
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (s->stopping)
        return;
    if (error) {
        switch_a3_control_failed(error, switch_a3_scheduler_fault_reason(), switch_a3_scheduler_owner());
    } else if (s->stop_status == -16 && !switch_a3_tx_pending() && !switch_a3_excursion_pending()) {
        s->stop_status = 0;
        s->state = SWITCH_A3_STOPPED;
    }
    switch_a3_control_notice();
}

static int32_t switch_a3_control_activate(uint32_t generation, int initial);

void switch_a3_control_retired(void)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s)
        return;
    if (s->quiescing && !switch_a3_tx_pending() && !switch_a3_excursion_pending() &&
        (s->quiescing == 2 || switch_a3_scheduler_home_ready(s->wlc))) {
        if (s->quiescing == 2)
            switch_a3_control_activate(s->applied_generation, 0);
        switch_a3_control_notice();
        return;
    }
    if (!s->stopping && s->stop_status == -16 && !switch_a3_tx_pending() && !switch_a3_excursion_pending()) {
        s->stop_status = 0;
        s->state = SWITCH_A3_STOPPED;
        switch_a3_control_notice();
    }
}

static __attribute__((noinline)) void switch_a3_control_resource_fault(int error, uint16_t reason)
{
    (void)reason;
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (error && s) {
        switch_a3_control_record(reason, error, 0, 0, &s->last_tsf, 0);
        switch_a3_control_failed(error, SWITCH_A3_FAULT_NONE, 0);
        switch_a3_control_notice();
    }
}

void switch_a3_control_fault(int error)
{
    switch_a3_control_resource_fault(error, SWITCH_A3_FAULT_RESOURCE);
}

void switch_a3_control_timer_fault(int error, const struct switch_a3_timer *timer, const struct switch_a3_owner *owner)
{
    (void)owner;
    if (!switch_a3_control_state)
        return;
    switch_a3_control_record(timer->fault, error, owner, timer, &timer->snapshot.actual_tsf, 0);
    switch_a3_control_failed(error, timer->fault, owner);
    switch_a3_control_notice();
}

static void switch_a3_control_invalidate(void)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    switch_a3_control_stop();
    if (s->clock_valid && !++s->clock_epoch)
        ++s->clock_epoch;
    s->applied_generation = 0;
    s->clock_valid = 0;
    if (!s->fault_status)
        s->fault_status = -25;
    switch_a3_control_notice();
}

void switch_a3_control_down(void)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s)
        return;
    s->native_up = 0;
    switch_a3_control_record(SWITCH_A3_FAULT_RADIO_DOWN, -25, 0, 0, 0, 0);
    switch_a3_control_invalidate();
}

void switch_a3_control_up(void)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s)
        return;
    s->native_up = 1;
    if (s->fault_status == -25)
        s->fault_status = 0;
    if (s->applied_generation && (s->configuration.flags & SWITCH_A3_CONFIG_ACK)) {
        const int result = switch_a3_ack_reconcile(s->wlc);
        if (result) {
            switch_a3_control_resource_fault(result, SWITCH_A3_FAULT_ACK);
            return;
        }
    }
    switch_a3_control_notice();
}

static int32_t switch_a3_control_clock(uint64_t *tsf)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s->native_up)
        return -25;
    const int32_t result = switch_a3_clock_read(s->wlc, tsf);
    if (result)
        return result;
    if (s->clock_valid && *tsf < s->last_tsf) {
        switch_a3_control_record(SWITCH_A3_FAULT_CLOCK_BACKWARD, -35, 0, 0, tsf, 0);
        switch_a3_control_failed(-35, SWITCH_A3_FAULT_CLOCK_BACKWARD, 0);
        s->last_tsf = *tsf;
        s->clock_valid = 0;
        return 0;
    }
    s->last_tsf = *tsf;
    s->clock_valid = 1;
    return 0;
}

static int32_t switch_a3_control_configure(const struct switch_a3_control *request, const uint8_t *payload,
                                           uint32_t length)
{
    static const uint8_t bssid[6] = {0, 0x25, 0, 0xff, 0x94, 0x73};
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    struct switch_a3_configuration configuration;
    if (length != sizeof configuration || !request->session || !request->config_generation)
        return -2;
    switch_a3_control_copy(&configuration, payload, sizeof configuration);
    if (!configuration.chanspec || configuration.flags & ~(SWITCH_A3_CONFIG_RX | SWITCH_A3_CONFIG_ACK) ||
        !switch_a3_mac_valid(configuration.address))
        return -2;
    if (configuration.ethertype)
        return -23;
    if (switch_a3_memcmp(configuration.bssid, bssid, 6) || request->config_generation < s->applied_generation)
        return -2;
    if (request->config_generation == s->applied_generation) {
        if (switch_a3_memcmp(&s->configuration, payload, sizeof configuration))
            return -2;
        return 0;
    }
    int32_t result = switch_a3_control_stop();
    if (result)
        return result;
    s->session = request->session;
    s->state_generation = request->config_generation;
    s->fault_status = 0;
    if (configuration.flags & SWITCH_A3_CONFIG_ACK) {
        result = switch_a3_ack_prepare(s->wlc);
        if (result) {
            s->fault_status = result;
            s->state = SWITCH_A3_FAULTED;
            return result;
        }
    }
    switch_a3_control_copy(&s->configuration, &configuration, sizeof configuration);
    s->applied_generation = request->config_generation;
    s->address_generation = request->config_generation;
    return 0;
}

static __attribute__((noinline)) int32_t switch_a3_control_activate(uint32_t generation, int initial)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    void *wlc = s->wlc;
    struct switch_a3_configuration *configuration = &s->configuration;
    uint16_t channel;
    int32_t result = switch_a3_scheduler_start(wlc, &channel);
    if (!result) {
        configuration->chanspec = channel;
        if (initial)
            result = switch_a3_ack_configure(wlc, configuration->address, 1);
        else
            result = switch_a3_ack_reconcile(wlc);
        if (result)
            switch_a3_control_resource_fault(result, SWITCH_A3_FAULT_ACK);
    }
    if (!result)
        result = switch_a3_rx_configure(wlc, configuration->address, 1, s->session, s->clock_epoch, generation);
    if (!result)
        result = switch_a3_tx_configure(wlc, configuration, &s->rings, s->session, s->clock_epoch, generation, 1);
    s->quiescing = 0;
    if (!result) {
        s->state = SWITCH_A3_RUNNING;
        result = switch_a3_scheduler_run(wlc, s->session, s->clock_epoch, generation,
                                         switch_a3_control_scheduler_changed, 0);
    }
    if (result && s->state != SWITCH_A3_FAULTED)
        switch_a3_control_failed(result, SWITCH_A3_FAULT_NONE, 0);
    return result;
}

static int32_t switch_a3_control_schedule(const struct switch_a3_control *request, const uint8_t *payload,
                                          uint32_t length)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    int32_t result = -2;
    if (length != sizeof(struct switch_a3_schedule) || request->config_generation <= s->applied_generation)
        goto rejected;
    struct switch_a3_schedule schedule;
    switch_a3_control_copy(&schedule, payload, sizeof schedule);
    void *wlc = s->wlc;
    const int running = s->state == SWITCH_A3_RUNNING;
    result = switch_a3_scheduler_validate(wlc, &schedule, running);
    if (result)
        goto rejected;
    if (running) {
        if (s->quiescing == 2)
            s->quiescing = 1;
        if (!s->quiescing) {
            s->quiescing = 1;
            const int tx = switch_a3_tx_cancel(wlc);
            result = switch_a3_scheduler_quiesce();
            if (tx || (result && result != -16)) {
                const int err = tx ? tx : result;
                switch_a3_control_fault(err);
                return err;
            }
        }
        if (switch_a3_tx_pending() || switch_a3_excursion_pending())
            return -16;
        if (!switch_a3_scheduler_home_ready(wlc)) {
            switch_a3_control_fault(-25);
            return -25;
        }
    }
    result = switch_a3_scheduler_install(s->wlc, &schedule);
    if (result)
        goto rejected;
    s->applied_generation = request->config_generation;
    s->schedule_generation = request->config_generation;
    s->state_generation = request->config_generation;
    if (running) {
        s->bound_generation = request->config_generation;
        result = switch_a3_control_activate(request->config_generation, 0);
    }
    return result;
rejected:
    if (s->quiescing) {
        s->quiescing = 2;
        switch_a3_control_retired();
    }
    return result;
}

static int32_t switch_a3_control_bind(const uint8_t *payload, uint32_t length)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    struct switch_a3_ring_binding rings;
    if (length != sizeof rings)
        return -2;
    switch_a3_control_copy(&rings, payload, sizeof rings);
    if (!switch_a3_tx_binding_valid(&rings))
        return -2;
    if (s->state == SWITCH_A3_RUNNING || s->schedule_generation != s->applied_generation)
        return -25;
    switch_a3_control_copy(&s->rings, &rings, sizeof rings);
    s->bound_generation = s->applied_generation;
    return 0;
}

static int32_t switch_a3_control_start(void)
{
    struct switch_a3_control_state_data *const s = switch_a3_control_state;
    const uint32_t generation = s->applied_generation;
    struct switch_a3_configuration *configuration = &s->configuration;
    if (!generation || s->bound_generation != generation || s->schedule_generation != generation ||
        configuration->flags != (SWITCH_A3_CONFIG_RX | SWITCH_A3_CONFIG_ACK))
        return -25;
    void *wlc = s->wlc;
    if (s->state == SWITCH_A3_RUNNING) {
        const int32_t result = switch_a3_ack_reconcile(wlc);
        if (result)
            switch_a3_control_resource_fault(result, SWITCH_A3_FAULT_ACK);
        return result;
    }
    return switch_a3_control_activate(generation, 1);
}

static int32_t switch_a3_control_apply(const struct switch_a3_control *request, const uint8_t *payload, uint32_t length)
{
    const struct switch_a3_control_state_data *const s = switch_a3_control_state;
    const uint32_t op = request->operation;
    if (s->session && request->session != s->session)
        return -2;
    if (op == SWITCH_A3_GET_CLOCK || op == SWITCH_A3_GET_STATE || op == SWITCH_A3_RESET_CLOCK || op == SWITCH_A3_STOP) {
        if (length)
            return -2;
        if (op == SWITCH_A3_STOP)
            return switch_a3_control_stop();
        if (op == SWITCH_A3_RESET_CLOCK) {
            switch_a3_control_record(SWITCH_A3_FAULT_CLOCK_RESET, 0, 0, 0, 0, 0);
            switch_a3_control_invalidate();
        }
        return 0;
    }
    if (request->clock_epoch != s->clock_epoch)
        return -35;
    if (op == SWITCH_A3_CONFIGURE)
        return switch_a3_control_configure(request, payload, length);
    if (!s->session || !s->address_generation)
        return -25;
    if (op == SWITCH_A3_INSTALL_SCHEDULE)
        return switch_a3_control_schedule(request, payload, length);
    if (request->config_generation != s->applied_generation)
        return -25;
    if (op == SWITCH_A3_START)
        return length ? -2 : switch_a3_control_start();
    if (op == SWITCH_A3_BIND_RINGS)
        return switch_a3_control_bind(payload, length);
    return -23;
}

int32_t switch_a3_control_request(const void *input, uint32_t input_length, void *output, uint32_t output_length)
{
    const struct switch_a3_control_state_data *const s = switch_a3_control_state;
    if (!s)
        return -25;
    if (!input || !output)
        return -2;
    if (input_length < sizeof(struct switch_a3_control) || output_length < sizeof(struct switch_a3_reply))
        return -14;
    struct switch_a3_control request;
    switch_a3_control_copy(&request, input, sizeof request);
    /* Broadcom GET pads the input to the reply capacity. */
    if (request.magic != SWITCH_A3_CONTROL_MAGIC ||
        (request.version | ((uint32_t)request.header_bytes << 16)) !=
            (SWITCH_A3_WIRE_VERSION | ((uint32_t)sizeof request << 16)) ||
        request.total_bytes < sizeof request || request.total_bytes > input_length || !request.request_id)
        return -2;
    struct switch_a3_reply reply;
    switch_a3_reply_init(&reply, SWITCH_A3_REPLY_MAGIC);
    reply.request_id = request.request_id;
    const int no_clock = request.operation == SWITCH_A3_GET_STATE || request.operation == SWITCH_A3_STOP ||
                         request.operation == SWITCH_A3_RESET_CLOCK;
    if (!no_clock)
        reply.status = switch_a3_control_clock(&reply.tsf);
    if (no_clock || !reply.status)
        reply.status = switch_a3_control_apply(&request, (const uint8_t *)input + sizeof request,
                                               request.total_bytes - sizeof request);
    if (no_clock && s->native_up)
        switch_a3_clock_read(s->wlc, &reply.tsf);
    reply.session = s->session ? s->session : request.session;
    switch_a3_control_report(&reply);
    switch_a3_control_copy(output, &reply, sizeof reply);
#if DEVELOPMENT || DEBUG
    if ((request.operation == SWITCH_A3_GET_CLOCK || request.operation == SWITCH_A3_GET_STATE) &&
        output_length >= sizeof reply + sizeof switch_a3_diagnostic) {
        switch_a3_diagnostic.session = reply.session;
        switch_a3_diagnostic.clock_epoch = reply.clock_epoch;
        switch_a3_diagnostic.request_id = reply.request_id;
        switch_a3_diagnostic.state_revision = reply.state_revision;
        const struct switch_a3_beacon_anchor *anchor = switch_a3_beacon_anchor(s->wlc);
        if (anchor)
            switch_a3_control_copy(&switch_a3_diagnostic.beacon, anchor, sizeof *anchor);
        else
            switch_a3_diagnostic.beacon.chanspec = 0;
        switch_a3_control_copy((uint8_t *)output + sizeof reply, &switch_a3_diagnostic, sizeof switch_a3_diagnostic);
    }
#endif
    return 0;
}
