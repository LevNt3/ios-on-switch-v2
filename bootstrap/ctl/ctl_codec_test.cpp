// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <stdint.h>
#include <string>
#include <vector>

#include "bootstrap/ctl/ctl_codec.h"

TEST(SwitchCtlCodec, AsciiToHidCoversPrintableAndControls)
{
    SwitchCtlKeyChord c = {};
    ASSERT_TRUE(switch_ctl_ascii_to_hid('a', &c));
    EXPECT_EQ(c.usage, 0x04u);
    EXPECT_EQ(c.modifiers, 0u);

    ASSERT_TRUE(switch_ctl_ascii_to_hid('Z', &c));
    EXPECT_EQ(c.usage, 0x1du);
    EXPECT_EQ(c.modifiers, kSwitchModLShift);

    ASSERT_TRUE(switch_ctl_ascii_to_hid('0', &c));
    EXPECT_EQ(c.usage, 0x27u);
    EXPECT_EQ(c.modifiers, 0u);

    ASSERT_TRUE(switch_ctl_ascii_to_hid('!', &c));
    EXPECT_EQ(c.usage, 0x1eu);
    EXPECT_EQ(c.modifiers, kSwitchModLShift);

    ASSERT_TRUE(switch_ctl_ascii_to_hid('\n', &c));
    EXPECT_EQ(c.usage, 0x28u);
    EXPECT_EQ(c.modifiers, 0u);

    for (char ch = 0x20; ch <= 0x7e; ++ch)
        EXPECT_TRUE(switch_ctl_ascii_to_hid(ch, &c)) << static_cast<int>(ch);

    EXPECT_FALSE(switch_ctl_ascii_to_hid('\x01', &c));
    EXPECT_FALSE(switch_ctl_ascii_to_hid('\x7f', &c));
}

TEST(SwitchCtlCodec, KeyAndModifierParsing)
{
    uint8_t usage = 0;
    ASSERT_TRUE(switch_ctl_parse_key("0x28", &usage));
    EXPECT_EQ(usage, 0x28u);
    ASSERT_TRUE(switch_ctl_parse_key("ENTER", &usage));
    EXPECT_EQ(usage, 0x28u);
    ASSERT_TRUE(switch_ctl_parse_key("a", &usage));
    EXPECT_EQ(usage, 0x04u);
    ASSERT_TRUE(switch_ctl_parse_key("f12", &usage));
    EXPECT_EQ(usage, 0x45u);
    EXPECT_FALSE(switch_ctl_parse_key("256", &usage));
    EXPECT_FALSE(switch_ctl_parse_key("bogus", &usage));

    uint8_t mods = 0;
    ASSERT_TRUE(switch_ctl_parse_modifiers("shift+cmd", &mods));
    EXPECT_EQ(mods, static_cast<uint8_t>(kSwitchModLShift | kSwitchModLGui));
    ASSERT_TRUE(switch_ctl_parse_modifiers("0x05", &mods));
    EXPECT_EQ(mods, 0x05u);
    ASSERT_TRUE(switch_ctl_parse_modifiers("none", &mods));
    EXPECT_EQ(mods, 0u);
    EXPECT_FALSE(switch_ctl_parse_modifiers("shift+nope", &mods));
}

TEST(SwitchCtlCodec, ButtonAndActionParsing)
{
    uint8_t btn = 0;
    bool wake = false;
    bool lock = false;
    ASSERT_TRUE(switch_ctl_parse_button("home", &btn, &wake, &lock));
    EXPECT_EQ(btn, kSwitchHidButtonHome);
    EXPECT_FALSE(wake);
    EXPECT_FALSE(lock);

    ASSERT_TRUE(switch_ctl_parse_button("wake", &btn, &wake, &lock));
    EXPECT_EQ(btn, kSwitchHidButtonPower);
    EXPECT_TRUE(wake);
    EXPECT_FALSE(lock);

    ASSERT_TRUE(switch_ctl_parse_button("lock", &btn, &wake, &lock));
    EXPECT_EQ(btn, kSwitchHidButtonPower);
    EXPECT_FALSE(wake);
    EXPECT_TRUE(lock);

    ASSERT_TRUE(switch_ctl_parse_button("capture", &btn, &wake, &lock));
    EXPECT_EQ(btn, kSwitchHidButtonCapture);

    EXPECT_FALSE(switch_ctl_parse_button("unknown", &btn, &wake, &lock));

    uint8_t action = 0;
    ASSERT_TRUE(switch_ctl_parse_action("click", &action));
    EXPECT_EQ(action, kSwitchHidActionClick);
    ASSERT_TRUE(switch_ctl_parse_action("down", &action));
    EXPECT_EQ(action, kSwitchHidActionDown);
    ASSERT_TRUE(switch_ctl_parse_action("up", &action));
    EXPECT_EQ(action, kSwitchHidActionUp);
    EXPECT_FALSE(switch_ctl_parse_action("hold", &action));
}

