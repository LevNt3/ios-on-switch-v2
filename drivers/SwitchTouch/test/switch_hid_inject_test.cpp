// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include "../SwitchHIDInjectABI.h"

TEST(SwitchHIDInject, LandscapeToPortraitNativeCornersAndBounds)
{
    uint16_t rx = 0;
    uint16_t ry = 0;

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 0, 0, true, &rx, &ry));
    EXPECT_EQ(rx, 0u);
    EXPECT_EQ(ry, 1279u);

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 1279, 0, true, &rx, &ry));
    EXPECT_EQ(rx, 0u);
    EXPECT_EQ(ry, 0u);

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 0, 719, true, &rx, &ry));
    EXPECT_EQ(rx, 719u);
    EXPECT_EQ(ry, 1279u);

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 1279, 719, true, &rx, &ry));
    EXPECT_EQ(rx, 719u);
    EXPECT_EQ(ry, 0u);

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 640, 360, false, &rx, &ry));
    EXPECT_EQ(rx, 640u);
    EXPECT_EQ(ry, 360u);

    EXPECT_FALSE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 1280, 0, true, &rx, &ry));
    EXPECT_FALSE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 0, 720, true, &rx, &ry));
    EXPECT_FALSE(switch_hid_inject_to_report_xy(99, 0, 0, true, &rx, &ry));
    EXPECT_FALSE(switch_hid_inject_to_report_xy(kSwitchHidCoordLandscape, 0, 0, true, nullptr, &ry));
}

TEST(SwitchHIDInject, PanelAndNormalizedCoordinates)
{
    uint16_t rx = 0;
    uint16_t ry = 0;

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordPanel, 719, 1279, true, &rx, &ry));
    EXPECT_EQ(rx, 719u);
    EXPECT_EQ(ry, 1279u);
    EXPECT_FALSE(switch_hid_inject_to_report_xy(kSwitchHidCoordPanel, 720, 0, true, &rx, &ry));
    EXPECT_FALSE(switch_hid_inject_to_report_xy(kSwitchHidCoordPanel, 0, 1280, true, &rx, &ry));

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordNormalized, 0, 0, true, &rx, &ry));
    EXPECT_EQ(rx, 0u);
    EXPECT_EQ(ry, 1279u);

    ASSERT_TRUE(switch_hid_inject_to_report_xy(kSwitchHidCoordNormalized, 65535, 65535, true, &rx, &ry));
    EXPECT_EQ(rx, 719u);
    EXPECT_EQ(ry, 0u);
}

TEST(SwitchHIDInject, EdgeBandDetection)
{
    EXPECT_TRUE(switch_hid_inject_is_edge(0, 500, true));
    EXPECT_TRUE(switch_hid_inject_is_edge(39, 500, true));
    EXPECT_FALSE(switch_hid_inject_is_edge(40, 500, true));
    EXPECT_FALSE(switch_hid_inject_is_edge(679, 500, true));
    EXPECT_TRUE(switch_hid_inject_is_edge(680, 500, true));
    EXPECT_TRUE(switch_hid_inject_is_edge(300, 39, true));
    EXPECT_TRUE(switch_hid_inject_is_edge(300, 1240, true));
    EXPECT_FALSE(switch_hid_inject_is_edge(300, 640, true));
}

TEST(SwitchHIDInject, TouchFrameLifecycleValidationAndOwnerRelease)
{
    SwitchHIDInjectTouchTracker tracker = {};
    uint32_t changed = 0;

    SwitchHIDInjectTouchFrame bad = {};
    bad.count = 11;
    EXPECT_FALSE(tracker.applyFrame(bad, true, 1, &changed));

    SwitchHIDInjectTouchFrame dup = {};
    dup.count = 2;
    dup.coordSpace = kSwitchHidCoordLandscape;
    dup.contacts[0] = {2, kSwitchHidContactDown, 100, 100, 0};
    dup.contacts[1] = {2, kSwitchHidContactDown, 200, 200, 0};
    EXPECT_FALSE(tracker.applyFrame(dup, true, 1, &changed));

    SwitchHIDInjectTouchFrame oob = {};
    oob.count = 1;
    oob.coordSpace = kSwitchHidCoordLandscape;
    oob.contacts[0] = {0, kSwitchHidContactDown, 1280, 100, 0};
    EXPECT_FALSE(tracker.applyFrame(oob, true, 1, &changed));

    // Two contacts: slot 0 at bottom landscape edge (y=715 -> panel x=715, inside 40px edge band), slot 3 interior.
    SwitchHIDInjectTouchFrame frame = {};
    frame.count = 2;
    frame.coordSpace = kSwitchHidCoordLandscape;
    frame.contacts[0] = {0, kSwitchHidContactDown | kSwitchHidContactAutoEdge, 640, 715, 0};
    frame.contacts[1] = {3, kSwitchHidContactDown | kSwitchHidContactAutoEdge, 640, 360, 0};
    ASSERT_TRUE(tracker.applyFrame(frame, true, 42, &changed));
    EXPECT_EQ(changed, (1u << 0) | (1u << 3));
    EXPECT_TRUE(tracker.slots[0].down);
    EXPECT_TRUE(tracker.slots[0].edge);
    EXPECT_EQ(tracker.slots[0].x, 715u);
    EXPECT_EQ(tracker.slots[0].y, 639u);
    EXPECT_TRUE(tracker.slots[3].down);
    EXPECT_FALSE(tracker.slots[3].edge);
    EXPECT_EQ(tracker.edgeMask(changed), 1u << 0);

    // Move slot 0 away from the edge: edge flag latches from touch-down, matching SwitchTouch.
    frame.count = 1;
    frame.contacts[0] = {0, kSwitchHidContactDown | kSwitchHidContactAutoEdge, 640, 400, 0};
    ASSERT_TRUE(tracker.applyFrame(frame, true, 42, &changed));
    EXPECT_EQ(changed, (1u << 0) | (1u << 3));
    EXPECT_TRUE(tracker.slots[0].down);
    EXPECT_TRUE(tracker.slots[0].edge);
    EXPECT_FALSE(tracker.slots[3].down);
    EXPECT_EQ(tracker.slots[3].x, 360u);
    EXPECT_EQ(tracker.slots[3].y, 639u);

    // Owner disconnect lifts slot 0 cleanly.
    EXPECT_EQ(tracker.releaseOwner(99), 0u);
    EXPECT_EQ(tracker.releaseOwner(42), 1u << 0);
    EXPECT_FALSE(tracker.anyDown());
}

