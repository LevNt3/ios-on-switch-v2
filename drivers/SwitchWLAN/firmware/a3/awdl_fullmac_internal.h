/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_AWDL_FULLMAC_INTERNAL_H
#define SWITCH_A3_AWDL_FULLMAC_INTERNAL_H

#include "awdl_fullmac.h"
#include "timer.h"
#include "util.h"

#define AWDL_TU_US             1024u
#define AWDL_AW_TU             16u
#define AWDL_AW_US             16384u
#define AWDL_EAW_AWS           4u
#define AWDL_EAW_TU            64u
#define AWDL_EAW_US            65536u
#define AWDL_SEQ_US            1048576u
#define AWDL_PSF_ROOT_US       (110u * AWDL_TU_US)
#define AWDL_PSF_FOLLOWER_US   (440u * AWDL_TU_US)
#define AWDL_ROOT_COUNTER_US   3140000u
#define AWDL_PEER_TIMEOUT_US   15000000u
#define AWDL_DATA_HOLD_US      2000000u
#define AWDL_DISCOVERY_HOLD_US 4000000u
#define AWDL_TX_PEER_GUARD_US  2048u
#define AWDL_RESYNC_US         1536
#define AWDL_MAX_PEERS         6u
#define AWDL_MAX_HOPS          10u
#define AWDL_RSSI_MIN          (-65)
#define AWDL_MAX_AF_BYTES      1400u

#define AWDL_SVC_DEDUP_US      4000000u
#define AWDL_EN0_SAMPLE_US     65536u
#define AWDL_EN0_BUSY_PPS      250u
#define AWDL_EN0_BURST_PKTS    24u
#define AWDL_EN0_BUSY_HOLD_US  327680u
#define AWDL_HOME_POLL_US      131072u
#define AWDL_IDLE_DWELL_US     48000u
#define AWDL_DATA_RATE_INITIAL 6u
#define AWDL_DATA_RATE_MAX     13u
#define AWDL_DATA_RATE_UP      6u
#define AWDL_DATA_RATE_DOWN    4u

struct awdl_fm_peer {
    uint8_t used, reachable, has_v2, has_seq, seq_count, master_channel, hops;
    uint8_t awdl_version, device_class, pending_event;
    uint8_t rate_index, ack_streak, miss_streak, rx_seq_valid, has_svc_cache;
    int8_t rssi;
    uint16_t next_aw_seq, rx_seq_last, last_svc_sui;
    uint32_t root_counter, root_metric, last_svc_hash, rx_seq_bitmap;
    uint64_t last_seen, next_aw_tsf, last_svc_fwd_tsf;
    uint8_t addr[6], root[6], parent[6];
    uint8_t seq[SWITCH_A3_AWDL_SLOTS];
    char hostname[32];
};

struct awdl_fm_parsed {
    uint8_t subtype, has_sync, has_v2, has_seq, seq_count, has_dps, has_service, has_service_match;
    uint8_t has_tlv1, has_tlv2, has_sui;
    uint8_t has_version, awdl_version, device_class, master_channel;
    uint16_t tx_counter, aw_seq, sui;
    uint32_t phy_tx_time, target_tx_time, svc_hash;
    uint8_t src[6], root[6], parent[6];
    uint8_t seq[SWITCH_A3_AWDL_SLOTS];
    uint32_t root_counter, hops, root_metric, self_metric;
    char hostname[32];
};

struct awdl_fm_state {
    uint8_t active, mif_urgent;
    uint8_t synced, mif_sent_valid, data_active, active_peer_valid;
    uint8_t role, role_dirty, wake_armed, wake_gpio, wake_gpiopol, en0_busy;
    uint8_t awdl_version, device_class, ht_streams;
    uint16_t slot_chanspec, sui, arpa_len, service_len, mgmt_seq, data_seq, base_seq, mif_chanspec;
    void *wlc;
    uint32_t flags, self_metric, self_counter, session, epoch;
    uint32_t root_metric, root_counter, hops;
    uint32_t resyncs, psf_tx, mif_tx, af_rx, af_filtered, af_forwarded, wake_events;
    uint32_t en0_activity_sample;
    uint64_t slot_until;
    uint64_t base_tsf, sched_anchor, data_active_until, next_psf;
    uint64_t last_counter_tick, last_mif_eaw, mif_until, en0_activity_tsf, en0_busy_until;
    uint8_t addr[6], country[2], root[6], parent[6], active_peer[6];
    struct switch_a3_awdl_chan seq[SWITCH_A3_AWDL_SLOTS];
    struct switch_a3_awdl_chan idle_seq[SWITCH_A3_AWDL_SLOTS];
    uint8_t service_bloom[32];
    uint8_t arpa_tlv[SWITCH_A3_AWDL_MAX_ARPA];
    uint8_t service_tlvs[SWITCH_A3_AWDL_MAX_SVCS];
    struct awdl_fm_peer peers[AWDL_MAX_PEERS];
    struct switch_a3_timer mif_timer;
};

extern struct awdl_fm_state *awdl_fm;
extern const uint8_t awdl_fm_bssid[6];

uint8_t switch_a3_awdl_fm_chan_primary(struct switch_a3_awdl_chan c);

uint16_t switch_a3_awdl_fm_aw_seq(uint64_t now);
uint64_t switch_a3_awdl_fm_eaw_start(uint64_t now);
unsigned switch_a3_awdl_fm_slot_of(uint16_t aw);
uint8_t switch_a3_awdl_fm_master_channel(void);
uint16_t switch_a3_awdl_fm_social_map(void);
uint16_t switch_a3_awdl_fm_build_af(uint8_t subtype, uint64_t now, uint8_t *buf, uint16_t cap);
int switch_a3_awdl_fm_parse_af(const uint8_t *f, uint32_t len, struct awdl_fm_parsed *a);
uint32_t switch_a3_awdl_fm_parse_data(const uint8_t *f, uint32_t len, struct switch_a3_awdl_msdu *out, uint32_t max,
                                      uint16_t *seq, int *retry);

#endif
