// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WLAN_OFFLOAD_H
#define SWITCH_WLAN_OFFLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "SwitchWLANStation.h"
#include "../../kits/SwitchEndian/SwitchEndian.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SWLAN_ARP_HOSTIP_MAX
#define SWLAN_ARP_HOSTIP_MAX 8
#endif

#ifndef SWLAN_ND_HOSTIP_MAX
#define SWLAN_ND_HOSTIP_MAX 8
#endif

enum {
    SWLAN_ARP_OL_AGENT = 0x01u,
    SWLAN_ARP_OL_SNOOP = 0x02u,
    SWLAN_ARP_OL_HOST_AUTO_REPLY = 0x04u,
    SWLAN_ARP_OL_PEER_AUTO_REPLY = 0x08u,
    SWLAN_ARP_OL_AWAKE = 0x0Fu,
    SWLAN_ARP_OL_WOW = 0x09u,
};

enum {
    SWLAN_PKT_FILTER_TYPE_PATTERN = 0u,
    SWLAN_PKT_FILTER_MODE_BLACKLIST = 0u,
    SWLAN_PKT_FILTER_MODE_WHITELIST = 1u,
    SWLAN_PKT_FILTER_HEADER_SIZE = 20u,
    SWLAN_PKT_FILTER_ENABLE_SIZE = 8u,
    SWLAN_PKT_FILTER_MAX_PATTERN = 58u,
    SWLAN_PKT_FILTER_MAX_BUF = 20u + 2u * 58u,
    SWLAN_PKT_FILTER_AWAKE_COUNT = 11u,
    // Firmware wowl_activate reserves filter IDs 128..255.
    SWLAN_PKT_FILTER_WOWL_MIN_ID = 128u,
};

enum {
    SWLAN_PKT_FILTER_ID_LLDP = 1u,
    SWLAN_PKT_FILTER_ID_IPX = 2u,
    SWLAN_PKT_FILTER_ID_WOL = 3u,
    SWLAN_PKT_FILTER_ID_CTP = 4u,
    SWLAN_PKT_FILTER_ID_NETBIOS_DGM = 5u,
    SWLAN_PKT_FILTER_ID_NETBIOS_NS = 6u,
    SWLAN_PKT_FILTER_ID_LLMNR_V4 = 7u,
    SWLAN_PKT_FILTER_ID_LLMNR_V6 = 8u,
    SWLAN_PKT_FILTER_ID_WSD_V4 = 9u,
    SWLAN_PKT_FILTER_ID_WSD_V6 = 10u,
    SWLAN_PKT_FILTER_ID_DROPBOX_LSP = 11u,
};

enum {
    SWLAN_WOWL_NET = 0x00000002u,
    SWLAN_WOWL_DEFAULT_MASK = 0x00000017u,
    SWLAN_WOWL_BASE_MASK = 0x0000001Fu,
    SWLAN_WOWL_GTK_FAILURE = 0x00000400u,
    SWLAN_WOWL_TCPKEEP_TIME = 0x00020000u,
    SWLAN_WOWL_TCPKEEP_DATA = 0x00100000u,
    SWLAN_WOWL_VALID_MASK = 0x0012041Fu,
};

enum {
    SWLAN_WOWL_PATTERN_MAX_COUNT = 8u,
    SWLAN_WOWL_PATTERN_MAX_LEN = 128u,
    SWLAN_WOWL_PATTERN_MAX_MASK = 16u,
    SWLAN_WOWL_PATTERN_HDR_SIZE = 28u,
    SWLAN_WOWL_PATTERN_MAX_BODY = 172u,
    SWLAN_WOWL_PATTERN_MAX_WIRE = 176u,
    SWLAN_WOWL_PATTERN_CLR_WIRE = 4u,
};

