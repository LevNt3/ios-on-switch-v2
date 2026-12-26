// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "bazel/testing/source_text.h"
#include "drivers/SwitchBluetooth/SwitchBluetoothLeFilter.h"
#include "drivers/SwitchBluetooth/firmware/payload.h"
#include "switch_bluetooth_patch_harness.h"

namespace {

struct EmittedRecord {
    uint16_t opcode;
    std::vector<uint8_t> params;
};

int captureRecord(void *ctx, uint16_t opcode, const uint8_t *params, uint8_t length)
{
    auto *out = static_cast<std::vector<EmittedRecord> *>(ctx);
    out->push_back({opcode, std::vector<uint8_t>(params, params + length)});
    return 0;
}

uint32_t le32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::vector<uint8_t> loadStockHcd()
{
    const std::string raw = switch_ios::test::SourceText("../../../bazel/pinned/firmware/BCM4356A3.hcd");
    return std::vector<uint8_t>(raw.begin(), raw.end());
}

TEST(SwitchBluetoothPatch, PatchesRealStockHcdAndValidatesBrcmCfgd)
{
    const std::vector<uint8_t> stock = loadStockHcd();
    ASSERT_EQ(stock.size(), 38950u);
    const std::vector<uint8_t> snapshot = stock;

    switch_bt_hcd_plan plan{};
    ASSERT_TRUE(h_patch_plan_init(stock.data(), static_cast<uint32_t>(stock.size()), switch_bt_fw_begin,
                                  switch_bt_fw_end, &plan));
    EXPECT_EQ(plan.cfgd_addr, 0x00218042u);
    EXPECT_EQ(plan.cfgd_body_len, 0x1297u);
    EXPECT_EQ(plan.cfgd_end_addr, 0x002192e9u);

    std::vector<EmittedRecord> emitted;
    uint32_t count = 0;
    const int err =
        h_patch_emit(stock.data(), static_cast<uint32_t>(stock.size()), &plan, switch_bt_fw_begin, switch_bt_fw_entry,
                     switch_bt_fw_payload, static_cast<uint32_t>(sizeof(switch_bt_fw_payload)), SWITCH_LE_RULE_TYPE,
                     SWITCH_LE_RULE_RSSI, captureRecord, &emitted, &count);
    ASSERT_EQ(err, 0);
    EXPECT_EQ(count, emitted.size());
    EXPECT_EQ(stock, snapshot) << "stock HCD bytes must never be mutated";

    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.back().opcode, SWITCH_BT_HCD_OP_LAUNCH_RAM);
    ASSERT_EQ(emitted.back().params.size(), 4u);
    EXPECT_EQ(le32(emitted.back().params.data()), 0xffffffffu);

    // Replay every Write_RAM record into virtual BCM4356A3 RAM.
    std::map<uint32_t, uint8_t> ram;
    for (size_t i = 0; i + 1 < emitted.size(); ++i) {
        ASSERT_EQ(emitted[i].opcode, SWITCH_BT_HCD_OP_WRITE_RAM);
        ASSERT_GE(emitted[i].params.size(), 4u);
        ASSERT_LE(emitted[i].params.size(), 255u);
        const uint32_t addr = le32(emitted[i].params.data());
        for (size_t j = 4; j < emitted[i].params.size(); ++j)
            ram[addr + static_cast<uint32_t>(j - 4u)] = emitted[i].params[j];
    }

    // Verify BRCMcfgD header and parse every LEB128 TLV to its 0xFE 00 00 terminator.
    uint8_t hdr[16] = {};
    for (uint32_t i = 0; i < 16u; ++i) {
        ASSERT_TRUE(ram.count(plan.cfgd_addr + i));
        hdr[i] = ram[plan.cfgd_addr + i];
    }
    EXPECT_EQ(std::memcmp(hdr, "BRCMcfgD", 8), 0);
    EXPECT_EQ(le32(hdr + 8u), 0u);
    const uint32_t newLen = le32(hdr + 12u);
    EXPECT_EQ(newLen, plan.cfgd_body_len + SWITCH_BT_HCD_INIT_TLV_LEN);

    uint32_t pos = plan.cfgd_addr + 16u;
    std::vector<uint32_t> initFns;
    for (;;) {
        ASSERT_TRUE(ram.count(pos));
        const uint8_t t0 = ram[pos++];
        if (t0 == 0xfeu) {
            EXPECT_EQ(ram[pos], 0x00u);
            EXPECT_EQ(ram[pos + 1u], 0x00u);
            pos += 2u;
            break;
        }
        const uint8_t t1 = ram[pos++];
        const uint16_t tag = static_cast<uint16_t>(t0 | (static_cast<uint16_t>(t1) << 8));
        uint32_t tlvLen = 0u;
        unsigned shift = 0u;
        for (;;) {
            const uint8_t b = ram[pos++];
            tlvLen |= static_cast<uint32_t>(b & 0x7fu) << shift;
            if ((b & 0x80u) == 0u)
                break;
            shift += 7u;
        }
        if (tag == 0x0106u) {
            ASSERT_EQ(tlvLen, 4u);
            uint8_t fnBytes[4] = {ram[pos], ram[pos + 1u], ram[pos + 2u], ram[pos + 3u]};
            initFns.push_back(le32(fnBytes));
        }
        pos += tlvLen;
    }
    EXPECT_EQ(pos, plan.cfgd_addr + 16u + newLen);
    ASSERT_GE(initFns.size(), 2u);
    bool sawStockInit = false;
    for (size_t i = 0; i + 1 < initFns.size(); ++i) {
        if (initFns[i] == 0x000d7808u)
            sawStockInit = true;
    }
    EXPECT_TRUE(sawStockInit) << "stock SRAM 0x0d7808 init must run before our appended 0x0106";
    EXPECT_EQ(initFns.back(), switch_bt_fw_entry & ~1u) << "our 0x0106 init must run last";

