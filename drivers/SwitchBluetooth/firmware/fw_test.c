/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "fw_test.h"
#include "rom_symbols.h"

extern void switch_bt_early_init(void);
extern volatile switch_bt_fw_config_t switch_bt_fw_config;
extern uint8_t switch_bt_island_end[];

static void test_guards_and_boot(void)
{
    populate_guards_and_patchram_code();

    switch_bt_write32(0x0002eb34u, switch_bt_read32(0x0002eb34u) ^ 1u);
    switch_bt_early_init();
    CHECK(switch_bt_read32(SWITCH_BT_RAM_ALLOC_BOT) == SWITCH_BT_ISLAND_BASE, 100u, 0, 0);
    CHECK(switch_bt_read32(SWITCH_BT_RAM_STAGE_CB) == (uint32_t)(uintptr_t)mock_orig_stage_cb, 101u, 0, 0);
    CHECK(switch_bt_read32(0x00310210u) == 0u, 102u, 0, 0);

    populate_guards_and_patchram_code();
    switch_bt_early_init();
    const uint32_t new_bot = switch_bt_read32(SWITCH_BT_RAM_ALLOC_BOT);
    CHECK(new_bot == (uint32_t)(uintptr_t)switch_bt_island_end, 103u, new_bot,
          (uint32_t)(uintptr_t)switch_bt_island_end);
    CHECK(new_bot > SWITCH_BT_ISLAND_BASE && new_bot <= SWITCH_BT_ISLAND_BASE + SWITCH_BT_ISLAND_MAX, 104u, new_bot, 0);

    CHECK(switch_bt_read32(0x00310000u + 118u * 4u) == (SWITCH_BT_ROM_ADV_2006_ADDR >> 2), 105u, 0, 0);
    CHECK(switch_bt_read32(0x000d0000u + 118u * 4u) == SWITCH_BT_ROM_ADV_2006_PATCH, 106u, 0, 0);
    CHECK(switch_bt_read32(0x00310000u + 119u * 4u) == (SWITCH_BT_ROM_ADV_FD4A_ADDR >> 2), 107u, 0, 0);
    CHECK(switch_bt_read32(0x000d0000u + 119u * 4u) == SWITCH_BT_ROM_ADV_FD4A_PATCH, 108u, 0, 0);
    CHECK(switch_bt_read32(0x00310000u + 120u * 4u) == (SWITCH_BT_ROM_ADV_FD54_ADDR >> 2), 109u, 0, 0);
    CHECK(switch_bt_read32(0x000d0000u + 120u * 4u) == SWITCH_BT_ROM_ADV_FD54_PATCH, 110u, 0, 0);
    CHECK(switch_bt_read32(0x00310210u) == ((1u << 22) | (1u << 23) | (1u << 24)), 111u, switch_bt_read32(0x00310210u),
          0);

    switch_bt_stage_fn stage_cb = (switch_bt_stage_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_STAGE_CB);
    g_orig_stage_rc = 7u;
    CHECK(stage_cb(4u) == 7u, 112u, g_orig_stage_calls, 7u);
    CHECK(switch_bt_read32(SWITCH_BT_RAM_EVENT_HOOK) == 0u && g_mock_timer_init_calls == 0u, 112u,
          g_mock_timer_init_calls, 1u);
    g_orig_stage_rc = 0u;
    g_orig_stage_calls = 0u;
    for (uint32_t s = 0u; s < 4u; ++s) {
        CHECK(stage_cb(s) == 0u, 112u, s, g_orig_stage_calls);
        CHECK(switch_bt_read32(SWITCH_BT_RAM_EVENT_HOOK) == 0u, 114u, s, 0u);
    }
    CHECK(stage_cb(4u) == 0u, 112u, 4u, g_orig_stage_calls);
    CHECK(g_orig_stage_calls == 5u, 112u, g_orig_stage_calls, 5u);
    CHECK(switch_bt_read32(SWITCH_BT_RAM_CMD_LOOKUP) != (uint32_t)(uintptr_t)mock_orig_cmd_lookup, 113u, 0, 0);
    CHECK(switch_bt_read32(SWITCH_BT_RAM_EVENT_HOOK) != 0u, 114u, 0, 0);
    CHECK(switch_bt_read32(SWITCH_BT_RAM_RPA_HOOK) != 0u, 115u, 0, 0);
    CHECK(switch_bt_read32(SWITCH_BT_RAM_MSG_HOOK) != 0u, 116u, 0, 0);
    CHECK(g_mock_timer_init_calls == 1u && g_mock_timer_arg == SWITCH_BT_COALESCE_MSG_ID, 117u, g_mock_timer_init_calls,
          g_mock_timer_arg);

    clear_events();
    dispatch_hci_cmd(SWITCH_BT_OP_FW_PROBE, NULL, 0u);
    CHECK(g_event_count == 1u, 118u, g_event_count, 0);
    CHECK(g_events[0].code == 0x0eu && g_events[0].plen == 3u + SWITCH_BT_PROBE_REPLY_LEN, 119u, g_events[0].code,
          g_events[0].plen);
    CHECK(switch_bt_le16(g_events[0].params + 1u) == SWITCH_BT_OP_FW_PROBE, 120u, 0, 0);
    CHECK(g_events[0].params[3] == 0u && switch_bt_le32(g_events[0].params + 4u) == SWITCH_BT_CFG_MAGIC, 121u, 0, 0);
    CHECK(g_events[0].params[8] == SWITCH_BT_FW_VERSION && g_events[0].params[9] == SWITCH_BT_FEAT_ALL, 122u, 0, 0);
    CHECK(g_events[0].params[10] == 52u && g_events[0].params[11] == 53u, 123u, 0, 0);

    switch_bt_fw_config.rule_type_offset = 53u;
    switch_bt_fw_config.rule_rssi_offset = 52u;
    clear_events();
    dispatch_hci_cmd(SWITCH_BT_OP_FW_PROBE, NULL, 0u);
    CHECK(g_event_count == 1u && g_events[0].params[10] == 53u && g_events[0].params[11] == 52u, 124u,
          g_events[0].params[10], g_events[0].params[11]);
    switch_bt_fw_config.rule_type_offset = 52u;
    switch_bt_fw_config.rule_rssi_offset = 53u;

    switch_bt_test_result.passed++;
}