enum {
    SWLAN_MKEEP_ALIVE_VERSION = 1u,
    SWLAN_MKEEP_ALIVE_SIZE = 11u,
    SWLAN_MKEEP_ALIVE_SLOT = 0u,
    SWLAN_MKEEP_ALIVE_PERIOD_MS = 30000u,
    SWLAN_MKEEP_ALIVE_WOW_PERIOD_MS = 110000u,
    SWLAN_MKEEP_ALIVE_SLOT_COUNT = 4u,
    SWLAN_MKEEP_ALIVE_OFFLOAD_FIRST = 1u,
    SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT = 3u,
    SWLAN_MKEEP_ALIVE_MIN_PERIOD_MS = 300u,
    SWLAN_MKEEP_ALIVE_MAX_FRAME = 128u,
    SWLAN_MKEEP_ALIVE_MAX_BUF = SWLAN_MKEEP_ALIVE_SIZE + SWLAN_MKEEP_ALIVE_MAX_FRAME,
};

enum {
    SWLAN_BCN_LI_BCN_AWAKE = 0u,
    SWLAN_BCN_LI_DTIM_AWAKE = 1u,
    SWLAN_BCN_LI_DTIM_WOW = 3u,
};

enum {
    SWLAN_TCPKA_CONN_ADD_SIZE = 116u,
    SWLAN_TCPKA_CONN_ENABLE_SIZE = 20u,
    SWLAN_TCPKA_WAKE_CAUSE_SIZE = 8u,
    SWLAN_TCPKA_MAX_PAYLOAD = 64u,
    SWLAN_TCPKA_TH_ACK = 0x0010u,
    SWLAN_TCPKA_MIN_ACK_GRACE_SEC = 5u,
    SWLAN_TCPKA_WAKE_NONE = 0u,
    SWLAN_TCPKA_WAKE_RX_DATA = 1u,
    SWLAN_TCPKA_WAKE_RX_RST = 2u,
    SWLAN_TCPKA_WAKE_TIMEOUT = 4u,
};

enum {
    SWLAN_TCPKA_RST_IMMEDIATE = -2,
};

struct __attribute__((packed)) swlan_mkeep_alive_pkt {
    uint16_t version;
    uint16_t length;
    uint32_t period_msec;
    uint16_t len_bytes;
    uint8_t keep_alive_id;
};

struct __attribute__((packed)) swlan_tcpka_conn_add {
    uint32_t reserved;
    uint16_t interval;
    uint16_t retry_interval;
    uint8_t dst_mac[6];
    uint8_t src_ip[4];
    uint8_t dst_ip[4];
    uint16_t ipid;
    uint16_t src_port;
    uint16_t dst_port;
    uint8_t ip_ttl;
    uint8_t pad[3];
    uint32_t seq;
    uint32_t ack;
    uint32_t tcpka_payload_len;
    uint16_t tcp_flags;
    uint16_t tcp_win;
    uint8_t tcpka_payload[SWLAN_TCPKA_MAX_PAYLOAD];
    int32_t rst_delay;
};

struct __attribute__((packed)) swlan_tcpka_conn_enable {
    uint32_t sess_id;
    uint32_t enable;
    uint16_t ipid;
    uint16_t pad;
    uint32_t seq;
    uint32_t ack;
};

struct __attribute__((packed)) swlan_tcpka_wake_cause {
    uint32_t sess_id;
    uint32_t cause;
};

#ifdef __cplusplus
static_assert(sizeof(struct swlan_mkeep_alive_pkt) == SWLAN_MKEEP_ALIVE_SIZE, "swlan_mkeep_alive_pkt must be 11 bytes");
static_assert(sizeof(struct swlan_tcpka_conn_add) == SWLAN_TCPKA_CONN_ADD_SIZE,
              "swlan_tcpka_conn_add must be 116 bytes");
static_assert(sizeof(struct swlan_tcpka_conn_enable) == SWLAN_TCPKA_CONN_ENABLE_SIZE,
              "swlan_tcpka_conn_enable must be 20 bytes");
static_assert(sizeof(struct swlan_tcpka_wake_cause) == SWLAN_TCPKA_WAKE_CAUSE_SIZE,
              "swlan_tcpka_wake_cause must be 8 bytes");
#else
_Static_assert(sizeof(struct swlan_mkeep_alive_pkt) == SWLAN_MKEEP_ALIVE_SIZE,
               "swlan_mkeep_alive_pkt must be 11 bytes");
_Static_assert(sizeof(struct swlan_tcpka_conn_add) == SWLAN_TCPKA_CONN_ADD_SIZE,
               "swlan_tcpka_conn_add must be 116 bytes");
