/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "clock.h"
#include "en0_offload.h"
#include "tx.h"
#include "test_support.h"

SWITCH_A3_CONTROL_RESULTS(11);

static uint8_t fake_wlc[0x300] __attribute__((aligned(4)));
static uint8_t fake_osh[16] __attribute__((aligned(4)));
static uint8_t fake_bsscfg[0x120] __attribute__((aligned(4)));
static uint8_t fake_other_bsscfg[0x120] __attribute__((aligned(4)));
static uint8_t fake_pfi[16] __attribute__((aligned(4)));
static uint8_t fake_wl[32] __attribute__((aligned(4)));
static uint8_t fake_dev[16] __attribute__((aligned(4)));
static uint8_t fake_other_dev[16] __attribute__((aligned(4)));
static uint8_t fake_key[32] __attribute__((aligned(4)));

static uint64_t mock_tsf;
static int mock_clock_err;
static int mock_pktget_fail;
static int mock_sendpkt_err;
static uint32_t mock_sendpkt_calls;
static uint32_t mock_last_pktget_len;
static void *mock_last_send_wlc;
static void *mock_last_send_wlcif;
static struct switch_a3_tx_packet mock_reply_pkt;
static uint8_t mock_reply_buf[320] __attribute__((aligned(4)));

static int mock_pktfetch_orig_rc;
static uint32_t mock_pktfetch_orig_calls;
static void *mock_pktfetch_key_out;

static int mock_pktfilter_orig_rc;
static uint32_t mock_pktfilter_orig_calls;
static void *mock_pktfilter_last_pfi;
static void *mock_pktfilter_last_pkt;

static const uint8_t self_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t peer_mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
static const uint8_t my_ip6_0[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x22, 0xff, 0xfe, 0x33, 0x44, 0x55};
static const uint8_t my_ip6_1[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0x42};
static const uint8_t peer_ip6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01};
static const uint8_t other_ip6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0x99};

SWITCH_A3_DEFINE_MEM_FUNCS()
SWITCH_A3_DEFINE_TEST_HEAP(4096)

int switch_a3_clock_read(void *wlc, uint64_t *tsf)
{
    (void)wlc;
    if (mock_clock_err)
        return mock_clock_err;
    *tsf = mock_tsf;
    return 0;
}

struct switch_a3_tx_packet *switch_a3_en0_pktget(void *osh, uint32_t bytes)
{
    (void)osh;
    mock_last_pktget_len = bytes;
    if (mock_pktget_fail || bytes > sizeof mock_reply_buf)
        return NULL;
    switch_a3_memzero(&mock_reply_pkt, sizeof mock_reply_pkt);
    switch_a3_memzero(mock_reply_buf, sizeof mock_reply_buf);
    mock_reply_pkt.data = mock_reply_buf;
    mock_reply_pkt.length = (uint16_t)bytes;
    return &mock_reply_pkt;
}

int switch_a3_en0_sendpkt(void *wlc, void *pkt, void *wlcif)
{
    (void)pkt;
    ++mock_sendpkt_calls;
    mock_last_send_wlc = wlc;
    mock_last_send_wlcif = wlcif;
    return mock_sendpkt_err;
}

int switch_a3_en0_pktfetch_original(void *wlc, void *bsscfg, void *scb, void *ctx)
{
    (void)wlc;
    (void)bsscfg;
    (void)scb;
    ++mock_pktfetch_orig_calls;
    if (ctx) {
        *(void **)((uint8_t *)ctx + 56) = mock_pktfetch_key_out;
        *(uint32_t *)((uint8_t *)ctx + 60) = 0u;
        uint8_t *pkt = *(uint8_t **)((uint8_t *)ctx + 20);
        if (pkt) {
            uint32_t *f2 = (uint32_t *)(pkt + 24);
            *f2 |= mock_pktfetch_orig_rc ? 0x30000u : 0x10000u;
        }
    }
    return mock_pktfetch_orig_rc;
}

int switch_a3_en0_pkt_filter_original(void *pfi, void *pkt)
{
    ++mock_pktfilter_orig_calls;
    mock_pktfilter_last_pfi = pfi;
    mock_pktfilter_last_pkt = pkt;
    return mock_pktfilter_orig_rc;
}

#define wr_be32 switch_a3_wr_be32