static void test_add_irk_bugfix(void)
{
    uint8_t add_irk[24];
    switch_bt_memset(add_irk, 0, sizeof(add_irk));
    add_irk[0] = 0x02u;

    clear_events();
    g_add_irk_sync_fail_before_rpa = 1u;
    dispatch_hci_cmd(0xfce9u, add_irk, sizeof(add_irk));
    CHECK(g_event_count == 1u, 200u, g_event_count, 0);
    CHECK(switch_bt_le16(g_events[0].params + 1u) == 0xfce9u && g_events[0].params[3] == 0x0cu, 201u,
          switch_bt_le16(g_events[0].params + 1u), g_events[0].params[3]);

    clear_events();
    g_add_irk_sync_fail_before_rpa = 0u;
    g_rpa_start_rc = 0u;
    g_rpa_done_calls = 0u;
    dispatch_hci_cmd(0xfce9u, add_irk, sizeof(add_irk));
    CHECK(g_event_count == 1u && switch_bt_le16(g_events[0].params + 1u) == 0xfce9u && g_events[0].params[3] == 0u,
          202u, g_event_count, g_events[0].params[3]);

    /* Unrelated intermediate AES callback (active != pending) must not prematurely disarm suppression. */
    clear_events();
    *(uint32_t *)(void *)(g_rpa_cb + 12u) = 0x00214100u;
    CHECK(mock_rom_80306(2u, NULL) == 0u, 203u, 0, 0);
    CHECK(g_event_count == 0u && g_rpa_cb[70] == 1u, 204u, g_event_count, g_rpa_cb[70]);
    *(uint32_t *)(void *)(g_rpa_cb + 12u) = 0x00214000u;
    CHECK(mock_rom_80306(2u, NULL) == 0u, 203u, 1u, 0);
    CHECK(g_rpa_done_calls == 2u && g_rpa_cb[70] == 0u, 204u, g_rpa_done_calls, g_rpa_cb[70]);
    CHECK(g_event_count == 0u, 205u, g_event_count, 0);

    clear_events();
    g_rpa_start_rc = 0x07u;
    CHECK(mock_rom_8034c(add_irk) == 0x07u, 206u, 0, 0);
    CHECK(g_event_count == 1u && switch_bt_le16(g_events[0].params + 1u) == 0x2027u && g_events[0].params[3] == 0x07u,
          207u, g_event_count, 0);

    clear_events();
    g_rpa_start_rc = 0u;
    CHECK(mock_rom_8034c(add_irk) == 0u, 208u, 0, 0);
    CHECK(g_event_count == 0u, 209u, g_event_count, 0);

    /* Concurrent busy 0xFCE9/0x02 while real host 0x2027 is pending must not suppress the real 0x2027. */
    g_rpa_start_rc = 0x2au;
    dispatch_hci_cmd(0xfce9u, add_irk, sizeof(add_irk));
    CHECK(g_event_count == 1u && switch_bt_le16(g_events[0].params + 1u) == 0xfce9u && g_events[0].params[3] == 0x2au,
          210u, g_event_count, g_events[0].params[3]);

    clear_events();
    CHECK(mock_rom_80306(2u, NULL) == 0u, 211u, 0, 0);
    CHECK(g_event_count == 1u && switch_bt_le16(g_events[0].params + 1u) == 0x2027u && g_events[0].params[3] == 0u,
          212u, g_event_count, 0);

    switch_bt_test_result.passed++;
}

