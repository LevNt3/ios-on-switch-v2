/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_AWDL_FULLMAC_H
#define SWITCH_A3_AWDL_FULLMAC_H

#include <stdint.h>
#include "awdl_fullmac_wire.h"

struct switch_a3_awdl_msdu {
    const uint8_t *dst, *src, *payload;
    uint16_t ethertype, len;
};

void switch_a3_awdl_initialize(void *wlc);
void switch_a3_awdl_pause(void);
void switch_a3_awdl_stop(void);
void switch_a3_awdl_down(void);
int switch_a3_awdl_active(void);
int32_t switch_a3_awdl_set(const void *input, uint32_t input_length);
int32_t switch_a3_awdl_get(void *output, uint32_t output_length);
void switch_a3_awdl_slot_enter(void *wlc, uint16_t chanspec, uint64_t until, uint32_t session, uint32_t epoch);
void switch_a3_awdl_slot_exit(void *wlc);
void switch_a3_awdl_poll_load(void *wlc, uint64_t now);
uint32_t switch_a3_awdl_home_poll_us(void);
uint32_t switch_a3_awdl_excursion_cap_us(void);
int switch_a3_awdl_is_data_active(void);
int switch_a3_awdl_rx_action(void *wlc, const uint8_t *frame, uint32_t length, uint64_t tsf, int8_t rssi,
                             uint16_t chanspec);
void switch_a3_awdl_rx_data(void *wlc, const uint8_t *frame, uint32_t length, uint64_t tsf);
uint32_t switch_a3_awdl_rx_decap(void *wlc, const uint8_t *frame, uint32_t length, uint64_t tsf,
                                 struct switch_a3_awdl_msdu *out, uint32_t max_msdus);
void switch_a3_awdl_note_data(void *wlc, const uint8_t peer_addr[6], uint64_t now);
void switch_a3_awdl_note_discovery(void *wlc, uint64_t now);
int switch_a3_awdl_tx_admit(void *wlc, const uint8_t dst[6], uint64_t now, uint16_t chanspec, uint64_t *until,
                            uint64_t *retry_at);
uint16_t switch_a3_awdl_tx_next_seq(void);
uint32_t switch_a3_awdl_tx_rate(const uint8_t dst[6], uint8_t *rate_index_out);
void switch_a3_awdl_tx_feedback(const uint8_t dst[6], int acked, uint8_t used_rate_index);
void switch_a3_wowl_wake(void *wlc, uint8_t gpio, uint8_t pol);

#endif