TEST(SwitchHIDInject, PersistentSingleContactSurvivesClose)
{
    SwitchHIDInjectTouchTracker tracker = {};
    uint32_t changed = 0;

    SwitchHIDInjectTouchContactReq req = {};
    req.coordSpace = kSwitchHidCoordLandscape;
    req.flags = kSwitchHidFramePersistent;
    req.contact = {1, kSwitchHidContactDown, 100, 200, 0};
    ASSERT_TRUE(tracker.applyContact(req, true, 7, &changed));
    EXPECT_EQ(changed, 1u << 1);
    EXPECT_EQ(tracker.releaseOwner(7), 0u);
    EXPECT_TRUE(tracker.slots[1].down);

    req.contact = {2, kSwitchHidContactDown, 300, 400, 0};
    ASSERT_TRUE(tracker.applyContact(req, true, 8, &changed));
    EXPECT_EQ(changed, 1u << 2);
    EXPECT_TRUE(tracker.slots[1].down);
    EXPECT_TRUE(tracker.slots[2].down);

    req.contact = {1, 0, 0, 0, 0};
    ASSERT_TRUE(tracker.applyContact(req, true, 9, &changed));
    EXPECT_EQ(changed, 1u << 1);
    EXPECT_FALSE(tracker.slots[1].down);
    EXPECT_TRUE(tracker.slots[2].down);

    // Lifting an already-up contact is a no-op.
    ASSERT_TRUE(tracker.applyContact(req, true, 9, &changed));
    EXPECT_EQ(changed, 0u);
}

TEST(SwitchHIDInject, ButtonBitsAndHoldClamp)
{
    EXPECT_EQ(switch_hid_inject_button_bit(kSwitchHidButtonPower), 1u << 0);
    EXPECT_EQ(switch_hid_inject_button_bit(kSwitchHidButtonVolumeUp), 1u << 1);
    EXPECT_EQ(switch_hid_inject_button_bit(kSwitchHidButtonVolumeDown), 1u << 2);
    EXPECT_EQ(switch_hid_inject_button_bit(kSwitchHidButtonHome), 1u << 3);
    EXPECT_EQ(switch_hid_inject_button_bit(kSwitchHidButtonSnapshot), 1u << 4);
    EXPECT_EQ(switch_hid_inject_button_bit(kSwitchHidButtonCapture), 0u);
    EXPECT_EQ(switch_hid_inject_button_bit(99), 0u);

    EXPECT_EQ(switch_hid_inject_clamp_hold_ms(0, 50), 50u);
    EXPECT_EQ(switch_hid_inject_clamp_hold_ms(120, 50), 120u);
    EXPECT_EQ(switch_hid_inject_clamp_hold_ms(99999, 50), SWITCH_HID_INJECT_MAX_HOLD_MS);
}

TEST(SwitchHIDInject, KeyboardRolloverStateMachine)
{
    SwitchHIDInjectKeyState kbd = {};
    EXPECT_TRUE(kbd.empty());

    ASSERT_TRUE(kbd.apply(0x04, 0x02, true));  // Shift + 'a'
    ASSERT_TRUE(kbd.apply(0x04, 0x02, true));  // duplicate is idempotent
    EXPECT_FALSE(kbd.empty());
    SwitchKeyboardReport r = kbd.report();
    EXPECT_EQ(r.id, 1u);
    EXPECT_EQ(r.modifiers, 0x02u);
    EXPECT_EQ(r.keys[0], 0x04u);
    EXPECT_EQ(r.keys[1], 0u);

    for (uint8_t k = 0x05; k <= 0x09; ++k)
        ASSERT_TRUE(kbd.apply(k, 0, true));
    EXPECT_FALSE(kbd.apply(0x0a, 0, true));  // 7th simultaneous key refused

    ASSERT_TRUE(kbd.apply(0x04, 0x02, false));
    r = kbd.report();
    EXPECT_EQ(r.modifiers, 0u);
    EXPECT_EQ(r.keys[0], 0u);
    EXPECT_FALSE(kbd.empty());

    kbd.clear();
    EXPECT_TRUE(kbd.empty());
}
