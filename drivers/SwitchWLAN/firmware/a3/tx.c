/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "tx.h"
#include "clock.h"
#include "tx_timing.h"
#include "timer.h"
#include "scheduler.h"
#include "control.h"
#include "diagnostic.h"
#include "rx.h"
#include "util.h"
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
#include "awdl_fullmac.h"
#endif

#define SWITCH_A3_TX_HEADROOM       202u
#define SWITCH_A3_TX_CREDITS        16u
#define SWITCH_A3_TX_AIR_LIMIT      8u
#define SWITCH_A3_TX_AMSDU_MAX      4u
#define SWITCH_A3_TX_LBUF_MAX       2048u
#define SWITCH_A3_TX_AMSDU_MAX_BODY 3835u

extern struct switch_a3_tx_packet **switch_a3_tx_packets;
extern void *switch_a3_malloc_zero(uint32_t length);
extern void *switch_a3_tx_allocate(uint32_t bytes);
extern void switch_a3_tx_free(void *allocation);
extern struct switch_a3_tx_packet *switch_a3_tx_packet_get(void *osh, uint32_t bytes);
extern void switch_a3_tx_packet_free(void *osh, struct switch_a3_tx_packet *packet, int send);
extern int switch_a3_tx_fetch(struct switch_a3_tx_fetch *request);
extern int switch_a3_tx_register(void *pcb, void (*callback)(void *, uint32_t, void *), void *arg,
                                 struct switch_a3_tx_packet *packet);
extern int switch_a3_tx_unregister(void *pcb, void (*callback)(void *, uint32_t, void *), void *arg, int cancel);
extern int switch_a3_tx_sendctl(void *wlc, struct switch_a3_tx_packet *packet, void *queue, void *scb, void *bsscfg,
                                int short_preamble, void *key, uint32_t rate);
extern void switch_a3_tx_sendup(void *wl, void *interface, struct switch_a3_tx_packet *packet);
extern uint16_t switch_a3_tx_phy_chanspec(void *pi);
extern int switch_a3_tx_original(void *source, void *destination, struct switch_a3_tx_packet *packets);
extern void switch_a3_tx_status_original(void *pcb, struct switch_a3_tx_packet *packet, uint32_t status);

_Static_assert(offsetof(struct switch_a3_configuration, bssid) == offsetof(struct switch_a3_configuration, address) + 6,
               "A3 address and bssid contiguous");
_Static_assert(offsetof(struct switch_a3_tx_header, request_id) == offsetof(struct switch_a3_tx_header, session) + 12,
               "A3 tx header identity contiguous");
_Static_assert(offsetof(struct switch_a3_tx_status, request_id) == offsetof(struct switch_a3_tx_status, session) + 12,
               "A3 tx status identity contiguous");

struct switch_a3_tx_pending {
    uint8_t group, cancelled, retries, agg_member;
    uint8_t waiting, is_eth, submitting, completed, radio, radio_status, suppress_retries, rate_index, agg_large;
    uint16_t prefix_bytes, body_bytes, eth_len, awdl_seq;
    struct switch_a3_tx_pending *next;
    struct switch_a3_tx_pending *agg_next;
    const uint8_t *prefix;
    const uint8_t *eth_bytes;
    void *wlc;
    struct switch_a3_tx_packet *radio_packet;
    struct switch_a3_tx_packet *source_packet;
    uint32_t compact_status, hardware_status;
    uint64_t retry_tsf;
    struct switch_a3_tx_fetch fetch;
    struct switch_a3_tx_header header;
};

struct switch_a3_tx_state_data {
    uint8_t enabled, waking;
    void *wlc;
    struct switch_a3_tx_pending *pending;

    union {
        struct switch_a3_owner owner;

        struct {
            uint32_t session, epoch, schedule;
        };
    };

    uint32_t firmware, count;
    struct switch_a3_configuration configuration;
    struct switch_a3_ring_binding rings;
    struct switch_a3_timer timer;
};

static struct switch_a3_tx_state_data *switch_a3_tx_state;

static void *switch_a3_tx_pointer(const void *base, size_t offset)
{
    return *(void *const *)((const uint8_t *)base + offset);
}

static __attribute__((noinline)) void switch_a3_tx_maybe_wake(struct switch_a3_tx_state_data *s, void *wlc)
{
    if (s->enabled && !s->waking && s->count)
        switch_a3_tx_wake(wlc);
}

static void switch_a3_tx_reply(void *wlc, const uint32_t *id, int result, uint32_t flags)
{
    if (id[3]) {
        struct switch_a3_tx_status reply = {
            .magic = SWITCH_A3_TX_STATUS_MAGIC,
            .version = SWITCH_A3_WIRE_VERSION,
            .header_bytes = sizeof reply,
            .total_bytes = sizeof reply,
            .session = id[0],
            .clock_epoch = id[1],
            .schedule_generation = id[2],
            .request_id = id[3],
            .status = result,
            .flags = flags,
            .credits = switch_a3_tx_credits(),
            .tsf = 0,
        };
        if (switch_a3_rx_event(wlc, &reply, sizeof reply))
            SWITCH_A3_DIAG_COUNT(TX_STATUS_EXPORT_DROP);
    }
}

