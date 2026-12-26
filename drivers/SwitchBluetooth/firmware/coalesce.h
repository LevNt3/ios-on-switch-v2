/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BT_FW_COALESCE_H
#define SWITCH_BT_FW_COALESCE_H

#include <stdint.h>

void switch_bt_coalesce_init(void);
void switch_bt_coalesce_reset(void);
void switch_bt_coalesce_flush(void);
void switch_bt_coalesce_on_scan_params(uint8_t scan_type, uint16_t interval, uint16_t window);
uint8_t switch_bt_coalesce_prepare_scan_enable(uint8_t host_dup);
void switch_bt_coalesce_finish_scan_enable(uint8_t host_dup, int ok);
uint8_t switch_bt_coalesce_set_dup_bypass(uint32_t dup_bypass);
int switch_bt_coalesce_handle_adv_event(void **ev_pkt_ptr);

#endif
