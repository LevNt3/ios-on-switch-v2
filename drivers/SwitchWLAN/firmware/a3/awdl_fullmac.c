/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "awdl_fullmac_internal.h"
#include "channel.h"
#include "clock.h"
#include "rx.h"
#include "scheduler.h"
#include "tx.h"

extern void *switch_a3_malloc_zero(uint32_t length);

struct awdl_fm_state *awdl_fm;

const uint8_t awdl_fm_bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

static __attribute__((noinline)) struct awdl_fm_peer *fm_peer_find(const uint8_t addr[6])
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !addr)
        return NULL;
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i)
        if (fm->peers[i].used && !switch_a3_memcmp(fm->peers[i].addr, addr, 6))
            return &fm->peers[i];
    return NULL;
}

int switch_a3_awdl_active(void)
{
    return awdl_fm && awdl_fm->active;
}

uint16_t switch_a3_awdl_tx_next_seq(void)
{
    static uint16_t fallback_seq;
    return awdl_fm ? ++awdl_fm->data_seq : ++fallback_seq;
}

uint32_t switch_a3_awdl_tx_rate(const uint8_t dst[6], uint8_t *rate_index_out)
{
    if (!dst || (dst[0] & 1u)) {
        if (rate_index_out)
            *rate_index_out = 0u;
        return 12u;
    }
    const struct awdl_fm_peer *p = fm_peer_find(dst);
    const uint8_t idx = (p && p->rate_index <= AWDL_DATA_RATE_MAX) ? p->rate_index : AWDL_DATA_RATE_INITIAL;
    if (rate_index_out)
        *rate_index_out = idx;
    if (idx < 3u)
        return 12u << idx;
    if (idx == 13u)
        return 0x0181000fu;
    return 0x01010000u | (idx <= 7u ? idx : idx + 3u);
}

void switch_a3_awdl_tx_feedback(const uint8_t dst[6], int acked, uint8_t used_rate_index)
{
    if (!dst || (dst[0] & 1u))
        return;
    struct awdl_fm_peer *p = fm_peer_find(dst);
    if (!p || p->rate_index != used_rate_index)
        return;
    if (acked) {
        p->miss_streak = 0u;
        if (p->rate_index < AWDL_DATA_RATE_MAX && ++p->ack_streak >= AWDL_DATA_RATE_UP) {
            ++p->rate_index;
            p->ack_streak = 0u;
        }
    } else {
        p->ack_streak = 0u;
        if (p->rate_index > 0u && ++p->miss_streak >= AWDL_DATA_RATE_DOWN) {
            --p->rate_index;
            p->miss_streak = 0u;
        }
    }
}

__attribute__((weak)) void switch_a3_wowl_wake(void *wlc, uint8_t gpio, uint8_t pol)
{
    (void)wlc;
    (void)gpio;
    (void)pol;
}

#define fm_zero       switch_a3_memzero
#define fm_copy       switch_a3_memcpy
#define fm_cmp6(a, b) switch_a3_memcmp((a), (b), 6)

_Static_assert(offsetof(struct awdl_fm_peer, parent) == offsetof(struct awdl_fm_peer, root) + 6 &&
                   offsetof(struct awdl_fm_parsed, parent) == offsetof(struct awdl_fm_parsed, root) + 6 &&
                   offsetof(struct awdl_fm_state, parent) == offsetof(struct awdl_fm_state, root) + 6 &&
                   offsetof(struct switch_a3_awdl_status, parent) == offsetof(struct switch_a3_awdl_status, root) + 6 &&
                   offsetof(struct switch_a3_awdl_event, parent) == offsetof(struct switch_a3_awdl_event, root) + 6,
               "AWDL root/parent contiguous");
_Static_assert(offsetof(struct awdl_fm_state, wake_events) == offsetof(struct awdl_fm_state, root_metric) + 36 &&
                   offsetof(struct switch_a3_awdl_status, wake_events) ==
                       offsetof(struct switch_a3_awdl_status, root_metric) + 36 &&
                   offsetof(struct awdl_fm_state, hops) == offsetof(struct awdl_fm_state, root_metric) + 8 &&
                   offsetof(struct switch_a3_awdl_event, hops) ==
                       offsetof(struct switch_a3_awdl_event, root_metric) + 8,
               "AWDL metrics contiguous");

uint8_t switch_a3_awdl_fm_chan_primary(struct switch_a3_awdl_chan c)
{
    if (c.opclass != 0x80u && c.opclass != 0x81u)
        return c.number;
    if (c.number == 42u)
        return 44u;
    if (c.number == 155u)
        return 149u;
    if (c.number == 58u || c.number == 106u || c.number == 122u || c.number == 138u || c.number == 171u)
        return (uint8_t)(c.number - 6u);
    return c.number;
}

#define fm_chan_primary switch_a3_awdl_fm_chan_primary

static __attribute__((noinline)) uint16_t fm_chan_bit(uint8_t ch)
{
    if (ch == 6u)
        return SWITCH_A3_SOCIAL_6;
    if (ch == 44u)
        return SWITCH_A3_SOCIAL_44;
    if (ch == 149u)
        return SWITCH_A3_SOCIAL_149;
    return 0u;
}

static int fm_is_social_slot(unsigned slot)
{
    return (0x0505u >> slot) & 1u;
}

static uint8_t fm_chan_opclass(uint8_t ch)
{
    if (ch <= 14u)
        return 0x51u;
    if (ch <= 48u)
        return 0x73u;
    if (ch <= 64u)
        return 0x76u;
    if (ch <= 144u)
        return 0x79u;
    return 0x7cu;
}

static uint8_t fm_home_channel(void *wlc)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!wlc || (fm->flags & SWITCH_A3_AWDL_CFG_UNASSOC))
        return 0u;
    const uint16_t home = switch_a3_channel_home(wlc);
    if (!home)
        return 0u;
    const uint16_t ctrl = switch_a3_channel_control(home);
    return ctrl && ctrl != UINT16_MAX ? (uint8_t)(ctrl & 0xffu) : 0u;
}

static int fm_chan_allowed(uint8_t ch, uint16_t legal, uint8_t home_ch)
{
    return ch && ((fm_chan_bit(ch) & legal) || (home_ch && ch == home_ch));
}

static int fm_away_run_ok(const struct switch_a3_awdl_chan seq[SWITCH_A3_AWDL_SLOTS], uint8_t home_ch, unsigned idx,
                          unsigned max_run)
{
    unsigned run = 1u;
    for (unsigned d = 1u; d < SWITCH_A3_AWDL_SLOTS; ++d) {
        const uint8_t c = fm_chan_primary(seq[(idx + 16u - d) & 15u]);
        if (!c || c == home_ch)
            break;
        ++run;
    }
    for (unsigned d = 1u; d < SWITCH_A3_AWDL_SLOTS; ++d) {
        const uint8_t c = fm_chan_primary(seq[(idx + d) & 15u]);
        if (!c || c == home_ch)
            break;
        ++run;
    }
    return run <= max_run;
}

static uint16_t fm_chan_to_chanspec(uint8_t ch)
{
    if (!ch)
        return 0u;
    return ch <= 14u ? (uint16_t)(0x1000u | ch) : (uint16_t)(0xd000u | ch);
}

__attribute__((noinline)) static int fm_peer_has_active_slots(void *wlc, const struct awdl_fm_peer *p, int mode)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!p || !p->used || !p->has_seq || !p->seq_count || mode <= 0)
        return 0;
    const uint16_t legal = wlc ? switch_a3_channel_socials(wlc) : 0u;
    const uint8_t home_ch = fm_home_channel(wlc);
    if (!legal && !home_ch)
        return 0;
    const int social_only = mode == 1 && !(fm->flags & SWITCH_A3_AWDL_CFG_UNASSOC);
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        if (social_only && !fm_is_social_slot(i))
            continue;
        const uint8_t ch = p->seq[i % p->seq_count];
        if (fm_chan_allowed(ch, legal, home_ch) && ch != fm_chan_primary(fm->idle_seq[i]))
            return 1;
    }
    return 0;
}