static void switch_a3_tx_finish(struct switch_a3_tx_pending *pending, int result, uint32_t flags)
{
    struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    void *wlc = pending->wlc;
    void *osh = switch_a3_tx_pointer(wlc, 4);
    struct switch_a3_tx_pending **link = &s->pending;
    while (*link && *link != pending)
        link = &(*link)->next;
    if (*link) {
        *link = pending->next;
        --s->count;
    }
    if (pending->source_packet)
        switch_a3_tx_packet_free(osh, pending->source_packet, 0);
    switch_a3_tx_packet_free(osh, pending->fetch.original, 1);
    switch_a3_tx_reply(
        wlc, (const uint32_t *)((const uint8_t *)&pending->header + offsetof(struct switch_a3_tx_header, session)),
        result, flags);
    switch_a3_tx_free(pending);
    switch_a3_control_retired();
    switch_a3_tx_maybe_wake(s, wlc);
}

static __attribute__((noinline, noclone)) void switch_a3_tx_discard(struct switch_a3_tx_pending *pending, int result,
                                                                    void *osh)
{
    if (pending->radio_packet) {
        struct switch_a3_tx_packet *packet = pending->radio_packet;
        pending->radio_packet = NULL;
        switch_a3_tx_packet_free(osh, packet, 1);
    }
    switch_a3_tx_finish(pending, result, 0);
}

static __attribute__((noinline)) void switch_a3_tx_detach_followers(struct switch_a3_tx_pending *leader)
{
    struct switch_a3_tx_pending *cur = leader->agg_next;
    leader->agg_next = NULL;
    while (cur) {
        struct switch_a3_tx_pending *next = cur->agg_next;
        cur->agg_next = NULL;
        cur->agg_member = 0u;
        cur->radio = 0u;
        cur->waiting = 1u;
        cur = next;
    }
}

static __attribute__((noinline)) void switch_a3_tx_write_awdl_msdu(uint8_t *out,
                                                                   const struct switch_a3_tx_pending *pending)
{
    static const uint8_t llc[10] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00, 0x03, 0x04};
    switch_a3_memcpy(out, llc, sizeof llc);
    switch_a3_wr16(out + 10, pending->awdl_seq);
    out[12] = 0x00u;
    out[13] = 0x00u;
    switch_a3_memcpy(out + 14, pending->eth_bytes + 12, pending->eth_len - 12u);
}

static __attribute__((noinline)) struct switch_a3_tx_packet *switch_a3_tx_build_eth(struct switch_a3_tx_pending *leader,
                                                                                    uint32_t max_body, uint64_t now)
{
    const struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    struct switch_a3_tx_pending *tail = leader, *split_frame = NULL;
    uint32_t body_len = 0u, chunk1_body = 0u, chunk2_len = 0u;
    unsigned count = 1u;

    if (max_body) {
        const uint32_t sub0 = (uint32_t)leader->eth_len + 16u;
        uint32_t body_padded = (sub0 + 3u) & ~3u;
        body_len = sub0;
        chunk1_body = body_padded;
        for (struct switch_a3_tx_pending *f = leader->next; f && count < SWITCH_A3_TX_AMSDU_MAX; f = f->next) {
            if (!(f->waiting & f->is_eth) || f->group || f->cancelled || f->retries || f->agg_member ||
                f->header.chanspec != leader->header.chanspec || f->header.rate != leader->header.rate ||
                f->header.earliest_tsf > now || (f->header.expiry_tsf & ~(uint64_t)255u) <= now ||
                switch_a3_memcmp(f->eth_bytes, leader->eth_bytes, 6u))
                continue;
            const uint32_t sub = (uint32_t)f->eth_len + 16u;
            const uint32_t cand_body = body_padded + sub;
            if (cand_body > max_body)
                break;
            const uint32_t next_padded = body_padded + ((sub + 3u) & ~3u);
            if (cand_body <= SWITCH_A3_TX_LBUF_MAX - SWITCH_A3_TX_HEADROOM - 26u) {
                chunk1_body = next_padded;
            } else {
                const uint32_t cand_chunk2 = cand_body - chunk1_body;
                if (cand_chunk2 > SWITCH_A3_TX_LBUF_MAX)
                    break;
                if (!split_frame)
                    split_frame = f;
                chunk2_len = cand_chunk2;
            }
            body_padded = next_padded;
            body_len = cand_body;
            tail->agg_next = f;
            tail = f;
            ++count;
        }
    }

    void *osh = switch_a3_tx_pointer(leader->wlc, 4);
    uint32_t chunk1_len;
    struct switch_a3_tx_packet *pkt1, *pkt2 = NULL;
    for (;;) {
        chunk1_len = count == 1u ? (uint32_t)leader->eth_len + 26u : (chunk2_len ? 26u + chunk1_body : 26u + body_len);
        pkt1 = switch_a3_tx_packet_get(osh, SWITCH_A3_TX_HEADROOM + chunk1_len);
        if (pkt1 && chunk2_len) {
            pkt2 = switch_a3_tx_packet_get(osh, chunk2_len);
            if (!pkt2) {
                pkt1->next = 0;
                switch_a3_tx_packet_free(osh, pkt1, 1);
                pkt1 = NULL;
            }
        }
        if (pkt1 || count == 1u)
            break;
        switch_a3_tx_detach_followers(leader);
        count = 1u;
        chunk2_len = 0u;
    }
    if (!pkt1)
        return NULL;
    uint8_t *hdr = pkt1->data + SWITCH_A3_TX_HEADROOM;
    pkt1->data = hdr;
    pkt1->length = (uint16_t)chunk1_len;
    pkt1->next = pkt2 ? pkt2->id : 0u;
    if (pkt2) {
        pkt2->length = (uint16_t)chunk2_len;
        pkt2->next = 0u;
    }
    switch_a3_memzero(hdr, 26u);
    hdr[0] = count > 1u ? 0x88u : 0x08u;
    if (leader->retries)
        hdr[1] = 0x08u;
    switch_a3_memcpy(hdr + 4, leader->eth_bytes, 6u);
    switch_a3_memcpy(hdr + 10, s->configuration.address, 12u);
    switch_a3_wr16(hdr + 22, (uint16_t)((leader->awdl_seq & 0xfffu) << 4));
    leader->agg_large = 0u;
    if (count == 1u) {
        switch_a3_tx_write_awdl_msdu(hdr + 24, leader);
        return pkt1;
    }
    leader->agg_large = (uint8_t)(26u + body_len > 2000u);
    hdr[24] = 0x80u;
    uint8_t *dst = hdr + 26u;
    for (struct switch_a3_tx_pending *f = leader; f; f = f->agg_next) {
        if (f == split_frame)
            dst = pkt2->data;
        const uint16_t msdu_len = (uint16_t)(f->eth_len + 2u);
        const uint32_t sub_len = 14u + msdu_len;
        const uint32_t pad = f->agg_next ? ((4u - (sub_len & 3u)) & 3u) : 0u;
        switch_a3_memcpy(dst, hdr + 4, 12u);
        switch_a3_wr_be16(dst + 12, msdu_len);
        switch_a3_tx_write_awdl_msdu(dst + 14, f);
        if (pad)
            switch_a3_memzero(dst + sub_len, pad);
        dst += sub_len + pad;
        if (f != leader) {
            f->agg_member = 1u;
            f->waiting = 0u;
            f->radio = 1u;
        }
    }
    return pkt1;
}

