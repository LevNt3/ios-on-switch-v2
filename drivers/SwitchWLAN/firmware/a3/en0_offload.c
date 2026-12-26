/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "clock.h"
#include "en0_offload.h"
#include "tx.h"
#include "util.h"

extern void *switch_a3_malloc_zero(uint32_t length);
extern int switch_a3_en0_pktfetch_original(void *wlc, void *bsscfg, void *scb, void *ctx);
extern struct switch_a3_tx_packet *switch_a3_en0_pktget(void *osh, uint32_t bytes);
extern int switch_a3_en0_sendpkt(void *wlc, void *pkt, void *wlcif);

#define EN0_RA_SLOTS     4u
#define EN0_MDNS_SLOTS   16u
#define EN0_ND_SLOTS     8u
#define EN0_ND_WINDOW_US 45000000ull

struct en0_cache_slot {
    uint8_t key[16];
    uint64_t tsf;
    uint32_t h1, h2, seq;
};

struct en0_nd_slot {
    uint8_t ip[16];
    uint8_t mac[6];
    uint16_t pad;
    uint32_t seq;
    uint64_t tsf;
};

struct en0_offload_state {
    struct switch_a3_en0_stats stats;
    void *wlc;
    uint32_t lru_seq;
    uint8_t ipv6[SWITCH_A3_EN0_IPV6_MAX][16];
    struct en0_cache_slot ra[EN0_RA_SLOTS];
    struct en0_cache_slot mdns[EN0_MDNS_SLOTS];
    struct en0_nd_slot nd[EN0_ND_SLOTS];
};

_Static_assert(offsetof(struct en0_offload_state, mdns) ==
                       offsetof(struct en0_offload_state, ra) + sizeof(((struct en0_offload_state *)0)->ra) &&
                   offsetof(struct en0_offload_state, nd) ==
                       offsetof(struct en0_offload_state, mdns) + sizeof(((struct en0_offload_state *)0)->mdns),
               "A3 en0 caches contiguous");
_Static_assert(offsetof(struct switch_a3_en0_stats, mdns_dropped) ==
                   offsetof(struct switch_a3_en0_stats, ra_dropped) + 4,
               "A3 en0 drop counters adjacent");

static struct en0_offload_state *en0_state;

static const uint8_t en0_mdns_v6[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
static const uint8_t en0_na_hdr[10] = {0x86, 0xdd, 0x60, 0, 0, 0, 0, 32, 58, 255};
static const uint8_t en0_llc_snap[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};

static __attribute__((noinline)) uint16_t en0_be16(const uint8_t *p)
{
    return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}

static __attribute__((noinline)) uint32_t en0_be32(const uint8_t *p)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4u; ++i)
        v = (v << 8) | p[i];
    return v;
}

static __attribute__((noinline)) uint8_t *en0_put(uint8_t *dst, const void *src, size_t n)
{
    switch_a3_memcpy(dst, src, n);
    return dst + n;
}

static __attribute__((noinline)) int en0_withdraw(void)
{
    if (en0_state)
        switch_a3_memzero(en0_state->ra, sizeof en0_state->ra + sizeof en0_state->mdns + sizeof en0_state->nd);
    return 1;
}

static __attribute__((noinline)) int en0_classify(const struct en0_offload_state *s, const uint8_t *et_l3, size_t avail)
{
    const uint32_t flags = s->stats.flags;
    const uint8_t *const l3 = et_l3 + 2;
    const uint16_t et = switch_a3_rd_be16(et_l3);
    if (et == 0x86ddu) {
        if (avail < 41u || (l3[0] >> 4) != 6u)
            return 0;
        const uint8_t nh = l3[6];
        if (nh == 58u) {
            if (l3[40] == 135u && (flags & SWITCH_A3_EN0_OFFLOAD_NDOE) && s->stats.ipv6_count)
                return 1;
            return (l3[40] == 134u && (flags & SWITCH_A3_EN0_OFFLOAD_RA_DEDUP)) ? 2 : 0;
        }
        if (nh == 17u && (flags & SWITCH_A3_EN0_OFFLOAD_MDNS_DEDUP) && avail >= 44u && l3[24] == 0xffu &&
            switch_a3_rd_be16(l3 + 42) == 5353u && switch_a3_memcmp(l3 + 24, en0_mdns_v6, 16) == 0)
            return 3;
        return 0;
    }
    if (et == 0x0800u && (flags & SWITCH_A3_EN0_OFFLOAD_MDNS_DEDUP) && avail >= 24u && l3[9] == 17u &&
        l3[16] == 0xe0u && l3[0] == 0x45u && switch_a3_rd_be16(l3 + 22) == 5353u && en0_be32(l3 + 16) == 0xe00000fbu)
        return 4;
    return 0;
}