    // Verify the island config header at 0x0020d5e8 carries this IPSW kind's exact rule offsets.
    uint8_t cfg[8] = {};
    for (uint32_t i = 0; i < 8u; ++i) {
        ASSERT_TRUE(ram.count(switch_bt_fw_begin + i));
        cfg[i] = ram[switch_bt_fw_begin + i];
    }
    EXPECT_EQ(le32(cfg), SWITCH_BT_CFG_MAGIC);
    EXPECT_EQ(cfg[4], SWITCH_BT_FW_VERSION);
    EXPECT_EQ(cfg[5], SWITCH_LE_RULE_TYPE);
    EXPECT_EQ(cfg[6], SWITCH_LE_RULE_RSSI);
    EXPECT_EQ(cfg[7], 0u);

    // Verify all remaining payload bytes landed verbatim.
    for (size_t i = 8; i < sizeof(switch_bt_fw_payload); ++i) {
        ASSERT_TRUE(ram.count(switch_bt_fw_begin + static_cast<uint32_t>(i)));
        EXPECT_EQ(ram[switch_bt_fw_begin + static_cast<uint32_t>(i)], switch_bt_fw_payload[i]);
    }
}

TEST(SwitchBluetoothPatch, RejectsMalformedOrOverlappingHcds)
{
    std::vector<uint8_t> hcd = loadStockHcd();
    switch_bt_hcd_plan plan{};

    // Overlapping island range (hits stock RAM writes at 0x0020d050..0x0020d5e8).
    EXPECT_FALSE(h_patch_plan_init(hcd.data(), static_cast<uint32_t>(hcd.size()), 0x0020d500u, 0x0020d600u, &plan));

    // Truncated HCD.
    EXPECT_FALSE(h_patch_plan_init(hcd.data(), static_cast<uint32_t>(hcd.size() - 1u), switch_bt_fw_begin,
                                   switch_bt_fw_end, &plan));

    // Corrupted BRCMcfgD magic.
    std::vector<uint8_t> badMagic = hcd;
    for (size_t i = 0; i + 8 <= badMagic.size(); ++i) {
        if (std::memcmp(badMagic.data() + i, "BRCMcfgD", 8) == 0) {
            badMagic[i] = 'X';
            break;
        }
    }
    EXPECT_FALSE(h_patch_plan_init(badMagic.data(), static_cast<uint32_t>(badMagic.size()), switch_bt_fw_begin,
                                   switch_bt_fw_end, &plan));

    // Corrupted 0xFE end marker.
    std::vector<uint8_t> badTail = hcd;
    for (size_t i = 0; i + 3 <= badTail.size(); ++i) {
        if (badTail[i] == 0x40u && badTail[i + 1] == 0x0bu && badTail[i + 2] == 0xfeu) {
            badTail[i + 2] = 0xffu;
            break;
        }
    }
    EXPECT_FALSE(h_patch_plan_init(badTail.data(), static_cast<uint32_t>(badTail.size()), switch_bt_fw_begin,
                                   switch_bt_fw_end, &plan));
}

TEST(SwitchBluetoothPatch, ValidatesProbeVscReply)
{
    const uint8_t ok[SWITCH_BT_PROBE_REPLY_LEN] = {
        0x00u, 'S', 'W', 'B', 'T', SWITCH_BT_FW_VERSION, SWITCH_BT_FEAT_ALL, SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI,
    };
    uint8_t feats = 0;
    EXPECT_TRUE(h_patch_probe_ok(ok, sizeof(ok), SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI, &feats));
    EXPECT_EQ(feats, SWITCH_BT_FEAT_ALL);

    // Wrong IPSW offsets rejected.
    EXPECT_FALSE(h_patch_probe_ok(ok, sizeof(ok), SWITCH_LE_RULE_RSSI, SWITCH_LE_RULE_TYPE, &feats));
    // Non-zero HCI status (e.g., 0x01 Unknown Command when guards failed) rejected.
    uint8_t bad[sizeof(ok)];
    std::memcpy(bad, ok, sizeof(ok));
    bad[0] = 0x01u;
    EXPECT_FALSE(h_patch_probe_ok(bad, sizeof(bad), SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI, &feats));
    // Truncated reply rejected.
    EXPECT_FALSE(h_patch_probe_ok(ok, sizeof(ok) - 1u, SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI, &feats));
    // Missing feature bit rejected.
    std::memcpy(bad, ok, sizeof(ok));
    bad[6] = SWITCH_BT_FEAT_ALL & ~SWITCH_BT_FEAT_APPLE_FILTER;
    EXPECT_FALSE(h_patch_probe_ok(bad, sizeof(bad), SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI, &feats));
}

}  // namespace