static void switch_a3_tx_completed(void *wlc, uint32_t status, void *argument)
{
    struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    struct switch_a3_tx_pending *pending = argument;
    void *owner_wlc = pending->wlc;
    if (wlc != owner_wlc)
        pending->cancelled = 1;
    pending->completed = 1;
    pending->compact_status = status;
    if (pending->submitting)
        return;
    const int valid_tx = !pending->cancelled && pending->radio_status;
    const int hw_sup = (pending->hardware_status & 0x7cu) != 0;
    const int acked = !pending->cancelled && (status & 2u);
    const int group_sent = valid_tx && pending->group && !hw_sup;
    const int unicast_unacked = valid_tx && !pending->group && !hw_sup;
    const int suppressed = valid_tx && !pending->group && hw_sup;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    if (pending->is_eth && !pending->group && !pending->cancelled && !pending->header.rate &&
        (acked || unicast_unacked))
        switch_a3_awdl_tx_feedback(pending->eth_bytes, acked, pending->rate_index);
#endif
    const int do_retry = pending->is_eth && !acked && (unicast_unacked || suppressed) && s->enabled;
    uint64_t now = 0;
    const int clock_ok = do_retry && !switch_a3_clock_read(wlc, &now);
    const uint64_t next_try = suppressed ? now + 16384u : now;
    const int result = pending->cancelled                       ? SWITCH_A3_TX_CANCELLED
                       : acked || group_sent || unicast_unacked ? SWITCH_A3_TX_SENT
                       : suppressed                             ? SWITCH_A3_TX_EXPIRED
                                                                : SWITCH_A3_TX_FAILED;
    const uint32_t flags = acked             ? SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED
                           : unicast_unacked ? SWITCH_A3_TX_ACK_VALID
                                             : 0;
    struct switch_a3_tx_pending *list = pending->agg_next;
    pending->agg_next = NULL;
    if (list) {
        struct switch_a3_tx_pending *tail = list;
        while (tail->agg_next)
            tail = tail->agg_next;
        tail->agg_next = pending;
    } else {
        list = pending;
    }
    const uint8_t had_waking = s->waking;
    s->waking = 1;
    const uint8_t retry_limit = unicast_unacked ? 3u : 4u;
    for (struct switch_a3_tx_pending *cur = list, *next; cur; cur = next) {
        next = cur->agg_next;
        cur->agg_next = NULL;
        cur->agg_member = 0;
        cur->radio_packet = NULL;
        uint8_t *const cnt = unicast_unacked ? &cur->retries : &cur->suppress_retries;
        if (clock_ok && !cur->cancelled && *cnt < retry_limit && next_try < cur->header.expiry_tsf) {
            ++*cnt;
            if (!unicast_unacked && next_try > cur->header.earliest_tsf)
                cur->header.earliest_tsf = next_try;
            cur->radio = cur->completed = cur->radio_status = 0;
            cur->compact_status = cur->hardware_status = 0;
            cur->retry_tsf = 0;
            cur->waiting = 1;
        } else {
            switch_a3_tx_finish(cur, cur->cancelled ? SWITCH_A3_TX_CANCELLED : result, cur->cancelled ? 0 : flags);
        }
    }
    s->waking = had_waking;
    switch_a3_tx_maybe_wake(s, owner_wlc);
}

void switch_a3_tx_radio_status(void *pcb, void *packet, uint32_t status)
{
    const struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    if (s && packet) {
        for (struct switch_a3_tx_pending *pending = s->pending; pending; pending = pending->next)
            if (packet == pending->radio_packet && pcb == switch_a3_tx_pointer(pending->wlc, 0x498)) {
                SWITCH_A3_DIAG_COUNT(TX_STATUS);
                pending->radio_status = 1;
                pending->hardware_status = status;
                break;
            }
    }
    switch_a3_tx_status_original(pcb, packet, status);
}