/* len_kind packs payload byte length in [15:0] and cache selector in [31] (0 = RA, 1 = mDNS). */
static __attribute__((noinline)) int en0_dedup_check(const uint8_t *key, const uint8_t *payload, uint32_t len_kind,
                                                     uint32_t min_life)
{
    struct en0_offload_state *const s = en0_state;
    uint64_t now_us;
    if (switch_a3_clock_read(s->wlc, &now_us) != 0)
        return 1;
    const unsigned len = len_kind & 0xffffu;
    const unsigned is_mdns = len_kind >> 31;
    uint32_t h1 = 5381u + len, h2 = 1u + len;
    for (unsigned i = 0; i < len; ++i) {
        const uint32_t b = payload[i];
        h1 = (h1 * 33u) ^ b;
        h2 = h2 * 31u + b;
    }
    uint32_t w = min_life / 3u;
    uint32_t hi = 60u;
    if (!is_mdns) {
        hi = 600u;
        if (w < 30u)
            w = 30u;
    }
    if (w > hi)
        w = hi;
    const uint32_t window_us = w * 1000000u;
    const size_t klen = 16u >> is_mdns;
    struct en0_cache_slot *slot = is_mdns ? s->mdns : s->ra;
    struct en0_cache_slot *victim = slot;
    for (unsigned n = 4u << (is_mdns * 2u); n--; ++slot) {
        if (slot->seq && switch_a3_memcmp(slot->key, key, klen) == 0) {
            const int same = !((slot->h1 ^ h1) | (slot->h2 ^ h2));
            if (same && (uint64_t)(now_us - slot->tsf) < (uint64_t)window_us) {
                ++(&s->stats.ra_dropped)[is_mdns];
                return 0;
            }
            if (!is_mdns || same) {
                victim = slot;
                break;
            }
        }
        if (slot->seq < victim->seq)
            victim = slot;
    }
    if (!++s->lru_seq)
        ++s->lru_seq;
    victim->seq = s->lru_seq;
    victim->tsf = now_us;
    victim->h1 = h1;
    victim->h2 = h2;
    switch_a3_memcpy(victim->key, key, klen);
    return 1;
}

