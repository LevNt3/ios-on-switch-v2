// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstring>

#include "switch_bluetooth_hci_harness.h"

namespace {

TEST(SwitchBluetoothHciTxQueue, WrapsAndReturnsBackpressureWhenFull)
{
    uint8_t storage[64] = {};
    switch_bt_tx_queue q = {};
    bt_hci_tx_init(&q, storage, sizeof(storage));
    EXPECT_TRUE(bt_hci_tx_empty(&q));

    uint8_t a[40];
    uint8_t b[32];
    std::memset(a, 0xaa, sizeof(a));
    std::memset(b, 0xbb, sizeof(b));
    EXPECT_TRUE(bt_hci_tx_push(&q, a, sizeof(a), true, 0x0c03));
    EXPECT_FALSE(bt_hci_tx_push(&q, b, sizeof(b), false, 0));

    const switch_bt_tx_item *head = bt_hci_tx_peek(&q);
    ASSERT_NE(head, nullptr);
    EXPECT_EQ(head->length, sizeof(a));
    EXPECT_EQ(head->opcode, 0x0c03u);
    EXPECT_EQ(head->is_cmd, 1u);
    uint8_t out[40] = {};
    bt_hci_tx_copy_head(&q, out);
    EXPECT_EQ(std::memcmp(out, a, sizeof(a)), 0);
    bt_hci_tx_pop(&q);
    EXPECT_TRUE(bt_hci_tx_empty(&q));

    EXPECT_TRUE(bt_hci_tx_push(&q, b, sizeof(b), false, 0));
    head = bt_hci_tx_peek(&q);
    ASSERT_NE(head, nullptr);
    EXPECT_EQ(head->length, sizeof(b));
    EXPECT_EQ(head->is_cmd, 0u);
    uint8_t outB[32] = {};
    bt_hci_tx_copy_head(&q, outB);
    EXPECT_EQ(std::memcmp(outB, b, sizeof(b)), 0);
    bt_hci_tx_pop(&q);
    EXPECT_TRUE(bt_hci_tx_empty(&q));
}

TEST(SwitchBluetoothHciTxQueue, CanPushChecksBytesAndItemsBeforeMutation)
{
    uint8_t storage[64] = {};
    switch_bt_tx_queue q = {};
    bt_hci_tx_init(&q, storage, sizeof(storage));

    EXPECT_TRUE(bt_hci_tx_can_push(&q, 64, 1));
    EXPECT_FALSE(bt_hci_tx_can_push(&q, 65, 1));
    EXPECT_TRUE(bt_hci_tx_can_push(&q, 64, SWITCH_BT_TX_ITEMS));
    EXPECT_FALSE(bt_hci_tx_can_push(&q, 64, SWITCH_BT_TX_ITEMS + 1u));

    uint8_t chunk[20];
    std::memset(chunk, 0x55, sizeof(chunk));
    ASSERT_TRUE(bt_hci_tx_push(&q, chunk, sizeof(chunk), false, 0));
    EXPECT_TRUE(bt_hci_tx_can_push(&q, 44, 2));
    EXPECT_FALSE(bt_hci_tx_can_push(&q, 45, 2));

    bt_hci_tx_pop(&q);
    EXPECT_TRUE(bt_hci_tx_can_push(&q, 64, 4));

    uint8_t bigStorage[512] = {};
    switch_bt_tx_queue bigQ = {};
    bt_hci_tx_init(&bigQ, bigStorage, sizeof(bigStorage));
    for (uint32_t i = 0; i < SWITCH_BT_TX_ITEMS; ++i) {
        const uint8_t byte = static_cast<uint8_t>(i);
        ASSERT_TRUE(bt_hci_tx_can_push(&bigQ, 1, 1));
        ASSERT_TRUE(bt_hci_tx_push(&bigQ, &byte, 1, false, 0));
    }
    EXPECT_FALSE(bt_hci_tx_can_push(&bigQ, 1, 1));
    EXPECT_FALSE(bt_hci_tx_push(&bigQ, chunk, 1, false, 0));
}

TEST(SwitchBluetoothHciSeq, ApcfCompletesAsynchronouslyAndCachesProgram)
{
    switch_le_filter f = {};
    f.apcf = true;
    f.ruleCount = 1;
    f.rules[0] = {0x10, -70};

    switch_bt_hci_seq seq = {};
    switch_bt_hci_done imm = {};
    ASSERT_TRUE(bt_hci_seq_start_apcf(&seq, &f, SWITCH_LE_OP_META, SWITCH_LE_META_RULE_ADD, &imm));
    EXPECT_FALSE(imm.send_answer);
    EXPECT_TRUE(bt_hci_seq_has_work(&seq));
    switch_bt_hci_done overlap = {};
    EXPECT_FALSE(bt_hci_seq_start_apcf(&seq, &f, SWITCH_LE_OP_META, SWITCH_LE_META_RULE_ADD, &overlap));

    unsigned steps = 0;
    switch_bt_hci_done done = {};
    switch_le_command cmd = {};
    while (bt_hci_seq_next(&seq, &cmd)) {
        EXPECT_EQ(cmd.opcode, SWITCH_LE_OP_APCF);
        EXPECT_FALSE(bt_hci_seq_next(&seq, &cmd));
        ++steps;
        bt_hci_seq_complete(&seq, &f, 0, nullptr, 0, &done);
    }
    EXPECT_GT(steps, 1u);
    EXPECT_TRUE(done.send_answer);
    EXPECT_EQ(done.answer_opcode, SWITCH_LE_OP_META);
    EXPECT_EQ(done.answer_status, 0u);
    EXPECT_EQ(done.answer_sub, SWITCH_LE_META_RULE_ADD);
    EXPECT_FALSE(done.apcf_failed);
    EXPECT_EQ(f.programmedCount, steps);

    switch_bt_hci_done repeat = {};
    ASSERT_TRUE(bt_hci_seq_start_apcf(&seq, &f, SWITCH_LE_OP_META, SWITCH_LE_META_RULE_ADD, &repeat));
    EXPECT_TRUE(repeat.send_answer);
    EXPECT_EQ(repeat.answer_status, 0u);
    EXPECT_FALSE(bt_hci_seq_has_work(&seq));
}

TEST(SwitchBluetoothHciSeq, ApcfTimeoutFailsWithoutHangingAndDisablesApcf)
{
    switch_le_filter f = {};
    f.apcf = true;
    f.ruleCount = 1;
    f.rules[0] = {0x10, -70};

    switch_bt_hci_seq seq = {};
    switch_bt_hci_done imm = {};
    ASSERT_TRUE(bt_hci_seq_start_apcf(&seq, &f, SWITCH_LE_OP_META, SWITCH_LE_META_RULE_ADD, &imm));

    switch_le_command cmd = {};
    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    switch_bt_hci_done done = {};
    bt_hci_seq_complete(&seq, &f, SWITCH_LE_SEND_NO_ANSWER, nullptr, 0, &done);
    EXPECT_TRUE(done.apcf_failed);
    EXPECT_EQ(done.apcf_failure.status, SWITCH_LE_SEND_NO_ANSWER);
    EXPECT_TRUE(done.send_answer);
    EXPECT_EQ(done.answer_status, SWITCH_LE_HARDWARE_FAILURE);
    EXPECT_FALSE(f.apcf);
    EXPECT_FALSE(bt_hci_seq_has_work(&seq));
}

TEST(SwitchBluetoothHciSeq, ApcfControllerRefusalSendsDisableBeforeReplying)
{
    switch_le_filter f = {};
    f.apcf = true;
    f.ruleCount = 1;
    f.rules[0] = {0x10, -70};

    switch_bt_hci_seq seq = {};
    switch_bt_hci_done imm = {};
    ASSERT_TRUE(bt_hci_seq_start_apcf(&seq, &f, SWITCH_LE_OP_META, SWITCH_LE_META_RULE_ADD, &imm));

    switch_le_command cmd = {};
    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    switch_bt_hci_done done = {};
    bt_hci_seq_complete(&seq, &f, 0x12, nullptr, 0, &done);
    EXPECT_FALSE(done.send_answer);
    EXPECT_FALSE(f.apcf);

    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_LE_OP_APCF);
    EXPECT_EQ(cmd.params[0], SWITCH_APCF_ENABLE);
    EXPECT_EQ(cmd.params[1], 0u);
    bt_hci_seq_complete(&seq, &f, 0, nullptr, 0, &done);
    EXPECT_TRUE(done.apcf_failed);
    EXPECT_TRUE(done.send_answer);
    EXPECT_EQ(done.answer_status, 0x12u);
    EXPECT_FALSE(bt_hci_seq_has_work(&seq));
}