int switch_a3_tx_cancel(void *wlc)
{
    struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    if (!s || wlc != s->wlc)
        return 0;
    s->enabled = 0;
    const int timer_status = switch_a3_timer_cancel_owned(&s->timer, wlc);
    /* Radio-down teardown can suppress PCB callbacks; retained requests then require a chip reset. */
    for (struct switch_a3_tx_pending *pending = s->pending, *next; pending; pending = next) {
        next = pending->next;
        pending->cancelled = 1;
        if (pending->waiting)
            switch_a3_tx_discard(pending, SWITCH_A3_TX_CANCELLED, switch_a3_tx_pointer(wlc, 4));
    }
    return timer_status;
}

uint32_t switch_a3_tx_pending(void)
{
    return switch_a3_tx_state ? switch_a3_tx_state->count : 0;
}

uint32_t switch_a3_tx_credits(void)
{
    const struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    return s && s->enabled && s->count < s->rings.credits ? s->rings.credits - s->count : 0;
}

int switch_a3_tx_binding_valid(const struct switch_a3_ring_binding *rings)
{
    return rings && rings->ring_count && rings->first_ring >= 2 &&
           (uint32_t)rings->first_ring + rings->ring_count <= 65536u && rings->max_frame >= 24 &&
           rings->max_frame <= SWITCH_A3_MAX_FRAME && rings->credits && rings->credits <= SWITCH_A3_TX_CREDITS &&
           !rings->reserved && !rings->reserved2;
}

int switch_a3_tx_configure(void *wlc, const struct switch_a3_configuration *configuration,
                           const struct switch_a3_ring_binding *rings, uint32_t session, uint32_t clock_epoch,
                           uint32_t schedule_generation, uint32_t firmware_generation)
{
    if (!wlc || !configuration || !switch_a3_tx_binding_valid(rings) || !session || !clock_epoch ||
        !schedule_generation || !firmware_generation || !configuration->chanspec ||
        !switch_a3_mac_valid(configuration->address) || !switch_a3_mac_valid(configuration->bssid))
        return -2;
    struct switch_a3_tx_state_data *s = switch_a3_tx_state;
    if (s && s->count)
        return -16;
    if (!s) {
        s = switch_a3_malloc_zero(sizeof *s);
        if (!s)
            return -27;
        switch_a3_tx_state = s;
    }
    const int timer_status = switch_a3_timer_initialize_owned(&s->timer, wlc);
    if (timer_status)
        return timer_status;
    s->wlc = wlc;
    switch_a3_memcpy(&s->configuration, configuration, sizeof *configuration);
    switch_a3_memcpy(&s->rings, rings, sizeof *rings);
    s->session = session;
    s->epoch = clock_epoch;
    s->schedule = schedule_generation;
    s->firmware = firmware_generation;
    s->enabled = 1;
    return 0;
}

static int switch_a3_tx_rate_valid(uint32_t rate)
{
    /* Legacy OFDM (500 kbps units): 0, 12, 24, 48, 72, 108; or Rev-2 20 MHz HT MCS 0..15 with optional SGI. */
    if ((rate & 0xff7fff00u) == 0x01010000u)
        return (rate & 0xffu) <= 15u;
    return !(rate & 3u) && rate <= 108u && ((0x08041049u >> (rate >> 2)) & 1u);
}

static uint32_t switch_a3_tx_admit_pending(void *wlc, struct switch_a3_tx_pending *pending, uint64_t now,
                                           uint64_t *until)
{
    pending->retry_tsf = 0;
    const uint32_t wire_bytes =
        pending->radio_packet ? pending->radio_packet->length
                              : (pending->is_eth ? (uint32_t)pending->eth_len + 26u : pending->header.frame_bytes);
    const uint32_t guard =
        pending->agg_next ? (pending->agg_large ? 1800u : 1200u) : (wire_bytes > 512u ? 1200u : 512u);
    uint16_t chanspec = pending->header.chanspec;
    const int pinned = chanspec != 0;
    if (pinned ? (switch_a3_scheduler_admit(wlc, chanspec, until) || (*until & ~(uint64_t)255u) <= now)
               : switch_a3_scheduler_admit_current(wlc, &chanspec, until))
        return 0;
    if ((!pinned || pending->agg_next) && *until <= now + guard)
        return 0;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    const uint8_t *dst =
        pending->is_eth
            ? pending->eth_bytes
            : (pending->radio_packet && pending->radio_packet->data ? pending->radio_packet->data + 4 : NULL);
    if (!pinned && dst) {
        uint64_t retry_at = 0;
        if (!switch_a3_awdl_tx_admit(wlc, dst, now, chanspec, until, &retry_at)) {
            if (retry_at > now)
                pending->retry_tsf = retry_at;
            return 0;
        }
        if (*until <= now + guard) {
            pending->retry_tsf = *until;
            return 0;
        }
    }
#else
    (void)now;
#endif
    const uint64_t rem = *until - now;
    return rem > 1800u ? SWITCH_A3_TX_AMSDU_MAX_BODY : rem > 1200u ? 1974u : 1u;
}

