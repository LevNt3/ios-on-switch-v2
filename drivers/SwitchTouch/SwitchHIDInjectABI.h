// SPDX-License-Identifier: BSD-2-Clause-Patent
// Development-only kernel HID injection ABI shared by SwitchHIDInject.cpp, bootstrap/ctl, and host tests.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_HID_INJECT_OPEN_TYPE       0x5348494Au /* 'SHIJ' */
#define SWITCH_HID_INJECT_PROPERTY        "SwitchHIDInject"
#define SWITCH_HID_INJECT_MAX_CONTACTS    10u
#define SWITCH_HID_INJECT_LOGICAL_WIDTH   1280u
#define SWITCH_HID_INJECT_LOGICAL_HEIGHT  720u
#define SWITCH_HID_INJECT_EDGE_BAND       40u
#define SWITCH_HID_INJECT_MAX_HOLD_MS     5000u
#define SWITCH_HID_INJECT_DEFAULT_HOLD_MS 50u
#define SWITCH_HID_INJECT_DEFAULT_KEY_MS  25u
#define SWITCH_HID_INJECT_KEYBOARD_KEYS   6u
#define SWITCH_HID_INJECT_KEYBOARD_BYTES  9u

enum {
    kSwitchHidInjectSelectorInfo = 0,
    kSwitchHidInjectSelectorTouchFrame = 1,
    kSwitchHidInjectSelectorTouchContact = 2,
    kSwitchHidInjectSelectorButton = 3,
    kSwitchHidInjectSelectorKey = 4,
};

enum {
    kSwitchHidCoordLandscape = 0,
    kSwitchHidCoordPanel = 1,
    kSwitchHidCoordNormalized = 2,
};

enum {
    kSwitchHidContactDown = 1u << 0,
    kSwitchHidContactEdge = 1u << 1,
    kSwitchHidContactAutoEdge = 1u << 2,
};

enum {
    kSwitchHidFramePersistent = 1u << 0,
};

enum {
    kSwitchHidButtonHome = 1,
    kSwitchHidButtonPower = 2,
    kSwitchHidButtonVolumeUp = 3,
    kSwitchHidButtonVolumeDown = 4,
    kSwitchHidButtonSnapshot = 5,
    kSwitchHidButtonCapture = 6,
};

enum {
    kSwitchHidActionDown = 1,
    kSwitchHidActionUp = 2,
    kSwitchHidActionClick = 3,
};

struct SwitchHIDInjectInfo {
    uint32_t logicalWidth;
    uint32_t logicalHeight;
    uint32_t reportWidth;
    uint32_t reportHeight;
    uint8_t portraitNative;
    uint8_t displayOn;
    uint8_t orientation;
    uint8_t recorderEnabled;
    uint8_t reserved[12];
};

struct SwitchHIDInjectContact {
    uint8_t id;
    uint8_t flags;
    uint16_t x;
    uint16_t y;
    uint16_t reserved;
};

struct SwitchHIDInjectTouchFrame {
    uint8_t count;
    uint8_t coordSpace;
    uint8_t flags;
    uint8_t reserved;
    uint32_t reserved2;
    struct SwitchHIDInjectContact contacts[SWITCH_HID_INJECT_MAX_CONTACTS];
};

struct SwitchHIDInjectTouchContactReq {
    struct SwitchHIDInjectContact contact;
    uint8_t coordSpace;
    uint8_t flags;
    uint8_t reserved[6];
};

struct SwitchHIDInjectButtonReq {
    uint8_t button;
    uint8_t action;
    uint8_t flags;
    uint8_t reserved;
    uint32_t holdMs;
};

struct SwitchHIDInjectKeyReq {
    uint8_t usage;
    uint8_t modifiers;
    uint8_t action;
    uint8_t flags;
    uint32_t holdMs;
};

struct __attribute__((packed)) SwitchKeyboardReport {
    uint8_t id;
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[SWITCH_HID_INJECT_KEYBOARD_KEYS];
};

#ifdef __cplusplus
}  // extern "C"