_Static_assert(sizeof(struct swlan_tcpka_conn_enable) == SWLAN_TCPKA_CONN_ENABLE_SIZE,
               "swlan_tcpka_conn_enable must be 20 bytes");
_Static_assert(sizeof(struct swlan_tcpka_wake_cause) == SWLAN_TCPKA_WAKE_CAUSE_SIZE,
               "swlan_tcpka_wake_cause must be 8 bytes");
#endif

struct swlan_pkt_filter_spec {
    uint32_t id;
    uint32_t type;
    uint32_t negate_match;
    int32_t offset;
    uint32_t size_bytes;
    const uint8_t *mask;
    const uint8_t *pattern;
};

static inline bool swlan_cap_has(const uint8_t *cap, size_t cap_len, const char *token)
{
    if (!cap || !token)
        return false;
    const size_t tlen = strlen(token);
    if (!tlen)
        return false;
    size_t i = 0;
    while (i < cap_len && cap[i]) {
        while (i < cap_len && cap[i] == ' ')
            ++i;
        const size_t start = i;
        while (i < cap_len && cap[i] && cap[i] != ' ')
            ++i;
        if (i - start == tlen && memcmp(cap + start, token, tlen) == 0)
            return true;
    }
    return false;
}

static inline bool swlan_arp_ipv4_usable(uint32_t ip_be)
{
    const uint32_t host = switch_be32(&ip_be);
    const uint8_t first = (uint8_t)(host >> 24);
    return host != 0u && first != 127u && first < 224u;
}

static inline bool swlan_arp_ipv4_append(uint32_t ip_be, uint32_t *out_be, unsigned *count, unsigned max_out)
{
    if (!out_be || !count || !swlan_arp_ipv4_usable(ip_be))
        return false;
    const unsigned cap = max_out < SWLAN_ARP_HOSTIP_MAX ? max_out : (unsigned)SWLAN_ARP_HOSTIP_MAX;
    if (*count >= cap)
        return false;
    for (unsigned i = 0; i < *count; ++i) {
        if (out_be[i] == ip_be)
            return false;
    }
    out_be[(*count)++] = ip_be;
    return true;
}

static inline unsigned swlan_arp_filter_ipv4(const uint32_t *in_be, size_t in_count, uint32_t *out_be, size_t max_out)
{
    if (!in_be || !out_be || !max_out)
        return 0u;
    const unsigned cap = max_out < SWLAN_ARP_HOSTIP_MAX ? (unsigned)max_out : (unsigned)SWLAN_ARP_HOSTIP_MAX;
    unsigned count = 0u;
    for (size_t i = 0; i < in_count && count < cap; ++i)
        swlan_arp_ipv4_append(in_be[i], out_be, &count, cap);
    return count;
}

static inline bool swlan_arp_ipv4_equal(const uint32_t *a, unsigned a_count, const uint32_t *b, unsigned b_count)
{
    return a_count == b_count && (!a_count || memcmp(a, b, (size_t)a_count * sizeof(*a)) == 0);
}

static inline bool swlan_nd_ipv6_usable(const uint8_t ip[16])
{
    if (!ip || ip[0] == 0xFFu)
        return false;
    uint8_t prefix_or = 0u;
    for (size_t i = 0; i < 15u; ++i)
        prefix_or |= ip[i];
    return !(prefix_or == 0u && ip[15] <= 1u);
}

static inline bool swlan_nd_ipv6_is_link_local(const uint8_t ip[16])
{
    return ip && ip[0] == 0xFEu && (ip[1] & 0xC0u) == 0x80u;
}

static inline bool swlan_nd_ipv6_bytes_equal(const uint8_t a[16], const uint8_t b[16])
{
    return memcmp(a, b, 16u) == 0;
}

static inline bool swlan_nd_ipv6_append(const uint8_t ip[16], uint8_t (*out)[16], unsigned *count, unsigned max_out)
{
    if (!out || !count || !swlan_nd_ipv6_usable(ip))
        return false;
    const unsigned cap = max_out < SWLAN_ND_HOSTIP_MAX ? max_out : (unsigned)SWLAN_ND_HOSTIP_MAX;
    if (*count >= cap)
        return false;
    for (unsigned i = 0; i < *count; ++i) {
        if (memcmp(out[i], ip, 16u) == 0)
            return false;
    }
    memcpy(out[(*count)++], ip, 16u);
    return true;
}

