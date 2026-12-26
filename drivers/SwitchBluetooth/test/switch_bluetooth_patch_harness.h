// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "../SwitchBluetoothPatch.h"

#ifdef __cplusplus
extern "C" {
#endif

bool h_patch_plan_init(const uint8_t *hcd, uint32_t size, uint32_t island_begin, uint32_t island_end,
                       switch_bt_hcd_plan *plan);
int h_patch_emit(const uint8_t *hcd, uint32_t size, const switch_bt_hcd_plan *plan, uint32_t island_begin,
                 uint32_t island_entry, const uint8_t *payload, uint32_t payload_len, uint8_t rule_type_offset,
                 uint8_t rule_rssi_offset, switch_bt_hcd_emit_fn emit, void *ctx, uint32_t *records_out);
bool h_patch_probe_ok(const uint8_t *reply, uint8_t length, uint8_t expected_type_off, uint8_t expected_rssi_off,
                      uint8_t *features_out);

#ifdef __cplusplus
}
#endif
