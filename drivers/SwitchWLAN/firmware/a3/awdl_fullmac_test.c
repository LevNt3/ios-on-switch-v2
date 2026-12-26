/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "awdl_fullmac.h"
#include "channel.h"
#include "clock.h"
#include "scheduler.h"
#include "timer.h"
#include "tx.h"
#include "tx_timing.h"
#include "test_support.h"

extern uint16_t switch_a3_awdl_fm_social_map(void);

SWITCH_A3_CONTROL_RESULTS(22);

static uint32_t test_wlc[16];
static uint64_t test_now, test_anchor, test_admit_until;
static uint32_t test_anchor_adjusts, test_wake_count, test_slot_updates, test_tx_wakes, test_tx_pending_count;
static uint16_t test_socials = SWITCH_A3_SOCIAL_6 | SWITCH_A3_SOCIAL_44 | SWITCH_A3_SOCIAL_149;
static uint16_t test_updated_slots[SWITCH_A3_MAX_SLOTS];
static int test_slot_update_error;
static uint8_t test_wake_gpio, test_wake_pol;
static uint16_t test_home = 0x1006u;
static struct switch_a3_awdl_event test_events[16];
static uint32_t test_event_count;

static struct switch_a3_tx_packet test_pkt;
static uint8_t test_tx_buf[1536];
static uint8_t test_last_tx[1536];
static uint16_t test_last_tx_len, test_last_alloc_bytes;
static uint32_t test_tx_count, test_timing_ok, test_alloc_fail_count;

static struct switch_a3_timer *test_timer;
static uint64_t test_timer_due;
static uint32_t test_timer_sess, test_timer_epoch;
static switch_a3_timer_callback test_timer_cb;
static void *test_timer_ctx;

#define t_zero switch_test_zero
#define t_copy switch_test_copy

SWITCH_A3_DEFINE_MEM_FUNCS()
SWITCH_A3_DEFINE_TEST_HEAP(4096)

int switch_a3_clock_read(void *wlc, uint64_t *tsf)
{
    if (wlc != test_wlc)
        return -2;
    *tsf = test_now;
    return 0;
}

uint16_t switch_a3_channel_control(uint32_t chanspec)
{
    return (uint16_t)chanspec;
}

uint16_t switch_a3_channel_home(void *wlc)
{
    return wlc == test_wlc ? test_home : 0u;
}

uint16_t switch_a3_channel_socials(void *wlc)
{
    return wlc == test_wlc ? test_socials : 0u;
}

uint64_t switch_a3_scheduler_anchor(void)
{
    return test_anchor;
}

void switch_a3_scheduler_adjust_anchor(uint64_t anchor_tsf)
{
    test_anchor = anchor_tsf;
    ++test_anchor_adjusts;
}

int switch_a3_scheduler_update_slots(void *wlc, const uint16_t chanspecs[SWITCH_A3_MAX_SLOTS])
{
    if (wlc != test_wlc || test_slot_update_error)
        return test_slot_update_error ? test_slot_update_error : -16;
    for (unsigned i = 0; i < SWITCH_A3_MAX_SLOTS; ++i)
        test_updated_slots[i] = chanspecs[i];
    ++test_slot_updates;
    return 0;
}

uint32_t switch_a3_tx_pending(void)
{
    return test_tx_pending_count;
}

void switch_a3_tx_wake(void *wlc)
{
    if (wlc == test_wlc)
        ++test_tx_wakes;
}

int switch_a3_scheduler_admit(void *wlc, uint16_t chanspec, uint64_t *until)
{
    (void)chanspec;
    if (wlc != test_wlc)
        return -35;
    *until = test_admit_until ? test_admit_until : test_now + 65536u;
    return 0;
}

int switch_a3_timer_initialize_owned(struct switch_a3_timer *timer, void *wlc)
{
    timer->wlc = wlc;
    return 0;
}

int switch_a3_timer_cancel_owned(struct switch_a3_timer *timer, void *wlc)
{
    (void)wlc;
    timer->snapshot.armed = 0;
    if (test_timer == timer)
        test_timer_cb = NULL;
    return 0;
}

int switch_a3_timer_arm_owned(struct switch_a3_timer *timer, void *wlc, uint64_t deadline, uint32_t session,
                              uint32_t epoch, switch_a3_timer_callback cb, void *ctx)
{
    (void)wlc;
    timer->snapshot.armed = 1;
    timer->snapshot.status = 0;
    timer->snapshot.requested_tsf = deadline;
    test_timer = timer;
    test_timer_due = deadline;
    test_timer_sess = session;
    test_timer_epoch = epoch;
    test_timer_cb = cb;
    test_timer_ctx = ctx;
    return 0;
}

struct switch_a3_tx_packet *switch_a3_tx_internal_alloc(void *wlc, uint16_t max_bytes)
{
    test_last_alloc_bytes = max_bytes;
    if (test_alloc_fail_count) {
        --test_alloc_fail_count;
        return NULL;
    }
    if (wlc != test_wlc || max_bytes > sizeof test_tx_buf)
        return NULL;
    test_pkt.data = test_tx_buf;
    test_pkt.length = max_bytes;
    return &test_pkt;
}

void switch_a3_tx_internal_free(void *wlc, struct switch_a3_tx_packet *packet)
{
    (void)wlc;
    (void)packet;
}

int switch_a3_tx_internal_submit(void *wlc, struct switch_a3_tx_packet *packet, uint16_t length, uint32_t rate,
                                 uint64_t now, uint64_t expiry)
{
    (void)rate;
    if (wlc != test_wlc || packet != &test_pkt || length > sizeof test_last_tx)
        return 0;
    uint32_t lifetime = 0;
    const int timing = switch_a3_tx_timing(packet->data, length, now, expiry, &lifetime);
    if (timing < 0)
        return 0;
    if (timing == 1)
        ++test_timing_ok;
    t_copy(test_last_tx, packet->data, length);
    test_last_tx_len = length;
    ++test_tx_count;
    return 1;
}

int switch_a3_rx_event(void *wlc, const void *data, uint32_t length)
{
    if (wlc != test_wlc || length != sizeof(struct switch_a3_awdl_event))
        return -2;
    if (test_event_count < 16u)
        t_copy(&test_events[test_event_count], data, length);
    ++test_event_count;
    return 0;
}

void switch_a3_wowl_wake(void *wlc, uint8_t gpio, uint8_t pol)
{
    if (wlc == test_wlc) {
        ++test_wake_count;
        test_wake_gpio = gpio;
        test_wake_pol = pol;
    }
}

static void t_reset(void)
{
    test_now = 1048576u;
    test_anchor = 1048576u;
    test_admit_until = 0;
    test_anchor_adjusts = 0;
    test_wake_count = 0;
    test_slot_updates = 0;
    test_slot_update_error = 0;
    test_tx_wakes = 0;
    test_tx_pending_count = 0;
    test_home = 0x1006u;
    test_socials = SWITCH_A3_SOCIAL_6 | SWITCH_A3_SOCIAL_44 | SWITCH_A3_SOCIAL_149;
    t_zero(test_updated_slots, sizeof test_updated_slots);
    t_zero(test_events, sizeof test_events);
    test_event_count = 0;
    test_wake_gpio = 0xffu;
    test_wake_pol = 0;
    test_tx_count = 0;
    test_timing_ok = 0;
    test_last_tx_len = 0;
    test_last_alloc_bytes = 0;
    test_alloc_fail_count = 0;
    test_timer = NULL;
    test_timer_cb = NULL;
    switch_a3_awdl_initialize(test_wlc);
}

static void t_default_cfg(struct switch_a3_awdl_cfg *cfg)
{
    t_zero(cfg, sizeof *cfg);
    cfg->magic = SWITCH_A3_AWDL_CFG_MAGIC;
    cfg->version = SWITCH_A3_AWDL_CFG_VERSION;
    cfg->size = (uint16_t)offsetof(struct switch_a3_awdl_cfg, service_tlvs);
    cfg->op = SWITCH_A3_AWDL_OP_CONFIGURE;
    cfg->awdl_version = 0x34u;
    cfg->device_class = 2u;
    cfg->ht_streams = 2u;
    cfg->flags = SWITCH_A3_AWDL_CFG_SUPPRESS_KA | SWITCH_A3_AWDL_CFG_HAS_BLOOM;
    cfg->self_metric = 60u;
    cfg->service_update_indicator = 1u;
    cfg->wake_gpio = 0xffu;
    cfg->addr[0] = 0x02u;
    cfg->addr[1] = 0xaau;
    cfg->addr[2] = 0xbbu;
    cfg->addr[3] = 0xccu;
    cfg->addr[4] = 0xddu;
    cfg->addr[5] = 0xeeu;
    cfg->country[0] = 'U';
    cfg->country[1] = 'S';
    cfg->hostname[0] = 's';
    cfg->hostname[1] = 'w';
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg->seq[i].number = 6u;
        cfg->seq[i].opclass = 0x51u;
    }
    cfg->service_bloom[0] = 0x55u;
}

