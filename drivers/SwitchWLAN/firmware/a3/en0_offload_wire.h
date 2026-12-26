/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_EN0_OFFLOAD_WIRE_H
#define SWITCH_A3_EN0_OFFLOAD_WIRE_H

#include <stddef.h>
#include <stdint.h>

#define SWITCH_A3_EN0_IOVAR    "switch_en0_offload"
#define SWITCH_A3_EN0_IPV6_MAX 8u

enum {
    SWITCH_A3_EN0_OFFLOAD_NDOE = 1u << 0,
    SWITCH_A3_EN0_OFFLOAD_RA_DEDUP = 1u << 1,
    SWITCH_A3_EN0_OFFLOAD_MDNS_DEDUP = 1u << 2,
    SWITCH_A3_EN0_OFFLOAD_WOW = 1u << 3,
    SWITCH_A3_EN0_OFFLOAD_ALL = 0x7u,
    SWITCH_A3_EN0_OFFLOAD_VALID = 0xFu,
};

struct switch_a3_en0_config {
    uint32_t flags;
    uint32_t ipv6_count;
    uint8_t ipv6[SWITCH_A3_EN0_IPV6_MAX][16];
};

struct switch_a3_en0_stats {
    uint32_t flags, ipv6_count, ns_replied, ra_dropped, mdns_dropped, pktfetch_hits;
};

#ifdef __cplusplus
#define SWITCH_A3_EN0_ASSERT static_assert
#else
#define SWITCH_A3_EN0_ASSERT _Static_assert
#endif
SWITCH_A3_EN0_ASSERT(sizeof(struct switch_a3_en0_config) == 136, "A3 en0_config wire size");
SWITCH_A3_EN0_ASSERT(sizeof(struct switch_a3_en0_stats) == 24, "A3 en0_stats wire size");
#undef SWITCH_A3_EN0_ASSERT

#endif