static void reset_env(uint32_t flags, uint32_t ipv6_count)
{
    switch_a3_memzero(fake_wlc, sizeof fake_wlc);
    switch_a3_memzero(fake_bsscfg, sizeof fake_bsscfg);
    switch_a3_memzero(fake_other_bsscfg, sizeof fake_other_bsscfg);
    switch_a3_memzero(fake_pfi, sizeof fake_pfi);
    switch_a3_memzero(fake_wl, sizeof fake_wl);
    switch_a3_memzero(fake_key, sizeof fake_key);
    *(void **)(fake_wlc + 4) = fake_osh;
    *(void **)(fake_wlc + 0x26c) = fake_bsscfg;
    switch_a3_memcpy(fake_bsscfg + 0xde, self_mac, 6);
    *(void **)(fake_pfi + 0) = fake_wlc;
    *(void **)(fake_wl + 16) = fake_dev;
    mock_tsf = 10000000ull;
    mock_clock_err = 0;
    mock_pktget_fail = 0;
    mock_sendpkt_err = 0;
    mock_sendpkt_calls = 0;
    mock_last_pktget_len = 0;
    mock_pktfetch_orig_rc = 0;
    mock_pktfetch_orig_calls = 0;
    mock_pktfetch_key_out = NULL;
    mock_pktfilter_orig_rc = 1;
    mock_pktfilter_orig_calls = 0;
    mock_pktfilter_last_pfi = NULL;
    mock_pktfilter_last_pkt = NULL;
    switch_test_heap_reset();
    switch_a3_en0_initialize(fake_wlc);
    struct switch_a3_en0_config cfg;
    switch_a3_memzero(&cfg, sizeof cfg);
    cfg.flags = flags;
    cfg.ipv6_count = ipv6_count;
    switch_a3_memcpy(cfg.ipv6[0], my_ip6_0, 16);
    switch_a3_memcpy(cfg.ipv6[1], my_ip6_1, 16);
    (void)switch_a3_en0_set(&cfg, sizeof cfg);
}

static uint16_t verify_icmp6_csum(const uint8_t *ip6, uint16_t plen)
{
    uint32_t sum = (uint32_t)plen + 58u;
    for (unsigned i = 0; i < 32u; i += 2u)
        sum += switch_a3_rd_be16(ip6 + 8 + i);
    for (unsigned i = 0; i < plen; i += 2u)
        sum += switch_a3_rd_be16(ip6 + 40 + i);
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)sum;
}

static void build_ns_frame(uint8_t *buf, const uint8_t *eth_src, const uint8_t *ip_src, const uint8_t *target)
{
    switch_a3_memzero(buf, 86);
    buf[0] = 0x33;
    buf[1] = 0x33;
    buf[2] = 0xff;
    buf[3] = target[13];
    buf[4] = target[14];
    buf[5] = target[15];
    switch_a3_memcpy(buf + 6, eth_src, 6);
    switch_a3_wr_be16(buf + 12, 0x86ddu);
    uint8_t *ip6 = buf + 14;
    ip6[0] = 0x60;
    switch_a3_wr_be16(ip6 + 4, 24u);
    ip6[6] = 58u;
    ip6[7] = 255u;
    switch_a3_memcpy(ip6 + 8, ip_src, 16);
    ip6[24] = 0xff;
    ip6[25] = 0x02;
    ip6[35] = 0x01;
    ip6[36] = 0xff;
    ip6[37] = target[13];
    ip6[38] = target[14];
    ip6[39] = target[15];
    ip6[40] = 135u;
    ip6[41] = 0u;
    switch_a3_memcpy(ip6 + 48, target, 16);
}

static uint16_t build_ra_frame(uint8_t *buf, uint8_t router_id, uint16_t router_life, uint32_t pio_valid,
                               uint32_t pio_pref, uint8_t extra_opt_type, uint8_t extra_opt_units, uint32_t extra_life)
{
    switch_a3_memzero(buf, 200);
    buf[0] = 0x33;
    buf[1] = 0x33;
    buf[5] = 0x01;
    switch_a3_memcpy(buf + 6, peer_mac, 6);
    switch_a3_wr_be16(buf + 12, 0x86ddu);
    uint8_t *ip6 = buf + 14;
    ip6[0] = 0x60;
    ip6[6] = 58u;
    ip6[7] = 255u;
    switch_a3_memcpy(ip6 + 8, peer_ip6, 16);
    ip6[23] = router_id;
    ip6[24] = 0xff;
    ip6[25] = 0x02;
    ip6[39] = 0x01;
    uint8_t *icmp = ip6 + 40;
    icmp[0] = 134u;
    icmp[4] = 64u;
    switch_a3_wr_be16(icmp + 6, router_life);
    uint16_t plen = 16u;
    uint8_t *pio = icmp + plen;
    pio[0] = 3u;
    pio[1] = 4u;
    pio[2] = 64u;
    pio[3] = 0xc0u;
    wr_be32(pio + 4, pio_valid);
    wr_be32(pio + 8, pio_pref);
    pio[16] = 0x20;
    pio[17] = 0x01;
    pio[18] = 0x0d;
    pio[19] = 0xb8;
    plen += 32u;
    if (extra_opt_type) {
        uint8_t *opt = icmp + plen;
        opt[0] = extra_opt_type;
        opt[1] = extra_opt_units;
        wr_be32(opt + 4, extra_life);
        plen += (uint16_t)(extra_opt_units * 8u);
    }
    switch_a3_wr_be16(ip6 + 4, plen);
    return (uint16_t)(54u + plen);
}

