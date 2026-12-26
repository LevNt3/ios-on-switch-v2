/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_EN0_OFFLOAD_H
#define SWITCH_A3_EN0_OFFLOAD_H

#include <stdint.h>
#include "en0_offload_wire.h"

void switch_a3_en0_initialize(void *wlc);
void switch_a3_en0_down(void);
int32_t switch_a3_en0_set(const void *input, uint32_t input_length);
int32_t switch_a3_en0_get(void *output, uint32_t output_length);
int switch_a3_en0_pktfetch_hook(void *wlc, void *bsscfg, void *scb, void *ctx);
int switch_a3_en0_rx_filter(void *pfi, void *pkt, void *wl, void *dev);
int switch_a3_en0_rx_hook(void *pfi, void *pkt);

#endif
