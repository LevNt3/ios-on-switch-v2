/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BT_FW_FILTER_H
#define SWITCH_BT_FW_FILTER_H

#include <stdint.h>

void switch_bt_filter_reset(void);
int switch_bt_filter_handle_fce9(const uint8_t *params, uint8_t plen, uint8_t *status_out);
int switch_bt_filter_match_report(const uint8_t *report, uint8_t rlen);

#endif