static uint16_t build_mdns_frame(uint8_t *buf, int is_v6, const uint8_t *eth_src, uint16_t dns_flags, uint16_t qd,
                                 uint16_t an, uint16_t ar, uint32_t ttl, uint8_t tag, int add_opt)
{
    switch_a3_memzero(buf, 220);
    switch_a3_memcpy(buf + 6, eth_src, 6);
    uint8_t *udp;
    uint16_t hdr_len;
    if (is_v6) {
        switch_a3_wr_be16(buf + 12, 0x86ddu);
        uint8_t *ip6 = buf + 14;
        ip6[0] = 0x60;
        ip6[6] = 17u;
        ip6[7] = 255u;
        switch_a3_memcpy(ip6 + 8, peer_ip6, 16);
        ip6[24] = 0xff;
        ip6[25] = 0x02;
        ip6[39] = 0xfb;
        udp = ip6 + 40;
        hdr_len = 54u;
    } else {
        switch_a3_wr_be16(buf + 12, 0x0800u);
        uint8_t *ip4 = buf + 14;
        ip4[0] = 0x45u;
        ip4[8] = 255u;
        ip4[9] = 17u;
        wr_be32(ip4 + 12, 0xc0a8010au);
        wr_be32(ip4 + 16, 0xe00000fbu);
        udp = ip4 + 20;
        hdr_len = 34u;
    }
    uint8_t *dns = udp + 8;
    switch_a3_wr_be16(dns + 2, dns_flags);
    switch_a3_wr_be16(dns + 4, qd);
    switch_a3_wr_be16(dns + 6, an);
    switch_a3_wr_be16(dns + 10, ar);
    uint16_t off = 12u;
    for (uint16_t i = 0; i < an; ++i) {
        if (i == 0) {
            dns[off++] = 3u;
            dns[off++] = 'a';
            dns[off++] = 'b';
            dns[off++] = tag;
            dns[off++] = 5u;
            dns[off++] = 'l';
            dns[off++] = 'o';
            dns[off++] = 'c';
            dns[off++] = 'a';
            dns[off++] = 'l';
            dns[off++] = 0u;
        } else {
            dns[off++] = 0xc0u;
            dns[off++] = 0x0cu;
        }
        switch_a3_wr_be16(dns + off, 1u);
        switch_a3_wr_be16(dns + off + 2, 1u);
        wr_be32(dns + off + 4, ttl);
        switch_a3_wr_be16(dns + off + 8, 4u);
        wr_be32(dns + off + 10, 0xc0a80100u | tag);
        off += 14u;
    }
    if (add_opt) {
        dns[off++] = 0u;
        switch_a3_wr_be16(dns + off, 41u);
        switch_a3_wr_be16(dns + off + 2, 1440u);
        wr_be32(dns + off + 4, 0u);
        switch_a3_wr_be16(dns + off + 8, 0u);
        off += 10u;
    }
    const uint16_t udp_len = (uint16_t)(8u + off);
    switch_a3_wr_be16(udp + 0, 5353u);
    switch_a3_wr_be16(udp + 2, 5353u);
    switch_a3_wr_be16(udp + 4, udp_len);
    if (is_v6)
        switch_a3_wr_be16(buf + 14 + 4, udp_len);
    else
        switch_a3_wr_be16(buf + 14 + 2, (uint16_t)(20u + udp_len));
    return (uint16_t)(hdr_len + udp_len);
}

