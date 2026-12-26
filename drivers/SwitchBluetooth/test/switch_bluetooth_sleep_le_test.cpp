// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include "switch_bluetooth_sleep_le_harness.h"

namespace {

TEST(SwitchBluetoothSleepLe, PausesAndRestoresScanWithSavedFilterDup)
{
    switch_bt_sleep_le s = {};
    bt_sleep_le_reset(&s);

    const uint8_t scanOn[2] = {1, 1};
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE, scanOn, sizeof(scanOn));
    EXPECT_FALSE(s.scan_enabled);
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE, false, 0);
    EXPECT_TRUE(s.scan_enabled);
    EXPECT_EQ(s.scan_filter_dup, 1u);

    bt_sleep_le_begin_pause(&s);
    switch_bt_sleep_le_cmd cmd = {};
    ASSERT_TRUE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE);
    EXPECT_EQ(cmd.length, 2u);
    EXPECT_EQ(cmd.params[0], 0u);
    EXPECT_EQ(cmd.params[1], 0u);
    bt_sleep_le_pause_done(&s, true);
    EXPECT_FALSE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_FALSE(s.scan_enabled);
    EXPECT_TRUE(bt_sleep_le_has_paused(&s));
    EXPECT_STREQ(bt_sleep_le_paused_note(&s), ", LE scan paused");

    bt_sleep_le_begin_restore(&s);
    ASSERT_TRUE(bt_sleep_le_next_restore(&s, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE);
    EXPECT_EQ(cmd.length, 2u);
    EXPECT_EQ(cmd.params[0], 1u);
    EXPECT_EQ(cmd.params[1], 1u);
    bt_sleep_le_restore_done(&s, true, true);
    EXPECT_FALSE(bt_sleep_le_next_restore(&s, &cmd));
    EXPECT_TRUE(s.scan_enabled);
    EXPECT_FALSE(bt_sleep_le_has_paused(&s));
}

TEST(SwitchBluetoothSleepLe, DarkWakeReSleepPreservesPausedAndRePausesMidRestore)
{
    switch_bt_sleep_le s = {};
    bt_sleep_le_reset(&s);

    const uint8_t scanOn[2] = {1, 0};
    const uint8_t advOn[1] = {1};
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE, scanOn, sizeof(scanOn));
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE, false, 0);
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE, advOn, sizeof(advOn));
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE, false, 0);

    bt_sleep_le_begin_pause(&s);
    switch_bt_sleep_le_cmd cmd = {};
    ASSERT_TRUE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE);
    bt_sleep_le_pause_done(&s, true);
    ASSERT_TRUE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE);
    bt_sleep_le_pause_done(&s, true);
    EXPECT_STREQ(bt_sleep_le_paused_note(&s), ", LE scan/adv paused");

    // Re-sleep before wake restore starts: paused flags stay set with no redundant HCI commands.
    bt_sleep_le_begin_pause(&s);
    EXPECT_FALSE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_TRUE(s.scan_paused);
    EXPECT_TRUE(s.adv_paused);

    // Wake restores scan, then dark-wake re-sleep hits before adv restores: only scan needs re-pausing.
    bt_sleep_le_begin_restore(&s);
    ASSERT_TRUE(bt_sleep_le_next_restore(&s, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE);
    bt_sleep_le_restore_done(&s, true, false);
    EXPECT_FALSE(s.scan_paused);
    EXPECT_TRUE(s.scan_enabled);
    EXPECT_TRUE(s.adv_paused);

    bt_sleep_le_begin_pause(&s);
    ASSERT_TRUE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE);
    bt_sleep_le_pause_done(&s, true);
    EXPECT_FALSE(bt_sleep_le_next_pause(&s, &cmd));
    EXPECT_TRUE(s.scan_paused);
    EXPECT_TRUE(s.adv_paused);
}

TEST(SwitchBluetoothSleepLe, LeMetaCoexAndResetKeepControllerStateExact)
{
    switch_bt_sleep_le s = {};
    bt_sleep_le_reset(&s);

    const uint8_t advOn[1] = {1};
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE, advOn, sizeof(advOn));
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_ADV_ENABLE, false, 0);
    EXPECT_TRUE(s.adv_enabled);

    // Peripheral connection stops advertising autonomously; central connection does not.
    const uint8_t centralConn[4] = {0, 0x10, 0x00, 0};
    bt_sleep_le_on_le_meta(&s, SWITCH_BT_LE_META_CONN_COMPLETE, centralConn, sizeof(centralConn));
    EXPECT_TRUE(s.adv_enabled);
    const uint8_t periphConn[4] = {0, 0x11, 0x00, 1};
    bt_sleep_le_on_le_meta(&s, SWITCH_BT_LE_META_ENH_CONN_COMPLETE, periphConn, sizeof(periphConn));
    EXPECT_FALSE(s.adv_enabled);

    // Coex scan off/on updates controller-committed scan state.
    bt_sleep_le_on_coex_scan(&s, true, 1);
    EXPECT_TRUE(s.scan_enabled);
    EXPECT_EQ(s.scan_filter_dup, 1u);
    bt_sleep_le_on_coex_scan(&s, false, 0);
    EXPECT_FALSE(s.scan_enabled);

    // Extended scan tracked only when continuous (duration=0, period=0), cleared on scan timeout.
    const uint8_t timedExt[6] = {1, 1, 10, 0, 0, 0};
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE, timedExt, sizeof(timedExt));
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE, false, 0);
    EXPECT_FALSE(s.ext_scan_enabled);

    const uint8_t contExt[6] = {1, 1, 0, 0, 0, 0};
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE, contExt, sizeof(contExt));
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_EXT_SCAN_ENABLE, false, 0);
    EXPECT_TRUE(s.ext_scan_enabled);
    bt_sleep_le_on_le_meta(&s, SWITCH_BT_LE_META_SCAN_TIMEOUT, nullptr, 0);
    EXPECT_FALSE(s.ext_scan_enabled);

    // HCI Reset clears all state once completed with status 0.
    const uint8_t scanOn[2] = {1, 1};
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE, scanOn, sizeof(scanOn));
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_LE_SET_SCAN_ENABLE, false, 0);
    EXPECT_TRUE(s.scan_enabled);
    bt_sleep_le_on_client_tx(&s, SWITCH_BT_SLEEP_OP_RESET, nullptr, 0);
    bt_sleep_le_on_client_complete(&s, SWITCH_BT_SLEEP_OP_RESET, false, 0);
    EXPECT_FALSE(s.scan_enabled);
    EXPECT_FALSE(bt_sleep_le_has_paused(&s));
}

}  // namespace