static_assert(sizeof(SwitchHIDInjectInfo) == 32, "SwitchHIDInjectInfo ABI size");
static_assert(sizeof(SwitchHIDInjectContact) == 8, "SwitchHIDInjectContact ABI size");
static_assert(sizeof(SwitchHIDInjectTouchFrame) == 88, "SwitchHIDInjectTouchFrame ABI size");
static_assert(sizeof(SwitchHIDInjectTouchContactReq) == 16, "SwitchHIDInjectTouchContactReq ABI size");
static_assert(sizeof(SwitchHIDInjectButtonReq) == 8, "SwitchHIDInjectButtonReq ABI size");
static_assert(sizeof(SwitchHIDInjectKeyReq) == 8, "SwitchHIDInjectKeyReq ABI size");
static_assert(sizeof(SwitchKeyboardReport) == SWITCH_HID_INJECT_KEYBOARD_BYTES, "SwitchKeyboardReport ABI size");

inline bool switch_hid_inject_to_report_xy(uint8_t coordSpace, uint16_t inX, uint16_t inY, bool portraitNative,
                                           uint16_t *outX, uint16_t *outY)
{
    if (!outX || !outY)
        return false;
    const uint32_t reportW = portraitNative ? SWITCH_HID_INJECT_LOGICAL_HEIGHT : SWITCH_HID_INJECT_LOGICAL_WIDTH;
    const uint32_t reportH = portraitNative ? SWITCH_HID_INJECT_LOGICAL_WIDTH : SWITCH_HID_INJECT_LOGICAL_HEIGHT;
    uint32_t lx = 0;
    uint32_t ly = 0;
    switch (coordSpace) {
    case kSwitchHidCoordLandscape:
        if (inX >= SWITCH_HID_INJECT_LOGICAL_WIDTH || inY >= SWITCH_HID_INJECT_LOGICAL_HEIGHT)
            return false;
        lx = inX;
        ly = inY;
        break;
    case kSwitchHidCoordPanel:
        if (inX >= reportW || inY >= reportH)
            return false;
        *outX = inX;
        *outY = inY;
        return true;
    case kSwitchHidCoordNormalized:
        lx = (static_cast<uint32_t>(inX) * (SWITCH_HID_INJECT_LOGICAL_WIDTH - 1u) + 32767u) / 65535u;
        ly = (static_cast<uint32_t>(inY) * (SWITCH_HID_INJECT_LOGICAL_HEIGHT - 1u) + 32767u) / 65535u;
        break;
    default:
        return false;
    }
    // Portrait-native panel maps handheld landscape (lx, ly) to column ly, row 1279 - lx (SwitchPortrait.h).
    *outX = static_cast<uint16_t>(portraitNative ? ly : lx);
    *outY = static_cast<uint16_t>(portraitNative ? (SWITCH_HID_INJECT_LOGICAL_WIDTH - 1u - lx) : ly);
    return true;
}

inline bool switch_hid_inject_is_edge(uint16_t rx, uint16_t ry, bool portraitNative)
{
    const uint32_t reportW = portraitNative ? SWITCH_HID_INJECT_LOGICAL_HEIGHT : SWITCH_HID_INJECT_LOGICAL_WIDTH;
    const uint32_t reportH = portraitNative ? SWITCH_HID_INJECT_LOGICAL_WIDTH : SWITCH_HID_INJECT_LOGICAL_HEIGHT;
    return rx < SWITCH_HID_INJECT_EDGE_BAND || rx >= reportW - SWITCH_HID_INJECT_EDGE_BAND ||
           ry < SWITCH_HID_INJECT_EDGE_BAND || ry >= reportH - SWITCH_HID_INJECT_EDGE_BAND;
}

inline uint32_t switch_hid_inject_clamp_hold_ms(uint32_t holdMs, uint32_t defaultMs)
{
    if (holdMs == 0)
        return defaultMs;
    return holdMs > SWITCH_HID_INJECT_MAX_HOLD_MS ? SWITCH_HID_INJECT_MAX_HOLD_MS : holdMs;
}