static uint32_t build_peer_af(uint8_t *out, uint8_t subtype, const uint8_t src[6], uint32_t metric, uint16_t counter,
                              uint16_t aw_seq, uint16_t sui, int with_service)
{
    static const uint8_t bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
    t_zero(out, 320);
    out[0] = 0xd0u;
    for (unsigned i = 4; i < 10; ++i)
        out[i] = 0xffu;
    t_copy(out + 10, src, 6);
    t_copy(out + 16, bssid, 6);
    out[24] = 0x7fu;
    out[25] = 0x00u;
    out[26] = 0x17u;
    out[27] = 0xf2u;
    out[28] = 0x08u;
    out[29] = 0x10u;
    out[30] = subtype;
    uint32_t at = 40u;

    /* TLV 4: Sync Params (33 bytes) */
    out[at] = 4u;
    out[at + 1] = 33u;
    out[at + 3] = 6u;
    out[at + 4] = (uint8_t)counter;
    out[at + 5] = (uint8_t)(counter >> 8);
    out[at + 6] = 6u;
    out[at + 32] = (uint8_t)aw_seq;
    out[at + 33] = (uint8_t)(aw_seq >> 8);
    at += 36u;

    /* TLV 18: Channel Sequence (38 bytes) */
    out[at] = 18u;
    out[at + 1] = 38u;
    out[at + 3] = 15u;
    out[at + 4] = 3u;
    for (unsigned i = 0; i < 16; ++i) {
        out[at + 9 + i * 2] = 6u;
        out[at + 10 + i * 2] = 0x51u;
    }
    at += 41u;

    /* TLV 24: Election v2 (40 bytes) */
    out[at] = 24u;
    out[at + 1] = 40u;
    t_copy(out + at + 3, src, 6);
    t_copy(out + at + 9, src, 6);
    out[at + 23] = (uint8_t)metric;
    out[at + 24] = (uint8_t)(metric >> 8);
    out[at + 27] = (uint8_t)metric;
    out[at + 28] = (uint8_t)(metric >> 8);
    at += 43u;

    /* TLV 6: Service Params (9 bytes) */
    out[at] = 6u;
    out[at + 1] = 9u;
    out[at + 6] = (uint8_t)sui;
    out[at + 7] = (uint8_t)(sui >> 8);
    at += 12u;

    if (with_service) {
        out[at] = 2u;
        out[at + 1] = 4u;
        out[at + 3] = 0x11u;
        at += 7u;
    }
    return at;
}

static uint32_t test_configure_and_status(void)
{
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == -25);
    SWITCH_REQUIRE(switch_a3_awdl_tx_admit(test_wlc, cfg.addr, 0, 0x1006u, NULL, NULL) == 1);
    switch_a3_awdl_pause();
    switch_a3_awdl_down();

    t_reset();
    t_default_cfg(&cfg);
    cfg.magic = 0;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == -2);
    t_default_cfg(&cfg);
    cfg.addr[0] = 0x01u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == -2);
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.magic == SWITCH_A3_AWDL_CFG_MAGIC && st.active == 1u && st.role == 1u && st.peer_count == 0u);
    SWITCH_REQUIRE(st.root_metric == 60u && st.hops == 0u);
    return 0;
}

static uint32_t test_psf_and_mif_tx(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    cfg.service_len = 6u;
    cfg.service_tlvs[0] = 2u;
    cfg.service_tlvs[1] = 3u;
    cfg.service_tlvs[3] = 0xabu;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs) + cfg.service_len) == 0);

    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_tx_count == 1u && test_timing_ok == 1u);
    SWITCH_REQUIRE(test_last_tx[30] == 0u);
    SWITCH_REQUIRE(test_last_alloc_bytes == test_last_tx_len && test_last_alloc_bytes < 320u);
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == test_now + 32768u);

    test_now = test_timer_due;
    switch_a3_timer_callback cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count == 2u && test_timing_ok == 2u);
    SWITCH_REQUIRE(test_last_tx[30] == 3u);
    SWITCH_REQUIRE(test_last_alloc_bytes == test_last_tx_len && test_last_alloc_bytes < 360u);
    SWITCH_REQUIRE(test_last_tx[test_last_tx_len - 6] == 2u && test_last_tx[test_last_tx_len - 3] == 0xabu);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.psf_tx == 1u && st.mif_tx == 1u);
    return 0;
}

static uint32_t test_election_and_resync(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t apple[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 0);
    const uint64_t rx_tsf = 1054000u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, rx_tsf, -50, 0x1006u) == 1);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.role == 2u && st.hops == 1u && st.root_metric == 520u && st.peer_count == 1u);
    SWITCH_REQUIRE(st.root[1] == 0x11u && st.parent[1] == 0x11u);
    SWITCH_REQUIRE(st.resyncs == 1u && test_anchor_adjusts == 1u);
    SWITCH_REQUIRE(st.base_tsf == rx_tsf + 32u * 1024u && st.base_seq == 8u);
    /* Configure emitted ROOT; rx_action emitted ROLE_CHANGED (FOLLOWER) and PEER_UP. */
    SWITCH_REQUIRE(test_event_count == 3u && test_events[0].type == SWITCH_A3_AWDL_EVT_ROLE_CHANGED &&
                   test_events[1].type == SWITCH_A3_AWDL_EVT_ROLE_CHANGED && test_events[1].role == 2u &&
                   test_events[2].type == SWITCH_A3_AWDL_EVT_PEER_UP && test_events[2].addr[1] == 0x11u);

    /* Updating scheduler anchor while synced to a parent must not clobber base_seq phase. */
    test_anchor += 4096u;
    test_now = rx_tsf + 1000u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.base_tsf == rx_tsf + 32u * 1024u && st.base_seq == 8u);

    /* Receiving parent AF after anchor drift resyncs scheduler anchor immediately. */
    cfg.op = SWITCH_A3_AWDL_OP_SET_WAKE;
    cfg.flags = SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL;
    cfg.wake_gpio = 0u;
    cfg.wake_gpiopol = 0u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, rx_tsf + 65536u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.resyncs == 2u && test_anchor_adjusts == 2u);
    return 0;
}

static uint32_t test_keepalive_suppression(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t apple[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 0);

    /* Non-service MIFs are absorbed on-chip; peer presence goes via structured events, never keepalive AFs. */
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2100000u, -50, 0x1006u) == 1);
    /* Frame carrying Service TLV -> always forwarded immediately. */
    const uint32_t sflen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 2200000u, -50, 0x1006u) == 0);
    /* Identical non-service keepalive 5 s later -> still absorbed on-chip. */
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 7500000u, -50, 0x1006u) == 1);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.af_rx == 4u && st.af_filtered == 3u && st.af_forwarded == 1u);
    return 0;
}

static uint32_t test_sui_change_forwards(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t apple[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    uint32_t flen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0x1006u) == 1);
    /* SUI-only change without service TLVs stays absorbed; ARPA hostname change updates PEER_UP. */
    flen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 8u, 0);
    const uint32_t events_before = test_event_count;
    frame[flen] = 16u;
    frame[flen + 1] = 8u;
    frame[flen + 2] = 0u;
    frame[flen + 3] = 3u;
    frame[flen + 4] = 4u;
    frame[flen + 5] = 'i';
    frame[flen + 6] = 'p';
    frame[flen + 7] = 'a';
    frame[flen + 8] = 'd';
    frame[flen + 9] = 0xc0u;
    frame[flen + 10] = 0x0cu;
    flen += 11u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2200000u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(test_event_count == events_before + 1u);
    SWITCH_REQUIRE(test_events[events_before].type == SWITCH_A3_AWDL_EVT_PEER_UP &&
                   test_events[events_before].hostname[0] == 'i' && test_events[events_before].hostname[3] == 'd' &&
                   test_events[events_before].hostname[4] == 0);
    return 0;
}

static uint32_t test_update_tlvs_preserves_peers(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t apple[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0x1006u) == 1);

    cfg.op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
    cfg.service_update_indicator = 9u;
    cfg.service_len = 5u;
    cfg.service_tlvs[0] = 2u;
    cfg.service_tlvs[1] = 2u;
    cfg.service_tlvs[3] = 0x5au;
    cfg.service_tlvs[4] = 0xa5u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs) + cfg.service_len) == 0);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.peer_count == 1u && st.role == 2u);

    test_now = 2000000u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == test_now + 4096u);
    return 0;
}

static uint8_t t_crc8_ccitt(const uint8_t *p, size_t n)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8u; ++bit)
            crc = (uint8_t)((crc & 0x80u) ? (((unsigned)crc << 1) ^ 0x07u) : ((unsigned)crc << 1));
    }
    return crc;
}