static __attribute__((noinline)) int fm_peer_expired(const struct awdl_fm_peer *p, uint64_t now)
{
    return now >= p->last_seen && now - p->last_seen > AWDL_PEER_TIMEOUT_US;
}

__attribute__((noinline)) static const struct awdl_fm_peer *fm_find_active_peer(void *wlc, uint64_t now, int mode)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    const struct awdl_fm_peer *fallback = NULL;
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        const struct awdl_fm_peer *p = &fm->peers[i];
        if (!p->used || fm_peer_expired(p, now) || !fm_peer_has_active_slots(wlc, p, mode))
            continue;
        if (fm->active_peer_valid && !fm_cmp6(p->addr, fm->active_peer))
            return p;
        if (!fallback)
            fallback = p;
    }
    return fallback;
}

static void fm_kick_active(int urgent_only);

/* Atomically commit schedule changes to both the scheduler and awdl_fm->seq so they never diverge. */
static int fm_apply_schedule(void *wlc, int mode, const struct awdl_fm_peer *peer, int kick)
{
    struct awdl_fm_state *const fm = awdl_fm;
    struct switch_a3_awdl_chan next[SWITCH_A3_AWDL_SLOTS];
    uint16_t cs[SWITCH_A3_AWDL_SLOTS];
    const uint16_t legal = wlc ? switch_a3_channel_socials(wlc) : 0u;
    const uint8_t home_ch = fm_home_channel(wlc);
    const int unassoc = (fm->flags & SWITCH_A3_AWDL_CFG_UNASSOC) != 0;
    const int bt_active = (fm->flags & SWITCH_A3_AWDL_CFG_BT_ACTIVE) != 0;
    if (fm->wake_armed) {
        mode = 0;
        kick = 0;
    }
    uint8_t parent_5g = 0u;
    if (fm->role == 2u) {
        const struct awdl_fm_peer *par = fm_peer_find(fm->parent);
        if (par && (par->master_channel == 44u || par->master_channel == 149u) &&
            (fm_chan_bit(par->master_channel) & legal))
            parent_5g = par->master_channel;
    }
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        struct switch_a3_awdl_chan c = fm->idle_seq[i];
        const uint8_t idle_ch = fm_chan_primary(c);
        if (parent_5g && (i == 2u || i == 10u) && (idle_ch == 44u || idle_ch == 149u)) {
            c.number = parent_5g;
            c.opclass = fm_chan_opclass(parent_5g);
        }
        next[i] = c;
    }
    if (fm->wake_armed) {
        const unsigned keep = fm_chan_primary(next[10]) > 14u ? 10u : (fm_chan_primary(next[2]) > 14u ? 2u : 0u);
        const struct switch_a3_awdl_chan chosen = next[keep];
        fm_zero(next, sizeof next);
        next[keep] = chosen;
    } else if (mode == 0 && !unassoc) {
        if (fm->en0_busy) {
            const unsigned keep_5g = fm_chan_primary(next[10]) > 14u ? 10u : (fm_chan_primary(next[2]) > 14u ? 2u : 8u);
            const uint8_t ch0 = fm_chan_primary(next[0]);
            const uint8_t ch8 = fm_chan_primary(next[8]);
            const unsigned keep_2g = ch0 && ch0 <= 14u ? 0u
                                     : ch8 && ch8 <= 14u
                                         ? 8u
                                         : (keep_5g == 10u && fm_chan_primary(next[2]) > 14u ? 2u : keep_5g);
            for (unsigned i = 0u; i < SWITCH_A3_AWDL_SLOTS; ++i) {
                const uint8_t ch = fm_chan_primary(next[i]);
                if (i == keep_5g || i == keep_2g || (home_ch && ch == home_ch))
                    continue;
                next[i].number = 0u;
                next[i].opclass = 0u;
            }
        } else if (bt_active && (fm_chan_primary(next[2]) > 14u || fm_chan_primary(next[10]) > 14u)) {
            int kept_2g = 0;
            for (unsigned i = 0u; i < SWITCH_A3_AWDL_SLOTS; ++i) {
                const uint8_t ch = fm_chan_primary(next[i]);
                if (!ch || ch > 14u || (home_ch && ch == home_ch))
                    continue;
                if (!kept_2g) {
                    kept_2g = 1;
                    continue;
                }
                next[i].number = 0u;
                next[i].opclass = 0u;
            }
        }
    }
    if (mode > 0 && peer && peer->has_seq && peer->seq_count && (legal || home_ch)) {
        for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
            const uint8_t ch = peer->seq[i % peer->seq_count];
            if (!fm_chan_allowed(ch, legal, home_ch))
                continue;
            if (unassoc || fm_is_social_slot(i) || (mode == 2 && home_ch && ch == home_ch)) {
                next[i].number = ch;
                next[i].opclass = fm_chan_opclass(ch);
            }
        }
        if (mode == 2 && !unassoc) {
            unsigned away = 0u;
            for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
                const uint8_t cur = fm_chan_primary(next[i]);
                if (cur && cur != home_ch)
                    ++away;
            }
            const int is_2g = home_ch >= 1u && home_ch <= 14u;
            const int split_even = fm->en0_busy != 0 || is_2g;
            const unsigned max_away = split_even ? 8u : 12u;
            const unsigned max_run = split_even ? 2u : 4u;
            for (unsigned band = 0u; band < (bt_active ? 1u : 2u); ++band) {
                for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
                    if (fm_is_social_slot(i))
                        continue;
                    const uint8_t ch = peer->seq[i % peer->seq_count];
                    if (!fm_chan_allowed(ch, legal, home_ch) || ch == home_ch)
                        continue;
                    if ((band == 0u) != (ch > 14u))
                        continue;
                    const uint8_t cur = fm_chan_primary(next[i]);
                    if (cur == ch)
                        continue;
                    const int was_away = cur && cur != home_ch;
                    if (!was_away && (away >= max_away || !fm_away_run_ok(next, home_ch, i, max_run)))
                        continue;
                    next[i].number = ch;
                    next[i].opclass = fm_chan_opclass(ch);
                    if (!was_away)
                        ++away;
                }
            }
        }
    }
    const int changed = switch_a3_memcmp(fm->seq, next, sizeof fm->seq) != 0;
    if (changed) {
        for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i)
            cs[i] = fm_chan_to_chanspec(fm_chan_primary(next[i]));
        if (switch_a3_scheduler_update_slots(wlc, cs) != 0)
            return 0;
        fm_copy(fm->seq, next, sizeof fm->seq);
    }
    fm->data_active = (uint8_t)mode;
    if (!mode) {
        fm->data_active_until = 0;
        fm->active_peer_valid = 0;
    }
    if (changed && !fm->wake_armed) {
        fm->mif_urgent = 1;
        if (kick)
            fm_kick_active(1);
    }
    return 1;
}

uint16_t switch_a3_awdl_fm_aw_seq(uint64_t now)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return 0u;
    if (now >= fm->base_tsf)
        return (uint16_t)(fm->base_seq + (uint16_t)((now - fm->base_tsf) >> 14));
    const uint64_t back = fm->base_tsf - now;
    return (uint16_t)(fm->base_seq - (uint16_t)((back + AWDL_AW_US - 1u) >> 14));
}

static uint64_t fm_aw_start(uint16_t seq, uint64_t now)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    const uint64_t current = now - ((now - fm->base_tsf) & (AWDL_AW_US - 1u));
    const int16_t delta = (int16_t)(uint16_t)(seq - switch_a3_awdl_fm_aw_seq(now));
    return current + (uint64_t)((int64_t)delta * (int64_t)AWDL_AW_US);
}