static inline unsigned swlan_nd_ipv6_prioritize(const uint8_t (*in)[16], const bool *deprecated, size_t in_count,
                                                uint8_t (*out)[16], size_t max_out)
{
    if (!in || !out || !max_out || !in_count)
        return 0u;
    const unsigned cap = max_out < SWLAN_ND_HOSTIP_MAX ? (unsigned)max_out : (unsigned)SWLAN_ND_HOSTIP_MAX;
    unsigned count = 0u;
    for (unsigned tier = 0u; tier < 3u && count < cap; ++tier) {
        for (size_t i = 0; i < in_count && count < cap; ++i) {
            const bool dep = deprecated ? deprecated[i] : false;
            const unsigned entry_tier = dep ? 2u : (swlan_nd_ipv6_is_link_local(in[i]) ? 0u : 1u);
            if (entry_tier == tier)
                swlan_nd_ipv6_append(in[i], out, &count, cap);
        }
    }
    return count;
}

static inline bool swlan_nd_ipv6_equal(const uint8_t (*a)[16], unsigned a_count, const uint8_t (*b)[16],
                                       unsigned b_count)
{
    if (a_count != b_count)
        return false;
    if (a_count == 0u)
        return true;
    return a && b && memcmp(a, b, (size_t)a_count * 16u) == 0;
}

static inline size_t swlan_pkt_filter_add_size(size_t size_bytes)
{
    return (size_t)SWLAN_PKT_FILTER_HEADER_SIZE + 2u * size_bytes;
}

static inline size_t swlan_pkt_filter_add_encode(const struct swlan_pkt_filter_spec *spec, uint8_t *out, size_t out_cap)
{
    if (!spec || !out || !spec->id || spec->id >= SWLAN_PKT_FILTER_WOWL_MIN_ID)
        return 0u;
    if (!spec->size_bytes || !spec->mask || !spec->pattern)
        return 0u;
    const size_t n = spec->size_bytes;
    if (n > (SIZE_MAX - SWLAN_PKT_FILTER_HEADER_SIZE) / 2u)
        return 0u;
    const size_t encoded_size = swlan_pkt_filter_add_size(n);
    if (encoded_size > out_cap)
        return 0u;
    switch_put_le32(out + 0, spec->id);
    switch_put_le32(out + 4, spec->type);
    switch_put_le32(out + 8, spec->negate_match);
    switch_put_le32(out + 12, (uint32_t)spec->offset);
    switch_put_le32(out + 16, spec->size_bytes);
    memcpy(out + SWLAN_PKT_FILTER_HEADER_SIZE, spec->mask, n);
    memcpy(out + SWLAN_PKT_FILTER_HEADER_SIZE + n, spec->pattern, n);
    return encoded_size;
}

static inline size_t swlan_pkt_filter_enable_encode(uint8_t out[SWLAN_PKT_FILTER_ENABLE_SIZE], uint32_t id, bool enable)
{
    switch_put_le32(out + 0, id);
    switch_put_le32(out + 4, enable ? 1u : 0u);
    return SWLAN_PKT_FILTER_ENABLE_SIZE;
}

static inline uint32_t swlan_pkt_filter_awake_id(unsigned index)
{
    return index < SWLAN_PKT_FILTER_AWAKE_COUNT ? index + 1u : 0u;
}