TEST(SwitchCtlCodec, SwipeInterpolationEndpointsAndMidpoint)
{
    uint16_t x = 0;
    uint16_t y = 0;
    switch_ctl_swipe_point(100, 600, 500, 200, 0, 10, &x, &y);
    EXPECT_EQ(x, 100u);
    EXPECT_EQ(y, 600u);

    switch_ctl_swipe_point(100, 600, 500, 200, 5, 10, &x, &y);
    EXPECT_EQ(x, 300u);
    EXPECT_EQ(y, 400u);

    switch_ctl_swipe_point(100, 600, 500, 200, 10, 10, &x, &y);
    EXPECT_EQ(x, 500u);
    EXPECT_EQ(y, 200u);
}

TEST(SwitchCtlCodec, RotationMatchesPortraitNativeGeometry)
{
    EXPECT_EQ(switch_ctl_auto_rotation(true, 4), 90u);   // handheld landscape right
    EXPECT_EQ(switch_ctl_auto_rotation(true, 3), 270u);  // flipped landscape left
    EXPECT_EQ(switch_ctl_auto_rotation(true, 1), 0u);    // portrait
    EXPECT_EQ(switch_ctl_auto_rotation(true, 2), 180u);  // portrait upside down
    EXPECT_EQ(switch_ctl_auto_rotation(true, 0), 90u);   // unknown defaults to handheld landscape
    EXPECT_EQ(switch_ctl_auto_rotation(false, 4), 0u);

    // 2x3 portrait source with padded stride (16 bytes/row). Distinct RGBA marker per pixel.
    // Row 0: A B
    // Row 1: C D
    // Row 2: E F
    // 90 deg CW -> 3x2 landscape:
    // Row 0: E C A
    // Row 1: F D B
    const uint32_t stride = 16;
    std::vector<uint8_t> src(static_cast<size_t>(3u) * stride, 0);
    const auto setPx = [&](uint32_t col, uint32_t row, uint8_t tag) {
        uint8_t *p = src.data() + static_cast<size_t>(row) * stride + static_cast<size_t>(col) * 4u;
        p[0] = tag;
        p[1] = static_cast<uint8_t>(tag + 1);
        p[2] = static_cast<uint8_t>(tag + 2);
        p[3] = 0xff;
    };
    setPx(0, 0, 10);  // A
    setPx(1, 0, 20);  // B
    setPx(0, 1, 30);  // C
    setPx(1, 1, 40);  // D
    setPx(0, 2, 50);  // E
    setPx(1, 2, 60);  // F

    std::vector<uint8_t> dst;
    uint32_t w = 0;
    uint32_t h = 0;
    ASSERT_TRUE(switch_ctl_rotate_bgra(src.data(), 2, 3, stride, 90, &dst, &w, &h));
    ASSERT_EQ(w, 3u);
    ASSERT_EQ(h, 2u);
    const auto at = [&](uint32_t x, uint32_t y) {
        return dst[(static_cast<size_t>(y) * w + x) * 4u];
    };
    EXPECT_EQ(at(0, 0), 50u);  // E
    EXPECT_EQ(at(1, 0), 30u);  // C
    EXPECT_EQ(at(2, 0), 10u);  // A
    EXPECT_EQ(at(0, 1), 60u);  // F
    EXPECT_EQ(at(1, 1), 40u);  // D
    EXPECT_EQ(at(2, 1), 20u);  // B

    // 270 deg CW -> 3x2:
    // Row 0: B D F
    // Row 1: A C E
    ASSERT_TRUE(switch_ctl_rotate_bgra(src.data(), 2, 3, stride, 270, &dst, &w, &h));
    ASSERT_EQ(w, 3u);
    ASSERT_EQ(h, 2u);
    EXPECT_EQ(at(0, 0), 20u);
    EXPECT_EQ(at(1, 0), 40u);
    EXPECT_EQ(at(2, 0), 60u);
    EXPECT_EQ(at(0, 1), 10u);
    EXPECT_EQ(at(1, 1), 30u);
    EXPECT_EQ(at(2, 1), 50u);

    // 180 deg -> 2x3:
    // Row 0: F E
    // Row 1: D C
    // Row 2: B A
    ASSERT_TRUE(switch_ctl_rotate_bgra(src.data(), 2, 3, stride, 180, &dst, &w, &h));
    ASSERT_EQ(w, 2u);
    ASSERT_EQ(h, 3u);
    EXPECT_EQ(at(0, 0), 60u);
    EXPECT_EQ(at(1, 0), 50u);
    EXPECT_EQ(at(0, 2), 20u);
    EXPECT_EQ(at(1, 2), 10u);
}

TEST(SwitchCtlCodec, JsonEscapingAndKvParsing)
{
    EXPECT_EQ(switch_ctl_json_escape("a\"b\\c\n\x07"), "\"a\\\"b\\\\c\\n\\u0007\"");

    const auto kvs = switch_ctl_parse_kv_line("ready=1 fan_profile=handheld soc_mc=43500 rail5v=0x3");
    ASSERT_EQ(kvs.size(), 4u);
    EXPECT_EQ(kvs[0].first, "ready");
    EXPECT_EQ(switch_ctl_format_json_scalar(kvs[0].second), "1");
    EXPECT_EQ(switch_ctl_format_json_scalar(kvs[1].second), "\"handheld\"");
    EXPECT_EQ(switch_ctl_format_json_scalar(kvs[2].second), "43500");
    EXPECT_EQ(switch_ctl_format_json_scalar(kvs[3].second), "3");
    EXPECT_EQ(switch_ctl_format_json_scalar("-12"), "-12");
}