static uint32_t test_awdl_wow_wake(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    t_zero(cfg.service_bloom, sizeof cfg.service_bloom);
    static const uint8_t airdrop_name[] = "\x08_airdrop\x04_tcp\x05local";
    const uint8_t hash = t_crc8_ccitt(airdrop_name, sizeof airdrop_name);
    cfg.service_bloom[hash >> 3] = (uint8_t)(1u << (hash & 7u));
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    cfg.op = SWITCH_A3_AWDL_OP_SET_WAKE;
    cfg.flags = SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL;
    cfg.wake_gpio = 0u;
    cfg.wake_gpiopol = 0u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t apple[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    /* TLV 2 (Service Response) must NOT wake while sleeping. */
    const uint32_t sflen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 2000000u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(test_wake_count == 0u);

    /* Non-matching TLV 1 (_airplay._tcp.local -> 0xc0 0x01) must NOT wake. */
    uint32_t qlen = build_peer_af(frame, 3u, apple, 520u, 32u, 4u, 7u, 0);
    frame[qlen] = 1u;
    frame[qlen + 1] = 7u;
    frame[qlen + 2] = 0u;
    frame[qlen + 7] = 0xc0u;
    frame[qlen + 8] = 0x01u;
    frame[qlen + 9] = 12u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, qlen + 10u, 2000100u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(test_wake_count == 0u);

    /* Matching TLV 1 (_airdrop._tcp.local -> 0xc0 0x07) MUST wake and forward. */
    frame[qlen + 8] = 0x07u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, qlen + 10u, 2000200u, -50, 0x1006u) == 0);
    SWITCH_REQUIRE(test_wake_count == 1u && test_wake_gpio == 0u && test_wake_pol == 0u);

    /* Broadcast data or unicast to another peer must NOT wake; unicast to our addr MUST wake. */
    uint8_t data_frame[32];
    t_zero(data_frame, sizeof data_frame);
    data_frame[0] = 0x08u;
    data_frame[4] = 0xffu;
    switch_a3_awdl_rx_data(test_wlc, data_frame, sizeof data_frame, 2000400u);
    SWITCH_REQUIRE(test_wake_count == 1u);
    t_copy(data_frame + 4, apple, 6);
    switch_a3_awdl_rx_data(test_wlc, data_frame, sizeof data_frame, 2000450u);
    SWITCH_REQUIRE(test_wake_count == 1u);
    t_copy(data_frame + 4, cfg.addr, 6);
    switch_a3_awdl_rx_data(test_wlc, data_frame, sizeof data_frame, 2000500u);
    SWITCH_REQUIRE(test_wake_count == 2u);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.wake_armed == 1u && st.wake_events == 2u);
    return 0;
}

static uint32_t test_stop_and_down(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL);

    cfg.op = SWITCH_A3_AWDL_OP_STOP;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_timer_cb == NULL);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(!st.active && !st.role && !st.peer_count && !st.wake_armed);
    return 0;
}

static int frame_has_tlv(const uint8_t *f, uint16_t len, uint8_t target)
{
    for (uint32_t at = 40u; at + 3u <= len;) {
        const uint8_t type = f[at];
        const uint32_t l = (uint32_t)f[at + 1] | ((uint32_t)f[at + 2] << 8);
        if (l > len - at - 3u)
            return -1;
        if (type == target)
            return 1;
        at += 3u + l;
    }
    return 0;
}

static uint32_t test_coalesced_window_steps_psf_and_mif(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint64_t end = test_now + 1048576u;
    test_admit_until = end;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, end, 7u, 1u);
    unsigned steps = 0;
    while (test_timer_cb && steps < 64u) {
        test_now = test_timer_due;
        switch_a3_timer_callback cb = test_timer_cb;
        test_timer_cb = NULL;
        cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
        ++steps;
    }
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.psf_tx >= 8u && st.mif_tx == 4u);
    return 0;
}

static uint32_t test_scheduler_anchor_alignment(void)
{
    t_reset();
    test_anchor = 1234567u;
    test_now = test_anchor;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = (i & 1u) ? 6u : 44u;
        cfg.seq[i].opclass = (i & 1u) ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    /* Slot 0 is away ch 44: emits initial PSF + 1 MIF. */
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0xd02cu, test_admit_until, 7u, 1u);
    SWITCH_REQUIRE(test_tx_count == 1u && test_timer_cb != NULL);
    test_now = test_timer_due;
    switch_a3_timer_callback cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count == 2u);

    /* Slot 1 is non-social home ch 6: no regular MIF emitted, only PSF when due. */
    test_now = test_anchor + 65536u;
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_admit_until, 7u, 1u);
    if (test_timer_cb) {
        test_now = test_timer_due;
        cb = test_timer_cb;
        test_timer_cb = NULL;
        cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    }

    /* Slot 2 is away ch 44: emits 2nd MIF without extra forced PSF on enter. */
    test_now = test_anchor + 2u * 65536u;
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0xd02cu, test_admit_until, 7u, 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL);
    test_now = test_timer_due;
    cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.psf_tx == 2u && st.mif_tx == 2u);
    return 0;
}

static uint32_t test_no_placeholder_arpa_tlv(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL);
    test_now = test_timer_due;
    switch_a3_timer_callback cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_last_tx[30] == 3u && frame_has_tlv(test_last_tx, test_last_tx_len, 16u) == 0);

    cfg.op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
    cfg.flags = SWITCH_A3_AWDL_CFG_HAS_BLOOM | SWITCH_A3_AWDL_CFG_HAS_ARPA;
    cfg.arpa_len = 8u;
    cfg.arpa_tlv[0] = 16u;
    cfg.arpa_tlv[1] = 5u;
    cfg.arpa_tlv[2] = 0u;
    cfg.arpa_tlv[3] = 3u;
    cfg.arpa_tlv[4] = 1u;
    cfg.arpa_tlv[5] = 'x';
    cfg.arpa_tlv[6] = 0xc0u;
    cfg.arpa_tlv[7] = 0x0cu;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_timer_cb != NULL);
    test_now = test_timer_due;
    cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_last_tx[30] == 3u && frame_has_tlv(test_last_tx, test_last_tx_len, 16u) == 1);
    return 0;
}

static uint32_t test_large_service_tlvs(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    cfg.service_len = 768u;
    cfg.service_tlvs[0] = 2u;
    cfg.service_tlvs[1] = (uint8_t)(765u & 0xffu);
    cfg.service_tlvs[2] = (uint8_t)(765u >> 8);
    cfg.service_tlvs[3] = 0x5au;
    cfg.service_tlvs[767] = 0xa5u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs) + cfg.service_len) == 0);

    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL);
    test_now = test_timer_due;
    switch_a3_timer_callback cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_last_tx[30] == 3u && test_last_tx_len > 900u);
    SWITCH_REQUIRE(test_last_tx[test_last_tx_len - 768u] == 2u && test_last_tx[test_last_tx_len - 1u] == 0xa5u);
    return 0;
}

static uint32_t test_oom_retry_preserves_psf_and_urgent_mif(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    cfg.service_len = 6u;
    cfg.service_tlvs[0] = 2u;
    cfg.service_tlvs[1] = 3u;
    cfg.service_tlvs[3] = 0xcdu;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs) + cfg.service_len) == 0);

    test_alloc_fail_count = 1u;
    test_admit_until = test_now + 4u * 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_admit_until, 7u, 1u);
    SWITCH_REQUIRE(test_tx_count == 0u);
    SWITCH_REQUIRE(test_last_alloc_bytes < 320u);
    /* PSF OOM backs off by one EAW instead of spinning every 4 ms; MIF at mid-EAW runs first. */
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == test_now + 32768u);

    /* Advance past mid-EAW (emits regular MIF) to the backed-off PSF due at eaw + 65536. */
    test_now = test_timer_due;
    switch_a3_timer_callback cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count == 1u && test_last_tx[30] == 3u);
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == 1048576u + 65536u);

    test_now = test_timer_due;
    cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count == 2u && test_last_tx[30] == 0u);
    SWITCH_REQUIRE(test_last_alloc_bytes == test_last_tx_len);

    /* Urgent MIF OOM backs off to the next EAW (+4096 us), never spinning at 4 ms. */
    test_admit_until = test_now + 2u * 65536u;
    cfg.op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
    cfg.service_update_indicator = 2u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs) + cfg.service_len) == 0);
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == test_now + 4096u);

    test_alloc_fail_count = 1u;
    test_now = test_timer_due;
    cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count == 2u);
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == 1048576u + 2u * 65536u + 4096u);

    test_now = test_timer_due;
    cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count == 3u && test_last_tx[30] == 3u);
    SWITCH_REQUIRE(test_last_alloc_bytes == test_last_tx_len);

    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.psf_tx == 1u && st.mif_tx == 2u);
    return 0;
}

static uint32_t test_slot_exit_cancels_timer(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL);
    switch_a3_awdl_slot_exit(test_wlc);
    SWITCH_REQUIRE(test_timer_cb == NULL);
    return 0;
}

