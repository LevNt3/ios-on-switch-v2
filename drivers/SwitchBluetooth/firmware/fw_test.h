/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BT_FW_TEST_H
#define SWITCH_BT_FW_TEST_H

#include <stdint.h>

#include "abi.h"

#define MOCK_EV_SLOTS 16u

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t passed;
    volatile uint32_t fail_code;
    volatile uint32_t detail0;
    volatile uint32_t detail1;
} switch_bt_test_result_t;

typedef struct {
    uint8_t code;
    uint8_t plen;
    uint8_t params[255];
} captured_ev_t;

extern switch_bt_test_result_t switch_bt_test_result;
extern captured_ev_t g_events[MOCK_EV_SLOTS];
extern uint32_t g_event_count;
extern uint32_t g_orig_stage_calls;
extern uint32_t g_orig_stage_rc;
extern uint32_t g_orig_reset_calls;
extern uint32_t g_orig_fce2_other_calls;
extern uint32_t g_orig_fce9_other_calls;
extern uint32_t g_rpa_done_calls;

extern uint8_t g_mock_scan_enabled;
extern uint8_t g_mock_filter_dup;
extern uint8_t g_mock_last_scan_dup_arg;
extern uint32_t g_mock_dup_alloc_calls;
extern uint32_t g_mock_timer_init_calls;
extern uint32_t g_mock_timer_start_calls;
extern uint32_t g_mock_timer_stop_calls;
extern uint32_t g_mock_timer_last_us;
extern uint32_t g_mock_timer_arg;

extern uint8_t g_rpa_cb[96];
extern uint32_t g_rpa_start_rc;
extern uint32_t g_add_irk_sync_fail_before_rpa;

void test_fail(uint32_t code, uint32_t d0, uint32_t d1);
void clear_events(void);
uint8_t *alloc_mock_pkt(void);
uint32_t mock_rom_80306(uint32_t op, void *arg);
uint32_t mock_rom_8034c(void *arg);
void mock_orig_cmd_lookup(uint8_t *cmd_pkt, void *desc, uint16_t ocf, uint16_t ogf);
uint32_t mock_orig_stage_cb(uint32_t stage);
void dispatch_hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen);
void send_adv_report(uint8_t ev_type, uint8_t addr_type, const uint8_t addr[6], const uint8_t *ad, uint8_t dlen,
                     int8_t rssi);
void populate_guards_and_patchram_code(void);

#define CHECK(cond, code, d0, d1)          \
    do {                                   \
        if (!(cond))                       \
            test_fail((code), (d0), (d1)); \
    } while (0)

#endif
