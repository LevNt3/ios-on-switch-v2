/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BLUETOOTH_SLEEP_LE_HARNESS_H
#define SWITCH_BLUETOOTH_SLEEP_LE_HARNESS_H

#include <stdbool.h>
#include <stdint.h>
#include "../SwitchBluetoothSleepLe.h"

#ifdef __cplusplus
extern "C" {
#endif

void bt_sleep_le_reset(switch_bt_sleep_le *s);
void bt_sleep_le_clear_paused(switch_bt_sleep_le *s);
bool bt_sleep_le_has_paused(const switch_bt_sleep_le *s);
void bt_sleep_le_on_client_tx(switch_bt_sleep_le *s, uint16_t opcode, const uint8_t *params, uint8_t length);
void bt_sleep_le_on_client_split_tx(switch_bt_sleep_le *s, uint16_t opcode);
void bt_sleep_le_on_client_complete(switch_bt_sleep_le *s, uint16_t opcode, bool is_status, uint8_t status);
void bt_sleep_le_on_coex_scan(switch_bt_sleep_le *s, bool enabled, uint8_t filter_dup);
void bt_sleep_le_on_le_meta(switch_bt_sleep_le *s, uint8_t subevent, const uint8_t *params, uint8_t length);
void bt_sleep_le_begin_pause(switch_bt_sleep_le *s);
bool bt_sleep_le_next_pause(switch_bt_sleep_le *s, switch_bt_sleep_le_cmd *out);
void bt_sleep_le_pause_done(switch_bt_sleep_le *s, bool ok);
void bt_sleep_le_begin_restore(switch_bt_sleep_le *s);
bool bt_sleep_le_next_restore(switch_bt_sleep_le *s, switch_bt_sleep_le_cmd *out);
void bt_sleep_le_restore_done(switch_bt_sleep_le *s, bool ok, bool clear_on_error);
const char *bt_sleep_le_paused_note(const switch_bt_sleep_le *s);

#ifdef __cplusplus
}
#endif
#endif