static uint32_t test_iovar_config_and_stats(void)
{
    struct switch_a3_en0_config cfg;
    struct switch_a3_en0_stats stats;
    switch_a3_memzero(&cfg, sizeof cfg);
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg) == -25);
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == -25);
    switch_a3_en0_initialize(fake_wlc);
    SWITCH_REQUIRE(switch_a3_en0_set(NULL, sizeof cfg) == -14);
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg - 1u) == -14);
    SWITCH_REQUIRE(switch_a3_en0_get(NULL, sizeof stats) == -14);
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats - 1u) == -14);
    cfg.flags = 0x10u;
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg) == -2);
    cfg.flags = SWITCH_A3_EN0_OFFLOAD_ALL;
    cfg.ipv6_count = SWITCH_A3_EN0_IPV6_MAX + 1u;
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg) == -2);
    cfg.ipv6_count = 2u;
    switch_a3_memcpy(cfg.ipv6[0], my_ip6_0, 16);
    switch_a3_memcpy(cfg.ipv6[1], my_ip6_1, 16);
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg) == 0);
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == 0);
    SWITCH_REQUIRE(stats.flags == SWITCH_A3_EN0_OFFLOAD_ALL && stats.ipv6_count == 2u && !stats.ns_replied &&
                   !stats.ra_dropped && !stats.mdns_dropped && !stats.pktfetch_hits);
    return 0;
}

static uint32_t test_ndoe_solicited_ns(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_NDOE, 2u);
    uint8_t buf[96];
    build_ns_frame(buf, peer_mac, peer_ip6, my_ip6_1);
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = 78u;
    /* First awake NS from an unseen peer passes up so XNU populates its Neighbor Cache. */
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    SWITCH_REQUIRE(mock_sendpkt_calls == 0u);
    /* Repeat NS within 45 s is answered and dropped on-chip. */
    mock_tsf += 1000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    SWITCH_REQUIRE(mock_sendpkt_calls == 1u && mock_last_pktget_len == 288u);
    SWITCH_REQUIRE(mock_last_send_wlc == fake_wlc && mock_last_send_wlcif == NULL);
    SWITCH_REQUIRE(mock_reply_pkt.data == mock_reply_buf + 202u && mock_reply_pkt.length == 86u);
    const uint8_t *out = mock_reply_pkt.data;
    SWITCH_REQUIRE(switch_a3_memcmp(out, peer_mac, 6) == 0);
    SWITCH_REQUIRE(switch_a3_memcmp(out + 6, self_mac, 6) == 0);
    SWITCH_REQUIRE(switch_a3_rd_be16(out + 12) == 0x86ddu);
    const uint8_t *ip6 = out + 14;
    SWITCH_REQUIRE(ip6[0] == 0x60u && switch_a3_rd_be16(ip6 + 4) == 32u && ip6[6] == 58u && ip6[7] == 255u);
    SWITCH_REQUIRE(switch_a3_memcmp(ip6 + 8, my_ip6_1, 16) == 0);
    SWITCH_REQUIRE(switch_a3_memcmp(ip6 + 24, peer_ip6, 16) == 0);
    const uint8_t *icmp = out + 54;
    SWITCH_REQUIRE(icmp[0] == 136u && icmp[1] == 0u && icmp[4] == 0x60u && !icmp[5] && !icmp[6] && !icmp[7]);
    SWITCH_REQUIRE(switch_a3_memcmp(icmp + 8, my_ip6_1, 16) == 0);
    SWITCH_REQUIRE(icmp[24] == 2u && icmp[25] == 1u && switch_a3_memcmp(icmp + 26, self_mac, 6) == 0);
    SWITCH_REQUIRE(verify_icmp6_csum(ip6, 32u) == 0xffffu);
    /* MAC change or 45 s expiry refreshes XNU once, then resumes on-chip replies. */
    const uint8_t peer_mac2[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};
    build_ns_frame(buf, peer_mac2, peer_ip6, my_ip6_1);
    mock_tsf += 1000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && mock_sendpkt_calls == 1u);
    mock_tsf += 1000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0 && mock_sendpkt_calls == 2u);
    mock_tsf += 45000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && mock_sendpkt_calls == 2u);
    mock_tsf += 1000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0 && mock_sendpkt_calls == 3u);
    struct switch_a3_en0_stats stats;
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == 0 && stats.ns_replied == 3u);
    /* WoW mode answers even brand-new peers on-chip, and leaving WoW clears the snoop cache. */
    reset_env(SWITCH_A3_EN0_OFFLOAD_NDOE | SWITCH_A3_EN0_OFFLOAD_WOW, 2u);
    build_ns_frame(buf, peer_mac, peer_ip6, my_ip6_1);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0 && mock_sendpkt_calls == 1u);
    struct switch_a3_en0_config cfg;
    switch_a3_memzero(&cfg, sizeof cfg);
    cfg.flags = SWITCH_A3_EN0_OFFLOAD_NDOE;
    cfg.ipv6_count = 2u;
    switch_a3_memcpy(cfg.ipv6[0], my_ip6_0, 16);
    switch_a3_memcpy(cfg.ipv6[1], my_ip6_1, 16);
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg) == 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && mock_sendpkt_calls == 1u);
    return 0;
}