uint64_t switch_a3_awdl_fm_eaw_start(uint64_t now)
{
    if (!awdl_fm)
        return 0u;
    const uint16_t aw = switch_a3_awdl_fm_aw_seq(now);
    return fm_aw_start((uint16_t)(aw & ~(AWDL_EAW_AWS - 1u)), now);
}

unsigned switch_a3_awdl_fm_slot_of(uint16_t aw)
{
    return ((unsigned)aw >> 2) & 15u;
}

uint8_t switch_a3_awdl_fm_master_channel(void)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return 6u;
    if (fm->role == 2u) {
        const struct awdl_fm_peer *p = fm_peer_find(fm->parent);
        if (p && p->master_channel)
            return p->master_channel;
    }
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i) {
        const uint8_t ch = fm_chan_primary(fm->seq[i]);
        if (ch == 44u || ch == 149u)
            return ch;
    }
    return 6u;
}

uint16_t switch_a3_awdl_fm_social_map(void)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return 0u;
    uint16_t map = 0;
    for (unsigned i = 0; i < SWITCH_A3_AWDL_SLOTS; ++i)
        map |= fm_chan_bit(fm_chan_primary(fm->seq[i]));
    return map;
}

#define fm_aw_seq    switch_a3_awdl_fm_aw_seq
#define fm_eaw_start switch_a3_awdl_fm_eaw_start
#define fm_slot_of   switch_a3_awdl_fm_slot_of

static void fm_tick_counter(uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm->last_counter_tick || now < fm->last_counter_tick ||
        now - fm->last_counter_tick > 64ull * AWDL_ROOT_COUNTER_US) {
        fm->last_counter_tick = now;
        return;
    }
    while (now - fm->last_counter_tick >= AWDL_ROOT_COUNTER_US) {
        fm->last_counter_tick += AWDL_ROOT_COUNTER_US;
        if (fm->role == 1u)
            ++fm->self_counter;
    }
}

struct fm_cand {
    const uint8_t *root, *via;
    uint32_t metric, counter, dist;
};

static int fm_better(const struct fm_cand *a, const struct fm_cand *b)
{
    const int cmp = fm_cmp6(a->root, b->root);
    if (cmp != 0)
        return a->metric != b->metric ? a->metric > b->metric : cmp > 0;
    if (a->metric > b->metric)
        return 1;
    if (a->counter != b->counter)
        return a->counter > b->counter && a->counter - b->counter > 2u;
    return a->dist < b->dist;
}

static int fm_electable(const struct awdl_fm_peer *p, uint64_t now)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!p || !p->used || !p->has_v2 || fm_peer_expired(p, now))
        return 0;
    return fm_cmp6(p->root, fm->addr) != 0 && fm_cmp6(p->parent, fm->addr) != 0 && p->hops + 1u <= AWDL_MAX_HOPS;
}

__attribute__((noinline)) static void fm_event_init(struct switch_a3_awdl_event *ev, uint8_t type)
{
    fm_zero(ev, sizeof *ev);
    ev->magic = SWITCH_A3_AWDL_EVENT_MAGIC;
    ev->version = SWITCH_A3_AWDL_EVENT_VERSION;
    ev->size = (uint16_t)sizeof *ev;
    ev->type = type;
}

__attribute__((noinline)) static void fm_emit_event(void *wlc, const struct switch_a3_awdl_event *ev)
{
    if (wlc)
        switch_a3_rx_event(wlc, ev, (uint32_t)sizeof *ev);
}

static void fm_emit_peer(void *wlc, uint8_t type, struct awdl_fm_peer *p)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (fm->wake_armed) {
        p->pending_event = type;
        return;
    }
    p->pending_event = 0u;
    struct switch_a3_awdl_event ev;
    fm_event_init(&ev, type);
    ev.awdl_version = p->awdl_version;
    ev.device_class = p->device_class;
    ev.rssi = p->rssi;
    fm_copy(ev.addr, p->addr, 6);
    fm_copy(ev.hostname, p->hostname, sizeof ev.hostname);
    fm_emit_event(wlc, &ev);
}

static void fm_emit_role(void *wlc)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (fm->wake_armed) {
        fm->role_dirty = 1u;
        return;
    }
    fm->role_dirty = 0u;
    struct switch_a3_awdl_event ev;
    fm_event_init(&ev, SWITCH_A3_AWDL_EVT_ROLE_CHANGED);
    ev.role = fm->role;
    fm_copy((uint8_t *)&ev + offsetof(struct switch_a3_awdl_event, root),
            (const uint8_t *)fm + offsetof(struct awdl_fm_state, root), 12);
    fm_copy((uint8_t *)&ev + offsetof(struct switch_a3_awdl_event, root_metric),
            (const uint8_t *)fm + offsetof(struct awdl_fm_state, root_metric), 12);
    fm_emit_event(wlc, &ev);
}

static void fm_peer_reset_tsf(struct awdl_fm_peer *p)
{
    p->has_v2 = p->has_seq = p->seq_count = 0u;
    p->has_svc_cache = p->rx_seq_valid = 0u;
    p->rx_seq_bitmap = 0u;
    p->last_seen = 0u;
    p->next_aw_tsf = 0u;
}

static void fm_expire_peers(void *wlc, uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        struct awdl_fm_peer *p = &fm->peers[i];
        if (!p->used)
            continue;
        if (!p->last_seen) {
            if (p->reachable)
                p->last_seen = now;
            continue;
        }
        if (fm_peer_expired(p, now)) {
            if (p->reachable) {
                p->reachable = 0u;
                if (fm->wake_armed) {
                    if (p->pending_event == SWITCH_A3_AWDL_EVT_PEER_UP) {
                        fm_zero(p, sizeof *p);
                    } else {
                        fm_peer_reset_tsf(p);
                        p->pending_event = SWITCH_A3_AWDL_EVT_PEER_DOWN;
                    }
                } else {
                    fm_emit_peer(wlc, SWITCH_A3_AWDL_EVT_PEER_DOWN, p);
                    fm_zero(p, sizeof *p);
                }
            } else if (!p->pending_event) {
                fm_zero(p, sizeof *p);
            }
        }
    }
}

static __attribute__((noinline)) void fm_fill_cand(struct fm_cand *c, const struct awdl_fm_peer *p)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (p) {
        c->root = p->root;
        c->via = p->addr;
        c->metric = p->root_metric;
        c->counter = p->root_counter;
        c->dist = p->hops;
    } else {
        c->root = c->via = fm->addr;
        c->metric = fm->self_metric;
        c->counter = fm->self_counter;
        c->dist = 0;
    }
}

static int fm_run_election(void *wlc, uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    struct fm_cand me, best, k;
    fm_fill_cand(&me, NULL);
    const struct awdl_fm_peer *cur = NULL;
    if (fm->role == 2u) {
        cur = fm_peer_find(fm->parent);
        if (!fm_electable(cur, now))
            cur = NULL;
    }
    const struct awdl_fm_peer *parent = cur && cur->rssi >= AWDL_RSSI_MIN ? cur : NULL;
    fm_fill_cand(&best, parent);
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        const struct awdl_fm_peer *p = &fm->peers[i];
        if (p == cur || p->rssi < AWDL_RSSI_MIN || !fm_electable(p, now))
            continue;
        fm_fill_cand(&k, p);
        if (parent && parent->hops <= 1u && p->hops >= 2u &&
            (!fm_cmp6(k.root, best.root) || k.metric <= best.metric + 16u))
            continue;
        if (!parent || (fm_better(&k, &best) && !fm_better(&best, &k))) {
            best = k;
            parent = p;
        }
    }
    if (parent && !fm_better(&best, &me)) {
        parent = NULL;
        best = me;
    } else if (!parent && cur) {
        parent = cur;
        fm_fill_cand(&best, cur);
    }
    const uint8_t new_role = parent ? 2u : 1u;
    const int changed = fm->role != new_role || fm_cmp6(fm->root, best.root) != 0 || fm_cmp6(fm->parent, best.via) != 0;
    fm->role = new_role;
    fm_copy(fm->root, best.root, 6);
    fm_copy(fm->parent, best.via, 6);
    fm->root_counter = best.counter;
    fm->root_metric = best.metric;
    fm->hops = parent ? best.dist + 1u : 0u;
    if (changed)
        fm_emit_role(wlc);
    return changed;
}

