// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <utility>
#include <vector>

#include "drivers/SwitchTouch/SwitchHIDInjectABI.h"

struct SwitchCtlKeyChord {
    uint8_t usage;
    uint8_t modifiers;
};

enum : uint8_t {
    kSwitchModLCtrl = 1u << 0,
    kSwitchModLShift = 1u << 1,
    kSwitchModLAlt = 1u << 2,
    kSwitchModLGui = 1u << 3,
    kSwitchModRCtrl = 1u << 4,
    kSwitchModRShift = 1u << 5,
    kSwitchModRAlt = 1u << 6,
    kSwitchModRGui = 1u << 7,
};

inline bool switch_ctl_ascii_to_hid(char ch, SwitchCtlKeyChord *out)
{
    if (!out)
        return false;
    if (ch >= 'a' && ch <= 'z') {
        *out = {static_cast<uint8_t>(0x04 + (ch - 'a')), 0};
        return true;
    }
    if (ch >= 'A' && ch <= 'Z') {
        *out = {static_cast<uint8_t>(0x04 + (ch - 'A')), kSwitchModLShift};
        return true;
    }
    if (ch >= '1' && ch <= '9') {
        *out = {static_cast<uint8_t>(0x1e + (ch - '1')), 0};
        return true;
    }

    struct AsciiMap {
        char ch;
        uint8_t usage;
        uint8_t modifiers;
    };

    static constexpr AsciiMap kMap[] = {
        {'0', 0x27, 0},
        {'\n', 0x28, 0},
        {'\r', 0x28, 0},
        {'\t', 0x2b, 0},
        {' ', 0x2c, 0},
        {'!', 0x1e, kSwitchModLShift},
        {'@', 0x1f, kSwitchModLShift},
        {'#', 0x20, kSwitchModLShift},
        {'$', 0x21, kSwitchModLShift},
        {'%', 0x22, kSwitchModLShift},
        {'^', 0x23, kSwitchModLShift},
        {'&', 0x24, kSwitchModLShift},
        {'*', 0x25, kSwitchModLShift},
        {'(', 0x26, kSwitchModLShift},
        {')', 0x27, kSwitchModLShift},
        {'-', 0x2d, 0},
        {'_', 0x2d, kSwitchModLShift},
        {'=', 0x2e, 0},
        {'+', 0x2e, kSwitchModLShift},
        {'[', 0x2f, 0},
        {'{', 0x2f, kSwitchModLShift},
        {']', 0x30, 0},
        {'}', 0x30, kSwitchModLShift},
        {'\\', 0x31, 0},
        {'|', 0x31, kSwitchModLShift},
        {';', 0x33, 0},
        {':', 0x33, kSwitchModLShift},
        {'\'', 0x34, 0},
        {'"', 0x34, kSwitchModLShift},
        {'`', 0x35, 0},
        {'~', 0x35, kSwitchModLShift},
        {',', 0x36, 0},
        {'<', 0x36, kSwitchModLShift},
        {'.', 0x37, 0},
        {'>', 0x37, kSwitchModLShift},
        {'/', 0x38, 0},
        {'?', 0x38, kSwitchModLShift},
    };
    for (const AsciiMap &entry : kMap) {
        if (ch == entry.ch) {
            *out = {entry.usage, entry.modifiers};
            return true;
        }
    }
    return false;
}

inline bool switch_ctl_parse_u32(const char *arg, uint32_t *out)
{
    if (!arg || !*arg || !out)
        return false;
    if (arg[0] == '-' || arg[0] == '+')
        return false;
    char *end = nullptr;
    errno = 0;
    const unsigned long value = strtoul(arg, &end, 0);
    if (errno != 0 || !end || *end != '\0' || value > 0xffffffffUL)
        return false;
    *out = static_cast<uint32_t>(value);
    return true;
}