static uint32_t test_ndoe_dad_ns(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_NDOE, 1u);
    uint8_t zero_ip[16], buf[96];
    switch_a3_memzero(zero_ip, 16);
    build_ns_frame(buf, peer_mac, zero_ip, my_ip6_0);
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = 78u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    SWITCH_REQUIRE(mock_sendpkt_calls == 1u);
    const uint8_t all_nodes_mac[6] = {0x33, 0x33, 0, 0, 0, 1};
    const uint8_t all_nodes_ip[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t *out = mock_reply_pkt.data;
    SWITCH_REQUIRE(switch_a3_memcmp(out, all_nodes_mac, 6) == 0);
    SWITCH_REQUIRE(switch_a3_memcmp(out + 14 + 8, my_ip6_0, 16) == 0);
    SWITCH_REQUIRE(switch_a3_memcmp(out + 14 + 24, all_nodes_ip, 16) == 0);
    SWITCH_REQUIRE(out[54] == 136u && out[58] == 0x20u);
    SWITCH_REQUIRE(verify_icmp6_csum(out + 14, 32u) == 0xffffu);
    return 0;
}

static uint32_t test_ndoe_forwards_and_errors(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_NDOE, 1u);
    uint8_t buf[96];
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = 78u;
    build_ns_frame(buf, self_mac, peer_ip6, my_ip6_0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    build_ns_frame(buf, peer_mac, peer_ip6, other_ip6);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    uint8_t mcast[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    build_ns_frame(buf, peer_mac, peer_ip6, mcast);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    build_ns_frame(buf, peer_mac, peer_ip6, my_ip6_0);
    buf[14 + 7] = 64u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    buf[14 + 7] = 255u;
    buf[55] = 1u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    buf[55] = 0u;
    /* Warm ND snoop cache with the first NS so subsequent error paths reach pktget/sendpkt. */
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    mock_pktget_fail = 1;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    mock_pktget_fail = 0;
    mock_sendpkt_err = -1;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && mock_sendpkt_calls == 1u);
    struct switch_a3_en0_stats stats;
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == 0 && !stats.ns_replied);
    return 0;
}

static uint32_t test_ra_dedup_window_and_lru(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_RA_DEDUP, 1u);
    uint8_t buf[200];
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = build_ra_frame(buf, 1u, 1800u, 300u, 180u, 0u, 0u, 0u);
    mock_tsf = 10000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 69999999ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    mock_tsf = 70000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 100000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    buf[54 + 16 + 19] ^= 1u;
    mock_tsf = 101000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 2u, 30u, 30u, 30u, 0u, 0u, 0u);
    mock_tsf = 200000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 229999999ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    mock_tsf = 230000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 3u, 3600u, 3600u, 3600u, 0u, 0u, 0u);
    mock_tsf = 300000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 899999999ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    mock_tsf = 900000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 4u, 1800u, 1800u, 1800u, 0u, 0u, 0u);
    mock_tsf = 901000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 5u, 1800u, 1800u, 1800u, 0u, 0u, 0u);
    mock_tsf = 902000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 4u, 1800u, 1800u, 1800u, 0u, 0u, 0u);
    mock_tsf = 903000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    struct switch_a3_en0_stats stats;
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == 0 && stats.ra_dropped == 5u);
    return 0;
}

static uint32_t test_ra_withdrawals_and_cache_clear(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_RA_DEDUP, 1u);
    uint8_t buf[200];
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = build_ra_frame(buf, 1u, 1800u, 1800u, 1800u, 25u, 3u, 120u);
    mock_tsf = 10000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 49999999ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    pkt.length = build_ra_frame(buf, 1u, 0u, 1800u, 1800u, 0u, 0u, 0u);
    mock_tsf = 50000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 1u, 1800u, 1800u, 1800u, 25u, 3u, 120u);
    mock_tsf = 51000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 2u, 1800u, 0u, 1800u, 0u, 0u, 0u);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 2u, 1800u, 1800u, 0u, 0u, 0u, 0u);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 2u, 1800u, 1800u, 1800u, 24u, 1u, 0u);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 2u, 1800u, 1800u, 1800u, 25u, 3u, 0u);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 2u, 1800u, 1800u, 1800u, 31u, 2u, 0u);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 3u, 1800u, 1800u, 1800u, 0u, 0u, 0u);
    buf[54 + 16 + 1] = 0u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_ra_frame(buf, 1u, 1800u, 1800u, 1800u, 25u, 3u, 120u);
    mock_tsf = 52000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 51000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 52000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    switch_a3_en0_down();
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 53000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    struct switch_a3_en0_config cfg;
    switch_a3_memzero(&cfg, sizeof cfg);
    cfg.flags = SWITCH_A3_EN0_OFFLOAD_RA_DEDUP;
    cfg.ipv6_count = 0u;
    SWITCH_REQUIRE(switch_a3_en0_set(&cfg, sizeof cfg) == 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    return 0;
}

