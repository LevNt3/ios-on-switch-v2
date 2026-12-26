/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "switch_bluetooth_sleep_le_harness.h"

void bt_sleep_le_reset(switch_bt_sleep_le *s)
{
    switch_bt_sleep_le_reset(s);
}

void bt_sleep_le_clear_paused(switch_bt_sleep_le *s)
{
    switch_bt_sleep_le_clear_paused(s);
}

bool bt_sleep_le_has_paused(const switch_bt_sleep_le *s)
{
    return switch_bt_sleep_le_has_paused(s);
}

void bt_sleep_le_on_client_tx(switch_bt_sleep_le *s, uint16_t opcode, const uint8_t *params, uint8_t length)
{
    switch_bt_sleep_le_on_client_tx(s, opcode, params, length);
}

void bt_sleep_le_on_client_split_tx(switch_bt_sleep_le *s, uint16_t opcode)
{
    switch_bt_sleep_le_on_client_split_tx(s, opcode);
}

void bt_sleep_le_on_client_complete(switch_bt_sleep_le *s, uint16_t opcode, bool is_status, uint8_t status)
{
    switch_bt_sleep_le_on_client_complete(s, opcode, is_status, status);
}

void bt_sleep_le_on_coex_scan(switch_bt_sleep_le *s, bool enabled, uint8_t filter_dup)
{
    switch_bt_sleep_le_on_coex_scan(s, enabled, filter_dup);
}

void bt_sleep_le_on_le_meta(switch_bt_sleep_le *s, uint8_t subevent, const uint8_t *params, uint8_t length)
{
    switch_bt_sleep_le_on_le_meta(s, subevent, params, length);
}

void bt_sleep_le_begin_pause(switch_bt_sleep_le *s)
{
    switch_bt_sleep_le_begin_pause(s);
}

bool bt_sleep_le_next_pause(switch_bt_sleep_le *s, switch_bt_sleep_le_cmd *out)
{
    return switch_bt_sleep_le_next_pause(s, out);
}

void bt_sleep_le_pause_done(switch_bt_sleep_le *s, bool ok)
{
    switch_bt_sleep_le_pause_done(s, ok);
}

void bt_sleep_le_begin_restore(switch_bt_sleep_le *s)
{
    switch_bt_sleep_le_begin_restore(s);
}

bool bt_sleep_le_next_restore(switch_bt_sleep_le *s, switch_bt_sleep_le_cmd *out)
{
    return switch_bt_sleep_le_next_restore(s, out);
}

void bt_sleep_le_restore_done(switch_bt_sleep_le *s, bool ok, bool clear_on_error)
{
    switch_bt_sleep_le_restore_done(s, ok, clear_on_error);
}

const char *bt_sleep_le_paused_note(const switch_bt_sleep_le *s)
{
    return switch_bt_sleep_le_paused_note(s);
}