static int switch_a3_tx_validate(struct switch_a3_tx_pending *pending, const uint8_t *bytes, uint32_t length)
{
    const struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    if (length < 14 + sizeof pending->header)
        return SWITCH_A3_TX_FAILED;
    struct switch_a3_tx_header decoded;
    switch_a3_memcpy(&decoded, bytes + 14, sizeof decoded);
    const uint32_t allowed_flags =
        SWITCH_A3_TX_NO_ACK | SWITCH_A3_TX_ON_CHANNEL_ONLY | SWITCH_A3_TX_RELATIVE_TTL | SWITCH_A3_TX_ETHERNET;
    const int rel_ttl = (decoded.flags & SWITCH_A3_TX_RELATIVE_TTL) != 0;
    const int is_eth = (decoded.flags & SWITCH_A3_TX_ETHERNET) != 0;
    if (decoded.magic != SWITCH_A3_TX_MAGIC ||
        (decoded.version | ((uint32_t)decoded.header_bytes << 16)) !=
            (SWITCH_A3_WIRE_VERSION | ((uint32_t)sizeof decoded << 16)) ||
        decoded.total_bytes != length - 14 || decoded.frame_bytes != length - 14 - sizeof decoded ||
        decoded.request_id != pending->header.request_id || decoded.reserved || decoded.session != s->session ||
        decoded.firmware_generation != s->firmware || !decoded.expiry_tsf || (decoded.flags & ~allowed_flags) ||
        (!rel_ttl && !is_eth && !(decoded.flags & SWITCH_A3_TX_ON_CHANNEL_ONLY)) ||
        (decoded.clock_epoch != s->epoch && (!rel_ttl || decoded.clock_epoch)) ||
        (decoded.schedule_generation != s->schedule && (!rel_ttl || decoded.schedule_generation)) ||
        !switch_a3_tx_rate_valid(decoded.rate))
        return SWITCH_A3_TX_FAILED;
    if (rel_ttl) {
        uint64_t now;
        if (decoded.earliest_tsf || decoded.expiry_tsf > 5000000u || switch_a3_clock_read(pending->wlc, &now) ||
            now > UINT64_MAX - decoded.expiry_tsf)
            return SWITCH_A3_TX_FAILED;
        decoded.expiry_tsf += now;
    } else if (decoded.earliest_tsf > decoded.expiry_tsf) {
        return SWITCH_A3_TX_FAILED;
    }
    const uint8_t *frame = bytes + 14 + sizeof decoded;
    if (decoded.frame_bytes < (is_eth ? 14u : 24u) ||
        (uint32_t)decoded.frame_bytes + (is_eth ? 26u : 0u) > s->rings.max_frame ||
        (!(frame[is_eth ? 0 : 4] & 1u) && (decoded.flags & SWITCH_A3_TX_NO_ACK)))
        return SWITCH_A3_TX_FAILED;
    if (!is_eth) {
        const uint16_t fc = switch_a3_rd16(frame);
        if ((fc & 0xc703u) || (switch_a3_rd16(frame + 22) & 15u) || ((fc & 0xfcu) != 0xd0u && (fc & 0x7cu) != 8u) ||
            switch_a3_memcmp(frame + 10, s->configuration.address, 12u) ||
            ((fc & 0xfcu) == 0x88u && (decoded.frame_bytes < 26 || (!(frame[4] & 1u) && (frame[24] & 0x60u)))))
            return SWITCH_A3_TX_FAILED;
    }
    switch_a3_memcpy(&pending->header, &decoded, sizeof decoded);
    return SWITCH_A3_TX_SENT;
}

static __attribute__((noinline)) int switch_a3_tx_hw_send(void *wlc, struct switch_a3_tx_packet *packet, int timing,
                                                          uint32_t lifetime, uint32_t rate)
{
    void *band = switch_a3_tx_pointer(wlc, 32);
    void *scb = band ? switch_a3_tx_pointer(band, 24) : NULL;
    void *bsscfg = scb ? switch_a3_tx_pointer(scb, 16) : NULL;
    void *queue = switch_a3_tx_pointer(wlc, 0x5cc);
    if (!scb || !bsscfg || !queue)
        return -1;
    if (!packet)
        return 0;
    *(uint32_t *)((uint8_t *)packet + 24) |= 0x200u;
    *(uint16_t *)((uint8_t *)packet + 28) = 0x1000u | (switch_a3_rd16(packet->data + 22) >> 4);
    *(uint32_t *)((uint8_t *)packet + 36) = lifetime;
    if (timing)
        packet->flags = (packet->flags & ~7u) | 7u;
    return switch_a3_tx_sendctl(wlc, packet, queue, scb, bsscfg, 0, NULL, rate);
}