static __attribute__((noinline)) int en0_ndoe_rx(struct en0_offload_state *s, const uint8_t *frame)
{
    void *const wlc = s->wlc;
    void *const bsscfg = *(void *const *)((const uint8_t *)wlc + 0x26c);
    const uint8_t *const src_ip = frame + 22;
    const uint8_t *const target = frame + 62;
    if (!bsscfg || target[0] == 0xffu || src_ip[0] == 0xffu)
        return 1;
    const uint8_t *const cur_mac = (const uint8_t *)bsscfg + 0xde;
    if (switch_a3_memcmp(frame + 6, cur_mac, 6) == 0)
        return 1;
    const uint8_t (*ip)[16] = s->ipv6;
    const uint8_t (*const ip_end)[16] = ip + s->stats.ipv6_count;
    while (ip < ip_end && switch_a3_memcmp(*ip, target, 16) != 0)
        ++ip;
    void *const osh = *(void *const *)((const uint8_t *)wlc + 4);
    if (ip == ip_end || !osh)
        return 1;
    uint8_t src_or = 0;
    for (unsigned i = 0; i < 16u; ++i)
        src_or |= src_ip[i];
    const int is_dad = !src_or;
    if (!is_dad && !(s->stats.flags & SWITCH_A3_EN0_OFFLOAD_WOW)) {
        uint64_t now_us;
        if (switch_a3_clock_read(wlc, &now_us) != 0)
            return 1;
        struct en0_nd_slot *slot = s->nd, *victim = slot;
        int known = 0;
        for (unsigned n = EN0_ND_SLOTS; n--; ++slot) {
            if (slot->seq && switch_a3_memcmp(slot->ip, src_ip, 16) == 0) {
                victim = slot;
                if (switch_a3_memcmp(slot->mac, frame + 6, 6) == 0 && (uint64_t)(now_us - slot->tsf) < EN0_ND_WINDOW_US)
                    known = 1;
                break;
            }
            if (slot->seq < victim->seq)
                victim = slot;
        }
        if (!++s->lru_seq)
            ++s->lru_seq;
        victim->seq = s->lru_seq;
        if (!known) {
            victim->tsf = now_us;
            switch_a3_memcpy(victim->ip, src_ip, 16u);
            switch_a3_memcpy(victim->mac, frame + 6, 6u);
            return 1;
        }
    }
    struct switch_a3_tx_packet *const reply = switch_a3_en0_pktget(osh, 288u);
    if (!reply)
        return 1;
    /* 202 B headroom satisfies wlc_sendpkt and places the IPv6 header (offset +14 = 216) on a 4-byte boundary. */
    uint8_t *const out = reply->data + 202u;
    reply->data = out;
    reply->length = 86u;
    switch_a3_memzero(out, 86u);
    uint8_t *p = en0_put(out + 6, cur_mac, 6u);
    p = en0_put(p, en0_na_hdr, sizeof en0_na_hdr);
    p = en0_put(p, target, 16u);
    if (is_dad) {
        out[0] = out[1] = 0x33u;
        out[5] = 1u;
        p[0] = 0xffu;
        p[1] = 2u;
        p[15] = 1u;
    } else {
        switch_a3_memcpy(out, frame + 6, 6u);
        switch_a3_memcpy(p, src_ip, 16u);
    }
    p[16] = 136u;
    p[20] = is_dad ? 0x20u : 0x60u;
    p = en0_put(p + 24, target, 16u);
    p[0] = 2u;
    p[1] = 1u;
    switch_a3_memcpy(p + 2, cur_mac, 6u);
    uint32_t sum = 90u;
    for (const uint8_t *q = out + 22; q < out + 86; q += 2)
        sum += en0_be16(q);
    sum = (sum & 0xffffu) + (sum >> 16);
    switch_a3_wr_be16(out + 56, (uint16_t)~(sum + (sum >> 16)));
    /* wlc_sendpkt unconditionally takes ownership of reply, even on failure. */
    if (switch_a3_en0_sendpkt(wlc, reply, NULL) == 0) {
        ++s->stats.ns_replied;
        return 0;
    }
    return 1;
}

static __attribute__((noinline)) int en0_ra_rx(const uint8_t *ip6, uint16_t ip6_plen)
{
    const uint8_t *const icmp = ip6 + 40;
    uint32_t min_life = en0_be16(icmp + 6);
    if (!min_life)
        return en0_withdraw();
    const uint8_t *p = icmp + 16;
    const uint8_t *const end = icmp + ip6_plen;
    while (p < end) {
        if (p + 2 > end || !p[1])
            return 1;
        const uint8_t t = p[0], u = p[1];
        const uint32_t len = (uint32_t)u * 8u;
        if (len > (uint32_t)(end - p))
            return 1;
        unsigned last = 0;
        if (t == 3u) {
            if (u != 4u)
                return 1;
            last = 8u;
        } else if (t == 24u || (t == 25u && u >= 3u) || (t == 31u && u >= 2u)) {
            last = 4u;
        } else if (t == 25u || t == 31u) {
            return 1;
        }
        for (unsigned pos = 4u; pos <= last; pos += 4u) {
            const uint32_t l = en0_be32(p + pos);
            if (!l)
                return en0_withdraw();
            if (l < min_life)
                min_life = l;
        }
        p += len;
    }
    return en0_dedup_check(ip6 + 8, icmp, ip6_plen, min_life);
}

