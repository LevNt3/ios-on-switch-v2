/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_AWDL_FULLMAC_WIRE_H
#define SWITCH_A3_AWDL_FULLMAC_WIRE_H

#include <stddef.h>
#include <stdint.h>

#define SWITCH_A3_AWDL_IOVAR         "switch_awdl_fm"
#define SWITCH_A3_AWDL_CFG_MAGIC     0x46415753u
#define SWITCH_A3_AWDL_CFG_VERSION   1u
#define SWITCH_A3_AWDL_EVENT_MAGIC   0x45415753u
#define SWITCH_A3_AWDL_EVENT_VERSION 1u
#define SWITCH_A3_AWDL_MAX_SVCS      1024u
#define SWITCH_A3_AWDL_MAX_ARPA      80u
#define SWITCH_A3_AWDL_SLOTS         16u

enum {
    SWITCH_A3_AWDL_OP_STOP = 0,
    SWITCH_A3_AWDL_OP_CONFIGURE = 1,
    SWITCH_A3_AWDL_OP_UPDATE_TLVS = 2,
    SWITCH_A3_AWDL_OP_SET_WAKE = 3,
    SWITCH_A3_AWDL_OP_SET_COEX = 4,
};

enum {
    SWITCH_A3_AWDL_EVT_PEER_UP = 1,
    SWITCH_A3_AWDL_EVT_PEER_DOWN = 2,
    SWITCH_A3_AWDL_EVT_ROLE_CHANGED = 3,
};

enum {
    SWITCH_A3_AWDL_CFG_SUPPRESS_KA = 1u << 0,
    SWITCH_A3_AWDL_CFG_HAS_BLOOM = 1u << 1,
    SWITCH_A3_AWDL_CFG_HAS_ARPA = 1u << 2,
    SWITCH_A3_AWDL_CFG_WAKE_ON_AWDL = 1u << 3,
    SWITCH_A3_AWDL_CFG_RESET_PEERS = 1u << 4,
    SWITCH_A3_AWDL_CFG_UNASSOC = 1u << 5,
    SWITCH_A3_AWDL_CFG_BT_ACTIVE = 1u << 6,
};

struct switch_a3_awdl_chan {
    uint8_t number;
    uint8_t opclass;
};

struct switch_a3_awdl_cfg {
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
    uint8_t service_tlvs[SWITCH_A3_AWDL_MAX_SVCS];
};

struct switch_a3_awdl_status {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t active;
    uint8_t role;
    uint8_t peer_count;
    uint8_t wake_armed;
    uint8_t root[6];
    uint8_t parent[6];
    uint32_t root_metric;
    uint32_t root_counter;
    uint32_t hops;
    uint32_t resyncs;
    uint32_t psf_tx;
    uint32_t mif_tx;
    uint32_t af_rx;
    uint32_t af_filtered;
    uint32_t af_forwarded;
    uint32_t wake_events;
    uint64_t base_tsf;
    uint16_t base_seq;
    uint16_t pad;
    uint32_t reserved;
};

struct switch_a3_awdl_event {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t type;
    uint8_t role;
    uint8_t awdl_version;
    uint8_t device_class;
    int8_t rssi;
    uint8_t pad0;
    uint8_t addr[6];
    uint8_t root[6];
    uint8_t parent[6];
    uint32_t root_metric;
    uint32_t root_counter;
    uint32_t hops;
    char hostname[32];
};

#ifdef __cplusplus
#define SWITCH_A3_AWDL_ASSERT static_assert
#else
#define SWITCH_A3_AWDL_ASSERT _Static_assert
#endif
SWITCH_A3_AWDL_ASSERT(offsetof(struct switch_a3_awdl_cfg, service_tlvs) == 212, "A3 awdl_cfg header size");
SWITCH_A3_AWDL_ASSERT(sizeof(struct switch_a3_awdl_cfg) == 1236, "A3 awdl_cfg wire size");
SWITCH_A3_AWDL_ASSERT(sizeof(struct switch_a3_awdl_status) == 80, "A3 awdl_status wire size");
SWITCH_A3_AWDL_ASSERT(sizeof(struct switch_a3_awdl_event) == 76, "A3 awdl_event wire size");
#undef SWITCH_A3_AWDL_ASSERT

#endif