__attribute__((noinline)) static int fm_send_af(void *wlc, uint8_t subtype, uint64_t now, uint64_t expiry)
{
    struct awdl_fm_state *const fm = awdl_fm;
    const uint16_t need = switch_a3_awdl_fm_build_af(subtype, now, NULL, AWDL_MAX_AF_BYTES);
    if (!need)
        return 0;
    struct switch_a3_tx_packet *pkt = switch_a3_tx_internal_alloc(wlc, need);
    if (!pkt)
        return 0;
    const uint16_t len = switch_a3_awdl_fm_build_af(subtype, now, pkt->data, need);
    if (!len) {
        switch_a3_tx_internal_free(wlc, pkt);
        return 0;
    }
    if (!switch_a3_tx_internal_submit(wlc, pkt, len, 12u, now, expiry))
        return 0;
    if (subtype == 0u)
        ++fm->psf_tx;
    else
        ++fm->mif_tx;
    return 1;
}

static void fm_mif_due(void *context, uint64_t requested, uint64_t actual, uint32_t session, uint32_t epoch);
static int fm_sample_en0_load(void *wlc, uint64_t now);

static void fm_sync_anchor(uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    const uint64_t anchor = switch_a3_scheduler_anchor();
    if (anchor && anchor != fm->sched_anchor) {
        fm->sched_anchor = anchor;
        if (fm->role != 2u || !fm->synced) {
            fm->base_tsf = anchor;
            fm->base_seq = (uint16_t)(fm->base_seq & ~63u);
        }
        if (!fm->last_counter_tick)
            fm->last_counter_tick = now;
        if (!fm->next_psf)
            fm->next_psf = now;
    } else if (!fm->base_tsf) {
        fm->base_tsf = now & ~(uint64_t)(AWDL_AW_US - 1u);
        fm->base_seq = 0;
        fm->last_counter_tick = now;
        fm->next_psf = now;
    }
}

static void fm_step_window(void *wlc, uint16_t ctrl, uint64_t now, uint64_t until, uint32_t session, uint32_t epoch,
                           int on_slot_enter)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (until <= now || until - now <= 2048u)
        return;
    const uint64_t limit = until - 2048u;
    fm_sync_anchor(now);
    fm_tick_counter(now);
    (void)fm_sample_en0_load(wlc, now);
    fm_expire_peers(wlc, now);
    const int role_changed = fm_run_election(wlc, now);
    if (fm->data_active) {
        const int expired = now >= fm->data_active_until;
        const struct awdl_fm_peer *active_peer = expired ? NULL : fm_find_active_peer(wlc, now, fm->data_active);
        if (expired || (fm->data_active == 2u && !active_peer))
            (void)fm_apply_schedule(wlc, 0, NULL, 0);
    } else if (role_changed) {
        (void)fm_apply_schedule(wlc, 0, NULL, 0);
    }
    if (fm->wake_armed)
        return;

    const uint8_t ch_num = (uint8_t)(ctrl & 0xffu);
    const unsigned slot = fm_slot_of(fm_aw_seq(now));
    const uint8_t slot_ch = fm_chan_primary(fm->seq[slot]);
    const uint64_t eaw = fm_eaw_start(now);
    const uint64_t eaw_end = eaw + AWDL_EAW_US;
    const uint64_t expiry = eaw_end < until ? eaw_end : until;
    uint64_t next_due = UINT64_MAX;

    if (slot_ch && (!ch_num || slot_ch == ch_num)) {
        const uint64_t period = fm->role == 2u ? AWDL_PSF_FOLLOWER_US : AWDL_PSF_ROOT_US;
        if (now >= fm->next_psf)
            fm->next_psf = now + (fm_send_af(wlc, 0u, now, expiry) ? period : AWDL_EAW_US);

        const int mif_slot = fm_is_social_slot(slot);
        const int mif_done = fm->mif_sent_valid && fm->last_mif_eaw == eaw && !fm->mif_urgent;
        if (!mif_done && (mif_slot || fm->mif_urgent)) {
            int sent_mark = 0;
            if (fm->mif_urgent) {
                if (!on_slot_enter || now + 4096u >= limit) {
                    if (fm_send_af(wlc, 3u, now, expiry)) {
                        fm->mif_urgent = 0;
                        sent_mark = 1;
                    } else if (eaw_end + 4096u < next_due) {
                        next_due = eaw_end + 4096u;
                    }
                } else if (now + 4096u < next_due) {
                    next_due = now + 4096u;
                }
            } else {
                const uint64_t mid = eaw + AWDL_EAW_US / 2u;
                if (now >= mid || mid >= limit) {
                    (void)fm_send_af(wlc, 3u, now, expiry);
                    sent_mark = 1;
                } else if (mid < next_due) {
                    next_due = mid;
                }
            }
            if (sent_mark) {
                fm->last_mif_eaw = eaw;
                fm->mif_sent_valid = 1;
            }
        }
    }

    if (fm->next_psf > now && fm->next_psf < limit && fm->next_psf < next_due)
        next_due = fm->next_psf;
    for (unsigned step = 1u; step <= SWITCH_A3_AWDL_SLOTS; ++step) {
        if (!fm_is_social_slot((slot + step) & 15u))
            continue;
        const uint64_t next_mif = eaw_end + (((step - 1u) << 16) + AWDL_EAW_US / 2u);
        if (next_mif < limit && next_mif < next_due)
            next_due = next_mif;
        break;
    }
    if (next_due == UINT64_MAX && eaw_end < limit)
        next_due = eaw_end + 2048u;

    if (next_due > now && next_due < limit) {
        if (next_due < now + 1024u)
            next_due = now + 1024u;
        if (next_due < limit) {
            fm->mif_chanspec = ctrl;
            fm->mif_until = until;
            switch_a3_timer_arm_owned(&fm->mif_timer, wlc, next_due, session, epoch, fm_mif_due, wlc);
        }
    }
}

static void fm_kick_active(int urgent_only)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed || !fm->wlc || !fm->slot_chanspec || !fm->session || !fm->epoch)
        return;
    uint64_t now = 0, until = 0;
    if (switch_a3_clock_read(fm->wlc, &now) || switch_a3_scheduler_admit(fm->wlc, fm->slot_chanspec, &until))
        return;
    if (fm->slot_until && until > fm->slot_until)
        until = fm->slot_until;
    if (now + 2048u >= until)
        return;
    if (urgent_only && now + 4096u + 2048u < until) {
        fm->mif_chanspec = fm->slot_chanspec;
        fm->mif_until = until;
        switch_a3_timer_arm_owned(&fm->mif_timer, fm->wlc, now + 4096u, fm->session, fm->epoch, fm_mif_due, fm->wlc);
        return;
    }
    fm_step_window(fm->wlc, fm->slot_chanspec, now, until, fm->session, fm->epoch, 0);
}

static void fm_mif_due(void *context, uint64_t requested, uint64_t actual, uint32_t session, uint32_t epoch)
{
    (void)requested;
    (void)actual;
    void *wlc = context;
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed || wlc != fm->wlc || session != fm->session || epoch != fm->epoch)
        return;
    if (fm->mif_timer.snapshot.status)
        return;
    uint64_t now = 0, until = 0;
    if (switch_a3_clock_read(wlc, &now) || switch_a3_scheduler_admit(wlc, fm->mif_chanspec, &until))
        return;
    if (until > fm->mif_until)
        until = fm->mif_until;
    fm_step_window(wlc, fm->mif_chanspec, now, until, session, epoch, 0);
}