inline uint8_t switch_hid_inject_button_bit(uint8_t button)
{
    switch (button) {
    case kSwitchHidButtonPower:
        return 1u << 0;
    case kSwitchHidButtonVolumeUp:
        return 1u << 1;
    case kSwitchHidButtonVolumeDown:
        return 1u << 2;
    case kSwitchHidButtonHome:
        return 1u << 3;
    case kSwitchHidButtonSnapshot:
        return 1u << 4;
    default:
        return 0;
    }
}

struct SwitchHIDInjectSlot {
    bool down;
    bool edge;
    uint16_t x;
    uint16_t y;
    uint64_t owner;
};

struct SwitchHIDInjectTouchTracker {
    SwitchHIDInjectSlot slots[SWITCH_HID_INJECT_MAX_CONTACTS];

    static bool resolveEdge(const SwitchHIDInjectSlot &prev, uint8_t flags, uint16_t rx, uint16_t ry,
                            bool portraitNative)
    {
        const bool explicitEdge = (flags & kSwitchHidContactEdge) != 0;
        if (prev.down)
            return prev.edge || explicitEdge;
        const bool autoEdge =
            (flags & kSwitchHidContactAutoEdge) != 0 && switch_hid_inject_is_edge(rx, ry, portraitNative);
        return explicitEdge || autoEdge;
    }

    uint32_t commitFrame(const bool (&nextDown)[SWITCH_HID_INJECT_MAX_CONTACTS],
                         const uint16_t (&nextX)[SWITCH_HID_INJECT_MAX_CONTACTS],
                         const uint16_t (&nextY)[SWITCH_HID_INJECT_MAX_CONTACTS],
                         const bool (&nextEdge)[SWITCH_HID_INJECT_MAX_CONTACTS], uint64_t slotOwner)
    {
        uint32_t changed = 0;
        for (unsigned i = 0; i < SWITCH_HID_INJECT_MAX_CONTACTS; ++i) {
            SwitchHIDInjectSlot &s = slots[i];
            if (nextDown[i]) {
                if (!s.down || s.x != nextX[i] || s.y != nextY[i])
                    changed |= 1u << i;
                s.down = true;
                s.edge = nextEdge[i];
                s.x = nextX[i];
                s.y = nextY[i];
                s.owner = slotOwner;
            } else if (s.down) {
                s.down = false;
                s.owner = 0;
                changed |= 1u << i;
            }
        }
        return changed;
    }

    bool applyFrame(const SwitchHIDInjectTouchFrame &req, bool portraitNative, uint64_t owner, uint32_t *changedMask)
    {
        if (req.count > SWITCH_HID_INJECT_MAX_CONTACTS || !changedMask)
            return false;
        uint16_t seen = 0;
        uint16_t nextX[SWITCH_HID_INJECT_MAX_CONTACTS] = {};
        uint16_t nextY[SWITCH_HID_INJECT_MAX_CONTACTS] = {};
        bool nextDown[SWITCH_HID_INJECT_MAX_CONTACTS] = {};
        bool nextEdge[SWITCH_HID_INJECT_MAX_CONTACTS] = {};
        const uint64_t slotOwner = ((req.flags & kSwitchHidFramePersistent) != 0) ? 0 : owner;

        for (uint8_t i = 0; i < req.count; ++i) {
            const SwitchHIDInjectContact &c = req.contacts[i];
            if (c.id >= SWITCH_HID_INJECT_MAX_CONTACTS)
                return false;
            const uint16_t bit = static_cast<uint16_t>(1u << c.id);
            if ((seen & bit) != 0)
                return false;
            seen = static_cast<uint16_t>(seen | bit);
            if ((c.flags & kSwitchHidContactDown) == 0)
                continue;
            uint16_t rx = 0;
            uint16_t ry = 0;
            if (!switch_hid_inject_to_report_xy(req.coordSpace, c.x, c.y, portraitNative, &rx, &ry))
                return false;
            nextDown[c.id] = true;
            nextX[c.id] = rx;
            nextY[c.id] = ry;
            nextEdge[c.id] = resolveEdge(slots[c.id], c.flags, rx, ry, portraitNative);
        }

        *changedMask = commitFrame(nextDown, nextX, nextY, nextEdge, slotOwner);
        return true;
    }