static inline size_t swlan_pkt_filter_encode_udp(uint32_t id, const uint8_t dst_mac[6], bool ipv6, uint16_t dst_port,
                                                 uint8_t *out, size_t out_cap, uint32_t *out_id)
{
    uint8_t mask[58];
    uint8_t pattern[58];
    const size_t size = ipv6 ? 58u : 38u;
    memset(mask, 0, size);
    memset(pattern, 0, size);
    memset(mask, 0xFF, 6u);
    memcpy(pattern, dst_mac, 6u);
    mask[12] = 0xFFu;
    mask[13] = 0xFFu;
    switch_put_be16(pattern + 12, ipv6 ? 0x86DDu : 0x0800u);
    if (!ipv6) {
        mask[14] = 0xFFu;
        pattern[14] = 0x45u;
    }
    const size_t proto_off = ipv6 ? 20u : 23u;
    const size_t port_off = ipv6 ? 56u : 36u;
    mask[proto_off] = 0xFFu;
    pattern[proto_off] = 17u;
    mask[port_off] = 0xFFu;
    mask[port_off + 1u] = 0xFFu;
    switch_put_be16(pattern + port_off, dst_port);

    const struct swlan_pkt_filter_spec spec = {
        id, SWLAN_PKT_FILTER_TYPE_PATTERN, 0u, 0, (uint32_t)size, mask, pattern,
    };
    if (out_id)
        *out_id = id;
    return swlan_pkt_filter_add_encode(&spec, out, out_cap);
}

static inline size_t swlan_pkt_filter_awake_encode(unsigned index, uint8_t *out, size_t out_cap, uint32_t *out_id)
{
    static const uint8_t kEthTypeMask[2] = {0xFFu, 0xFFu};
    static const uint8_t kEthTypes[4][2] = {
        {0x88u, 0xCCu},  // LLDP
        {0x81u, 0x37u},  // IPX/NetWare
        {0x08u, 0x42u},  // Raw Wake-on-LAN
        {0x90u, 0x00u},  // Ethernet CTP/Loopback
    };

    struct swlan_udp_filter_row {
        uint32_t id;
        uint8_t mac[6];
        bool ipv6;
        uint16_t port;
    };
    static const struct swlan_udp_filter_row kUdpRows[7] = {
        {SWLAN_PKT_FILTER_ID_NETBIOS_DGM, {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}, false, 138u},
        {SWLAN_PKT_FILTER_ID_NETBIOS_NS, {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}, false, 137u},
        {SWLAN_PKT_FILTER_ID_LLMNR_V4, {0x01u, 0x00u, 0x5Eu, 0x00u, 0x00u, 0xFCu}, false, 5355u},
        {SWLAN_PKT_FILTER_ID_LLMNR_V6, {0x33u, 0x33u, 0x00u, 0x01u, 0x00u, 0x03u}, true, 5355u},
        {SWLAN_PKT_FILTER_ID_WSD_V4, {0x01u, 0x00u, 0x5Eu, 0x7Fu, 0xFFu, 0xFAu}, false, 3702u},
        {SWLAN_PKT_FILTER_ID_WSD_V6, {0x33u, 0x33u, 0x00u, 0x00u, 0x00u, 0x0Cu}, true, 3702u},
        {SWLAN_PKT_FILTER_ID_DROPBOX_LSP, {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu}, false, 17500u},
    };

    if (index < 4u) {
        const struct swlan_pkt_filter_spec spec = {
            swlan_pkt_filter_awake_id(index), SWLAN_PKT_FILTER_TYPE_PATTERN, 0u, 12, 2u, kEthTypeMask, kEthTypes[index],
        };
        if (out_id)
            *out_id = spec.id;
        return swlan_pkt_filter_add_encode(&spec, out, out_cap);
    }
    if (index < SWLAN_PKT_FILTER_AWAKE_COUNT) {
        const struct swlan_udp_filter_row *r = &kUdpRows[index - 4u];
        return swlan_pkt_filter_encode_udp(r->id, r->mac, r->ipv6, r->port, out, out_cap, out_id);
    }

    if (out_id)
        *out_id = 0u;
    return 0u;
}

static inline uint32_t swlan_wowl_mask(uint32_t requested_flags, bool secured)
{
    uint32_t mask = requested_flags & SWLAN_WOWL_BASE_MASK;
    if (!mask)
        mask = SWLAN_WOWL_DEFAULT_MASK;
    if (secured)
        mask |= SWLAN_WOWL_GTK_FAILURE;
    return mask & SWLAN_WOWL_VALID_MASK;
}

static inline size_t swlan_wowl_pattern_clr_encode(uint8_t out[SWLAN_WOWL_PATTERN_CLR_WIRE])
{
    if (!out)
        return 0u;
    memcpy(out, "clr", SWLAN_WOWL_PATTERN_CLR_WIRE);
    return SWLAN_WOWL_PATTERN_CLR_WIRE;
}