void switch_a3_awdl_slot_enter(void *wlc, uint16_t chanspec, uint64_t until, uint32_t session, uint32_t epoch)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || wlc != fm->wlc)
        return;
    const uint16_t ctrl = switch_a3_channel_control(chanspec);
    fm->slot_chanspec = ctrl;
    fm->slot_until = until;
    fm->session = session;
    fm->epoch = epoch;
    if (!fm->active)
        return;
    uint64_t now = 0;
    if (switch_a3_clock_read(wlc, &now) || now + 2048u >= until)
        return;
    fm_step_window(wlc, ctrl, now, until, session, epoch, 1);
}

static int fm_reapply_current_schedule(void *wlc, uint64_t now)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    const int expired = fm->data_active && now >= fm->data_active_until;
    const int next_mode = expired ? 0 : (int)fm->data_active;
    const struct awdl_fm_peer *active_peer = next_mode ? fm_find_active_peer(wlc, now, next_mode) : NULL;
    const int apply_mode = next_mode == 2 && !active_peer ? 0 : next_mode;
    return fm_apply_schedule(wlc, apply_mode, apply_mode ? active_peer : NULL, 0);
}

static int fm_sample_en0_load(void *wlc, uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed)
        return 0;
    const uint32_t cur = switch_a3_en0_activity;
    if (!fm->en0_activity_tsf || now < fm->en0_activity_tsf) {
        fm->en0_activity_tsf = now;
        fm->en0_activity_sample = cur;
        return 0;
    }
    const uint64_t elapsed = now - fm->en0_activity_tsf;
    const uint32_t delta = cur - fm->en0_activity_sample;
    const int early_busy = !fm->en0_busy && delta >= AWDL_EN0_BURST_PKTS;
    if (!early_busy && elapsed < AWDL_EN0_SAMPLE_US)
        return 0;
    fm->en0_activity_tsf = now;
    fm->en0_activity_sample = cur;
    const uint32_t elapsed32 = elapsed > 60000000ull ? 60000000u : (uint32_t)elapsed;
    const int busy_now =
        early_busy || ((uint64_t)delta * 1000000ull >= (uint64_t)AWDL_EN0_BUSY_PPS * (uint64_t)elapsed32);
    const uint8_t was = fm->en0_busy;
    if (busy_now) {
        fm->en0_busy = 1u;
        fm->en0_busy_until = now + AWDL_EN0_BUSY_HOLD_US;
    } else if (now >= fm->en0_busy_until) {
        fm->en0_busy = 0u;
    }
    if (fm->en0_busy != was && wlc) {
        (void)fm_reapply_current_schedule(wlc, now);
        return 1;
    }
    return 0;
}

void switch_a3_awdl_poll_load(void *wlc, uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed)
        return;
    const int updated = fm_sample_en0_load(wlc, now);
    if (!updated && fm->data_active && now >= fm->data_active_until && wlc)
        (void)fm_apply_schedule(wlc, 0, NULL, 0);
}

uint32_t switch_a3_awdl_home_poll_us(void)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed || (!fm->en0_busy && !fm->data_active))
        return 0u;
    return AWDL_HOME_POLL_US;
}

uint32_t switch_a3_awdl_excursion_cap_us(void)
{
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed || fm->data_active || !fm->en0_busy ||
        (fm->flags & SWITCH_A3_AWDL_CFG_UNASSOC))
        return 0u;
    return AWDL_IDLE_DWELL_US;
}

int switch_a3_awdl_is_data_active(void)
{
    struct awdl_fm_state *const fm = awdl_fm;
    return fm && fm->active && fm->data_active == 2u;
}

void switch_a3_awdl_slot_exit(void *wlc)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !wlc || wlc != fm->wlc)
        return;
    switch_a3_timer_cancel_owned(&fm->mif_timer, wlc);
    fm->slot_chanspec = 0;
    fm->slot_until = 0;
}

static struct awdl_fm_peer *fm_peer_get(const uint8_t addr[6], int *is_new)
{
    struct awdl_fm_state *const fm = awdl_fm;
    struct awdl_fm_peer *free_slot = NULL, *oldest = NULL;
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        struct awdl_fm_peer *p = &fm->peers[i];
        if (p->used && !fm_cmp6(p->addr, addr)) {
            *is_new = 0;
            return p;
        }
        if (!p->used && !free_slot)
            free_slot = p;
        if (p->used && !p->reachable && !p->pending_event && (!oldest || p->last_seen < oldest->last_seen))
            oldest = p;
    }
    struct awdl_fm_peer *p = free_slot ? free_slot : oldest;
    if (!p)
        return NULL;
    fm_zero(p, sizeof *p);
    p->used = 1;
    p->rate_index = AWDL_DATA_RATE_INITIAL;
    fm_copy(p->addr, addr, 6);
    *is_new = 1;
    return p;
}