inline std::string switch_ctl_lower(const char *s)
{
    std::string out;
    if (!s)
        return out;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p)
        out.push_back(static_cast<char>(tolower(*p)));
    return out;
}

inline bool switch_ctl_parse_key(const char *arg, uint8_t *usage)
{
    if (!arg || !*arg || !usage)
        return false;
    uint32_t num = 0;
    if (switch_ctl_parse_u32(arg, &num)) {
        if (num > 0xffu)
            return false;
        *usage = static_cast<uint8_t>(num);
        return true;
    }
    const std::string lower = switch_ctl_lower(arg);
    if (lower.size() == 1 && lower[0] >= 'a' && lower[0] <= 'z') {
        *usage = static_cast<uint8_t>(0x04 + (lower[0] - 'a'));
        return true;
    }

    struct KeyName {
        const char *name;
        uint8_t usage;
    };

    static const KeyName kNames[] = {
        {"enter", 0x28},     {"return", 0x28},   {"esc", 0x29},    {"escape", 0x29},
        {"backspace", 0x2a}, {"delete", 0x2a},   {"tab", 0x2b},    {"space", 0x2c},
        {"capslock", 0x39},  {"f1", 0x3a},       {"f2", 0x3b},     {"f3", 0x3c},
        {"f4", 0x3d},        {"f5", 0x3e},       {"f6", 0x3f},     {"f7", 0x40},
        {"f8", 0x41},        {"f9", 0x42},       {"f10", 0x43},    {"f11", 0x44},
        {"f12", 0x45},       {"home", 0x4a},     {"pageup", 0x4b}, {"forwarddelete", 0x4c},
        {"end", 0x4d},       {"pagedown", 0x4e}, {"right", 0x4f},  {"left", 0x50},
        {"down", 0x51},      {"up", 0x52},
    };
    for (const KeyName &entry : kNames) {
        if (lower == entry.name) {
            *usage = entry.usage;
            return true;
        }
    }
    return false;
}

inline bool switch_ctl_modifier_bit(const std::string &tok, uint8_t *bit)
{
    struct ModName {
        const char *name;
        uint8_t mask;
    };

    static constexpr ModName kMods[] = {
        {"ctrl", kSwitchModLCtrl},    {"lctrl", kSwitchModLCtrl},   {"control", kSwitchModLCtrl},
        {"shift", kSwitchModLShift},  {"lshift", kSwitchModLShift}, {"alt", kSwitchModLAlt},
        {"opt", kSwitchModLAlt},      {"option", kSwitchModLAlt},   {"lalt", kSwitchModLAlt},
        {"gui", kSwitchModLGui},      {"cmd", kSwitchModLGui},      {"command", kSwitchModLGui},
        {"meta", kSwitchModLGui},     {"lgui", kSwitchModLGui},     {"rctrl", kSwitchModRCtrl},
        {"rshift", kSwitchModRShift}, {"ralt", kSwitchModRAlt},     {"ropt", kSwitchModRAlt},
        {"rgui", kSwitchModRGui},     {"rcmd", kSwitchModRGui},
    };
    for (const ModName &entry : kMods) {
        if (tok == entry.name) {
            *bit = entry.mask;
            return true;
        }
    }
    return false;
}

inline bool switch_ctl_parse_modifiers(const char *arg, uint8_t *modifiers)
{
    if (!arg || !*arg || !modifiers)
        return false;
    uint32_t num = 0;
    if (switch_ctl_parse_u32(arg, &num)) {
        if (num > 0xffu)
            return false;
        *modifiers = static_cast<uint8_t>(num);
        return true;
    }
    const std::string lower = switch_ctl_lower(arg);
    if (lower == "none") {
        *modifiers = 0;
        return true;
    }
    uint8_t mask = 0;
    size_t start = 0;
    while (start <= lower.size()) {
        size_t end = lower.find_first_of(",+", start);
        if (end == std::string::npos)
            end = lower.size();
        const std::string tok = lower.substr(start, end - start);
        uint8_t bit = 0;
        if (tok.empty() || !switch_ctl_modifier_bit(tok, &bit))
            return false;
        mask = static_cast<uint8_t>(mask | bit);
        if (end == lower.size())
            break;
        start = end + 1;
    }
    *modifiers = mask;
    return true;
}