static inline size_t swlan_wowl_pattern_add_encode(uint32_t id, uint32_t offset, const uint8_t *pattern, uint32_t len,
                                                   uint8_t *out, size_t out_cap)
{
    if (!pattern || !out || len == 0u || len > SWLAN_WOWL_PATTERN_MAX_LEN)
        return 0u;
    const uint32_t masksize = (len + 7u) / 8u;
    const uint32_t patternoffset = SWLAN_WOWL_PATTERN_HDR_SIZE + masksize;
    const size_t wire_len = 4u + (size_t)patternoffset + (size_t)len;
    if (wire_len > out_cap)
        return 0u;
    memcpy(out, "add", 4u);
    switch_put_le32(out + 4u, masksize);
    switch_put_le32(out + 8u, offset);
    switch_put_le32(out + 12u, patternoffset);
    switch_put_le32(out + 16u, len);
    switch_put_le32(out + 20u, id);
    switch_put_le32(out + 24u, 0u);
    switch_put_le32(out + 28u, 0u);
    const uint32_t full_bytes = len / 8u;
    const uint32_t rem_bits = len & 7u;
    memset(out + 4u + SWLAN_WOWL_PATTERN_HDR_SIZE, 0xFF, full_bytes);
    if (rem_bits)
        out[4u + SWLAN_WOWL_PATTERN_HDR_SIZE + full_bytes] = (uint8_t)((1u << rem_bits) - 1u);
    memcpy(out + 4u + patternoffset, pattern, len);
    return wire_len;
}

static inline void swlan_mkeep_alive_put_hdr(uint8_t out[SWLAN_MKEEP_ALIVE_SIZE], uint8_t keep_alive_id,
                                             uint32_t period_msec, uint16_t eth_len)
{
    switch_put_le16(out + 0, SWLAN_MKEEP_ALIVE_VERSION);
    switch_put_le16(out + 2, (uint16_t)(SWLAN_MKEEP_ALIVE_SIZE + eth_len));
    switch_put_le32(out + 4, period_msec);
    switch_put_le16(out + 8, eth_len);
    out[10] = keep_alive_id;
}

static inline size_t swlan_mkeep_alive_null_encode(uint8_t out[SWLAN_MKEEP_ALIVE_SIZE], uint8_t keep_alive_id,
                                                   uint32_t period_msec)
{
    swlan_mkeep_alive_put_hdr(out, keep_alive_id, period_msec, 0u);
    return SWLAN_MKEEP_ALIVE_SIZE;
}

static inline size_t swlan_mkeep_alive_frame_encode(uint8_t *out, size_t out_cap, uint8_t keep_alive_id,
                                                    uint32_t period_msec, const uint8_t *eth, size_t eth_len)
{
    if (!out || keep_alive_id >= SWLAN_MKEEP_ALIVE_SLOT_COUNT)
        return 0u;
    if (period_msec == 0u) {
        if (out_cap < SWLAN_MKEEP_ALIVE_SIZE)
            return 0u;
        return swlan_mkeep_alive_null_encode(out, keep_alive_id, 0u);
    }
    if (period_msec < SWLAN_MKEEP_ALIVE_MIN_PERIOD_MS || !eth || eth_len < 14u || eth_len > SWLAN_MKEEP_ALIVE_MAX_FRAME)
        return 0u;
    const size_t encoded_size = SWLAN_MKEEP_ALIVE_SIZE + eth_len;
    if (out_cap < encoded_size)
        return 0u;
    swlan_mkeep_alive_put_hdr(out, keep_alive_id, period_msec, (uint16_t)eth_len);
    memcpy(out + SWLAN_MKEEP_ALIVE_SIZE, eth, eth_len);
    return encoded_size;
}