__attribute__((noinline)) int switch_a3_awdl_rx_action(void *wlc, const uint8_t *frame, uint32_t length, uint64_t tsf,
                                                       int8_t rssi, uint16_t chanspec)
{
    (void)chanspec;
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || wlc != fm->wlc)
        return 0;
    struct awdl_fm_parsed a;
    if (switch_a3_awdl_fm_parse_af(frame, length, &a))
        return 0;
    if (!fm_cmp6(a.src, fm->addr) || (a.src[0] & 1u))
        return 0;

    ++fm->af_rx;
    int is_new = 0;
    struct awdl_fm_peer *p = fm_peer_get(a.src, &is_new);
    if (p) {
        int meta_changed = 0;
        p->rssi = is_new ? rssi : (int8_t)(((int32_t)p->rssi * 3 + (int32_t)rssi) >> 2);
        p->last_seen = tsf;
        if (a.has_v2 && a.has_v2 >= p->has_v2) {
            fm_copy((uint8_t *)p + offsetof(struct awdl_fm_peer, root),
                    (const uint8_t *)&a + offsetof(struct awdl_fm_parsed, root), 12);
            p->root_counter = a.root_counter;
            p->hops = a.hops > 255u ? 255u : (uint8_t)a.hops;
            p->root_metric = a.root_metric;
            p->has_v2 = a.has_v2;
        }
        int seq_changed = 0;
        if (a.has_seq) {
            p->has_seq = 1;
            if (a.seq_count) {
                seq_changed = p->seq_count != a.seq_count || switch_a3_memcmp(p->seq, a.seq, a.seq_count) != 0;
                fm_copy(p->seq, a.seq, a.seq_count);
                p->seq_count = a.seq_count;
            }
        }
        if (a.has_version && (p->awdl_version != a.awdl_version || p->device_class != a.device_class)) {
            p->awdl_version = a.awdl_version;
            p->device_class = a.device_class;
            meta_changed = 1;
        }
        if (a.hostname[0] && switch_a3_memcmp(p->hostname, a.hostname, sizeof p->hostname) != 0) {
            fm_copy(p->hostname, a.hostname, sizeof p->hostname);
            meta_changed = 1;
        }

        int timed = 0;
        if (a.has_sync && a.tx_counter && a.tx_counter <= AWDL_EAW_TU) {
            p->master_channel = a.master_channel;
            int32_t delay = (int32_t)(a.phy_tx_time - a.target_tx_time);
            if (delay < 0 || delay > (int32_t)AWDL_EAW_US)
                delay = 0;
            const uint32_t countdown = (uint32_t)a.tx_counter << 10;
            if (tsf <= UINT64_MAX - countdown && tsf + countdown >= (uint64_t)delay) {
                p->next_aw_tsf = tsf + countdown - (uint64_t)delay;
                p->next_aw_seq = (uint16_t)((a.aw_seq & ~(AWDL_EAW_AWS - 1u)) + AWDL_EAW_AWS);
                timed = 1;
            }
        }

        const int role_changed = fm_run_election(wlc, tsf);
        const int is_parent = fm->role == 2u && !fm_cmp6(p->addr, fm->parent);
        if (!fm->data_active && (role_changed || (timed && is_parent)))
            (void)fm_apply_schedule(wlc, 0, NULL, 0);

        if (timed && is_parent) {
            fm->base_tsf = p->next_aw_tsf;
            fm->base_seq = p->next_aw_seq;
            const uint16_t aw = fm_aw_seq(tsf);
            const uint64_t start = fm_aw_start((uint16_t)(aw & ~63u), tsf);
            const uint64_t cur_anchor = switch_a3_scheduler_anchor();
            int64_t err = (int64_t)((start - cur_anchor) & (AWDL_SEQ_US - 1u));
            if (err > (int64_t)(AWDL_SEQ_US / 2u))
                err -= (int64_t)AWDL_SEQ_US;
            if (!fm->synced || err > AWDL_RESYNC_US || err < -AWDL_RESYNC_US) {
                fm->synced = 1;
                ++fm->resyncs;
                fm->sched_anchor = start;
                switch_a3_scheduler_adjust_anchor(start);
            }
        }
        if (seq_changed && fm->data_active && fm->active_peer_valid && !fm_cmp6(p->addr, fm->active_peer)) {
            const int keep = fm_peer_has_active_slots(wlc, p, fm->data_active);
            (void)fm_apply_schedule(wlc, keep ? fm->data_active : 0, keep ? p : NULL, 1);
        }
        if ((timed || a.has_seq) && switch_a3_tx_pending())
            switch_a3_tx_wake(wlc);

        if (!p->reachable && timed && p->has_seq && (a.subtype == 3u || a.has_dps)) {
            p->reachable = 1;
            meta_changed = 1;
        }
        if (p->reachable && meta_changed)
            fm_emit_peer(wlc, SWITCH_A3_AWDL_EVT_PEER_UP, p);
    }

    if (fm->wake_armed) {
        if (!a.has_service_match)
            goto filtered;
        ++fm->wake_events;
        switch_a3_wowl_wake(wlc, fm->wake_gpio, fm->wake_gpiopol);
        goto forwarded;
    }

    if (!a.has_service ||
        (a.has_tlv1 && !a.has_tlv2 && (fm->flags & SWITCH_A3_AWDL_CFG_HAS_BLOOM) && !a.has_service_match))
        goto filtered;
    if (p && p->has_svc_cache && p->last_svc_hash == a.svc_hash && (!a.has_sui || p->last_svc_sui == a.sui) &&
        tsf >= p->last_svc_fwd_tsf && tsf - p->last_svc_fwd_tsf < AWDL_SVC_DEDUP_US)
        goto filtered;
    if (p) {
        p->has_svc_cache = 1u;
        p->last_svc_hash = a.svc_hash;
        if (a.has_sui)
            p->last_svc_sui = a.sui;
        p->last_svc_fwd_tsf = tsf;
    }
forwarded:
    ++fm->af_forwarded;
    return 0;
filtered:
    ++fm->af_filtered;
    return 1;
}

void switch_a3_awdl_note_discovery(void *wlc, uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed || !wlc || wlc != fm->wlc || fm->data_active >= 2u)
        return;
    if (!now && switch_a3_clock_read(wlc, &now))
        return;
    const uint64_t until = now + AWDL_DISCOVERY_HOLD_US;
    if (until > fm->data_active_until)
        fm->data_active_until = until;
    if (!fm->data_active) {
        const struct awdl_fm_peer *active_peer = fm_find_active_peer(wlc, now, 1);
        (void)fm_apply_schedule(wlc, 1, active_peer, 0);
    }
}

void switch_a3_awdl_note_data(void *wlc, const uint8_t peer_addr[6], uint64_t now)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || fm->wake_armed || !wlc || wlc != fm->wlc || !peer_addr || (peer_addr[0] & 1u))
        return;
    if (!now && switch_a3_clock_read(wlc, &now))
        return;
    const struct awdl_fm_peer *p = fm_peer_find(peer_addr);
    if (!fm_peer_has_active_slots(wlc, p, 2))
        return;
    const int peer_changed = !fm->active_peer_valid || fm_cmp6(fm->active_peer, peer_addr) != 0;
    fm_copy(fm->active_peer, peer_addr, 6);
    fm->active_peer_valid = 1;
    const uint64_t until = now + AWDL_DATA_HOLD_US;
    if (until > fm->data_active_until)
        fm->data_active_until = until;
    if (fm->data_active != 2u || peer_changed)
        (void)fm_apply_schedule(wlc, 2, p, 1);
}

int switch_a3_awdl_tx_admit(void *wlc, const uint8_t dst[6], uint64_t now, uint16_t chanspec, uint64_t *until,
                            uint64_t *retry_at)
{
    if (retry_at)
        *retry_at = 0;
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || wlc != fm->wlc || !dst)
        return 1;
    uint64_t retry_open = 0;
    const uint8_t cur_ch = (uint8_t)(chanspec & 0xffu);
    if (dst[0] & 1u) {
        if (!fm->base_tsf)
            return 1;
        const uint32_t phase =
            (((uint32_t)now - (uint32_t)fm->base_tsf) + ((uint32_t)fm->base_seq << 14)) & (AWDL_SEQ_US - 1u);
        const unsigned slot = phase >> 16;
        const uint32_t elapsed = phase & (AWDL_EAW_US - 1u);
        const uint8_t prev_ch = fm_chan_primary(fm->seq[(slot + 15u) & 15u]);
        if (elapsed < 1536u && prev_ch != cur_ch) {
            retry_open = now + (1536u - elapsed);
            goto defer;
        }
        return 1;
    }
    const struct awdl_fm_peer *p = fm_peer_find(dst);
    if (!p || !p->has_seq || !p->seq_count || !p->next_aw_tsf)
        return 1;
    const uint32_t phase =
        (((uint32_t)now - (uint32_t)p->next_aw_tsf) + ((uint32_t)p->next_aw_seq << 14)) & (AWDL_SEQ_US - 1u);
    const unsigned slot = phase >> 16;
    const uint32_t elapsed = phase & (AWDL_EAW_US - 1u);
    const uint32_t rem = AWDL_EAW_US - elapsed;
    const uint8_t peer_ch = p->seq[slot % p->seq_count];
    unsigned scan_from = 1u;
    if (peer_ch && peer_ch == cur_ch) {
        const uint8_t prev_ch = p->seq[((slot + 15u) & 15u) % p->seq_count];
        if (elapsed < AWDL_TX_PEER_GUARD_US && prev_ch != peer_ch) {
            retry_open = now + (AWDL_TX_PEER_GUARD_US - elapsed);
            goto defer;
        }
        unsigned run = 1u;
        while (run < SWITCH_A3_AWDL_SLOTS && p->seq[((slot + run) & 15u) % p->seq_count] == peer_ch)
            ++run;
        if (run == SWITCH_A3_AWDL_SLOTS)
            return 1;
        const uint32_t span = rem + ((run - 1u) << 16);
        if (span > AWDL_TX_PEER_GUARD_US + 1024u) {
            const uint64_t peer_close = now + (span - AWDL_TX_PEER_GUARD_US);
            if (until && peer_close < *until)
                *until = peer_close;
            return 1;
        }
        scan_from = run;
    }
    for (unsigned step = scan_from; retry_at && step < SWITCH_A3_AWDL_SLOTS; ++step) {
        const unsigned s = (slot + step) & 15u;
        if (p->seq[s % p->seq_count] != cur_ch)
            continue;
        uint32_t delay = rem + ((step - 1u) << 16);
        if (p->seq[((s + 15u) & 15u) % p->seq_count] != cur_ch)
            delay += AWDL_TX_PEER_GUARD_US;
        retry_open = now + delay;
        break;
    }