static __attribute__((noinline, noclone)) void switch_a3_tx_air(struct switch_a3_tx_pending *pending, uint32_t max_body,
                                                                uint64_t init_now)
{
    const struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    void *wlc = pending->wlc;
    void *osh = switch_a3_tx_pointer(wlc, 4);
    void *pcb = switch_a3_tx_pointer(wlc, 0x498);
    int fail_status = SWITCH_A3_TX_FAILED;
    if (!pcb || switch_a3_tx_hw_send(wlc, NULL, 0, 0, 0) < 0)
        goto discard;
    uint32_t rate = pending->header.rate;
    if (!rate) {
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
        rate = pending->is_eth ? switch_a3_awdl_tx_rate(pending->eth_bytes, &pending->rate_index) : 12u;
#else
        rate = 12u;
#endif
    }
    struct switch_a3_tx_packet *packet = pending->radio_packet;
    if (pending->is_eth) {
        const uint32_t agg_cap = max_body > 1u && !pending->group && !pending->cancelled && !pending->retries &&
                                         (rate & 0xff7fff00u) == 0x01010000u
                                     ? max_body
                                     : 0u;
        packet = switch_a3_tx_build_eth(pending, agg_cap, init_now);
        if (!packet)
            goto discard;
        pending->radio_packet = packet;
    }
    if (switch_a3_tx_register(pcb, switch_a3_tx_completed, pending, packet)) {
        switch_a3_tx_detach_followers(pending);
        goto discard;
    }
    pending->radio = pending->submitting = 1;
    uint64_t now = 0, until = 0;
    uint32_t lifetime = 0;
    const int cancelled = pending->cancelled || !s->enabled;
    const int clock_err = cancelled ? 0 : switch_a3_clock_read(wlc, &now);
    const int admitted = !cancelled && !clock_err && pending->header.earliest_tsf <= now &&
                         switch_a3_tx_admit_pending(wlc, pending, now, &until) != 0u;
    uint64_t agg_expiry = pending->header.expiry_tsf;
    for (const struct switch_a3_tx_pending *f = pending->agg_next; f; f = f->agg_next)
        if (f->header.expiry_tsf < agg_expiry)
            agg_expiry = f->header.expiry_tsf;
    const int timing = !admitted ? -1
                                 : switch_a3_tx_timing(packet->data, packet->length, now,
                                                       until < agg_expiry ? until : agg_expiry, &lifetime);
    if (timing < 0) {
        const int had_agg = pending->agg_next != NULL;
        switch_a3_tx_unregister(pcb, switch_a3_tx_completed, pending, 1);
        switch_a3_tx_detach_followers(pending);
        if (!cancelled && !clock_err &&
            (!admitted ? now < pending->header.expiry_tsf
                       : (had_agg && timing == -2 && (pending->header.expiry_tsf & ~(uint64_t)255u) > now))) {
            if (pending->is_eth) {
                pending->radio_packet = NULL;
                switch_a3_tx_packet_free(osh, packet, 1);
            }
            pending->radio = pending->submitting = 0;
            pending->waiting = 1;
            return;
        }
        fail_status = cancelled                                                           ? SWITCH_A3_TX_CANCELLED
                      : timing == -2 || (!clock_err && now >= pending->header.expiry_tsf) ? SWITCH_A3_TX_EXPIRED
                                                                                          : SWITCH_A3_TX_FAILED;
        goto discard;
    }
    if (pending->group && pending->source_packet) {
        switch_a3_tx_packet_free(osh, pending->source_packet, 0);
        pending->source_packet = NULL;
    }
    SWITCH_A3_DIAG_COUNT(TX_NATIVE);
    const int accepted = switch_a3_tx_hw_send(wlc, packet, timing, lifetime, rate) > 0;
    pending->submitting = 0;
    if (!accepted && !pending->completed) {
        switch_a3_tx_unregister(pcb, switch_a3_tx_completed, pending, 1);
        pending->completed = 1;
        pending->compact_status = 0;
    }
    if (pending->completed)
        switch_a3_tx_completed(wlc, pending->compact_status, pending);
    return;
discard:
    switch_a3_tx_discard(pending, fail_status, osh);
}

struct switch_a3_tx_packet *switch_a3_tx_internal_alloc(void *wlc, uint16_t max_bytes)
{
    if (!wlc || !max_bytes || max_bytes > SWITCH_A3_MAX_FRAME)
        return NULL;
    void *osh = switch_a3_tx_pointer(wlc, 4);
    if (!osh)
        return NULL;
    struct switch_a3_tx_packet *packet = switch_a3_tx_packet_get(osh, SWITCH_A3_TX_HEADROOM + max_bytes);
    if (!packet)
        return NULL;
    packet->data += SWITCH_A3_TX_HEADROOM;
    packet->length = max_bytes;
    return packet;
}

void switch_a3_tx_internal_free(void *wlc, struct switch_a3_tx_packet *packet)
{
    if (wlc && packet)
        switch_a3_tx_packet_free(switch_a3_tx_pointer(wlc, 4), packet, 1);
}

int switch_a3_tx_internal_submit(void *wlc, struct switch_a3_tx_packet *packet, uint16_t length, uint32_t rate,
                                 uint64_t now, uint64_t expiry)
{
    void *osh = wlc ? switch_a3_tx_pointer(wlc, 4) : NULL;
    if (!osh || !packet || length < 24u || !*((const uint8_t *)wlc + 25)) {
        switch_a3_tx_internal_free(wlc, packet);
        return 0;
    }
    packet->length = length;
    uint32_t lifetime = 0;
    const int timing = switch_a3_tx_timing(packet->data, packet->length, now, expiry, &lifetime);
    const int accepted = timing >= 0 && switch_a3_tx_hw_send(wlc, packet, timing, lifetime, rate ? rate : 12u) > 0;
    if (!accepted)
        switch_a3_tx_packet_free(osh, packet, 1);
    return accepted;
}

static void switch_a3_tx_due(void *wlc, uint64_t requested, uint64_t actual, uint32_t session, uint32_t epoch)
{
    (void)requested;
    (void)actual;
    struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    if (!s || session != s->session || epoch != s->epoch)
        return;
    if (s->timer.snapshot.status)
        switch_a3_control_timer_fault(s->timer.snapshot.status, &s->timer, &s->owner);
    else
        switch_a3_tx_wake(wlc);
}