static uint32_t test_mdns_dedup_v4_and_v6(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_MDNS_DEDUP, 1u);
    uint8_t buf[220];
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 2u, 1u, 120u, '1', 1);
    mock_tsf = 10000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 49999999ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    mock_tsf = 50000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 2u, 1u, 120u, '2', 1);
    mock_tsf = 51000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_mdns_frame(buf, 1, peer_mac, 0x8400u, 0u, 1u, 0u, 300u, '1', 0);
    mock_tsf = 100000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    mock_tsf = 159999999ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    mock_tsf = 160000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    for (uint8_t i = 0; i < 17u; ++i) {
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, (uint8_t)('a' + i), 0);
        mock_tsf = 200000000ull + (uint64_t)i * 1000000ull;
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    }
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, 'a', 0);
    mock_tsf = 218000000ull;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, 'q', 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    struct switch_a3_en0_stats stats;
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == 0 && stats.mdns_dropped == 3u);
    return 0;
}

static uint32_t test_mdns_safety_forwards(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_MDNS_DEDUP, 1u);
    uint8_t buf[220];
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, 'z', 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 0);
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 0u, 'z', 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, 'z', 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    for (int iter = 0; iter < 2; ++iter) {
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x0000u, 0u, 1u, 0u, 120u, '1', 0);
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 1u, 1u, 0u, 120u, '2', 0);
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8600u, 0u, 1u, 0u, 120u, '3', 0);
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 29u, '4', 0);
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 0u, 1u, 0u, '5', 1);
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, '6', 0);
        buf[14 + 6] = 0x20u;
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
        pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, '7', 0);
        buf[34 + 8 + 12] = 0x40u;
        SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    }
    mock_clock_err = -35;
    pkt.length = build_mdns_frame(buf, 0, peer_mac, 0x8400u, 0u, 1u, 0u, 120u, '8', 0);
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1);
    return 0;
}

static uint32_t test_rx_filter_guards(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_ALL, 1u);
    uint8_t buf[96];
    build_ns_frame(buf, peer_mac, peer_ip6, my_ip6_0);
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = 78u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_other_dev) == 1 && !mock_sendpkt_calls);
    pkt.flags = 0x2000u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    pkt.flags = 0u;
    pkt.next = 1u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    pkt.next = 0u;
    pkt.link = 1u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    pkt.link = 0u;
    pkt.length = 53u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    return 0;
}

static void init_split_rx_pkt(uint8_t *raw_pkt, uint8_t *ctx, uint8_t *body, uint16_t len, uint16_t flags,
                              uint16_t lfragsz)
{
    switch_a3_memzero(raw_pkt, 96);
    switch_a3_memzero(ctx, 64);
    *(uint8_t **)(raw_pkt + 8) = body;
    switch_a3_wr16(raw_pkt + 12, len);
    switch_a3_wr16(raw_pkt + 14, flags);
    switch_a3_wr16(raw_pkt + 80, lfragsz);
    *(uint8_t **)(ctx + 4) = body;
    *(uint8_t **)(ctx + 20) = raw_pkt;
}

