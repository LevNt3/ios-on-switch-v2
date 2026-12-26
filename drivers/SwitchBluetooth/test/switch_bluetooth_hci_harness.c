/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "switch_bluetooth_hci_harness.h"

void bt_hci_tx_init(switch_bt_tx_queue *q, uint8_t *data, uint32_t capacity)
{
    switch_bt_tx_queue_init(q, data, capacity);
}

void bt_hci_tx_reset(switch_bt_tx_queue *q)
{
    switch_bt_tx_queue_reset(q);
}

uint32_t bt_hci_tx_used(const switch_bt_tx_queue *q)
{
    return switch_bt_tx_queue_used_bytes(q);
}

bool bt_hci_tx_empty(const switch_bt_tx_queue *q)
{
    return switch_bt_tx_queue_empty(q);
}

bool bt_hci_tx_can_push(const switch_bt_tx_queue *q, size_t bytes, uint32_t items)
{
    return switch_bt_tx_queue_can_push(q, bytes, items);
}

bool bt_hci_tx_push(switch_bt_tx_queue *q, const uint8_t *bytes, size_t length, bool is_cmd, uint16_t opcode)
{
    return switch_bt_tx_queue_push(q, bytes, length, is_cmd, opcode);
}

const switch_bt_tx_item *bt_hci_tx_peek(const switch_bt_tx_queue *q)
{
    return switch_bt_tx_queue_peek(q);
}

void bt_hci_tx_copy_head(const switch_bt_tx_queue *q, uint8_t *dst)
{
    switch_bt_tx_queue_copy_head(q, dst);
}

void bt_hci_tx_pop(switch_bt_tx_queue *q)
{
    switch_bt_tx_queue_pop(q);
}

void bt_hci_seq_reset(switch_bt_hci_seq *s)
{
    switch_bt_hci_seq_reset(s);
}

bool bt_hci_seq_has_work(const switch_bt_hci_seq *s)
{
    return switch_bt_hci_seq_has_work(s);
}

bool bt_hci_seq_start_apcf(switch_bt_hci_seq *s, switch_le_filter *f, uint16_t reply_opcode, uint8_t reply_sub,
                           switch_bt_hci_done *immediate)
{
    return switch_bt_hci_seq_start_apcf(s, f, reply_opcode, reply_sub, immediate);
}

void bt_hci_seq_start_coex_scan(switch_bt_hci_seq *s, bool scanning, uint8_t filter_dup, const uint8_t *params,
                                uint8_t len)
{
    switch_bt_hci_seq_start_coex_scan(s, scanning, filter_dup, params, len);
}

void bt_hci_seq_start_afh_withdraw(switch_bt_hci_seq *s, uint16_t want_mhz, const uint8_t map[10], unsigned usable)
{
    switch_bt_hci_seq_start_afh_withdraw(s, want_mhz, map, usable);
}

void bt_hci_seq_start_afh_read(switch_bt_hci_seq *s, uint16_t mhz, const uint8_t map[10], unsigned first, unsigned last,
                               unsigned usable, const uint16_t *handles, unsigned count)
{
    switch_bt_hci_seq_start_afh_read(s, mhz, map, first, last, usable, handles, count);
}

void bt_hci_seq_start_afh_set(switch_bt_hci_seq *s, uint16_t mhz, const uint8_t map[10], unsigned first, unsigned last,
                              unsigned usable)
{
    switch_bt_hci_seq_start_afh_set(s, mhz, map, first, last, usable);
}

bool bt_hci_seq_next(switch_bt_hci_seq *s, switch_le_command *out)
{
    return switch_bt_hci_seq_next(s, out);
}

void bt_hci_seq_complete(switch_bt_hci_seq *s, switch_le_filter *f, uint8_t status, const uint8_t *ret, uint8_t ret_len,
                         switch_bt_hci_done *done)
{
    switch_bt_hci_seq_complete(s, f, status, ret, ret_len, done);
}