static uint32_t test_on_chip_active_schedule_expansion(void)
{
    t_reset();
    test_home = 0xd02cu;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = i == 2u ? 149u : i == 10u ? 44u : 6u;
        cfg.seq[i].opclass = (i == 2u || i == 10u) ? 0x80u : 0x51u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    /* Put active 5 GHz slots (44 in slots 0,1,3,10 and 149 in slots 2,9,11) in peer's TLV 18. */
    static const uint8_t peer_seq[16] = {44, 44, 149, 44, 44, 44, 6, 44, 6, 149, 44, 149, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_seq[i];
        frame[40u + 36u + 10u + i * 2u] = peer_seq[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(test_slot_updates == 0u);

    /* Unicast data RX adopts all zero-excursion home-channel (ch 44) slots plus legal 5 GHz away slots. */
    uint8_t data[32];
    t_zero(data, sizeof data);
    data[0] = 0x08u;
    t_copy(data + 4, cfg.addr, 6);
    t_copy(data + 10, peer, 6);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 2001000u);
    SWITCH_REQUIRE(test_slot_updates == 1u);
    SWITCH_REQUIRE(
        test_updated_slots[0] == 0xd02cu && test_updated_slots[1] == 0xd02cu && test_updated_slots[2] == 0xd095u &&
        test_updated_slots[3] == 0xd02cu && test_updated_slots[4] == 0xd02cu && test_updated_slots[5] == 0xd02cu &&
        test_updated_slots[6] == 0x1006u && test_updated_slots[7] == 0xd02cu && test_updated_slots[8] == 0x1006u &&
        test_updated_slots[9] == 0xd095u && test_updated_slots[10] == 0xd02cu && test_updated_slots[11] == 0xd095u &&
        test_updated_slots[12] == 0xd02cu && test_updated_slots[13] == 0xd02cu && test_updated_slots[14] == 0xd02cu &&
        test_updated_slots[15] == 0xd02cu);

    /* Unassociated mode expands all 16/16 slots to match the peer's exact channels (including ch 149). */
    static const uint8_t peer_149[16] = {149, 149, 149, 149, 149, 149, 149, 149, 6, 149, 149, 149, 149, 149, 149, 149};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_149[i];
        frame[40u + 36u + 10u + i * 2u] = peer_149[i] == 6u ? 0x51u : 0x80u;
    }
    cfg.flags |= SWITCH_A3_AWDL_CFG_UNASSOC;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2002000u, -45, 0xd095u) == 1);
    SWITCH_REQUIRE(test_updated_slots[0] == 0xd095u && test_updated_slots[6] == 0xd095u &&
                   test_updated_slots[7] == 0xd095u && test_updated_slots[15] == 0xd095u);

    /* RESET_PEERS clears peers on OP_CONFIGURE even when the MAC address is unchanged. */
    cfg.flags = SWITCH_A3_AWDL_CFG_SUPPRESS_KA | SWITCH_A3_AWDL_CFG_HAS_BLOOM | SWITCH_A3_AWDL_CFG_RESET_PEERS;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.peer_count == 0u);

    /* Re-learn peer and verify 2 s idle expiry reverts cleanly back to idle slots. */
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2003000u, -45, 0xd095u) == 1);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 2004000u);
    const uint32_t before_idle = test_slot_updates;
    test_now = 2004000u + 1500000u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_slot_updates == before_idle);
    test_now = 2004000u + 2000001u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_slot_updates == before_idle + 1u);
    SWITCH_REQUIRE(test_updated_slots[0] == 0x1006u && test_updated_slots[1] == 0x1006u &&
                   test_updated_slots[2] == 0xd095u && test_updated_slots[10] == 0xd02cu);
    return 0;
}

static uint32_t test_on_chip_peer_tx_admit(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x22, 0x33, 0x44, 0x55, 0x66};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 520u, 64u, 0u, 7u, 0);
    /* Peer is on ch 44 in slots 0..1, ch 149 in slot 2, ch 6 in slot 8. */
    static const uint8_t peer_seq[16] = {44, 44, 149, 44, 44, 44, 44, 44, 6, 149, 44, 149, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_seq[i];
        frame[40u + 36u + 10u + i * 2u] = peer_seq[i] == 6u ? 0x51u : 0x80u;
    }
    /* At tsf=1048576 (slot 0 start), tx_counter=64 -> next_aw_tsf=1048576+65536, next_aw_seq=4 (slot 1). */
    test_tx_pending_count = 1u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 1048576u, -50, 0xd02cu) == 1);
    SWITCH_REQUIRE(test_tx_wakes == 1u);

    /* In slot 0 on ch 44: peer is on ch 44 in slots 0..1 (consecutive), so admitted and until clamped to slot 1 end - 2048. */
    uint64_t until = 1048576u + 4u * 65536u;
    uint64_t retry = 0;
    SWITCH_REQUIRE(switch_a3_awdl_tx_admit(test_wlc, peer, 1048576u + 10000u, 0xd02cu, &until, &retry) == 1);
    SWITCH_REQUIRE(until == 1048576u + 2u * 65536u - 2048u);

    /* In slot 0 on ch 6: peer is on ch 44 now, next ch 6 is slot 8 (+2048 guard). */
    until = 1048576u + 12u * 65536u;
    SWITCH_REQUIRE(switch_a3_awdl_tx_admit(test_wlc, peer, 1048576u + 10000u, 0x1006u, &until, &retry) == 0);
    SWITCH_REQUIRE(retry == 1048576u + 8u * 65536u + 2048u);

    /* Inside opening guard of slot 8 on ch 6 -> deferred to guard end. */
    until = 1048576u + 10u * 65536u;
    SWITCH_REQUIRE(switch_a3_awdl_tx_admit(test_wlc, peer, 1048576u + 8u * 65536u + 500u, 0x1006u, &until, &retry) ==
                   0);
    SWITCH_REQUIRE(retry == 1048576u + 8u * 65536u + 2048u);

    /* Multicast mDNS frame waits past 1536 us slot opening guard on channel transition, then admits immediately. */
    const uint8_t mcast[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
    until = 1048576u + 3u * 65536u;
    SWITCH_REQUIRE(switch_a3_awdl_tx_admit(test_wlc, mcast, 1048576u + 2u * 65536u + 400u, 0xd095u, &until, &retry) ==
                   0);
    SWITCH_REQUIRE(retry == 1048576u + 2u * 65536u + 1536u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_admit(test_wlc, mcast, 1048576u + 2u * 65536u + 1536u, 0xd095u, &until, &retry) ==
                   1);
    return 0;
}

static uint32_t test_non_social_away_slot_skips_mif(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = i == 1u ? 44u : 6u;
        cfg.seq[i].opclass = i == 1u ? 0x80u : 0x51u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    /* Consume initial PSF in slot 0 first so slot 1 only tests MIF behavior. */
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    test_tx_count = 0;
    test_timer_cb = NULL;

    /* Slot 1 is non-social away ch 44: must NOT emit a periodic MIF. */
    test_now = test_anchor + 65536u;
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0xd02cu, test_admit_until, 7u, 1u);
    if (test_timer_cb) {
        test_now = test_timer_due;
        switch_a3_timer_callback cb = test_timer_cb;
        test_timer_cb = NULL;
        cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    }
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0);
    SWITCH_REQUIRE(st.mif_tx == 0u);
    return 0;
}

static uint32_t test_2g_home_active_schedule_caps_consecutive_away(void)
{
    t_reset();
    test_home = 0x100bu;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = i == 2u ? 149u : i == 10u ? 44u : i == 8u ? 6u : 0u;
        cfg.seq[i].opclass = (i == 2u || i == 10u) ? 0x80u : i == 8u ? 0x51u : 0u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    static const uint8_t peer_seq[16] = {44, 44, 149, 44, 44, 44, 6, 44, 6, 149, 44, 149, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_seq[i];
        frame[40u + 36u + 10u + i * 2u] = peer_seq[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0x1006u) == 1);

    uint8_t data[32];
    t_zero(data, sizeof data);
    data[0] = 0x08u;
    t_copy(data + 4, cfg.addr, 6);
    t_copy(data + 10, peer, 6);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 2001000u);
    SWITCH_REQUIRE(test_slot_updates == 1u);
    /* Slots 1 and 9 stay home (0) on 2.4 GHz so max consecutive away is 2 slots (131 ms). */
    SWITCH_REQUIRE(test_updated_slots[0] == 0xd02cu && test_updated_slots[1] == 0u &&
                   test_updated_slots[2] == 0xd095u && test_updated_slots[3] == 0xd02cu &&
                   test_updated_slots[9] == 0u && test_updated_slots[10] == 0xd02cu &&
                   test_updated_slots[11] == 0xd095u);
    return 0;
}