static uint32_t test_pktfetch_hook(void)
{
    static const uint8_t snap_prefix[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
    reset_env(SWITCH_A3_EN0_OFFLOAD_ALL, 1u);
    fake_key[14] = 8u;
    mock_pktfetch_key_out = fake_key;
    uint8_t raw_pkt[96] __attribute__((aligned(4)));
    uint8_t ctx[64] __attribute__((aligned(4)));
    uint8_t body[96];

    mock_pktfetch_orig_rc = 1;
    init_split_rx_pkt(raw_pkt, ctx, body, 64u, 0x2000u, 32u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 1);
    SWITCH_REQUIRE(mock_pktfetch_orig_calls == 1u);
    mock_pktfetch_orig_rc = 0;

    switch_a3_memzero(body, sizeof body);
    switch_a3_memcpy(body + 8, snap_prefix, 6);
    switch_a3_wr_be16(body + 14, 0x86ddu);
    body[16] = 0x60u;
    body[16 + 6] = 58u;
    body[16 + 40] = 135u;
    init_split_rx_pkt(raw_pkt, ctx, body, 57u, 0x2000u, 24u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 1);
    SWITCH_REQUIRE((*(uint32_t *)(raw_pkt + 24) & 0x30000u) == 0x30000u);

    body[16 + 40] = 134u;
    init_split_rx_pkt(raw_pkt, ctx, body, 57u, 0x2000u, 24u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 1);
    SWITCH_REQUIRE((*(uint32_t *)(raw_pkt + 24) & 0x30000u) == 0x30000u);

    switch_a3_memzero(body + 16, 48);
    body[16] = 0x60u;
    body[16 + 6] = 17u;
    body[16 + 24] = 0xffu;
    body[16 + 25] = 0x02u;
    body[16 + 39] = 0xfbu;
    body[16 + 42] = 0x14u;
    body[16 + 43] = 0xe9u;
    init_split_rx_pkt(raw_pkt, ctx, body, 60u, 0x2000u, 40u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 1);
    SWITCH_REQUIRE((*(uint32_t *)(raw_pkt + 24) & 0x30000u) == 0x30000u);

    switch_a3_memzero(body + 14, 48);
    switch_a3_wr_be16(body + 14, 0x0800u);
    body[16] = 0x45u;
    body[16 + 9] = 17u;
    wr_be32(body + 16 + 16, 0xe00000fbu);
    body[16 + 22] = 0x14u;
    body[16 + 23] = 0xe9u;
    init_split_rx_pkt(raw_pkt, ctx, body, 40u, 0x2000u, 40u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 1);
    SWITCH_REQUIRE((*(uint32_t *)(raw_pkt + 24) & 0x30000u) == 0x30000u);

    body[16 + 9] = 6u;
    init_split_rx_pkt(raw_pkt, ctx, body, 40u, 0x2000u, 40u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 0);
    SWITCH_REQUIRE((*(uint32_t *)(raw_pkt + 24) & 0x30000u) == 0x10000u);
    body[16 + 9] = 17u;
    body[16 + 23] = 0xeau;
    init_split_rx_pkt(raw_pkt, ctx, body, 40u, 0x2000u, 40u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 0);
    body[16 + 23] = 0xe9u;
    init_split_rx_pkt(raw_pkt, ctx, body, 40u, 0u, 0u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 0);
    init_split_rx_pkt(raw_pkt, ctx, body, 40u, 0x2000u, 40u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_other_bsscfg, NULL, ctx) == 0);

    struct switch_a3_en0_stats stats;
    SWITCH_REQUIRE(switch_a3_en0_get(&stats, sizeof stats) == 0 && stats.pktfetch_hits == 4u);
    return 0;
}

static __attribute__((noinline, noipa)) int call_rx_hook_asm(void *pfi, void *pkt, void *wl, void *dev,
                                                             uint32_t *out_r4, uint32_t *out_r8)
{
    register uint32_t r0_reg __asm__("r0") = (uint32_t)(uintptr_t)pfi;
    register uint32_t r1_reg __asm__("r1") = (uint32_t)(uintptr_t)pkt;
    register uint32_t r2_reg __asm__("r2") = (uint32_t)(uintptr_t)wl;
    register uint32_t r3_reg __asm__("r3") = (uint32_t)(uintptr_t)dev;
    __asm__ volatile("push.w {r4, r8}\n"
                     "mov r4, r2\n"
                     "mov r8, r3\n"
                     "bl switch_a3_en0_rx_hook\n"
                     "mov r2, r4\n"
                     "mov r3, r8\n"
                     "pop.w {r4, r8}\n"
                     : "+r"(r0_reg), "+r"(r1_reg), "+r"(r2_reg), "+r"(r3_reg)
                     :
                     : "ip", "lr", "cc", "memory");
    *out_r4 = r2_reg;
    *out_r8 = r3_reg;
    return (int)r0_reg;
}