static __attribute__((noinline)) int en0_mdns_rx(const uint8_t *frame, const uint8_t *udp, uint16_t udp_max)
{
    const uint16_t udp_len = en0_be16(udp + 4);
    if (udp_len < 20u || udp_len > udp_max)
        return 1;
    const uint8_t *const dns = udp + 8;
    const uint16_t dns_len = (uint16_t)(udp_len - 8u);
    if ((dns[2] & 0x82u) != 0x80u || (dns[4] | dns[5]))
        return 1;
    uint32_t rr_total = 0;
    for (unsigned k = 6u; k <= 10u; k += 2u)
        rr_total += en0_be16(dns + k);
    if (!rr_total || rr_total > 64u)
        return 1;
    uint32_t min_ttl = 0xffffffffu;
    size_t off = 12u;
    while (rr_total--) {
        for (unsigned steps = 128u;;) {
            if (!steps-- || off >= dns_len)
                return 1;
            const uint8_t b = dns[off++];
            if (!b)
                break;
            if (b >= 0xc0u) {
                if (off >= dns_len || (en0_be16(dns + off - 1u) & 0x3fffu) >= dns_len)
                    return 1;
                ++off;
                break;
            }
            if (b >= 64u || b > (size_t)dns_len - off)
                return 1;
            off += b;
        }
        if (off + 10u > dns_len)
            return 1;
        const uint8_t *const rr = dns + off;
        off += 10u + en0_be16(rr + 8);
        if (off > dns_len)
            return 1;
        /* EDNS0 OPT pseudo-RR repurposes the TTL field for extended RCODE/flags (normally 0). */
        if (en0_be16(rr) != 41u) {
            const uint32_t ttl = en0_be32(rr + 4);
            if (!ttl)
                return en0_withdraw();
            if (ttl < 30u)
                return 1;
            if (ttl < min_ttl)
                min_ttl = ttl;
        }
    }
    if (min_ttl == 0xffffffffu)
        return 1;
    /* frame + 6..13 holds eth_src[6] followed directly by ethertype[2]. */
    return en0_dedup_check(frame + 6, dns, (uint32_t)dns_len | 0x80000000u, min_ttl);
}

int switch_a3_en0_rx_filter(void *pfi, void *pkt_arg, void *wl, void *dev)
{
    struct en0_offload_state *const s = en0_state;
    struct switch_a3_tx_packet *const pkt = pkt_arg;
    if (!s || !s->stats.flags || !pfi || !pkt || !wl || dev != *(void *const *)((const uint8_t *)wl + 16))
        return 1;
    ++switch_a3_en0_activity;
    /* Awake pkt_filter rules match only non-IP ethertypes or multicast/broadcast MACs; bypass them for unicast IPv4
     * and non-ICMPv6 IPv6 packets that cannot be multicast-to-unicast mDNS frames. */
    if (!(s->stats.flags & SWITCH_A3_EN0_OFFLOAD_WOW) && !pkt->next && !pkt->link && pkt->data) {
        const uint8_t *const frame = pkt->data;
        if (pkt->length >= 34u && !(frame[0] & 1u)) {
            if (frame[12] == 0x08u && frame[13] == 0x00u && (frame[23] != 17u || frame[30] != 0xe0u))
                return 2;
            if (pkt->length >= 54u && frame[12] == 0x86u && frame[13] == 0xddu && frame[20] != 58u &&
                (frame[20] != 17u || frame[38] != 0xffu))
                return 2;
        }
    }
    if ((pkt->flags & 0x2000u) || pkt->next || pkt->link || !pkt->data || pkt->length < 54u)
        return 1;
    const uint8_t *const frame = pkt->data;
    const size_t frame_len = pkt->length;
    const int kind = en0_classify(s, frame + 12, frame_len - 14u);
    if (!kind)
        return 1;
    void *const wlc = *(void *const *)pfi;
    if (!wlc)
        return 1;
    s->wlc = wlc;
    const uint8_t *const l3 = frame + 14;
    if (kind == 4) {
        const uint16_t ip4_len = en0_be16(l3 + 2);
        if ((l3[6] & 0x3fu) || l3[7] || ip4_len < 40u || (size_t)ip4_len > frame_len - 14u)
            return 1;
        return en0_mdns_rx(frame, l3 + 20, (uint16_t)(ip4_len - 20u));
    }
    const uint16_t ip6_plen = en0_be16(l3 + 4);
    if ((size_t)ip6_plen > frame_len - 54u)
        return 1;
    if (kind == 3)
        return ip6_plen >= 20u ? en0_mdns_rx(frame, l3 + 40, ip6_plen) : 1;
    if (l3[7] != 255u || l3[41])
        return 1;
    if (kind == 1)
        return ip6_plen >= 24u ? en0_ndoe_rx(s, frame) : 1;
    return ip6_plen >= 16u ? en0_ra_rx(l3, ip6_plen) : 1;
}