static uint32_t test_sleep_suppresses_events_and_flushes_on_wake(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer1[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t peer2[6] = {0x02, 0x66, 0x77, 0x88, 0x99, 0xaa};
    uint8_t frame[320];
    const uint32_t f1 = build_peer_af(frame, 3u, peer1, 520u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, f1, 2000000u, -50, 0x1006u) == 1);
    const uint32_t awake_events = test_event_count;

    /* Arm wake: peer1 expires, peer2 arrives, role changes -> ZERO PCIe events emitted while asleep. */
    cfg.op = SWITCH_A3_AWDL_OP_SET_WAKE;
    cfg.flags = SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL;
    cfg.wake_gpio = 0u;
    cfg.wake_gpiopol = 0u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint32_t f2 = build_peer_af(frame, 3u, peer2, 600u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, f2, 5000000u, -45, 0x1006u) == 1);
    test_now = 17500000u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_event_count == awake_events);

    /* Disarm wake -> flushes role_dirty, PEER_DOWN(peer1), and PEER_UP(peer2). */
    cfg.flags = 0u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_event_count == awake_events + 3u);
    unsigned saw_role = 0, saw_down1 = 0, saw_up2 = 0;
    for (uint32_t i = awake_events; i < test_event_count; ++i) {
        if (test_events[i].type == SWITCH_A3_AWDL_EVT_ROLE_CHANGED && test_events[i].role == 2u)
            ++saw_role;
        else if (test_events[i].type == SWITCH_A3_AWDL_EVT_PEER_DOWN && test_events[i].addr[1] == 0x11u)
            ++saw_down1;
        else if (test_events[i].type == SWITCH_A3_AWDL_EVT_PEER_UP && test_events[i].addr[1] == 0x66u)
            ++saw_up2;
    }
    SWITCH_REQUIRE(saw_role == 1u && saw_down1 == 1u && saw_up2 == 1u);
    return 0;
}

static uint32_t test_pause_preserves_peers_until_expiry(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0x1006u) == 1);

    switch_a3_awdl_pause();
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.peer_count == 1u);

    /* First slot enter in new epoch re-anchors peer last_seen; 10 s later without hearing it, PEER_DOWN fires. */
    test_now = 500000u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 2u);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.peer_count == 1u);
    const uint32_t before_expire = test_event_count;
    test_now = 500000u + 15000000u + 1000u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 2u);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.peer_count == 0u);
    SWITCH_REQUIRE(test_event_count == before_expire + 1u &&
                   test_events[before_expire].type == SWITCH_A3_AWDL_EVT_PEER_DOWN);
    return 0;
}

static uint32_t test_20mhz_caps_v2_election_and_data_keepalive(void)
{
    t_reset();
    test_home = 0xd02cu;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = i == 2u ? 149u : i == 10u ? 44u : 6u;
        cfg.seq[i].opclass = i == 2u ? 0x7cu : i == 10u ? 0x73u : 0x51u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x31, 0x42, 0x53, 0x64, 0x75};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 540u, 32u, 4u, 7u, 0);
    static const uint8_t peer_seq[16] = {44, 44, 149, 44, 44, 44, 6, 44, 6, 149, 44, 149, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_seq[i];
        frame[40u + 36u + 10u + i * 2u] = peer_seq[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -50, 0xd02cu) == 1);
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.role == 2u && st.root_metric == 540u);

    /* A subsequent TLV-5-only PSF carrying v1 metric 65 must not overwrite TLV-24 election state or flip root. */
    uint8_t tlv5[128];
    t_zero(tlv5, sizeof tlv5);
    static const uint8_t bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
    tlv5[0] = 0xd0u;
    for (unsigned i = 4; i < 10; ++i)
        tlv5[i] = 0xffu;
    t_copy(tlv5 + 10, peer, 6);
    t_copy(tlv5 + 16, bssid, 6);
    tlv5[24] = 0x7fu;
    tlv5[26] = 0x17u;
    tlv5[27] = 0xf2u;
    tlv5[28] = 0x08u;
    tlv5[29] = 0x10u;
    tlv5[30] = 0u;
    uint32_t at = 40u;
    tlv5[at] = 5u;
    tlv5[at + 1] = 21u;
    t_copy(tlv5 + at + 8, peer, 6);
    tlv5[at + 14] = 65u;
    tlv5[at + 18] = 65u;
    at += 24u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, tlv5, at, 2100000u, -50, 0xd02cu) == 1);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.role == 2u && st.root_metric == 540u);

    /* Active expansion inside an admitted slot must arm urgent MIF and advertise 20 MHz opclasses + HT Cap 0x11ac. */
    test_now = 2165000u;
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0xd02cu, test_admit_until, 7u, 1u);
    test_timer_cb = NULL;
    test_tx_count = 0;

    uint8_t data[32];
    t_zero(data, sizeof data);
    data[0] = 0x08u;
    t_copy(data + 4, cfg.addr, 6);
    t_copy(data + 10, peer, 6);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 2166000u);
    SWITCH_REQUIRE(test_slot_updates == 1u);
    SWITCH_REQUIRE(test_timer_cb != NULL && test_timer_due == test_now + 4096u);

    test_now = test_timer_due;
    switch_a3_timer_callback cb = test_timer_cb;
    test_timer_cb = NULL;
    cb(test_timer_ctx, test_timer_due, test_now, test_timer_sess, test_timer_epoch);
    SWITCH_REQUIRE(test_tx_count >= 1u && test_last_tx[30] == 3u);

    unsigned saw_ht = 0, saw_seq = 0;
    for (uint32_t pos = 40u; pos + 3u <= test_last_tx_len;) {
        const uint8_t type = test_last_tx[pos];
        const uint32_t len = test_last_tx[pos + 1u] | ((uint32_t)test_last_tx[pos + 2u] << 8);
        const uint8_t *v = test_last_tx + pos + 3u;
        SWITCH_REQUIRE(pos + 3u + len <= test_last_tx_len);
        if (type == 7u && len >= 5u) {
            saw_ht = 1u;
            SWITCH_REQUIRE(v[2] == 0xacu && v[3] == 0x11u);
        } else if (type == 18u && len >= 6u + 32u) {
            saw_seq = 1u;
            for (unsigned i = 0; i < 16u; ++i) {
                const uint8_t ch = v[6u + i * 2u];
                const uint8_t op = v[7u + i * 2u];
                SWITCH_REQUIRE(op != 0x80u);
                if (ch == 44u)
                    SWITCH_REQUIRE(op == 0x73u);
                else if (ch == 149u)
                    SWITCH_REQUIRE(op == 0x7cu);
                else if (ch == 6u)
                    SWITCH_REQUIRE(op == 0x51u);
            }
        }
        pos += 3u + len;
    }
    SWITCH_REQUIRE(saw_ht && saw_seq);

    /* Unicast data RX keeps the peer alive past the 10 s action-frame timeout, then expires 10 s after data stops. */
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 6000000u);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 10000000u);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 14000000u);
    test_now = 14500000u;
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0xd02cu, test_admit_until, 7u, 1u);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.peer_count == 1u);

    test_now = 14000000u + 15000001u;
    test_admit_until = test_now + 65536u;
    switch_a3_awdl_slot_enter(test_wlc, 0xd02cu, test_admit_until, 7u, 1u);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.peer_count == 0u);
    return 0;
}

static uint32_t test_discovery_preserves_en0_airtime(void)
{
    t_reset();
    test_home = 0xd02cu;
    test_now = 2000000u;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = i == 0u || i == 8u ? 6u : i == 2u ? 149u : i == 10u ? 44u : 0u;
        cfg.seq[i].opclass = i == 0u || i == 8u ? 0x51u : (i == 2u || i == 10u) ? 0x80u : 0u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    static const uint8_t peer_seq[16] = {44, 44, 149, 44, 44, 44, 6, 44, 6, 149, 44, 149, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_seq[i];
        frame[40u + 36u + 10u + i * 2u] = peer_seq[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, test_now, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(test_slot_updates == 0u);

    cfg.op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
    cfg.service_update_indicator = 9u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_slot_updates == 1u);
    SWITCH_REQUIRE(test_updated_slots[0] == 0xd02cu && test_updated_slots[2] == 0xd095u &&
                   test_updated_slots[8] == 0x1006u && test_updated_slots[10] == 0xd02cu);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        if (i != 0u && i != 2u && i != 8u && i != 10u)
            SWITCH_REQUIRE(test_updated_slots[i] == 0u);
    }

    test_now = 2000000u + 4000001u;
    switch_a3_awdl_slot_enter(test_wlc, 0x1006u, test_now + 65536u, 7u, 1u);
    SWITCH_REQUIRE(test_slot_updates == 2u && test_updated_slots[0] == 0x1006u);

    uint8_t data[32];
    t_zero(data, sizeof data);
    data[0] = 0x08u;
    t_copy(data + 4, cfg.addr, 6);
    t_copy(data + 10, peer, 6);
    test_now = 7000000u;
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, test_now);
    SWITCH_REQUIRE(test_slot_updates == 3u && test_updated_slots[4] == 0xd02cu && test_updated_slots[5] == 0xd02cu &&
                   test_updated_slots[12] == 0xd02cu && test_updated_slots[13] == 0xd02cu);

    test_now = 7100000u;
    cfg.service_update_indicator = 10u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_slot_updates == 3u && test_updated_slots[4] == 0xd02cu && test_updated_slots[13] == 0xd02cu);
    return 0;
}