inline bool switch_ctl_parse_button(const char *name, uint8_t *button, bool *isWake, bool *isLock)
{
    if (!name || !button || !isWake || !isLock)
        return false;
    *isWake = false;
    *isLock = false;
    const std::string lower = switch_ctl_lower(name);
    if (lower == "home") {
        *button = kSwitchHidButtonHome;
        return true;
    }
    if (lower == "power") {
        *button = kSwitchHidButtonPower;
        return true;
    }
    if (lower == "wake") {
        *button = kSwitchHidButtonPower;
        *isWake = true;
        return true;
    }
    if (lower == "lock") {
        *button = kSwitchHidButtonPower;
        *isLock = true;
        return true;
    }
    if (lower == "volup") {
        *button = kSwitchHidButtonVolumeUp;
        return true;
    }
    if (lower == "voldown") {
        *button = kSwitchHidButtonVolumeDown;
        return true;
    }
    if (lower == "screenshot") {
        *button = kSwitchHidButtonSnapshot;
        return true;
    }
    if (lower == "capture") {
        *button = kSwitchHidButtonCapture;
        return true;
    }
    return false;
}

inline bool switch_ctl_parse_action(const char *name, uint8_t *action)
{
    if (!name || !action)
        return false;
    const std::string lower = switch_ctl_lower(name);
    if (lower == "click") {
        *action = kSwitchHidActionClick;
        return true;
    }
    if (lower == "down") {
        *action = kSwitchHidActionDown;
        return true;
    }
    if (lower == "up") {
        *action = kSwitchHidActionUp;
        return true;
    }
    return false;
}

inline void switch_ctl_swipe_point(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1, unsigned step, unsigned steps,
                                   uint16_t *outX, uint16_t *outY)
{
    if (steps == 0 || step >= steps) {
        *outX = x1;
        *outY = y1;
        return;
    }
    const int64_t dx = static_cast<int64_t>(x1) - static_cast<int64_t>(x0);
    const int64_t dy = static_cast<int64_t>(y1) - static_cast<int64_t>(y0);
    const int64_t numX = dx * static_cast<int64_t>(step);
    const int64_t numY = dy * static_cast<int64_t>(step);
    const int64_t half = static_cast<int64_t>(steps) / 2;
    const int64_t rx =
        static_cast<int64_t>(x0) + (numX >= 0 ? (numX + half) : (numX - half)) / static_cast<int64_t>(steps);
    const int64_t ry =
        static_cast<int64_t>(y0) + (numY >= 0 ? (numY + half) : (numY - half)) / static_cast<int64_t>(steps);
    *outX = static_cast<uint16_t>(rx);
    *outY = static_cast<uint16_t>(ry);
}

inline const char *switch_ctl_orientation_name(uint8_t orientation)
{
    switch (orientation) {
    case 1:
        return "portrait";
    case 2:
        return "portrait_upside_down";
    case 3:
        return "landscape_left";
    case 4:
        return "landscape_right";
    case 5:
        return "face_up";
    case 6:
        return "face_down";
    default:
        return "unknown";
    }
}

// Handheld Switch landscape is UIDeviceOrientationLandscapeRight (4): panel top is on the user's right, so rotating
// the portrait 720x1280 panel 90 deg CW produces an upright 1280x720 landscape image (SwitchPortrait.h).
inline unsigned switch_ctl_auto_rotation(bool portraitNative, uint8_t orientation)
{
    if (!portraitNative)
        return 0;
    switch (orientation) {
    case 1:
        return 0;
    case 2:
        return 180;
    case 3:
        return 270;
    case 4:
    default:
        return 90;
    }
}

