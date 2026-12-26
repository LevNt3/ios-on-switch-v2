/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BLUETOOTH_HCI_HARNESS_H
#define SWITCH_BLUETOOTH_HCI_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../SwitchBluetoothHci.h"

#ifdef __cplusplus
extern "C" {
#endif

void bt_hci_tx_init(switch_bt_tx_queue *q, uint8_t *data, uint32_t capacity);
void bt_hci_tx_reset(switch_bt_tx_queue *q);
uint32_t bt_hci_tx_used(const switch_bt_tx_queue *q);
bool bt_hci_tx_empty(const switch_bt_tx_queue *q);
bool bt_hci_tx_can_push(const switch_bt_tx_queue *q, size_t bytes, uint32_t items);
bool bt_hci_tx_push(switch_bt_tx_queue *q, const uint8_t *bytes, size_t length, bool is_cmd, uint16_t opcode);
const switch_bt_tx_item *bt_hci_tx_peek(const switch_bt_tx_queue *q);
void bt_hci_tx_copy_head(const switch_bt_tx_queue *q, uint8_t *dst);
void bt_hci_tx_pop(switch_bt_tx_queue *q);

void bt_hci_seq_reset(switch_bt_hci_seq *s);
bool bt_hci_seq_has_work(const switch_bt_hci_seq *s);
bool bt_hci_seq_start_apcf(switch_bt_hci_seq *s, switch_le_filter *f, uint16_t reply_opcode, uint8_t reply_sub,
                           switch_bt_hci_done *immediate);
void bt_hci_seq_start_coex_scan(switch_bt_hci_seq *s, bool scanning, uint8_t filter_dup, const uint8_t *params,
                                uint8_t len);
void bt_hci_seq_start_afh_withdraw(switch_bt_hci_seq *s, uint16_t want_mhz, const uint8_t map[10], unsigned usable);
void bt_hci_seq_start_afh_read(switch_bt_hci_seq *s, uint16_t mhz, const uint8_t map[10], unsigned first, unsigned last,
                               unsigned usable, const uint16_t *handles, unsigned count);
void bt_hci_seq_start_afh_set(switch_bt_hci_seq *s, uint16_t mhz, const uint8_t map[10], unsigned first, unsigned last,
                              unsigned usable);
bool bt_hci_seq_next(switch_bt_hci_seq *s, switch_le_command *out);
void bt_hci_seq_complete(switch_bt_hci_seq *s, switch_le_filter *f, uint8_t status, const uint8_t *ret, uint8_t ret_len,
                         switch_bt_hci_done *done);

#ifdef __cplusplus
}
#endif

#endif