static uint32_t test_awake_service_tlv_dedup_and_bloom(void)
{
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    t_zero(cfg.service_bloom, sizeof cfg.service_bloom);
    static const uint8_t airdrop_name[] = "\x08_airdrop\x04_tcp\x05local";
    const uint8_t hash = t_crc8_ccitt(airdrop_name, sizeof airdrop_name);
    cfg.service_bloom[hash >> 3] = (uint8_t)(1u << (hash & 7u));
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];

    uint32_t qlen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    frame[qlen] = 1u;
    frame[qlen + 1] = 7u;
    frame[qlen + 2] = 0u;
    frame[qlen + 7] = 0xc0u;
    frame[qlen + 8] = 0x01u;
    frame[qlen + 9] = 12u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, qlen + 10u, 2000000u, -50, 0x1006u) == 1);

    frame[qlen + 10] = 2u;
    frame[qlen + 11] = 4u;
    frame[qlen + 12] = 0u;
    frame[qlen + 13] = 0x99u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, qlen + 17u, 2050000u, -50, 0x1006u) == 0);

    frame[qlen + 8] = 0x07u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, qlen + 10u, 2100000u, -50, 0x1006u) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, qlen + 10u, 2200000u, -50, 0x1006u) == 1);

    uint32_t sflen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 3000000u, -50, 0x1006u) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 3500000u, -50, 0x1006u) == 1);

    sflen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 8u, 1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 3600000u, -50, 0x1006u) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 3700000u, -50, 0x1006u) == 1);

    frame[sflen - 4] = 0x22u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 3800000u, -50, 0x1006u) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 3900000u, -50, 0x1006u) == 1);

    cfg.op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
    cfg.service_update_indicator = 2u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 4000000u, -50, 0x1006u) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 4100000u, -50, 0x1006u) == 1);

    cfg.op = SWITCH_A3_AWDL_OP_CONFIGURE;
    cfg.service_update_indicator = 3u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 4200000u, -50, 0x1006u) == 0);

    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 4200000u + 3999999u, -50, 0x1006u) == 1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, sflen, 4200000u + 4000000u, -50, 0x1006u) == 0);
    return 0;
}

static uint32_t test_per_peer_rate_control(void)
{
    t_reset();
    SWITCH_REQUIRE(!switch_a3_awdl_active());
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_active());

    const uint16_t seq0 = switch_a3_awdl_tx_next_seq();
    SWITCH_REQUIRE(switch_a3_awdl_tx_next_seq() == (uint16_t)(seq0 + 1u));

    const uint8_t mcast[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
    const uint8_t peer1[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t peer2[6] = {0x02, 0x66, 0x77, 0x88, 0x99, 0xaa};
    uint8_t idx = 0xffu;
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(mcast, &idx) == 12u && idx == 0u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer1, &idx) == 0x01010006u && idx == 6u);

    uint8_t frame[320];
    const uint32_t f1 = build_peer_af(frame, 3u, peer1, 520u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, f1, 2000000u, -50, 0x1006u) == 1);
    const uint32_t f2 = build_peer_af(frame, 3u, peer2, 500u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, f2, 2001000u, -50, 0x1006u) == 1);

    for (unsigned step = 6u; step < 13u; ++step) {
        for (unsigned ack = 0; ack < 5u; ++ack) {
            switch_a3_awdl_tx_feedback(peer1, 1, (uint8_t)step);
            (void)switch_a3_awdl_tx_rate(peer1, &idx);
            SWITCH_REQUIRE(idx == step);
        }
        switch_a3_awdl_tx_feedback(peer1, 1, (uint8_t)step);
        (void)switch_a3_awdl_tx_rate(peer1, &idx);
        SWITCH_REQUIRE(idx == step + 1u);
    }
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer1, &idx) == 0x0181000fu && idx == 13u);
    for (unsigned ack = 0; ack < 12u; ++ack)
        switch_a3_awdl_tx_feedback(peer1, 1, 13u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer1, &idx) == 0x0181000fu && idx == 13u);

    for (unsigned miss = 0; miss < 8u; ++miss)
        switch_a3_awdl_tx_feedback(peer1, 0, 12u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer1, &idx) == 0x0181000fu && idx == 13u);

    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer2, &idx) == 0x01010006u && idx == 6u);
    for (unsigned miss = 0; miss < 3u; ++miss)
        switch_a3_awdl_tx_feedback(peer2, 0, 6u);
    switch_a3_awdl_tx_feedback(peer2, 1, 6u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer2, &idx) == 0x01010006u && idx == 6u);

    for (unsigned step = 6u; step > 0u; --step) {
        for (unsigned miss = 0; miss < 3u; ++miss) {
            switch_a3_awdl_tx_feedback(peer2, 0, (uint8_t)step);
            (void)switch_a3_awdl_tx_rate(peer2, &idx);
            SWITCH_REQUIRE(idx == step);
        }
        switch_a3_awdl_tx_feedback(peer2, 0, (uint8_t)step);
        (void)switch_a3_awdl_tx_rate(peer2, &idx);
        SWITCH_REQUIRE(idx == step - 1u);
    }
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer2, &idx) == 12u && idx == 0u);
    for (unsigned miss = 0; miss < 8u; ++miss)
        switch_a3_awdl_tx_feedback(peer2, 0, 0u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer2, &idx) == 12u && idx == 0u);
    SWITCH_REQUIRE(switch_a3_awdl_tx_rate(peer1, &idx) == 0x0181000fu && idx == 13u);
    return 0;
}

static uint32_t build_awdl_msdu(uint8_t *out, int rfc1042, uint16_t seq, uint16_t ethertype, const uint8_t *payload,
                                uint16_t plen)
{
    static const uint8_t kRfc[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
    static const uint8_t kLlc[8] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00};
    uint32_t at = 0u;
    if (rfc1042) {
        t_copy(out, kRfc, 6u);
        const uint16_t inner = (uint16_t)(16u + plen);
        out[6] = (uint8_t)(inner >> 8);
        out[7] = (uint8_t)inner;
        at = 8u;
    }
    t_copy(out + at, kLlc, 8u);
    out[at + 8] = 0x03u;
    out[at + 9] = 0x04u;
    out[at + 10] = (uint8_t)seq;
    out[at + 11] = (uint8_t)(seq >> 8);
    out[at + 12] = 0u;
    out[at + 13] = 0u;
    out[at + 14] = (uint8_t)(ethertype >> 8);
    out[at + 15] = (uint8_t)ethertype;
    t_copy(out + at + 16, payload, plen);
    return at + 16u + plen;
}

