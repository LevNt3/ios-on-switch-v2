/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_SAE_H
#define SWITCH_A3_SAE_H

#include "p256.h"
#include <stddef.h>
#include <stdint.h>

enum {
    SWITCH_A3_SAE_GROUP_P256 = 19,
    SWITCH_A3_SAE_STATUS_OK = 0,
    SWITCH_A3_SAE_STATUS_ACT_REQ = 76,
    SWITCH_A3_SAE_STATUS_H2E = 126,
    SWITCH_A3_SAE_MAX_SSID = 32,
    SWITCH_A3_SAE_MAX_PASS = 64,
    SWITCH_A3_SAE_MAX_TOKEN = 64,
    SWITCH_A3_SAE_MAX_REJECTED = 16,
    SWITCH_A3_SAE_MAX_FRAME = 176,
    SWITCH_A3_SAE_PMKSA_SLOTS = 2,
};

enum switch_a3_sae_state {
    SWITCH_A3_SAE_IDLE = 0,
    SWITCH_A3_SAE_DERIVE_PWE_HNP,
    SWITCH_A3_SAE_DERIVE_PT,
    SWITCH_A3_SAE_DERIVE_PWE_MUL,
    SWITCH_A3_SAE_DERIVE_COMMIT_MUL,
    SWITCH_A3_SAE_WAIT_PEER_COMMIT,
    SWITCH_A3_SAE_DERIVE_K_MUL1,
    SWITCH_A3_SAE_DERIVE_K_MUL2,
    SWITCH_A3_SAE_WAIT_PEER_CONFIRM,
    SWITCH_A3_SAE_ACCEPTED,
    SWITCH_A3_SAE_FAILED,
};

enum switch_a3_sae_action {
    SWITCH_A3_SAE_ACT_NONE = 0,
    SWITCH_A3_SAE_ACT_MORE,
    SWITCH_A3_SAE_ACT_TX,
    SWITCH_A3_SAE_ACT_DONE,
    SWITCH_A3_SAE_ACT_FAIL,
};

struct switch_a3_sae_tx {
    uint16_t seq;
    uint16_t status;
    uint16_t len;
    uint8_t body[SWITCH_A3_SAE_MAX_FRAME];
};

struct switch_a3_sae_ctx {
    uint8_t state;
    uint8_t h2e;
    uint8_t h2e_fallback_tried;
    uint8_t bad_key;
    uint8_t ssid_len;
    uint8_t pass_len;
    uint8_t token_len;
    uint8_t peer_rejected_len;
    uint8_t hnp_counter;
    uint8_t has_pending_confirm;
    uint16_t send_confirm;
    const uint8_t *ssid;
    const uint8_t *pass;
    void *rand_ctx;
    uint8_t own_mac[6];
    uint8_t peer_mac[6];
    uint8_t token[SWITCH_A3_SAE_MAX_TOKEN];
    uint8_t peer_rejected[SWITCH_A3_SAE_MAX_REJECTED];

    union {
        struct switch_a3_p256_point pwe;
        uint8_t pending_confirm[34];
    };
    struct switch_a3_u256 sae_rand;
    struct switch_a3_u256 own_scalar;
    struct switch_a3_p256_point own_element;
    struct switch_a3_u256 peer_scalar;
    struct switch_a3_p256_point peer_element;

    union {
        struct switch_a3_p256_mul_ctx mul;

        struct {
            uint8_t kck[32];
            uint8_t pmk[32];
            uint8_t pmkid[16];
        };
    };
};

struct switch_a3_pmksa_entry {
    uint8_t valid;
    uint8_t bssid[6];
    uint8_t pmkid[16];
    uint8_t pmk[32];
};

struct switch_a3_pmksa_cache {
    uint8_t next_slot;
    struct switch_a3_pmksa_entry entries[SWITCH_A3_SAE_PMKSA_SLOTS];
};

void switch_a3_sae_reset(struct switch_a3_sae_ctx *ctx);
int switch_a3_sae_start(struct switch_a3_sae_ctx *ctx, const uint8_t own_mac[6], const uint8_t peer_mac[6],
                        const uint8_t *ssid, size_t ssid_len, const uint8_t *pass, size_t pass_len, uint8_t h2e,
                        void *rand_ctx);
enum switch_a3_sae_action switch_a3_sae_step(struct switch_a3_sae_ctx *ctx, uint32_t max_bits,
                                             struct switch_a3_sae_tx *tx);
enum switch_a3_sae_action switch_a3_sae_rx(struct switch_a3_sae_ctx *ctx, uint16_t seq, uint16_t status,
                                           const uint8_t *body, size_t body_len, struct switch_a3_sae_tx *tx);
int switch_a3_sae_retransmit(struct switch_a3_sae_ctx *ctx, struct switch_a3_sae_tx *tx);

void switch_a3_pmksa_clear(struct switch_a3_pmksa_cache *cache);
void switch_a3_pmksa_store(struct switch_a3_pmksa_cache *cache, const uint8_t bssid[6], const uint8_t pmkid[16],
                           const uint8_t pmk[32]);
const struct switch_a3_pmksa_entry *switch_a3_pmksa_find(const struct switch_a3_pmksa_cache *cache,
                                                         const uint8_t bssid[6]);

#endif
