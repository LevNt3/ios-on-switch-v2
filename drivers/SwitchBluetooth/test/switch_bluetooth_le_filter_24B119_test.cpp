// SwitchBluetoothLeFilter.h against the bytes 24B119's controller and bluetoothd sent on the 22 Nov 2026 boot.
#include <gtest/gtest.h>

#include <vector>

#include "switch_bluetooth_le_filter_harness.h"

namespace {

using Bytes = std::vector<uint8_t>;

// A 0x32 rule as logged: empty blob and mask, then its last two bytes.
Bytes logged(uint8_t byte52, uint8_t byte53)
{
    Bytes p(54, 0);
    p[0] = 0x32;
    p[1] = 0x02;
    p[52] = byte52;
    p[53] = byte53;
    return p;
}

bool take(switch_le_filter &f, const Bytes &p, uint8_t *sub)
{
    return h_le_take(&f, SWITCH_LE_OP_META, p.data(), static_cast<uint8_t>(p.size()), sub);
}

Bytes appleSelection(const switch_le_filter &f)
{
    switch_le_command out[SWITCH_LE_MAX_COMMANDS];
    const unsigned n = h_le_program(&f, out, SWITCH_LE_MAX_COMMANDS);
    EXPECT_EQ(n, 7u);  // no UUIDs or addresses: the Apple filter's selection is the sixth
    return Bytes(out[5].params, out[5].params + out[5].length);
}

TEST(SwitchBluetoothLeFilter24B119, ControllerCapabilities)
{
    const uint8_t caps[] = {0x00, 0x11, 0x01, 0x00, 0x04, 0x80, 0x01, 0x10, 0x01, 0x60, 0x00, 0x14, 0x00, 0x01, 0x01};
    EXPECT_TRUE(h_le_capabilities(caps, sizeof(caps)));
}

TEST(SwitchBluetoothLeFilter24B119, RulesCarryTheRssiFloorThenTheType)
{
    switch_le_filter f{};
    f.apcf = true;
    uint8_t sub = 0;
    ASSERT_TRUE(take(f, logged(0xba, 0x0f), &sub));  // bluetoothd: type 15, RSSI -70
    EXPECT_EQ(sub, 0x32);
    ASSERT_TRUE(take(f, logged(0xa6, 0x05), &sub));  // AirDrop at -90
    ASSERT_TRUE(take(f, logged(0xc4, 0x10), &sub));
    ASSERT_TRUE(take(f, logged(0xc4, 0x07), &sub));
    ASSERT_EQ(f.ruleCount, 4u) << "types 16 and 7 at the same floor stay two rules";
    const uint8_t types[] = {15, 5, 16, 7};
    const int8_t floors[] = {-70, -90, -60, -60};
    for (unsigned i = 0; i < 4; ++i) {
        EXPECT_EQ(f.rules[i].type, types[i]);
        EXPECT_EQ(f.rules[i].rssi, floors[i]);
    }
    EXPECT_EQ(appleSelection(f), (Bytes{0x01, 0x00, 0x02, 0x20, 0x00, 0x00, 0x00, 0x00, 0xa6, 0x00}));

    ASSERT_TRUE(take(f, {0x1e}, &sub));
    ASSERT_TRUE(take(f, logged(0xba, 0x0f), &sub));
    ASSERT_TRUE(take(f, logged(0xb0, 0x0f), &sub));  // type 15 again, at -80
    ASSERT_EQ(f.ruleCount, 1u);
    EXPECT_EQ(appleSelection(f), (Bytes{0x01, 0x00, 0x02, 0x20, 0x00, 0x00, 0x00, 0x00, 0xb0, 0x00}));
}

TEST(SwitchBluetoothLeFilter24B119, TheOtherFilterCommandsAreTaken)
{
    switch_le_filter f{};
    f.apcf = true;
    uint8_t sub = 0;
    ASSERT_TRUE(take(f, {0x01, 0x27, 0x10, 0x05, 0x00}, &sub));
    EXPECT_EQ(sub, 0x01);
    EXPECT_EQ(f.features, 0x00051027u);
    ASSERT_TRUE(take(f, {0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x04, 0x00, 0x00, 0x00, 0x00}, &sub));
    EXPECT_EQ(sub, 0x05);
    EXPECT_TRUE(f.uuidFiltering);
    ASSERT_TRUE(take(f, {0x35, 0x02}, &sub));
    EXPECT_EQ(sub, 0x35);
    ASSERT_TRUE(take(f, {0x1e}, &sub));
    EXPECT_EQ(sub, 0x1e);
}

}  // namespace