    bool applyContact(const SwitchHIDInjectTouchContactReq &req, bool portraitNative, uint64_t owner,
                      uint32_t *changedMask)
    {
        if (!changedMask || req.contact.id >= SWITCH_HID_INJECT_MAX_CONTACTS)
            return false;
        const uint8_t id = req.contact.id;
        const bool down = (req.contact.flags & kSwitchHidContactDown) != 0;
        const bool persistent = (req.flags & kSwitchHidFramePersistent) != 0;
        SwitchHIDInjectSlot &s = slots[id];
        if (down) {
            uint16_t rx = 0;
            uint16_t ry = 0;
            if (!switch_hid_inject_to_report_xy(req.coordSpace, req.contact.x, req.contact.y, portraitNative, &rx, &ry))
                return false;
            if (!s.down) {
                const bool explicitEdge = (req.contact.flags & kSwitchHidContactEdge) != 0;
                const bool autoEdge = (req.contact.flags & kSwitchHidContactAutoEdge) != 0 &&
                                      switch_hid_inject_is_edge(rx, ry, portraitNative);
                s.edge = explicitEdge || autoEdge;
            } else if ((req.contact.flags & kSwitchHidContactEdge) != 0) {
                s.edge = true;
            }
            s.down = true;
            s.x = rx;
            s.y = ry;
            s.owner = persistent ? 0 : owner;
            *changedMask = 1u << id;
            return true;
        }
        if (!s.down) {
            *changedMask = 0;
            return true;
        }
        s.down = false;
        s.owner = 0;
        *changedMask = 1u << id;
        return true;
    }

    uint32_t releaseOwner(uint64_t owner)
    {
        if (owner == 0)
            return 0;
        uint32_t changed = 0;
        for (unsigned i = 0; i < SWITCH_HID_INJECT_MAX_CONTACTS; ++i) {
            if (slots[i].down && slots[i].owner == owner) {
                slots[i].down = false;
                slots[i].owner = 0;
                changed |= 1u << i;
            }
        }
        return changed;
    }

    bool anyDown() const
    {
        for (const SwitchHIDInjectSlot &s : slots) {
            if (s.down)
                return true;
        }
        return false;
    }

    uint32_t edgeMask(uint32_t changedMask) const
    {
        uint32_t mask = 0;
        for (unsigned i = 0; i < SWITCH_HID_INJECT_MAX_CONTACTS; ++i) {
            if (slots[i].edge && (slots[i].down || ((changedMask & (1u << i)) != 0)))
                mask |= 1u << i;
        }
        return mask;
    }
};

struct SwitchHIDInjectKeyState {
    uint8_t modifiers;
    uint8_t keys[SWITCH_HID_INJECT_KEYBOARD_KEYS];

    bool press(uint8_t usage, uint8_t mods)
    {
        modifiers = static_cast<uint8_t>(modifiers | mods);
        if (usage == 0)
            return true;
        uint8_t *emptySlot = nullptr;
        for (uint8_t &key : keys) {
            if (key == usage)
                return true;
            if (key == 0 && !emptySlot)
                emptySlot = &key;
        }
        if (!emptySlot)
            return false;
        *emptySlot = usage;
        return true;
    }

    void release(uint8_t usage, uint8_t mods)
    {
        modifiers = static_cast<uint8_t>(modifiers & static_cast<uint8_t>(~mods));
        if (usage == 0)
            return;
        for (uint8_t &key : keys) {
            if (key == usage)
                key = 0;
        }
    }

    bool apply(uint8_t usage, uint8_t mods, bool down)
    {
        if (down)
            return press(usage, mods);
        release(usage, mods);
        return true;
    }

    void clear()
    {
        modifiers = 0;
        for (uint8_t &k : keys)
            k = 0;
    }

    bool empty() const
    {
        if (modifiers != 0)
            return false;
        for (const uint8_t k : keys) {
            if (k != 0)
                return false;
        }
        return true;
    }

    SwitchKeyboardReport report() const
    {
        SwitchKeyboardReport r = {};
        r.id = 1;
        r.modifiers = modifiers;
        for (unsigned i = 0; i < SWITCH_HID_INJECT_KEYBOARD_KEYS; ++i)
            r.keys[i] = keys[i];
        return r;
    }
};
#endif