static void test_dup_bypass_and_coalescing(void)
{
    static const uint8_t addr[6] = {1, 2, 3, 4, 5, 6};
    static const uint8_t ad25[25] = {2, 1, 6, 21, 0xff, 0x4c, 0x00, 0x10, 0x02, 1, 2};

    clear_events();
    const uint8_t fce2_other[2] = {0x0bu, 0x00u};
    dispatch_hci_cmd(0xfce2u, fce2_other, sizeof(fce2_other));
    CHECK(g_orig_fce2_other_calls == 1u && g_event_count == 1u && g_events[0].params[4] == 0x0bu, 300u,
          g_orig_fce2_other_calls, g_event_count);

    clear_events();
    const uint8_t dup_on[8] = {0x1eu, 0, 0, 0, 0, 0, 0x40u, 0};
    dispatch_hci_cmd(0xfce2u, dup_on, sizeof(dup_on));
    CHECK(g_event_count == 1u && g_events[0].params[3] == 0u && g_events[0].params[4] == 0x1eu, 301u, 0, 0);

    const uint8_t bg_params[7] = {0x00u, 0xe0u, 0x01u, 0x30u, 0x00u, 0x01u, 0x00u};
    dispatch_hci_cmd(0x200bu, bg_params, sizeof(bg_params));
    const uint8_t scan_on[2] = {0x01u, 0x01u};
    dispatch_hci_cmd(0x200cu, scan_on, sizeof(scan_on));
    CHECK(g_mock_scan_enabled == 1u && g_mock_last_scan_dup_arg == 0u && g_mock_filter_dup == 0u, 302u,
          g_mock_last_scan_dup_arg, g_mock_filter_dup);

    switch_bt_write32(SWITCH_BT_RAM_DUP_TBL_PTR, 0u);
    g_mock_dup_alloc_calls = 0u;
    const uint8_t dup_off[8] = {0x1eu, 0, 0, 0, 0, 0, 0, 0};
    dispatch_hci_cmd(0xfce2u, dup_off, sizeof(dup_off));
    CHECK(g_mock_dup_alloc_calls == 1u && g_mock_filter_dup == 1u, 303u, g_mock_dup_alloc_calls, g_mock_filter_dup);
    dispatch_hci_cmd(0xfce2u, dup_on, sizeof(dup_on));
    CHECK(g_mock_filter_dup == 0u, 304u, g_mock_filter_dup, 0);

    clear_events();
    g_mock_timer_start_calls = 0u;
    g_mock_timer_stop_calls = 0u;
    send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), -60);
    send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), -61);
    send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), -62);
    CHECK(g_event_count == 0u, 305u, g_event_count, 0);
    CHECK(g_mock_timer_start_calls == 1u && g_mock_timer_last_us == SWITCH_BT_COALESCE_US, 306u,
          g_mock_timer_start_calls, g_mock_timer_last_us);

    switch_bt_msg_hook_fn msg_hook = (switch_bt_msg_hook_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_MSG_HOOK);
    CHECK(msg_hook(SWITCH_BT_COALESCE_MSG_ID, 1u) == 0u, 307u, 0, 0);
    CHECK(msg_hook(0x7003u, 1u) == 0x7003u, 308u, 0, 0);
    CHECK(g_event_count == 1u && g_events[0].code == 0x3eu && g_events[0].params[0] == 0x02u, 309u, g_event_count, 0);
    CHECK(g_events[0].params[1] == 3u && g_events[0].plen == 2u + 3u * 35u, 310u, g_events[0].params[1],
          g_events[0].plen);

    clear_events();
    for (uint8_t i = 0; i < 8u; ++i)
        send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), (int8_t)(-50 - i));
    CHECK(g_event_count == 1u && g_events[0].params[1] == 7u && g_events[0].plen == 247u, 311u, g_event_count,
          g_events[0].params[1]);
    const uint8_t scan_off[2] = {0x00u, 0x00u};
    dispatch_hci_cmd(0x200cu, scan_off, sizeof(scan_off));
    CHECK(g_event_count == 3u && g_events[0].params[1] == 7u && g_events[1].code == 0x3eu &&
              g_events[1].params[1] == 1u && g_events[2].code == 0x0eu &&
              switch_bt_le16(g_events[2].params + 1u) == 0x200cu,
          312u, g_event_count, g_events[1].code);

    const uint8_t active_params[7] = {0x01u, 0xe0u, 0x01u, 0x30u, 0x00u, 0x01u, 0x00u};
    dispatch_hci_cmd(0x200bu, active_params, sizeof(active_params));
    dispatch_hci_cmd(0x200cu, scan_on, sizeof(scan_on));
    clear_events();
    g_mock_timer_start_calls = 0u;
    send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), -55);
    CHECK(g_event_count == 1u && g_mock_timer_start_calls == 0u, 313u, g_event_count, g_mock_timer_start_calls);

    dispatch_hci_cmd(0x200cu, scan_off, sizeof(scan_off));
    const uint8_t cont_params[7] = {0x00u, 0x30u, 0x00u, 0x30u, 0x00u, 0x01u, 0x00u};
    dispatch_hci_cmd(0x200bu, cont_params, sizeof(cont_params));
    dispatch_hci_cmd(0x200cu, scan_on, sizeof(scan_on));
    clear_events();
    send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), -55);
    CHECK(g_event_count == 1u && g_mock_timer_start_calls == 0u, 314u, g_event_count, g_mock_timer_start_calls);

    dispatch_hci_cmd(0x200cu, scan_off, sizeof(scan_off));
    dispatch_hci_cmd(0x200bu, bg_params, sizeof(bg_params));
    dispatch_hci_cmd(0x200cu, scan_on, sizeof(scan_on));
    clear_events();
    send_adv_report(0u, 1u, addr, ad25, sizeof(ad25), -55);
    CHECK(g_event_count == 0u, 315u, g_event_count, 0);
    uint8_t *conn_ev = alloc_mock_pkt();
    *(uint32_t *)(void *)(conn_ev + 4u) = 0x7041u;
    conn_ev[8] = 0x3eu;
    conn_ev[9] = 19u;
    conn_ev[10] = 0x01u;
    switch_bt_rom_send_event(conn_ev);
    CHECK(g_event_count == 2u && g_events[0].params[0] == 0x02u && g_events[1].params[0] == 0x01u, 316u, g_event_count,
          g_events[0].params[0]);

    dispatch_hci_cmd(0x200cu, scan_off, sizeof(scan_off));
    switch_bt_test_result.passed++;
}