static uint32_t test_rx_hook_trampoline(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_ALL, 1u);
    uint8_t buf[96];
    build_ns_frame(buf, peer_mac, peer_ip6, my_ip6_0);
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = 78u;
    uint32_t out_r4 = 0, out_r8 = 0;

    mock_pktfilter_orig_rc = 42;
    const int fwd = call_rx_hook_asm(fake_pfi, &pkt, fake_wl, fake_other_dev, &out_r4, &out_r8);
    SWITCH_REQUIRE(fwd == 42 && mock_pktfilter_orig_calls == 1u);
    SWITCH_REQUIRE(mock_pktfilter_last_pfi == fake_pfi && mock_pktfilter_last_pkt == &pkt);
    SWITCH_REQUIRE(out_r4 == (uint32_t)(uintptr_t)fake_wl && out_r8 == (uint32_t)(uintptr_t)fake_other_dev);

    mock_pktfilter_orig_calls = 0;
    const int warm = call_rx_hook_asm(fake_pfi, &pkt, fake_wl, fake_dev, &out_r4, &out_r8);
    SWITCH_REQUIRE(warm == 42 && mock_pktfilter_orig_calls == 1u && mock_sendpkt_calls == 0u);
    mock_pktfilter_orig_calls = 0;
    const int drp = call_rx_hook_asm(fake_pfi, &pkt, fake_wl, fake_dev, &out_r4, &out_r8);
    SWITCH_REQUIRE(drp == 0 && mock_pktfilter_orig_calls == 0u && mock_sendpkt_calls == 1u);
    SWITCH_REQUIRE(out_r4 == (uint32_t)(uintptr_t)fake_wl && out_r8 == (uint32_t)(uintptr_t)fake_dev);

    uint8_t tcp4[64];
    switch_a3_memzero(tcp4, sizeof tcp4);
    tcp4[0] = 0x02u;
    switch_a3_wr_be16(tcp4 + 12, 0x0800u);
    tcp4[14] = 0x45u;
    tcp4[23] = 6u;
    pkt.data = tcp4;
    pkt.length = 54u;
    pkt.flags = 0x2000u;
    mock_pktfilter_orig_calls = 0;
    const int fast = call_rx_hook_asm(fake_pfi, &pkt, fake_wl, fake_dev, &out_r4, &out_r8);
    SWITCH_REQUIRE(fast == 1 && mock_pktfilter_orig_calls == 0u);
    SWITCH_REQUIRE(out_r4 == (uint32_t)(uintptr_t)fake_wl && out_r8 == (uint32_t)(uintptr_t)fake_dev);

    reset_env(SWITCH_A3_EN0_OFFLOAD_ALL | SWITCH_A3_EN0_OFFLOAD_WOW, 1u);
    mock_pktfilter_orig_rc = 42;
    mock_pktfilter_orig_calls = 0;
    const int wow = call_rx_hook_asm(fake_pfi, &pkt, fake_wl, fake_dev, &out_r4, &out_r8);
    SWITCH_REQUIRE(wow == 42 && mock_pktfilter_orig_calls == 1u);
    return 0;
}

static uint32_t test_ndoe_disabled_and_empty_table(void)
{
    reset_env(SWITCH_A3_EN0_OFFLOAD_NDOE, 0u);
    uint8_t buf[96];
    build_ns_frame(buf, peer_mac, peer_ip6, my_ip6_0);
    struct switch_a3_tx_packet pkt;
    switch_a3_memzero(&pkt, sizeof pkt);
    pkt.data = buf;
    pkt.length = 78u;
    SWITCH_REQUIRE(switch_a3_en0_rx_filter(fake_pfi, &pkt, fake_wl, fake_dev) == 1 && !mock_sendpkt_calls);
    uint8_t raw_pkt[96] __attribute__((aligned(4))), ctx[64] __attribute__((aligned(4))), body[96];
    static const uint8_t snap_prefix[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
    switch_a3_memzero(body, sizeof body);
    switch_a3_memcpy(body, snap_prefix, 6);
    switch_a3_wr_be16(body + 6, 0x86ddu);
    body[8] = 0x60u;
    body[8 + 6] = 58u;
    body[8 + 40] = 135u;
    init_split_rx_pkt(raw_pkt, ctx, body, 49u, 0x2000u, 24u);
    SWITCH_REQUIRE(switch_a3_en0_pktfetch_hook(fake_wlc, fake_bsscfg, NULL, ctx) == 0);
    return 0;
}

void switch_control_test_run(void)
{
    uint32_t (*const tests[11])(void) = {
        test_iovar_config_and_stats,
        test_ndoe_solicited_ns,
        test_ndoe_dad_ns,
        test_ndoe_forwards_and_errors,
        test_ra_dedup_window_and_lru,
        test_ra_withdrawals_and_cache_clear,
        test_mdns_dedup_v4_and_v6,
        test_mdns_safety_forwards,
        test_rx_filter_guards,
        test_pktfetch_hook,
        test_rx_hook_trampoline,
    };
    for (unsigned i = 0; i < 11u; ++i)
        switch_control_test_results[i] = tests[i]();
    if (!switch_control_test_results[10])
        switch_control_test_results[10] = test_ndoe_disabled_and_empty_table();
    switch_control_test_done = 0x53574133u;
}