static inline size_t swlan_keepalive_frame_build_eth(uint8_t *out_eth, size_t out_cap, const uint8_t dst_mac[6],
                                                     const uint8_t src_mac[6], uint16_t ethertype,
                                                     const uint8_t *ip_pkt, size_t ip_len)
{
    if (!out_eth || !dst_mac || !src_mac || !ip_pkt || ip_len == 0u || ip_len > SWLAN_MKEEP_ALIVE_MAX_FRAME - 14u)
        return 0u;
    const size_t frame_len = 14u + ip_len;
    if (out_cap < frame_len)
        return 0u;
    memcpy(out_eth, dst_mac, 6u);
    memcpy(out_eth + 6u, src_mac, 6u);
    switch_put_be16(out_eth + 12u, ethertype);
    memcpy(out_eth + 14u, ip_pkt, ip_len);
    return frame_len;
}

// Both xnu-10063 and xnu-12377 tcp_fill_keepalive_offload_frames store t_keepidle and t_keepintvl
// in TCP_RETRANSHZ (1000 Hz / ms) ticks without dividing by TCP_RETRANSHZ.
static inline uint16_t swlan_tcpka_xnu_ticks_to_sec(uint16_t ticks_ms)
{
    return ticks_ms == 0u ? 0u : (uint16_t)(((uint32_t)ticks_ms + 999u) / 1000u);
}

static inline bool swlan_tcpka_parse_ipv4_probe(const uint8_t *ip, size_t ip_len, const uint8_t dst_mac[6],
                                                uint16_t xnu_interval_ms, uint16_t xnu_keep_retry_ms, uint8_t keep_cnt,
                                                struct swlan_tcp_keepalive *out)
{
    if (!ip || !dst_mac || !out || ip_len < 40u)
        return false;
    if (((unsigned)dst_mac[0] | dst_mac[1] | dst_mac[2] | dst_mac[3] | dst_mac[4] | dst_mac[5]) == 0u)
        return false;
    if ((ip[0] >> 4) != 4u || ip[9] != 6u)
        return false;
    const size_t ihl = (size_t)(ip[0] & 0x0Fu) * 4u;
    if (ihl < 20u || ip_len < ihl + 20u)
        return false;

    const uint8_t *tcp = ip + ihl;
    const uint16_t src_port = switch_be16(tcp + 0u);
    const uint16_t dst_port = switch_be16(tcp + 2u);
    if (src_port == 0u || dst_port == 0u || switch_be32(ip + 12u) == 0u || switch_be32(ip + 16u) == 0u)
        return false;

    const uint16_t interval_sec = swlan_tcpka_xnu_ticks_to_sec(xnu_interval_ms);
    if (interval_sec == 0u)
        return false;
    const uint16_t retry_step_sec = swlan_tcpka_xnu_ticks_to_sec(xnu_keep_retry_ms);
    uint16_t retry_total_sec = 0u;
    if (retry_step_sec > 0u) {
        const uint32_t retries = keep_cnt ? (uint32_t)keep_cnt : 1u;
        const uint32_t retry_sec = (uint32_t)interval_sec + retries * (uint32_t)retry_step_sec;
        retry_total_sec = retry_sec > 0xFFFFu ? (uint16_t)0xFFFFu : (uint16_t)retry_sec;
    }

    memcpy(out->dst_mac, dst_mac, 6u);
    memcpy(out->src_ip, ip + 12u, 4u);
    memcpy(out->dst_ip, ip + 16u, 4u);
    out->src_port = src_port;
    out->dst_port = dst_port;
    out->ipid = switch_be16(ip + 4u);
    out->tcp_win = switch_be16(tcp + 14u);
    out->tcp_flags = (uint16_t)(tcp[13] & 0x3Fu);
    if (out->tcp_flags == 0u)
        out->tcp_flags = SWLAN_TCPKA_TH_ACK;
    out->interval_sec = interval_sec;
    out->retry_interval_sec = retry_total_sec;
    out->ip_ttl = ip[8];
    out->pad = 0u;
    // XNU tcp_make_keepalive_frame(is_probe=TRUE) sets th_seq = htonl(snd_una - 1); BCM4356A3
    // tcpka_build_pkt transmits seq - 1 when payload_len == 0 and replies to peer probes with seq.
    out->seq = switch_be32(tcp + 4u) + 1u;
    out->ack = switch_be32(tcp + 8u);
    return true;
}