static void make_rule(uint8_t out[54], uint8_t sub, uint8_t type, int8_t rssi, const uint8_t *blob, const uint8_t *mask)
{
    switch_bt_memset(out, 0, 54u);
    out[0] = sub;
    out[1] = 0x02u;
    if (blob)
        switch_bt_memcpy(out + 8u, blob, 22u);
    if (mask)
        switch_bt_memcpy(out + 30u, mask, 22u);
    out[switch_bt_fw_config.rule_type_offset] = type;
    out[switch_bt_fw_config.rule_rssi_offset] = (uint8_t)rssi;
}

static void test_apple_continuity_filtering(void)
{
    static const uint8_t addr_a[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    static const uint8_t addr_b[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

    const uint8_t active_params[7] = {0x01u, 0xe0u, 0x01u, 0x30u, 0x00u, 0x01u, 0x00u};
    const uint8_t scan_on[2] = {0x01u, 0x00u};
    dispatch_hci_cmd(0x200bu, active_params, sizeof(active_params));
    dispatch_hci_cmd(0x200cu, scan_on, sizeof(scan_on));

    switch_bt_fw_config.rule_type_offset = 52u;
    switch_bt_fw_config.rule_rssi_offset = 53u;
    uint8_t blob[22], mask[22], rule_cmd[54];
    switch_bt_memset(blob, 0, sizeof(blob));
    switch_bt_memset(mask, 0, sizeof(mask));
    blob[0] = 0xaau;
    mask[0] = 0xffu;
    blob[2] = 0x05u;
    mask[2] = 0x0fu;
    make_rule(rule_cmd, 0x32u, 0x05u, -70, blob, mask);
    clear_events();
    dispatch_hci_cmd(0xfce9u, rule_cmd, sizeof(rule_cmd));
    CHECK(g_event_count == 1u && g_events[0].params[3] == 0u && g_events[0].params[4] == 0x32u, 400u, 0, 0);

    static const uint8_t multi_tlv_match[] = {
        0x02, 0x01, 0x1a, 0x0c, 0xff, 0x4c, 0x00, 0x10, 0x02, 0x0b, 0x1e, 0x05, 0x03, 0xaa, 0x99, 0xf5,
    };
    clear_events();
    send_adv_report(0u, 1u, addr_a, multi_tlv_match, sizeof(multi_tlv_match), -70);
    CHECK(g_event_count == 1u, 401u, g_event_count, 0);

    clear_events();
    send_adv_report(0u, 1u, addr_a, multi_tlv_match, sizeof(multi_tlv_match), -71);
    CHECK(g_event_count == 0u, 402u, g_event_count, 0);

    uint8_t bad_nibble[sizeof(multi_tlv_match)];
    switch_bt_memcpy(bad_nibble, multi_tlv_match, sizeof(multi_tlv_match));
    bad_nibble[sizeof(bad_nibble) - 1u] = 0xf4u;
    clear_events();
    send_adv_report(0u, 1u, addr_a, bad_nibble, sizeof(bad_nibble), -50);
    CHECK(g_event_count == 0u, 403u, g_event_count, 0);

    static const uint8_t short_tlv[] = {0x07, 0xff, 0x4c, 0x00, 0x05, 0x02, 0xaa, 0x99};
    clear_events();
    send_adv_report(0u, 1u, addr_a, short_tlv, sizeof(short_tlv), -50);
    CHECK(g_event_count == 0u, 404u, g_event_count, 0);

    uint8_t non_apple[sizeof(multi_tlv_match)];
    switch_bt_memcpy(non_apple, multi_tlv_match, sizeof(multi_tlv_match));
    non_apple[5] = 0x75u;
    clear_events();
    send_adv_report(0u, 1u, addr_a, non_apple, sizeof(non_apple), -50);
    CHECK(g_event_count == 0u, 405u, g_event_count, 0);

    const uint8_t reset_rules[1] = {0x1eu};
    dispatch_hci_cmd(0xfce9u, reset_rules, sizeof(reset_rules));
    switch_bt_fw_config.rule_rssi_offset = 52u;
    switch_bt_fw_config.rule_type_offset = 53u;
    uint8_t r24[54];
    switch_bt_memset(r24, 0, sizeof(r24));
    r24[0] = 0x32u;
    r24[1] = 0x02u;
    r24[52] = 0xbau;
    r24[53] = 0x0fu;
    dispatch_hci_cmd(0xfce9u, r24, sizeof(r24));

    static const uint8_t adv_t15[] = {0x07, 0xff, 0x4c, 0x00, 0x0f, 0x02, 0x01, 0x02};
    static const uint8_t adv_t16[] = {0x07, 0xff, 0x4c, 0x00, 0x10, 0x02, 0x01, 0x02};
    clear_events();
    send_adv_report(0u, 1u, addr_a, adv_t15, sizeof(adv_t15), -70);
    send_adv_report(0u, 1u, addr_a, adv_t15, sizeof(adv_t15), -71);
    send_adv_report(0u, 1u, addr_a, adv_t16, sizeof(adv_t16), -40);
    CHECK(g_event_count == 1u, 406u, g_event_count, 0);

    r24[52] = 0xb0u;
    dispatch_hci_cmd(0xfce9u, r24, sizeof(r24));
    clear_events();
    send_adv_report(0u, 1u, addr_a, adv_t15, sizeof(adv_t15), -75);
    CHECK(g_event_count == 1u, 407u, g_event_count, 0);

    r24[0] = 0x33u;
    dispatch_hci_cmd(0xfce9u, r24, sizeof(r24));
    clear_events();
    send_adv_report(0u, 1u, addr_a, adv_t16, sizeof(adv_t16), -99);
    CHECK(g_event_count == 1u, 408u, g_event_count, 0);

    for (uint8_t t = 0; t < SWITCH_BT_MAX_RULES; ++t) {
        make_rule(rule_cmd, 0x32u, t, -90, NULL, NULL);
        clear_events();
        dispatch_hci_cmd(0xfce9u, rule_cmd, sizeof(rule_cmd));
        CHECK(g_events[0].params[3] == 0u, 409u, t, g_events[0].params[3]);
    }
    make_rule(rule_cmd, 0x32u, 0xfeu, -90, NULL, NULL);
    clear_events();
    dispatch_hci_cmd(0xfce9u, rule_cmd, sizeof(rule_cmd));
    CHECK(g_events[0].params[3] == 0x07u, 410u, g_events[0].params[3], 0);
    dispatch_hci_cmd(0xfce9u, reset_rules, sizeof(reset_rules));

    const uint8_t pcf_on[2] = {0x05u, 0x00u};
    const uint8_t uuid16_add[12] = {0x07u, 0x00u, 0, 0, 0, 0, 0, 0, 0x02u, 0x00u, 0xb2u, 0xfcu};
    uint8_t uuid128_add[29];
    switch_bt_memset(uuid128_add, 0, sizeof(uuid128_add));
    uuid128_add[0] = 0x50u;
    for (uint8_t i = 0; i < 16u; ++i)
        uuid128_add[13u + i] = (uint8_t)(0x20u + i);

    dispatch_hci_cmd(0xfce9u, pcf_on, sizeof(pcf_on));
    dispatch_hci_cmd(0xfce9u, uuid16_add, sizeof(uuid16_add));
    dispatch_hci_cmd(0xfce9u, uuid128_add, sizeof(uuid128_add));

    const uint8_t v3_add[2] = {0x61u, 0x00u};
    clear_events();
    dispatch_hci_cmd(0xfce9u, v3_add, sizeof(v3_add));
    CHECK(g_events[0].params[3] == 0x01u && g_events[0].params[4] == 0x61u, 411u, g_events[0].params[3], 0);

    static const uint8_t adv_uuid16[] = {0x03, 0x03, 0xb2, 0xfc};
    uint8_t adv_uuid128[18];
    adv_uuid128[0] = 17u;
    adv_uuid128[1] = 0x07u;
    for (uint8_t i = 0; i < 16u; ++i)
        adv_uuid128[2u + i] = (uint8_t)(0x20u + i);

    clear_events();
    send_adv_report(0u, 1u, addr_a, adv_uuid16, sizeof(adv_uuid16), -60);
    send_adv_report(0u, 1u, addr_a, adv_uuid128, sizeof(adv_uuid128), -60);
    send_adv_report(0u, 1u, addr_a, adv_t16, sizeof(adv_t16), -60);
    CHECK(g_event_count == 2u, 412u, g_event_count, 0);

    const uint8_t addr_add[9] = {0x35u, 0x00u, 0x01u, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    dispatch_hci_cmd(0xfce9u, addr_add, sizeof(addr_add));
    clear_events();
    send_adv_report(0u, 3u, addr_b, adv_t16, sizeof(adv_t16), -80);
    send_adv_report(0u, 0u, addr_b, adv_t16, sizeof(adv_t16), -80);
    CHECK(g_event_count == 1u, 413u, g_event_count, 0);

    const uint8_t v3_clear[2] = {0x61u, 0x02u};
    const uint8_t addr_clear[2] = {0x35u, 0x02u};
    clear_events();
    dispatch_hci_cmd(0xfce9u, v3_clear, sizeof(v3_clear));
    CHECK(g_events[0].params[3] == 0u, 414u, g_events[0].params[3], 0);
    dispatch_hci_cmd(0xfce9u, addr_clear, sizeof(addr_clear));
    clear_events();
    send_adv_report(0u, 0u, addr_a, adv_t16, sizeof(adv_t16), -99);
    CHECK(g_event_count == 1u, 415u, g_event_count, 0);

    const uint8_t fce9_other[1] = {0x04u};
    g_orig_fce9_other_calls = 0u;
    dispatch_hci_cmd(0xfce9u, fce9_other, sizeof(fce9_other));
    CHECK(g_orig_fce9_other_calls == 1u, 416u, g_orig_fce9_other_calls, 0);

    make_rule(rule_cmd, 0x32u, 0x05u, -50, NULL, NULL);
    dispatch_hci_cmd(0xfce9u, rule_cmd, sizeof(rule_cmd));
    const uint8_t bg_params[7] = {0x00u, 0xe0u, 0x01u, 0x30u, 0x00u, 0x01u, 0x00u};
    dispatch_hci_cmd(0x200bu, bg_params, sizeof(bg_params));
    dispatch_hci_cmd(0x200cu, scan_on, sizeof(scan_on));
    send_adv_report(0u, 1u, addr_a, multi_tlv_match, sizeof(multi_tlv_match), -40);
    clear_events();
    g_mock_timer_stop_calls = 0u;
    dispatch_hci_cmd(0x0c03u, NULL, 0u);
    CHECK(g_orig_reset_calls == 1u && g_mock_timer_stop_calls == 1u, 417u, g_orig_reset_calls, g_mock_timer_stop_calls);
    CHECK(g_event_count == 1u && switch_bt_le16(g_events[0].params + 1u) == 0x0c03u, 418u, g_event_count, 0);
    clear_events();
    send_adv_report(0u, 0u, addr_a, adv_t16, sizeof(adv_t16), -99);
    CHECK(g_event_count == 1u, 419u, g_event_count, 0);

    switch_bt_test_result.passed++;
}

void switch_bt_test_main(void)
{
    switch_bt_test_result.magic = 0;
    switch_bt_test_result.passed = 0;
    switch_bt_test_result.fail_code = 0;
    switch_bt_test_result.detail0 = 0;
    switch_bt_test_result.detail1 = 0;

    test_guards_and_boot();
    test_add_irk_bugfix();
    test_dup_bypass_and_coalescing();
    test_apple_continuity_filtering();

    switch_bt_test_result.magic = 0x50415353u;
    __asm__ volatile("dsb" ::: "memory");
}