defer:
    if (retry_open && retry_at && (!until || retry_open < *until))
        *retry_at = retry_open;
    return 0;
}

void switch_a3_awdl_rx_data(void *wlc, const uint8_t *frame, uint32_t length, uint64_t tsf)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || wlc != fm->wlc || length < 24u)
        return;
    const int unicast_to_self = !(frame[4] & 1u) && !fm_cmp6(frame + 4, fm->addr);
    if (unicast_to_self) {
        if (tsf) {
            struct awdl_fm_peer *p = fm_peer_find(frame + 10);
            if (p)
                p->last_seen = tsf;
        }
        switch_a3_awdl_note_data(wlc, frame + 10, tsf);
    }
    if (!fm->wake_armed || !unicast_to_self)
        return;
    ++fm->wake_events;
    switch_a3_wowl_wake(wlc, fm->wake_gpio, fm->wake_gpiopol);
}

uint32_t switch_a3_awdl_rx_decap(void *wlc, const uint8_t *frame, uint32_t length, uint64_t tsf,
                                 struct switch_a3_awdl_msdu *out, uint32_t max_msdus)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm || !fm->active || wlc != fm->wlc)
        return 0u;
    switch_a3_awdl_rx_data(wlc, frame, length, tsf);
    uint16_t seq = 0u;
    int retry = 0;
    const uint32_t n = switch_a3_awdl_fm_parse_data(frame, length, out, max_msdus, &seq, &retry);
    if (!n)
        return 0u;
    struct awdl_fm_peer *p = fm_peer_find(frame + 10);
    if (p) {
        if (!p->rx_seq_valid) {
            p->rx_seq_last = seq;
            p->rx_seq_bitmap = 1u;
            p->rx_seq_valid = 1u;
        } else {
            const int16_t diff = (int16_t)(uint16_t)(seq - p->rx_seq_last);
            if (diff > 0) {
                const uint16_t shift = (uint16_t)diff;
                p->rx_seq_bitmap = (shift >= 32u ? 0u : (p->rx_seq_bitmap << shift)) | 1u;
                p->rx_seq_last = seq;
            } else {
                const uint16_t back = (uint16_t)(p->rx_seq_last - seq);
                if (back < 32u) {
                    const uint32_t bit = 1u << back;
                    if (retry && (p->rx_seq_bitmap & bit))
                        return 0u;
                    p->rx_seq_bitmap |= bit;
                } else if (!retry) {
                    p->rx_seq_last = seq;
                    p->rx_seq_bitmap = 1u;
                }
            }
        }
    }
    return n;
}

SWITCH_A3_INIT_TEXT void switch_a3_awdl_initialize(void *wlc)
{
    struct awdl_fm_state *fm = awdl_fm;
    if (!fm) {
        fm = switch_a3_malloc_zero(sizeof *fm);
        if (!fm)
            return;
        awdl_fm = fm;
    } else {
        fm_zero(fm, sizeof *fm);
    }
    fm->wlc = wlc;
    fm->wake_gpio = 0xffu;
    fm->wake_gpiopol = 0u;
    if (wlc)
        switch_a3_timer_initialize_owned(&fm->mif_timer, wlc);
}

_Static_assert(offsetof(struct awdl_fm_state, active_peer_valid) == 5 && offsetof(struct awdl_fm_state, synced) == 2 &&
                   offsetof(struct awdl_fm_state, next_psf) == offsetof(struct awdl_fm_state, slot_until) + 32 &&
                   offsetof(struct awdl_fm_state, last_counter_tick) == offsetof(struct awdl_fm_state, base_tsf) + 32,
               "AWDL pause/reset fields contiguous");

/* Preserve reachable peer identities across transient TSF epoch resets while invalidating stale TSF state. */
void switch_a3_awdl_pause(void)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return;
    if (fm->wlc)
        switch_a3_timer_cancel_owned(&fm->mif_timer, fm->wlc);
    fm_zero(fm, 6u);
    fm->slot_chanspec = 0;
    fm->en0_busy = 0;
    fm->en0_activity_tsf = 0;
    fm->en0_busy_until = 0;
    fm_zero(&fm->slot_until, offsetof(struct awdl_fm_state, next_psf) - offsetof(struct awdl_fm_state, slot_until));
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        struct awdl_fm_peer *p = &fm->peers[i];
        if (p->used && p->reachable) {
            fm_peer_reset_tsf(p);
            p->pending_event = 0;
        } else {
            fm_zero(p, sizeof *p);
        }
    }
}

void switch_a3_awdl_stop(void)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return;
    switch_a3_awdl_pause();
    fm->role = 0;
    fm->role_dirty = 0;
    fm_zero(fm->peers, sizeof fm->peers);
}

void switch_a3_awdl_down(void)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return;
    switch_a3_awdl_stop();
    fm->wake_armed = 0;
}

struct awdl_fm_cfg_hdr {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t op;
    uint8_t awdl_version;
    uint8_t device_class;
    uint8_t ht_streams;
    uint32_t flags;
    uint32_t self_metric;
    uint16_t service_update_indicator;
    uint16_t arpa_len;
    uint16_t service_len;
    uint8_t wake_gpio;
    uint8_t wake_gpiopol;
    uint8_t addr[6];
    uint8_t country[2];
    char hostname[32];
    struct switch_a3_awdl_chan seq[SWITCH_A3_AWDL_SLOTS];
    uint8_t service_bloom[32];
    uint8_t arpa_tlv[SWITCH_A3_AWDL_MAX_ARPA];
};

_Static_assert(sizeof(struct awdl_fm_cfg_hdr) == offsetof(struct switch_a3_awdl_cfg, service_tlvs),
               "A3 awdl_cfg header layout");

static void fm_clear_svc_cache(struct awdl_fm_state *fm)
{
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i)
        fm->peers[i].has_svc_cache = 0u;
}

_Static_assert(offsetof(struct awdl_fm_state, arpa_tlv) == offsetof(struct awdl_fm_state, service_bloom) + 32 &&
                   offsetof(struct awdl_fm_cfg_hdr, arpa_tlv) == offsetof(struct awdl_fm_cfg_hdr, service_bloom) + 32,
               "AWDL bloom/arpa contiguous");

static __attribute__((noinline)) void fm_copy_tlvs(struct awdl_fm_state *fm, const struct awdl_fm_cfg_hdr *cfg,
                                                   const uint8_t *service_src)
{
    fm->sui = cfg->service_update_indicator;
    fm->arpa_len = cfg->arpa_len;
    fm_copy(fm->service_bloom, cfg->service_bloom, 32u + cfg->arpa_len);
    fm->service_len = cfg->service_len;
    if (cfg->service_len)
        fm_copy(fm->service_tlvs, service_src, cfg->service_len);
}

