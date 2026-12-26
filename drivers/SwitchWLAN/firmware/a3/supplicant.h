/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_SUPPLICANT_H
#define SWITCH_A3_SUPPLICANT_H

#include <stddef.h>
#include <stdint.h>

enum {
    SWITCH_A3_AKM_NONE = 0,
    SWITCH_A3_AKM_PSK = 2,
    SWITCH_A3_AKM_PSK_SHA256 = 6,
    SWITCH_A3_AKM_SAE = 8,
    SWITCH_A3_SUP_MAX_IE = 96,
    SWITCH_A3_SUP_MAX_FRAME = 384,
    SWITCH_A3_SUP_MAX_REPLY = 224,
};

struct switch_a3_sup_gtk {
    uint8_t index;
    uint8_t key[16];
    uint8_t rsc[6];
};

struct switch_a3_sup_igtk {
    uint16_t key_id;
    uint8_t ipn[6];
    uint8_t key[16];
};

struct switch_a3_sup_step {
    uint16_t reply_len;
    uint8_t exempt_security;
    uint8_t has_ptk;
    uint8_t has_gtk;
    uint8_t has_igtk;
    uint8_t has_td;
    uint8_t completed;
    uint8_t tsn_disabled_flags;
    uint8_t tk[16];
    struct switch_a3_sup_gtk gtk;
    struct switch_a3_sup_igtk igtk;
    uint8_t reply[SWITCH_A3_SUP_MAX_REPLY];
};

struct switch_a3_sup_ctx {
    uint8_t active;
    uint8_t akm;
    uint8_t mfp_active;
    uint8_t have_aa;
    uint8_t have_tptk;
    uint8_t have_ptk;
    uint8_t have_replay;
    uint8_t have_gtk;
    uint8_t have_igtk;
    uint8_t m2_ies_len;
    uint8_t tsn_disabled_flags;
    uint8_t fail_code;
    void *rand_ctx;
    uint32_t t_m1_us;
    uint32_t t_m2_us;
    uint32_t t_m3_us;
    uint32_t m1_m2_us;
    uint32_t m2_m3_us;
    uint32_t m3_m4_us;
    uint32_t total_us;
    uint8_t spa[6];
    uint8_t aa[6];
    uint8_t pmk[32];
    uint8_t tptk[48];
    uint8_t ptk[48];
    uint8_t anonce[32];
    uint8_t snonce[32];
    uint8_t replay[8];
    uint8_t m2_ies[SWITCH_A3_SUP_MAX_IE];
    struct switch_a3_sup_gtk gtk;
    struct switch_a3_sup_igtk igtk;
};

void switch_a3_sup_wipe(struct switch_a3_sup_ctx *ctx);
int switch_a3_sup_init(struct switch_a3_sup_ctx *ctx, uint8_t akm, uint8_t mfp_active, const uint8_t pmk[32],
                       const uint8_t spa[6], const uint8_t *m2_ies, size_t m2_ies_len, void *rand_ctx);
int switch_a3_sup_rx(struct switch_a3_sup_ctx *ctx, const uint8_t peer_mac[6], const uint8_t *eapol, size_t eapol_len,
                     uint32_t now_us, struct switch_a3_sup_step *step);

#endif