void switch_a3_tx_wake(void *wlc)
{
    struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    if (!s || wlc != s->wlc || s->waking)
        return;
    s->waking = 1;
    uint64_t now = 0, next_deadline = UINT64_MAX;
    /* Native submission can synchronously retire any queued packet; rescan the live list. */
    for (unsigned attempt = 0; attempt < SWITCH_A3_TX_CREDITS && s->pending; ++attempt) {
        const int clock_status = switch_a3_clock_read(wlc, &now);
        unsigned in_flight = 0;
        for (const struct switch_a3_tx_pending *p = s->pending; p; p = p->next)
            if (p->radio && !p->completed && !p->agg_member)
                ++in_flight;
        struct switch_a3_tx_pending *pending = s->pending;
        uint32_t admit = 0;
        int expired = 0;
        for (; pending; pending = pending->next) {
            if (!pending->waiting)
                continue;
            expired = pending->cancelled || clock_status || !*((const uint8_t *)wlc + 25) ||
                      now >= pending->header.expiry_tsf;
            if (expired)
                break;
            if (!pending->group && in_flight >= SWITCH_A3_TX_AIR_LIMIT)
                continue;
            uint64_t until;
            if (pending->header.earliest_tsf <= now && (admit = switch_a3_tx_admit_pending(wlc, pending, now, &until)))
                break;
        }
        if (!pending)
            break;
        if (expired) {
            switch_a3_tx_discard(pending,
                                 pending->cancelled                              ? SWITCH_A3_TX_CANCELLED
                                 : clock_status || !*((const uint8_t *)wlc + 25) ? SWITCH_A3_TX_FAILED
                                                                                 : SWITCH_A3_TX_EXPIRED,
                                 switch_a3_tx_pointer(wlc, 4));
        } else {
            pending->waiting = 0;
            switch_a3_tx_air(pending, admit, now);
        }
    }
    for (const struct switch_a3_tx_pending *pending = s->pending; pending; pending = pending->next)
        if (pending->waiting) {
            uint64_t deadline = pending->header.expiry_tsf;
            if (pending->header.earliest_tsf > now && pending->header.earliest_tsf < deadline)
                deadline = pending->header.earliest_tsf;
            if (pending->retry_tsf > now && pending->retry_tsf < deadline)
                deadline = pending->retry_tsf;
            if (deadline < next_deadline)
                next_deadline = deadline;
        }
    int result;
    if (next_deadline == UINT64_MAX) {
        result = switch_a3_timer_cancel_owned(&s->timer, wlc);
    } else {
        result = switch_a3_timer_arm_owned(&s->timer, wlc, next_deadline, s->session, s->epoch, switch_a3_tx_due, wlc);
        if (result == SWITCH_A3_TIMER_ELAPSED)
            result = switch_a3_timer_defer_owned(&s->timer, wlc, s->session, s->epoch, switch_a3_tx_due, wlc);
    }
    s->waking = 0;
    if (result)
        switch_a3_control_timer_fault(result, &s->timer, &s->owner);
}

static void switch_a3_tx_submit(struct switch_a3_tx_pending *pending, const uint8_t *bytes, uint32_t length)
{
    const struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    const int validation = switch_a3_tx_validate(pending, bytes, length);
    const int cancelled = pending->cancelled || !s->enabled;
    if (cancelled || validation != SWITCH_A3_TX_SENT) {
        switch_a3_tx_finish(pending, cancelled ? SWITCH_A3_TX_CANCELLED : validation, 0);
        return;
    }
    const uint8_t *frame = bytes + 14 + sizeof pending->header;
    if (pending->header.flags & SWITCH_A3_TX_ETHERNET) {
        pending->is_eth = 1u;
        pending->eth_bytes = frame;
        pending->eth_len = pending->header.frame_bytes;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
        pending->awdl_seq = switch_a3_awdl_tx_next_seq();
#else
        static uint16_t local_seq;
        pending->awdl_seq = ++local_seq;
#endif
        pending->group = frame[0] & 1u;
    } else {
        struct switch_a3_tx_packet *packet = switch_a3_tx_internal_alloc(pending->wlc, pending->header.frame_bytes);
        if (!packet) {
            switch_a3_tx_finish(pending, SWITCH_A3_TX_FAILED, 0);
            return;
        }
        switch_a3_memcpy(packet->data, frame, packet->length);
        pending->group = packet->data[4] & 1u;
        pending->radio_packet = packet;
        if (pending->source_packet) {
            switch_a3_tx_packet_free(switch_a3_tx_pointer(pending->wlc, 4), pending->source_packet, 0);
            pending->source_packet = NULL;
        }
    }
    pending->waiting = 1;
#if defined(SWITCH_A3_FULLMAC_AWDL) && SWITCH_A3_FULLMAC_AWDL
    if (pending->group && pending->is_eth)
        switch_a3_awdl_note_discovery(pending->wlc, 0);
    else if (!pending->group && (pending->is_eth || (pending->radio_packet->data[0] & 0x0cu) == 8u))
        switch_a3_awdl_note_data(pending->wlc, pending->is_eth ? pending->eth_bytes : pending->radio_packet->data + 4,
                                 0);
#endif
    switch_a3_tx_wake(pending->wlc);
}

static void switch_a3_tx_fetched(struct switch_a3_tx_packet *packet, struct switch_a3_tx_packet *original,
                                 void *argument, int cancelled)
{
    struct switch_a3_tx_pending *pending = argument;
    void *osh = switch_a3_tx_pointer(pending->wlc, 4);
    if (cancelled || !packet || original != pending->fetch.original || packet->length != pending->body_bytes) {
        if (packet)
            switch_a3_tx_packet_free(osh, packet, 0);
        switch_a3_tx_finish(pending, cancelled || pending->cancelled ? SWITCH_A3_TX_CANCELLED : SWITCH_A3_TX_FAILED, 0);
        return;
    }
    packet->data -= pending->prefix_bytes;
    packet->length += pending->prefix_bytes;
    switch_a3_memcpy(packet->data, pending->prefix, pending->prefix_bytes);
    pending->source_packet = packet;
    switch_a3_tx_submit(pending, packet->data, packet->length);
}