TEST(SwitchBluetoothHciSeq, CoexScanAndAfhAdvanceByCompletions)
{
    switch_le_filter f = {};
    switch_bt_hci_seq seq = {};
    const uint8_t scan[7] = {0, 0x20, 0x01, 0x10, 0x00, 0, 0};
    bt_hci_seq_start_coex_scan(&seq, true, 1, scan, sizeof(scan));

    switch_le_command cmd = {};
    switch_bt_hci_done done = {};
    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_OP_LE_SET_SCAN_ENABLE);
    EXPECT_EQ(cmd.params[0], 0u);
    bt_hci_seq_complete(&seq, &f, 0, nullptr, 0, &done);
    EXPECT_FALSE(done.coex_scan_applied);

    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_COEX_OP_LE_SCAN_PARAMS);
    bt_hci_seq_complete(&seq, &f, 0, nullptr, 0, &done);
    EXPECT_TRUE(done.coex_scan_applied);
    EXPECT_EQ(done.coex_scan_len, sizeof(scan));

    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_BT_OP_LE_SET_SCAN_ENABLE);
    EXPECT_EQ(cmd.params[0], 1u);
    bt_hci_seq_complete(&seq, &f, 0, nullptr, 0, &done);
    EXPECT_FALSE(bt_hci_seq_has_work(&seq));

    uint8_t map[10];
    unsigned first = 0;
    unsigned last = 0;
    const unsigned usable = switch_coex_afh_map(2437, map, &first, &last);
    const uint16_t handles[2] = {0x000b, 0x000c};
    bt_hci_seq_start_afh_read(&seq, 2437, map, first, last, usable, handles, 2);

    uint8_t reply[13] = {0x0b, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_COEX_OP_READ_AFH_MAP);
    bt_hci_seq_complete(&seq, &f, 0, reply, sizeof(reply), &done);
    EXPECT_FALSE(done.afh_reads_done);

    ASSERT_TRUE(bt_hci_seq_next(&seq, &cmd));
    EXPECT_EQ(cmd.opcode, SWITCH_COEX_OP_READ_AFH_MAP);
    bt_hci_seq_complete(&seq, &f, 0, reply, sizeof(reply), &done);
    EXPECT_TRUE(done.afh_reads_done);
    EXPECT_TRUE(done.afh_on_wifi);
    EXPECT_EQ(done.afh_handle_count, 2u);
}

}  // namespace