inline const uint8_t *switch_ctl_rotated_pixel(const uint8_t *src, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                               unsigned degreesCW, uint32_t dx, uint32_t dy)
{
    uint32_t sx = dx;
    uint32_t sy = dy;
    if (degreesCW == 90) {
        sx = dy;
        sy = srcH - 1u - dx;
    } else if (degreesCW == 180) {
        sx = srcW - 1u - dx;
        sy = srcH - 1u - dy;
    } else if (degreesCW == 270) {
        sx = srcW - 1u - dy;
        sy = dx;
    }
    return src + static_cast<size_t>(sy) * srcStride + static_cast<size_t>(sx) * 4u;
}

inline bool switch_ctl_rotate_bgra(const uint8_t *src, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                   unsigned degreesCW, std::vector<uint8_t> *dst, uint32_t *dstW, uint32_t *dstH)
{
    if (!src || !dst || !dstW || !dstH || srcW == 0 || srcH == 0 || srcStride < srcW * 4u)
        return false;
    if (degreesCW != 0 && degreesCW != 90 && degreesCW != 180 && degreesCW != 270)
        return false;
    const bool swapped = degreesCW == 90 || degreesCW == 270;
    const uint32_t outW = swapped ? srcH : srcW;
    const uint32_t outH = swapped ? srcW : srcH;
    dst->resize(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u);
    uint8_t *out = dst->data();
    const size_t dstStride = static_cast<size_t>(outW) * 4u;
    if (degreesCW == 0) {
        for (uint32_t y = 0; y < srcH; ++y)
            memcpy(out + static_cast<size_t>(y) * dstStride, src + static_cast<size_t>(y) * srcStride, dstStride);
    } else {
        for (uint32_t dy = 0; dy < outH; ++dy) {
            uint8_t *row = out + static_cast<size_t>(dy) * dstStride;
            for (uint32_t dx = 0; dx < outW; ++dx) {
                memcpy(row + static_cast<size_t>(dx) * 4u,
                       switch_ctl_rotated_pixel(src, srcW, srcH, srcStride, degreesCW, dx, dy), 4);
            }
        }
    }
    *dstW = outW;
    *dstH = outH;
    return true;
}

inline std::string switch_ctl_json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (const unsigned char ch : s) {
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (ch < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

inline std::vector<std::pair<std::string, std::string>> switch_ctl_parse_kv_line(const std::string &line)
{
    std::vector<std::pair<std::string, std::string>> items;
    size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t' || line[pos] == '\n' || line[pos] == '\r'))
            ++pos;
        if (pos >= line.size())
            break;
        size_t end = line.find_first_of(" \t\r\n", pos);
        if (end == std::string::npos)
            end = line.size();
        const size_t eq = line.find('=', pos);
        if (eq != std::string::npos && eq > pos && eq < end)
            items.emplace_back(line.substr(pos, eq - pos), line.substr(eq + 1, end - eq - 1));
        pos = end;
    }
    return items;
}

inline std::string switch_ctl_format_json_scalar(const std::string &val)
{
    if (val.empty())
        return "\"\"";
    char *end = nullptr;
    errno = 0;
    const long long dec = strtoll(val.c_str(), &end, 10);
    if (errno == 0 && end && *end == '\0' && (val.size() == 1 || val[0] != '0' || val[1] == '\0') &&
        (val.size() <= 2 || val[0] != '-' || val[1] != '0')) {
        (void)dec;
        return val;
    }
    if (val.size() > 2 && val[0] == '0' && (val[1] == 'x' || val[1] == 'X')) {
        errno = 0;
        const unsigned long long hex = strtoull(val.c_str(), &end, 16);
        if (errno == 0 && end && *end == '\0') {
            char buf[32];
            snprintf(buf, sizeof(buf), "%llu", hex);
            return {buf};
        }
    }
    return switch_ctl_json_escape(val);
}