int switch_a3_en0_pktfetch_hook(void *wlc, void *bsscfg, void *scb, void *ctx)
{
    /* wlc_pktfetch_required populates ctx->key/key_idx and caches checked/required bits in pkt->flags2. */
    const int orig = switch_a3_en0_pktfetch_original(wlc, bsscfg, scb, ctx);
    if (orig)
        return orig;
    struct en0_offload_state *const s = en0_state;
    if (!s || !s->stats.flags || !wlc || !bsscfg || !ctx || bsscfg != *(void *const *)((const uint8_t *)wlc + 0x26c))
        return 0;
    struct switch_a3_tx_packet *const pkt = *(struct switch_a3_tx_packet *const *)((const uint8_t *)ctx + 20);
    if (!pkt || !(pkt->flags & 0x2000u) || !*(const uint16_t *)((const uint8_t *)pkt + 80))
        return 0;
    const uint8_t *const body = *(const uint8_t *const *)((const uint8_t *)ctx + 4);
    const uint8_t *const key = *(const uint8_t *const *)((const uint8_t *)ctx + 56);
    const int iv_len = key ? *(const int8_t *)(key + 14) : 0;
    if (!body || !pkt->data || iv_len < 0 || pkt->length < 8u)
        return 0;
    const uint8_t *const snap = body + iv_len;
    const uintptr_t off = (uintptr_t)snap - (uintptr_t)pkt->data;
    if (off > (uintptr_t)(pkt->length - 8u))
        return 0;
    const size_t rem = (size_t)(pkt->length - 8u - off);
    if (snap[6] == 0x08u && snap[7] == 0x00u) {
        if (rem < 24u || snap[17] != 17u || snap[24] != 0xe0u)
            return 0;
    } else if (snap[6] == 0x86u && snap[7] == 0xddu) {
        if (rem < 41u || (snap[14] != 58u && (snap[14] != 17u || snap[32] != 0xffu)))
            return 0;
    } else {
        return 0;
    }
    if (!en0_classify(s, snap + 6, rem) || switch_a3_memcmp(snap, en0_llc_snap, 6) != 0)
        return 0;
    /* wlc_recvdata_ordered checks cached pkt->flags2 bit 17 before calling wlc_pktfetch_required again. */
    *(uint32_t *)((uint8_t *)pkt + 24) |= 0x30000u;
    ++s->stats.pktfetch_hits;
    return 1;
}

SWITCH_A3_INIT_TEXT void switch_a3_en0_initialize(void *wlc)
{
    en0_state = switch_a3_malloc_zero(sizeof *en0_state);
    if (en0_state)
        en0_state->wlc = wlc;
}

void switch_a3_en0_down(void)
{
    en0_withdraw();
}

int32_t switch_a3_en0_set(const void *input, uint32_t input_length)
{
    struct en0_offload_state *const s = en0_state;
    if (!s)
        return -25;
    if (!input || input_length < sizeof(struct switch_a3_en0_config))
        return -14;
    uint32_t hdr[2];
    switch_a3_memcpy(hdr, input, sizeof hdr);
    if ((hdr[0] & ~SWITCH_A3_EN0_OFFLOAD_VALID) || hdr[1] > SWITCH_A3_EN0_IPV6_MAX)
        return -2;
    if (!hdr[1] || hdr[0] != s->stats.flags)
        en0_withdraw();
    s->stats.flags = hdr[0];
    s->stats.ipv6_count = hdr[1];
    switch_a3_memcpy(s->ipv6, (const uint8_t *)input + 8, sizeof s->ipv6);
    return 0;
}

int32_t switch_a3_en0_get(void *output, uint32_t output_length)
{
    struct en0_offload_state *const s = en0_state;
    if (!s)
        return -25;
    if (!output || output_length < sizeof(struct switch_a3_en0_stats))
        return -14;
    switch_a3_memcpy(output, &s->stats, sizeof s->stats);
    return 0;
}