int32_t switch_a3_awdl_set(const void *input, uint32_t input_length)
{
    struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return -25;
    const uint32_t hdr_len = (uint32_t)sizeof(struct awdl_fm_cfg_hdr);
    if (!input || input_length < hdr_len)
        return -2;
    struct awdl_fm_cfg_hdr cfg;
    fm_copy(&cfg, input, hdr_len);
    if (cfg.magic != SWITCH_A3_AWDL_CFG_MAGIC || cfg.version != SWITCH_A3_AWDL_CFG_VERSION ||
        cfg.arpa_len > SWITCH_A3_AWDL_MAX_ARPA || cfg.service_len > SWITCH_A3_AWDL_MAX_SVCS ||
        hdr_len + cfg.service_len > input_length)
        return -2;
    const uint8_t *service_src = (const uint8_t *)input + hdr_len;

    if (cfg.op == SWITCH_A3_AWDL_OP_STOP) {
        switch_a3_awdl_down();
        return 0;
    }
    if (cfg.op == SWITCH_A3_AWDL_OP_SET_WAKE) {
        const uint8_t was_armed = fm->wake_armed;
        fm->wake_armed = (cfg.flags & SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL) != 0;
        fm->wake_gpio = cfg.wake_gpio;
        fm->wake_gpiopol = cfg.wake_gpiopol;
        if (fm->wake_armed) {
            fm->mif_urgent = 0;
            if (fm->wlc)
                switch_a3_timer_cancel_owned(&fm->mif_timer, fm->wlc);
        }
        if (was_armed && !fm->wake_armed && fm->active) {
            if (fm->role_dirty)
                fm_emit_role(fm->wlc);
            for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
                struct awdl_fm_peer *p = &fm->peers[i];
                if (!p->used || !p->pending_event)
                    continue;
                const uint8_t ev = p->pending_event;
                fm_emit_peer(fm->wlc, ev, p);
                if (ev == SWITCH_A3_AWDL_EVT_PEER_DOWN)
                    fm_zero(p, sizeof *p);
            }
        }
        if (fm->active && fm->wlc && was_armed != fm->wake_armed)
            (void)fm_apply_schedule(fm->wlc, 0, NULL, !fm->wake_armed);
        return 0;
    }
    if (cfg.op == SWITCH_A3_AWDL_OP_SET_COEX) {
        const uint32_t next_bt = cfg.flags & SWITCH_A3_AWDL_CFG_BT_ACTIVE;
        if ((fm->flags & SWITCH_A3_AWDL_CFG_BT_ACTIVE) != next_bt) {
            fm->flags = (fm->flags & ~SWITCH_A3_AWDL_CFG_BT_ACTIVE) | next_bt;
            uint64_t now = 0;
            if (fm->active && fm->wlc && !switch_a3_clock_read(fm->wlc, &now))
                (void)fm_reapply_current_schedule(fm->wlc, now);
        }
        return 0;
    }
    if (cfg.op == SWITCH_A3_AWDL_OP_UPDATE_TLVS) {
        fm->flags = (fm->flags & ~(SWITCH_A3_AWDL_CFG_HAS_BLOOM | SWITCH_A3_AWDL_CFG_HAS_ARPA)) |
                    (cfg.flags & (SWITCH_A3_AWDL_CFG_HAS_BLOOM | SWITCH_A3_AWDL_CFG_HAS_ARPA));
        fm_copy_tlvs(fm, &cfg, service_src);
        fm_clear_svc_cache(fm);
        if (!fm->wake_armed)
            fm->mif_urgent = 1;
        switch_a3_awdl_note_discovery(fm->wlc, 0);
        fm_kick_active(1);
        return 0;
    }
    if (cfg.op != SWITCH_A3_AWDL_OP_CONFIGURE)
        return -23;
    if (cfg.addr[0] & 1u)
        return -2;

    const int was_active = fm->active != 0;
    const int reset_peers = (cfg.flags & SWITCH_A3_AWDL_CFG_RESET_PEERS) != 0;
    const int same_addr = !reset_peers && fm->role != 0 && fm_cmp6(fm->addr, cfg.addr) == 0;
    const int addr_changed = !was_active || !same_addr;
    const int svc_changed =
        !addr_changed && (fm->sui != cfg.service_update_indicator || fm->arpa_len != cfg.arpa_len ||
                          fm->service_len != cfg.service_len ||
                          (cfg.service_len && switch_a3_memcmp(fm->service_tlvs, service_src, cfg.service_len) != 0));
    fm_copy(fm->addr, cfg.addr, 6);
    fm->awdl_version = cfg.awdl_version ? cfg.awdl_version : 0x34u;
    fm->device_class = cfg.device_class ? cfg.device_class : 2u;
    fm->ht_streams = cfg.ht_streams ? cfg.ht_streams : 2u;
    fm->flags = cfg.flags & ~SWITCH_A3_AWDL_CFG_RESET_PEERS;
    fm->self_metric = cfg.self_metric ? cfg.self_metric : 60u;
    fm->country[0] = cfg.country[0] ? cfg.country[0] : 'X';
    fm->country[1] = cfg.country[1] ? cfg.country[1] : 'X';
    fm_copy(fm->idle_seq, cfg.seq, sizeof fm->idle_seq);
    fm_copy(fm->seq, cfg.seq, sizeof fm->seq);
    fm_copy_tlvs(fm, &cfg, service_src);
    fm->wake_armed = (cfg.flags & SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL) != 0;
    if (cfg.wake_gpio != 0xffu) {
        fm->wake_gpio = cfg.wake_gpio;
        fm->wake_gpiopol = cfg.wake_gpiopol;
    }
    if (addr_changed) {
        if (!same_addr)
            fm_zero(fm->peers, sizeof fm->peers);
        fm_zero(&fm->synced, 4u);
        fm_zero(&fm->base_tsf,
                offsetof(struct awdl_fm_state, last_counter_tick) - offsetof(struct awdl_fm_state, base_tsf));
        fm->role = 1u;
        fm->role_dirty = 0u;
        fm_copy(fm->root, fm->addr, 6);
        fm_copy(fm->parent, fm->addr, 6);
        fm->root_metric = fm->self_metric;
        fm->root_counter = fm->self_counter = 0;
        fm->hops = 0;
        fm->en0_busy = 0;
        fm->en0_activity_tsf = 0;
        fm->en0_busy_until = 0;
    } else {
        if (svc_changed) {
            fm_clear_svc_cache(fm);
            fm->mif_urgent = 1;
        }
        if (fm->data_active) {
            uint64_t now = 0;
            const int clock_ok = fm->wlc && !switch_a3_clock_read(fm->wlc, &now);
            const int ok = fm->wlc && (clock_ok ? fm_reapply_current_schedule(fm->wlc, now)
                                                : fm_apply_schedule(fm->wlc, 0, NULL, 0));
            if (!ok)
                fm->data_active = 0;
        } else if (fm->wlc && (fm->en0_busy || (fm->flags & SWITCH_A3_AWDL_CFG_BT_ACTIVE))) {
            (void)fm_apply_schedule(fm->wlc, 0, NULL, 0);
        }
    }
    fm->active = 1u;
    fm_emit_role(fm->wlc);
    if (same_addr) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i)
            if (fm->peers[i].used && fm->peers[i].reachable)
                fm_emit_peer(fm->wlc, SWITCH_A3_AWDL_EVT_PEER_UP, &fm->peers[i]);
    }
    fm_kick_active(0);
    return 0;
}

int32_t switch_a3_awdl_get(void *output, uint32_t output_length)
{
    if (!output || output_length < sizeof(struct switch_a3_awdl_status))
        return -14;
    const struct awdl_fm_state *const fm = awdl_fm;
    if (!fm)
        return -25;
    struct switch_a3_awdl_status st;
    fm_zero(&st, sizeof st);
    st.magic = SWITCH_A3_AWDL_CFG_MAGIC;
    st.version = SWITCH_A3_AWDL_CFG_VERSION;
    st.size = sizeof st;
    st.active = fm->active;
    st.role = fm->role;
    st.wake_armed = fm->wake_armed;
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i)
        if (fm->peers[i].used && fm->peers[i].reachable)
            ++st.peer_count;
    fm_copy((uint8_t *)&st + offsetof(struct switch_a3_awdl_status, root),
            (const uint8_t *)fm + offsetof(struct awdl_fm_state, root), 12);
    fm_copy((uint8_t *)&st + offsetof(struct switch_a3_awdl_status, root_metric),
            (const uint8_t *)fm + offsetof(struct awdl_fm_state, root_metric), 40);
    st.base_tsf = fm->base_tsf;
    st.base_seq = fm->base_seq;
    fm_copy(output, &st, sizeof st);
    return 0;
}