static uint32_t test_rx_data_decap_amsdu_and_dup_filter(void)
{
    static const uint8_t bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
    t_reset();
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint8_t af[320];
    const uint32_t flen = build_peer_af(af, 3u, peer, 520u, 32u, 4u, 7u, 0);
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, af, flen, 2000000u, -50, 0x1006u) == 1);

    struct switch_a3_awdl_msdu msdus[8];
    uint8_t f[256];
    static const uint8_t p1[5] = {'h', 'e', 'l', 'l', 'o'};
    static const uint8_t p2[3] = {0xde, 0xad, 0xbe};
    static const uint8_t p3[4] = {1, 2, 3, 4};

    t_zero(f, sizeof f);
    f[0] = 0x08u;
    t_copy(f + 4, cfg.addr, 6u);
    t_copy(f + 10, peer, 6u);
    t_copy(f + 16, bssid, 6u);
    uint32_t len = 24u + build_awdl_msdu(f + 24, 0, 0x1234u, 0x86ddu, p1, sizeof p1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2001000u, msdus, 8u) == 1u);
    SWITCH_REQUIRE(msdus[0].ethertype == 0x86ddu && msdus[0].len == 5u && msdus[0].payload[0] == 'h' &&
                   msdus[0].payload[4] == 'o' && msdus[0].dst[5] == 0xeeu && msdus[0].src[5] == 0x88u);

    f[1] = 0x08u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2001100u, msdus, 8u) == 0u);
    f[1] = 0x00u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2001200u, msdus, 8u) == 1u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0x1235u, 0x86ddu, p1, sizeof p1);
    f[1] = 0x08u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2001300u, msdus, 8u) == 1u);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2001400u, msdus, 8u) == 0u);

    t_zero(f, sizeof f);
    f[0] = 0x88u;
    f[1] = 0x80u;
    t_copy(f + 4, cfg.addr, 6u);
    t_copy(f + 10, peer, 6u);
    t_copy(f + 16, bssid, 6u);
    len = 30u + build_awdl_msdu(f + 30, 1, 0x1236u, 0x0800u, p2, sizeof p2) + 2u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2002000u, msdus, 8u) == 1u);
    SWITCH_REQUIRE(msdus[0].ethertype == 0x0800u && msdus[0].len == 3u && msdus[0].payload[0] == 0xdeu &&
                   msdus[0].payload[2] == 0xbeu);

    t_zero(f, sizeof f);
    f[0] = 0x88u;
    f[1] = 0x00u;
    t_copy(f + 4, cfg.addr, 6u);
    t_copy(f + 10, peer, 6u);
    t_copy(f + 16, bssid, 6u);
    f[24] = 0x80u;
    uint32_t at = 26u;
    const uint8_t sub_da[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
    t_copy(f + at, cfg.addr, 6u);
    t_copy(f + at + 6, peer, 6u);
    uint32_t l0 = build_awdl_msdu(f + at + 14, 0, 0x2001u, 0x86ddu, p1, sizeof p1);
    f[at + 12] = (uint8_t)(l0 >> 8);
    f[at + 13] = (uint8_t)l0;
    at += 14u + l0 + ((4u - ((14u + l0) & 3u)) & 3u);

    t_copy(f + at, sub_da, 6u);
    t_copy(f + at + 6, peer, 6u);
    uint32_t l1 = build_awdl_msdu(f + at + 14, 1, 0x2002u, 0x0806u, p2, sizeof p2);
    f[at + 12] = (uint8_t)(l1 >> 8);
    f[at + 13] = (uint8_t)l1;
    at += 14u + l1 + ((4u - ((14u + l1) & 3u)) & 3u);

    t_copy(f + at, cfg.addr, 6u);
    t_copy(f + at + 6, peer, 6u);
    uint32_t l2 = build_awdl_msdu(f + at + 14, 0, 0x2003u, 0x88b5u, p3, sizeof p3);
    f[at + 12] = (uint8_t)(l2 >> 8);
    f[at + 13] = (uint8_t)l2;
    at += 14u + l2;

    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, at, 2003000u, msdus, 8u) == 3u);
    SWITCH_REQUIRE(msdus[0].ethertype == 0x86ddu && msdus[0].len == 5u && msdus[0].payload[0] == 'h');
    SWITCH_REQUIRE(msdus[1].ethertype == 0x0806u && msdus[1].len == 3u && msdus[1].dst[0] == 0x33u &&
                   msdus[1].payload[1] == 0xadu);
    SWITCH_REQUIRE(msdus[2].ethertype == 0x88b5u && msdus[2].len == 4u && msdus[2].payload[3] == 4u);

    f[1] = 0x08u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, at, 2003100u, msdus, 8u) == 0u);

    /* Out-of-order A-MPDU retries and 16-bit sequence wrap-around are handled by the 32-entry sliding bitmap. */
    t_zero(f, sizeof f);
    f[0] = 0x08u;
    t_copy(f + 4, cfg.addr, 6u);
    t_copy(f + 10, peer, 6u);
    t_copy(f + 16, bssid, 6u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0x2010u, 0x86ddu, p1, sizeof p1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003110u, msdus, 8u) == 1u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0x2012u, 0x86ddu, p1, sizeof p1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003120u, msdus, 8u) == 1u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0x2011u, 0x86ddu, p1, sizeof p1);
    f[1] = 0x08u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003130u, msdus, 8u) == 1u);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003140u, msdus, 8u) == 0u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0x2010u, 0x86ddu, p1, sizeof p1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003150u, msdus, 8u) == 0u);
    f[1] = 0x00u;
    len = 24u + build_awdl_msdu(f + 24, 0, 0xffffu, 0x86ddu, p1, sizeof p1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003160u, msdus, 8u) == 1u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0x0001u, 0x86ddu, p1, sizeof p1);
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003170u, msdus, 8u) == 1u);
    len = 24u + build_awdl_msdu(f + 24, 0, 0xffffu, 0x86ddu, p1, sizeof p1);
    f[1] = 0x08u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, len, 2003180u, msdus, 8u) == 0u);

    f[0] = 0x48u;
    f[1] = 0x00u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, 24u, 2003200u, msdus, 8u) == 0u);
    f[0] = 0x08u;
    f[1] = 0x01u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, at, 2003200u, msdus, 8u) == 0u);
    f[1] = 0x00u;
    f[16] ^= 1u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_decap(test_wlc, f, at, 2003200u, msdus, 8u) == 0u);
    return 0;
}

static uint32_t test_dfs_home_parent_social_and_hysteresis(void)
{
    t_reset();
    test_home = 0xd040u;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = (i == 0u || i == 8u) ? 6u : i == 2u ? 149u : i == 10u ? 44u : 0u;
        cfg.seq[i].opclass = (i == 0u || i == 8u) ? 0x51u : i == 2u ? 0x7cu : i == 10u ? 0x73u : 0u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t flen = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    frame[40u + 6u] = 44u;
    static const uint8_t peer_dfs[16] = {6, 64, 44, 64, 64, 64, 64, 64, 6, 64, 44, 64, 64, 64, 64, 64};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_dfs[i];
        frame[40u + 36u + 10u + i * 2u] = peer_dfs[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, flen, 2000000u, -45, 0xd02cu) == 1);
    SWITCH_REQUIRE(test_slot_updates == 1u && test_updated_slots[2] == 0xd02cu && test_updated_slots[10] == 0xd02cu);

    uint8_t data[32];
    t_zero(data, sizeof data);
    data[0] = 0x08u;
    t_copy(data + 4, cfg.addr, 6);
    t_copy(data + 10, peer, 6);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 2001000u);
    SWITCH_REQUIRE(test_slot_updates == 2u && test_updated_slots[1] == 0xd040u && test_updated_slots[3] == 0xd040u &&
                   test_updated_slots[15] == 0xd040u);

    /* Flexible 5 GHz home (ch 36) away budget: up to 12 away slots, max 4 consecutive away (including wrap). */
    t_reset();
    test_home = 0xd024u;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = (i == 0u || i == 8u) ? 6u : i == 2u ? 149u : i == 10u ? 44u : 0u;
        cfg.seq[i].opclass = (i == 0u || i == 8u) ? 0x51u : i == 2u ? 0x7cu : i == 10u ? 0x73u : 0u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    const uint32_t f5 = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    static const uint8_t peer_all44[16] = {6, 44, 44, 44, 44, 44, 44, 44, 6, 44, 44, 44, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_all44[i];
        frame[40u + 36u + 10u + i * 2u] = peer_all44[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, f5, 2000000u, -45, 0xd02cu) == 1);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 2001000u);
    unsigned away = 0u, run = 0u, max_run = 0u;
    for (unsigned i = 0; i < 32u; ++i) {
        const uint16_t s = test_updated_slots[i & 15u];
        if (i < 16u && s && s != 0xd024u)
            ++away;
        if (s && s != 0xd024u) {
            if (++run > max_run)
                max_run = run;
        } else {
            run = 0u;
        }
    }
    SWITCH_REQUIRE(away == 12u && max_run <= 4u && test_updated_slots[1] == 0xd02cu &&
                   test_updated_slots[3] == 0xd02cu && test_updated_slots[6] == 0xd02cu &&
                   test_updated_slots[11] == 0xd02cu);

    /* Election hop hysteresis: keep healthy direct parent over a >=3-hop peer with same root or metric +<=16. */
    const uint8_t deep[6] = {0x02, 0x99, 0x88, 0x77, 0x66, 0x55};
    uint8_t df[320];
    const uint32_t dlen = build_peer_af(df, 3u, deep, 520u, 32u, 4u, 7u, 0);
    /* Offset of TLV 24 value in build_peer_af: header(40) + TLV4(36) + TLV18(41) + hdr(3) = 120. */
    const uint32_t v24 = 40u + 36u + 41u + 3u;
    t_copy(df + v24, peer, 6u);
    df[v24 + 12u] = 50u;
    df[v24 + 16u] = 3u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, df, dlen, 2002000u, -45, 0xd02cu) == 1);
    struct switch_a3_awdl_status st;
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.hops == 1u && st.parent[1] == 0x11u);
    const uint32_t dlen2 = build_peer_af(df, 3u, deep, 536u, 32u, 4u, 7u, 0);
    df[v24 + 16u] = 3u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, df, dlen2, 2003000u, -45, 0xd02cu) == 1);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.hops == 1u && st.parent[1] == 0x11u);
    const uint32_t dlen3 = build_peer_af(df, 3u, deep, 537u, 32u, 4u, 7u, 0);
    df[v24 + 16u] = 3u;
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, df, dlen3, 2004000u, -45, 0xd02cu) == 1);
    SWITCH_REQUIRE(switch_a3_awdl_get(&st, sizeof st) == 0 && st.hops == 4u && st.parent[1] == 0x99u);
    return 0;
}