static inline size_t swlan_tcpka_conn_add_encode(const struct swlan_tcp_keepalive *ka, uint8_t *out, size_t out_cap)
{
    if (!ka || !out || out_cap < SWLAN_TCPKA_CONN_ADD_SIZE || ka->src_port == 0u || ka->dst_port == 0u)
        return 0u;
    if (((unsigned)ka->dst_mac[0] | ka->dst_mac[1] | ka->dst_mac[2] | ka->dst_mac[3] | ka->dst_mac[4] |
         ka->dst_mac[5]) == 0u ||
        switch_le32(ka->src_ip) == 0u || switch_le32(ka->dst_ip) == 0u)
        return 0u;

    // Firmware fires periodic probes when cnt == interval (interval + 1 s) and skips TX when 0.
    uint16_t wire_interval = 0u;
    if (ka->interval_sec > 0u)
        wire_interval = ka->interval_sec > 1u ? (uint16_t)(ka->interval_sec - 1u) : 1u;

    // Firmware increments retry_cnt from enable and resets it only on matching RX ACK, so a non-zero
    // retry_interval must exceed wire_interval to avoid timing out before the first probe is sent.
    uint16_t wire_retry = 0u;
    if (ka->retry_interval_sec > 0u) {
        uint32_t retry = ka->retry_interval_sec > 1u ? (uint32_t)ka->retry_interval_sec - 1u : 1u;
        if (wire_interval > 0u) {
            const uint32_t min_retry = (uint32_t)wire_interval + SWLAN_TCPKA_MIN_ACK_GRACE_SEC;
            if (retry < min_retry)
                retry = min_retry;
        }
        wire_retry = retry > 0xFFFFu ? (uint16_t)0xFFFFu : (uint16_t)retry;
    }

    memset(out, 0, SWLAN_TCPKA_CONN_ADD_SIZE);
    switch_put_le16(out + 0x04u, wire_interval);
    switch_put_le16(out + 0x06u, wire_retry);
    memcpy(out + 0x08u, ka->dst_mac, 6u);
    memcpy(out + 0x0Eu, ka->src_ip, 4u);
    memcpy(out + 0x12u, ka->dst_ip, 4u);
    switch_put_le16(out + 0x16u, ka->ipid);
    switch_put_le16(out + 0x18u, ka->src_port);
    switch_put_le16(out + 0x1Au, ka->dst_port);
    out[0x1Cu] = ka->ip_ttl;
    switch_put_le32(out + 0x20u, ka->seq);
    switch_put_le32(out + 0x24u, ka->ack);
    // Keep payload_len == 0: avoids the stock firmware session-list head bug and sends RFC 1122 probes.
    const uint16_t flags = (uint16_t)(ka->tcp_flags & 0x003Fu);
    switch_put_le16(out + 0x2Cu, flags ? flags : SWLAN_TCPKA_TH_ACK);
    switch_put_le16(out + 0x2Eu, ka->tcp_win);
    switch_put_le32(out + 0x70u, (uint32_t)(int32_t)SWLAN_TCPKA_RST_IMMEDIATE);
    return SWLAN_TCPKA_CONN_ADD_SIZE;
}

static inline size_t swlan_tcpka_conn_enable_encode(uint32_t sess_id, bool enable, uint8_t *out, size_t out_cap)
{
    if (!out || out_cap < SWLAN_TCPKA_CONN_ENABLE_SIZE || sess_id == 0u || sess_id > SWLAN_TCPKA_MAX_SESSIONS)
        return 0u;
    memset(out, 0, SWLAN_TCPKA_CONN_ENABLE_SIZE);
    switch_put_le32(out + 0x00u, sess_id);
    switch_put_le32(out + 0x04u, enable ? 1u : 0u);
    return SWLAN_TCPKA_CONN_ENABLE_SIZE;
}

static inline bool swlan_tcpka_wake_cause_decode(const uint8_t *buf, size_t len, uint32_t *out_sess_id,
                                                 uint32_t *out_cause)
{
    if (!buf || len < SWLAN_TCPKA_WAKE_CAUSE_SIZE || !out_sess_id || !out_cause)
        return false;
    *out_sess_id = switch_le32(buf + 0u);
    *out_cause = switch_le32(buf + 4u);
    return true;
}

#ifdef __cplusplus
}
#endif

#endif