static int switch_a3_tx_private(struct switch_a3_tx_packet *packet, uint16_t *skip)
{
    static const uint8_t marker[6] = SWITCH_A3_TX_MARKER_BYTES;
    if (!packet->data)
        return 0;
    *skip = *((uint8_t *)packet + 18) * 4u;
    if ((uint32_t)*skip + 14u > packet->length)
        return 0;
    const uint8_t *ethernet = packet->data + *skip;
    return ethernet[12] == 0x88u && ethernet[13] == 0xb5u && !switch_a3_memcmp(ethernet, marker, 6);
}

static int switch_a3_tx_bound(const struct switch_a3_tx_state_data *s, struct switch_a3_tx_packet *packet, void *wlc)
{
    if (!s || !wlc || wlc != s->wlc || !(packet->flags & 0x4000u) || packet->next)
        return 0;
    const uint16_t ring = *(const uint16_t *)((const uint8_t *)packet + 62);
    return (uint32_t)ring - s->rings.first_ring < s->rings.ring_count;
}

static void switch_a3_tx_consume(struct switch_a3_tx_state_data *s, void *osh, struct switch_a3_tx_packet *packet,
                                 uint16_t skip)
{
    SWITCH_A3_DIAG_COUNT(TX_INGRESS);
    void *wlc = s->wlc;
    const uint8_t *ethernet = packet->data + skip;
    uint32_t request_id;
    switch_a3_memcpy(&request_id, ethernet + 8, sizeof request_id);
    const uint32_t id[4] = {s->session, s->epoch, s->schedule, request_id};
    struct switch_a3_tx_pending *pending = NULL;
    int fail = 0;
    if (ethernet[6] != 0x02 || ethernet[7] != 0x57 || !request_id)
        fail = -1;
    else if (!s->enabled)
        fail = SWITCH_A3_TX_CANCELLED;
    else if (s->count >= s->rings.credits || !(pending = switch_a3_tx_allocate(sizeof *pending)))
        fail = SWITCH_A3_TX_FAILED;
    if (fail) {
        switch_a3_tx_packet_free(osh, packet, 1);
        if (fail > 0)
            switch_a3_tx_reply(wlc, id, fail, 0);
        return;
    }
    switch_a3_memcpy((uint8_t *)&pending->header + offsetof(struct switch_a3_tx_header, session), id, sizeof id);
    pending->fetch.original = packet;
    pending->wlc = wlc;
    pending->prefix = ethernet;
    pending->prefix_bytes = packet->length - skip;
    struct switch_a3_tx_pending **tail = &s->pending;
    while (*tail)
        tail = &(*tail)->next;
    pending->next = NULL;
    *tail = pending;
    ++s->count;
    if (packet->flags & 0x200u) {
        pending->body_bytes = *(const uint16_t *)((const uint8_t *)packet + 80);
        if (*(const uint16_t *)((const uint8_t *)packet + 84) ||
            (uint32_t)pending->prefix_bytes + pending->body_bytes > 1920u) {
            switch_a3_tx_finish(pending, SWITCH_A3_TX_FAILED, 0);
            return;
        }
        if (pending->body_bytes) {
            pending->fetch.headroom = pending->prefix_bytes;
            pending->fetch.callback = switch_a3_tx_fetched;
            pending->fetch.context = pending;
            if (switch_a3_tx_fetch(&pending->fetch))
                switch_a3_tx_finish(pending, SWITCH_A3_TX_FAILED, 0);
            return;
        }
    }
    switch_a3_tx_submit(pending, pending->prefix, pending->prefix_bytes);
}

int switch_a3_tx_ingress(void *source_device, void *destination_device, void *opaque_packets)
{
    void *wl = destination_device ? switch_a3_tx_pointer(destination_device, 24) : NULL;
    void *wlc = wl ? switch_a3_tx_pointer(wl, 8) : NULL;
    void *osh = wlc ? switch_a3_tx_pointer(wlc, 4) : NULL;
    if (!osh)
        return 1;
    struct switch_a3_tx_state_data *const s = switch_a3_tx_state;
    struct switch_a3_tx_packet *packet = opaque_packets, *head = NULL, *tail = NULL;
    const uint8_t had_waking = s ? s->waking : 0;
    int wake = 0, saw_private = 0;
    uint32_t en0_count = 0;
    while (packet) {
        struct switch_a3_tx_packet *next = packet->link ? switch_a3_tx_packets[packet->link] : NULL;
        uint16_t skip;
        if (switch_a3_tx_private(packet, &skip)) {
            saw_private = 1;
            packet->link = 0;
            if (switch_a3_tx_bound(s, packet, wlc)) {
                s->waking = 1;
                switch_a3_tx_consume(s, osh, packet, skip);
                wake = 1;
            } else {
                switch_a3_tx_packet_free(osh, packet, 1);
            }
        } else {
            ++en0_count;
            if (saw_private) {
                if (tail)
                    tail->link = packet->id;
                else
                    head = packet;
                tail = packet;
            } else {
                if (!head)
                    head = packet;
                tail = packet;
            }
        }
        packet = next;
    }
    if (en0_count)
        switch_a3_en0_activity += en0_count;
    if (wake) {
        s->waking = had_waking;
        switch_a3_tx_maybe_wake(s, wlc);
    }
    if (!saw_private)
        return opaque_packets ? switch_a3_tx_original(source_device, destination_device, opaque_packets) : 0;
    if (tail) {
        tail->link = 0;
        return switch_a3_tx_original(source_device, destination_device, head);
    }
    return 0;
}