static uint32_t test_dynamic_three_way_coex(void)
{
    t_reset();
    test_home = 0xd024u;
    struct switch_a3_awdl_cfg cfg;
    t_default_cfg(&cfg);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        cfg.seq[i].number = (i == 0u || i == 8u) ? 6u : i == 2u ? 149u : i == 10u ? 44u : 0u;
        cfg.seq[i].opclass = (i == 0u || i == 8u) ? 0x51u : i == 2u ? 0x7cu : i == 10u ? 0x73u : 0u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 0u && !switch_a3_awdl_is_data_active() &&
                   switch_a3_awdl_home_poll_us() == 0u);

    switch_a3_en0_activity = 0u;
    switch_a3_awdl_poll_load(test_wlc, 1000000u);
    switch_a3_en0_activity = 20u;
    switch_a3_awdl_poll_load(test_wlc, 2000000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 0u && switch_a3_awdl_home_poll_us() == 0u);

    switch_a3_en0_activity = 44u;
    switch_a3_awdl_poll_load(test_wlc, 2010000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 48000u && switch_a3_awdl_home_poll_us() == 131072u);
    unsigned active_idle = 0u;
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i)
        if (test_updated_slots[i])
            ++active_idle;
    SWITCH_REQUIRE(active_idle == 2u && test_updated_slots[0] == 0x1006u && test_updated_slots[10] == 0xd02cu);

    switch_a3_en0_activity = 46u;
    switch_a3_awdl_poll_load(test_wlc, 2200000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 48000u);
    switch_a3_en0_activity = 48u;
    switch_a3_awdl_poll_load(test_wlc, 2350000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 0u && switch_a3_awdl_home_poll_us() == 0u);
    active_idle = 0u;
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i)
        if (test_updated_slots[i])
            ++active_idle;
    SWITCH_REQUIRE(active_idle == 4u);

    switch_a3_en0_activity = 96u;
    switch_a3_awdl_poll_load(test_wlc, 4020000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 48000u);

    /* Discovery (OP_UPDATE_TLVS / multicast mDNS) lifts en0_busy throttling even without a diverging peer. */
    test_now = 4030000u;
    cfg.op = SWITCH_A3_AWDL_OP_UPDATE_TLVS;
    cfg.service_update_indicator = 3u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&cfg, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 0u && test_updated_slots[0] == 0x1006u &&
                   test_updated_slots[2] == 0xd095u && test_updated_slots[8] == 0x1006u &&
                   test_updated_slots[10] == 0xd02cu);
    switch_a3_en0_activity = 1300u;
    switch_a3_awdl_poll_load(test_wlc, 8040000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 48000u && test_updated_slots[0] == 0x1006u &&
                   test_updated_slots[2] == 0u && test_updated_slots[10] == 0xd02cu);

    switch_a3_awdl_note_discovery(test_wlc, 8050000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 0u && test_updated_slots[2] == 0xd095u &&
                   test_updated_slots[8] == 0x1006u);
    switch_a3_en0_activity = 2500u;
    switch_a3_awdl_poll_load(test_wlc, 12060000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 48000u);

    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t frame[320];
    const uint32_t f5 = build_peer_af(frame, 3u, peer, 520u, 32u, 4u, 7u, 0);
    static const uint8_t peer_all44[16] = {6, 44, 44, 44, 44, 44, 44, 44, 6, 44, 44, 44, 44, 44, 44, 44};
    for (unsigned i = 0; i < 16u; ++i) {
        frame[40u + 36u + 9u + i * 2u] = peer_all44[i];
        frame[40u + 36u + 10u + i * 2u] = peer_all44[i] == 6u ? 0x51u : 0x80u;
    }
    SWITCH_REQUIRE(switch_a3_awdl_rx_action(test_wlc, frame, f5, 12070000u, -45, 0xd02cu) == 1);
    uint8_t data[32];
    t_zero(data, sizeof data);
    data[0] = 0x08u;
    t_copy(data + 4, cfg.addr, 6);
    t_copy(data + 10, peer, 6);
    switch_a3_awdl_rx_data(test_wlc, data, sizeof data, 12080000u);
    SWITCH_REQUIRE(switch_a3_awdl_is_data_active() && switch_a3_awdl_excursion_cap_us() == 0u);
    unsigned away = 0u, run = 0u, max_run = 0u;
    for (unsigned i = 0; i < 32u; ++i) {
        const uint16_t s = test_updated_slots[i & 15u];
        if (i < 16u && s && s != 0xd024u)
            ++away;
        if (s && s != 0xd024u) {
            if (++run > max_run)
                max_run = run;
        } else {
            run = 0u;
        }
    }
    SWITCH_REQUIRE(away == 8u && max_run <= 2u);

    switch_a3_awdl_poll_load(test_wlc, 12500000u);
    away = 0u;
    for (unsigned i = 0; i < 16u; ++i)
        if (test_updated_slots[i] && test_updated_slots[i] != 0xd024u)
            ++away;
    SWITCH_REQUIRE(away == 12u);

    /* BT active drops only the duplicate ch 6 slot (slot 8) in idle and keeps ch 6 + 5 GHz in en0_busy. */
    test_now = 15000000u;
    switch_a3_awdl_poll_load(test_wlc, test_now);
    SWITCH_REQUIRE(!switch_a3_awdl_is_data_active() && switch_a3_awdl_excursion_cap_us() == 0u);
    struct switch_a3_awdl_cfg coex;
    t_default_cfg(&coex);
    coex.op = SWITCH_A3_AWDL_OP_SET_COEX;
    coex.flags = SWITCH_A3_AWDL_CFG_BT_ACTIVE;
    SWITCH_REQUIRE(switch_a3_awdl_set(&coex, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_updated_slots[0] == 0x1006u && test_updated_slots[2] == 0xd095u &&
                   test_updated_slots[8] == 0u && test_updated_slots[10] == 0xd02cu);
    SWITCH_REQUIRE((switch_a3_awdl_fm_social_map() & SWITCH_A3_SOCIAL_6) != 0u);

    switch_a3_en0_activity = 2600u;
    switch_a3_awdl_poll_load(test_wlc, 15020000u);
    SWITCH_REQUIRE(switch_a3_awdl_excursion_cap_us() == 48000u && test_updated_slots[0] == 0x1006u &&
                   test_updated_slots[2] == 0u && test_updated_slots[8] == 0u && test_updated_slots[10] == 0xd02cu);
    SWITCH_REQUIRE((switch_a3_awdl_fm_social_map() & SWITCH_A3_SOCIAL_6) != 0u);

    /* When home is ch 6, keeping both ch 6 slots costs zero excursions even during en0_busy + BT active. */
    test_home = 0x1006u;
    coex.flags = 0u;
    SWITCH_REQUIRE(switch_a3_awdl_set(&coex, offsetof(struct switch_a3_awdl_cfg, service_tlvs)) == 0);
    SWITCH_REQUIRE(test_updated_slots[0] == 0x1006u && test_updated_slots[2] == 0u &&
                   test_updated_slots[8] == 0x1006u && test_updated_slots[10] == 0xd02cu);
    return 0;
}

static uint32_t test_discovery_and_fullmac_data(void)
{
    uint32_t err = test_discovery_preserves_en0_airtime();
    if (!err)
        err = test_awake_service_tlv_dedup_and_bloom();
    if (!err)
        err = test_per_peer_rate_control();
    if (!err)
        err = test_rx_data_decap_amsdu_and_dup_filter();
    if (!err)
        err = test_dfs_home_parent_social_and_hysteresis();
    if (!err)
        err = test_dynamic_three_way_coex();
    return err;
}

void switch_control_test_run(void)
{
    switch_control_test_results[0] = test_configure_and_status();
    switch_control_test_results[1] = test_psf_and_mif_tx();
    switch_control_test_results[2] = test_election_and_resync();
    switch_control_test_results[3] = test_keepalive_suppression();
    switch_control_test_results[4] = test_sui_change_forwards();
    switch_control_test_results[5] = test_update_tlvs_preserves_peers();
    switch_control_test_results[6] = test_awdl_wow_wake();
    switch_control_test_results[7] = test_stop_and_down();
    switch_control_test_results[8] = test_coalesced_window_steps_psf_and_mif();
    switch_control_test_results[9] = test_scheduler_anchor_alignment();
    switch_control_test_results[10] = test_no_placeholder_arpa_tlv();
    switch_control_test_results[11] = test_large_service_tlvs();
    switch_control_test_results[12] = test_oom_retry_preserves_psf_and_urgent_mif();
    switch_control_test_results[13] = test_slot_exit_cancels_timer();
    switch_control_test_results[14] = test_on_chip_active_schedule_expansion();
    switch_control_test_results[15] = test_on_chip_peer_tx_admit();
    switch_control_test_results[16] = test_non_social_away_slot_skips_mif();
    switch_control_test_results[17] = test_2g_home_active_schedule_caps_consecutive_away();
    switch_control_test_results[18] = test_sleep_suppresses_events_and_flushes_on_wake();
    switch_control_test_results[19] = test_pause_preserves_peers_until_expiry();
    switch_control_test_results[20] = test_20mhz_caps_v2_election_and_data_keepalive();
    switch_control_test_results[21] = test_discovery_and_fullmac_data();
    switch_control_test_done = 0x53574133u;
}
