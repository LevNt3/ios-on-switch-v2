/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_SECURITY_H
#define SWITCH_A3_SECURITY_H

#include "sec_wire.h"
#include <stddef.h>
#include <stdint.h>

int32_t switch_a3_early_attach(void *wlc);
void switch_a3_sec_initialize(void *wlc);
void switch_a3_sec_down(void);
int32_t switch_a3_sec_set(const void *input, uint32_t input_len);
int32_t switch_a3_sec_get(void *output, uint32_t output_len);

int switch_a3_sec_sae_active(void);
int switch_a3_sec_rx_auth(void *wlc, const uint8_t *frame, size_t frame_len);

void *switch_a3_auth_tx_hook(void *bsscfg, const uint8_t *da, void *bi, void *scb, uint16_t alg, uint16_t seq,
                             uint16_t status, void *key, void *challenge, int short_preamble);
int switch_a3_eapol_rx_hook(void *wlc, void *scb, void *frminfo);

uint32_t switch_a3_rsn_calc_hook(void *ctx, void *calc_data);
int32_t switch_a3_rsn_build_hook(void *ctx, void *build_data);
int32_t switch_a3_rsn_parse_hook(void *ctx, void *parse_data);

#endif
