/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_SEC_WIRE_H
#define SWITCH_A3_SEC_WIRE_H

#include <stdint.h>

#define SWITCH_A3_SEC_IOVAR       "switch_sec_cfg"
#define SWITCH_A3_SEC_CFG_MAGIC   0x43455353u
#define SWITCH_A3_SEC_CFG_VERSION 1u
#define SWITCH_A3_SUP_EVENT_MAGIC 0x50555353u

enum {
    SWITCH_A3_SEC_OP_CLEAR = 0,
    SWITCH_A3_SEC_OP_CONFIGURE = 1,
    SWITCH_A3_SEC_OP_CLEAR_PMKSA = 2,
};

enum {
    SWITCH_A3_SEC_FLAG_PMK_READY = 1u << 0,
    SWITCH_A3_SEC_FLAG_MFP_CAP = 1u << 1,
    SWITCH_A3_SEC_FLAG_MFP_REQ = 1u << 2,
    SWITCH_A3_SEC_FLAG_SAE_H2E = 1u << 3,
    SWITCH_A3_SEC_FLAG_HAS_BSSID = 1u << 4,
};

enum {
    SWITCH_A3_SUP_REASON_OK = 0,
    SWITCH_A3_SUP_REASON_BAD_KEY = 14,
    SWITCH_A3_SUP_REASON_TIMEOUT = 15,
    SWITCH_A3_SUP_REASON_COMMIT_REJECT = 16,
};

struct switch_a3_sec_cfg {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t op;
    uint8_t akm;
    uint8_t flags;
    uint8_t ssid_len;
    uint8_t key_len;
    uint8_t rsn_ie_len;
    uint8_t rsnxe_len;
    uint8_t reserved;
    uint8_t target_bssid[6];
    uint8_t pad[2];
    uint8_t ssid[32];
    uint8_t key[64];
    uint8_t rsn_ie[64];
    uint8_t rsnxe[8];
};

struct switch_a3_sec_status {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint8_t mfp_attached;
    uint8_t rsnxe_registered;
    uint8_t active_akm;
    uint8_t sae_state;
    uint8_t pmksa_count;
    uint8_t tsn_disabled_flags;
    uint8_t keyed;
    uint8_t h2e_used;
    uint32_t sae_commits_tx;
    uint32_t sae_confirms_tx;
    uint32_t eapol_rx;
    uint32_t eapol_tx;
};

struct switch_a3_sup_event {
    uint32_t magic;
    uint8_t akm;
    uint8_t tsn_disabled_flags;
    uint8_t mfp_active;
    uint8_t h2e_used;
    uint32_t m1_m2_us;
    uint32_t m2_m3_us;
    uint32_t m3_m4_us;
    uint32_t total_us;
};

#ifdef __cplusplus
#define SWITCH_A3_SEC_ASSERT static_assert
#else
#define SWITCH_A3_SEC_ASSERT _Static_assert
#endif
SWITCH_A3_SEC_ASSERT(sizeof(struct switch_a3_sec_cfg) == 192, "A3 sec_cfg wire size");
SWITCH_A3_SEC_ASSERT(sizeof(struct switch_a3_sec_status) == 32, "A3 sec_status wire size");
SWITCH_A3_SEC_ASSERT(sizeof(struct switch_a3_sup_event) == 24, "A3 sup_event wire size");
#undef SWITCH_A3_SEC_ASSERT

#endif
