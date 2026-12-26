// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "bootstrap/ctl/ctl_hid.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "bootstrap/ctl/ctl_codec.h"

namespace {
void sleepMs(uint32_t ms)
{
    if (ms == 0)
        return;
    timespec req = {static_cast<time_t>(ms / 1000u), static_cast<long>((ms % 1000u) * 1000000UL)};
    timespec rem = {};
    while (nanosleep(&req, &rem) == -1 && errno == EINTR)
        req = rem;
}

class HidConnection {
    io_connect_t conn_ = IO_OBJECT_NULL;

public:
    HidConnection() = default;

    ~HidConnection()
    {
        if (conn_ != IO_OBJECT_NULL)
            IOServiceClose(conn_);
    }

    HidConnection(const HidConnection &) = delete;
    HidConnection &operator=(const HidConnection &) = delete;

    kern_return_t open()
    {
        CFMutableDictionaryRef matching = IOServiceMatching("SwitchHIDDevice");
        if (!matching)
            return kIOReturnNoMemory;
        io_iterator_t iterator = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator);
        if (kr != KERN_SUCCESS)
            return kr;

        io_service_t found = IO_OBJECT_NULL;
        for (io_service_t service = IOIteratorNext(iterator); service != IO_OBJECT_NULL;
             service = IOIteratorNext(iterator)) {
            CFTypeRef prop =
                IORegistryEntryCreateCFProperty(service, CFSTR(SWITCH_HID_INJECT_PROPERTY), kCFAllocatorDefault, 0);
            const bool match = (prop == kCFBooleanTrue);
            if (prop)
                CFRelease(prop);
            if (match) {
                found = service;
                break;
            }
            IOObjectRelease(service);
        }
        IOObjectRelease(iterator);

        if (found == IO_OBJECT_NULL)
            return kIOReturnNotFound;
        kr = IOServiceOpen(found, mach_task_self(), SWITCH_HID_INJECT_OPEN_TYPE, &conn_);
        IOObjectRelease(found);
        return kr;
    }

    kern_return_t info(SwitchHIDInjectInfo *out) const
    {
        size_t outSize = sizeof(*out);
        return IOConnectCallStructMethod(conn_, kSwitchHidInjectSelectorInfo, nullptr, 0, out, &outSize);
    }

    kern_return_t touchFrame(const SwitchHIDInjectTouchFrame &frame) const
    {
        return IOConnectCallStructMethod(conn_, kSwitchHidInjectSelectorTouchFrame, &frame, sizeof(frame), nullptr,
                                         nullptr);
    }

    kern_return_t touchContact(const SwitchHIDInjectTouchContactReq &req) const
    {
        return IOConnectCallStructMethod(conn_, kSwitchHidInjectSelectorTouchContact, &req, sizeof(req), nullptr,
                                         nullptr);
    }

    kern_return_t button(const SwitchHIDInjectButtonReq &req) const
    {
        return IOConnectCallStructMethod(conn_, kSwitchHidInjectSelectorButton, &req, sizeof(req), nullptr, nullptr);
    }

    kern_return_t key(const SwitchHIDInjectKeyReq &req) const
    {
        return IOConnectCallStructMethod(conn_, kSwitchHidInjectSelectorKey, &req, sizeof(req), nullptr, nullptr);
    }
};

int openHid(HidConnection &hid)
{
    const kern_return_t kr = hid.open();
    if (kr == KERN_SUCCESS)
        return 0;
    if (kr == kIOReturnNotFound) {
        fprintf(stderr, "switch-ctl: SwitchHIDInject service not found (is a development kernel running?)\n");
    } else if (kr == kIOReturnNotPrivileged || kr == kIOReturnNotPermitted) {
        fprintf(stderr, "switch-ctl: permission denied opening SwitchHIDInject (%#x); run as root\n",
                static_cast<unsigned>(kr));
    } else {
        fprintf(stderr, "switch-ctl: IOServiceOpen(SwitchHIDInject) failed: %#x\n", static_cast<unsigned>(kr));
    }
    return 1;
}
}  // namespace

bool switch_ctl_query_info(SwitchHIDInjectInfo *out)
{
    if (!out)
        return false;
    HidConnection hid;
    if (hid.open() != KERN_SUCCESS)
        return false;
    return hid.info(out) == KERN_SUCCESS;
}

int switch_ctl_cmd_tap(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: switch-ctl tap <x> <y> [--hold-ms N] [--panel]\n");
        return 2;
    }
    uint32_t x = 0;
    uint32_t y = 0;
    if (!switch_ctl_parse_u32(argv[0], &x) || !switch_ctl_parse_u32(argv[1], &y) || x > 65535u || y > 65535u) {
        fprintf(stderr, "switch-ctl tap: invalid coordinates (%s, %s)\n", argv[0], argv[1]);
        return 2;
    }
    uint32_t holdMs = 50;
    uint8_t coordSpace = kSwitchHidCoordLandscape;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_u32(argv[++i], &holdMs) || holdMs > 10000u) {
                fprintf(stderr, "switch-ctl tap: invalid --hold-ms value\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--panel") == 0) {
            coordSpace = kSwitchHidCoordPanel;
        } else {
            fprintf(stderr, "switch-ctl tap: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    HidConnection hid;
    if (openHid(hid) != 0)
        return 1;

    SwitchHIDInjectTouchFrame down = {};
    down.count = 1;
    down.coordSpace = coordSpace;
    down.contacts[0] = {0, kSwitchHidContactDown | kSwitchHidContactAutoEdge, static_cast<uint16_t>(x),
                        static_cast<uint16_t>(y), 0};
    kern_return_t kr = hid.touchFrame(down);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "switch-ctl tap: touch down failed: %#x\n", static_cast<unsigned>(kr));
        return 1;
    }
    sleepMs(holdMs);
    SwitchHIDInjectTouchFrame up = {};
    up.count = 0;
    up.coordSpace = coordSpace;
    kr = hid.touchFrame(up);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "switch-ctl tap: touch up failed: %#x\n", static_cast<unsigned>(kr));
        return 1;
    }
    return 0;
}

int switch_ctl_cmd_swipe(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: switch-ctl swipe <x0> <y0> <x1> <y1> [--ms N] [--steps N] [--panel]\n");
        return 2;
    }
    uint32_t coords[4] = {};
    for (int i = 0; i < 4; ++i) {
        if (!switch_ctl_parse_u32(argv[i], &coords[i]) || coords[i] > 65535u) {
            fprintf(stderr, "switch-ctl swipe: invalid coordinate: %s\n", argv[i]);
            return 2;
        }
    }
    uint32_t totalMs = 250;
    uint32_t steps = 20;
    uint8_t coordSpace = kSwitchHidCoordLandscape;
    for (int i = 4; i < argc; ++i) {
        if (strcmp(argv[i], "--ms") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_u32(argv[++i], &totalMs) || totalMs > 30000u) {
                fprintf(stderr, "switch-ctl swipe: invalid --ms value\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--steps") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_u32(argv[++i], &steps) || steps == 0 || steps > 1000u) {
                fprintf(stderr, "switch-ctl swipe: invalid --steps value\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--panel") == 0) {
            coordSpace = kSwitchHidCoordPanel;
        } else {
            fprintf(stderr, "switch-ctl swipe: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    HidConnection hid;
    if (openHid(hid) != 0)
        return 1;

    const uint32_t stepMs = totalMs / steps;
    const uint32_t remMs = totalMs % steps;
    SwitchHIDInjectTouchFrame frame = {};
    frame.count = 1;
    frame.coordSpace = coordSpace;
    for (uint32_t s = 0; s <= steps; ++s) {
        uint16_t cx = 0;
        uint16_t cy = 0;
        switch_ctl_swipe_point(static_cast<uint16_t>(coords[0]), static_cast<uint16_t>(coords[1]),
                               static_cast<uint16_t>(coords[2]), static_cast<uint16_t>(coords[3]), s, steps, &cx, &cy);
        frame.contacts[0] = {0, kSwitchHidContactDown | kSwitchHidContactAutoEdge, cx, cy, 0};
        const kern_return_t kr = hid.touchFrame(frame);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "switch-ctl swipe: step %u failed: %#x\n", s, static_cast<unsigned>(kr));
            return 1;
        }
        if (s < steps)
            sleepMs(stepMs + (s < remMs ? 1u : 0u));
    }

    SwitchHIDInjectTouchFrame up = {};
    up.count = 0;
    up.coordSpace = coordSpace;
    const kern_return_t kr = hid.touchFrame(up);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "switch-ctl swipe: touch up failed: %#x\n", static_cast<unsigned>(kr));
        return 1;
    }
    return 0;
}

int switch_ctl_cmd_touch(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: switch-ctl touch down|move|up <id> [<x> <y>] [--panel] [--edge]\n");
        return 2;
    }
    const std::string phase = switch_ctl_lower(argv[0]);
    const bool isDown = (phase == "down" || phase == "move");
    const bool isUp = (phase == "up");
    if (!isDown && !isUp) {
        fprintf(stderr, "switch-ctl touch: expected down, move, or up, got %s\n", argv[0]);
        return 2;
    }
    uint32_t id = 0;
    if (!switch_ctl_parse_u32(argv[1], &id) || id >= SWITCH_HID_INJECT_MAX_CONTACTS) {
        fprintf(stderr, "switch-ctl touch: invalid contact id (0..9): %s\n", argv[1]);
        return 2;
    }
    uint32_t x = 0;
    uint32_t y = 0;
    int optStart = 2;
    if (isDown) {
        if (argc < 4 || !switch_ctl_parse_u32(argv[2], &x) || !switch_ctl_parse_u32(argv[3], &y) || x > 65535u ||
            y > 65535u) {
            fprintf(stderr, "switch-ctl touch %s: requires valid <x> <y>\n", argv[0]);
            return 2;
        }
        optStart = 4;
    } else if (argc >= 4 && argv[2][0] != '-' && argv[3][0] != '-') {
        if (!switch_ctl_parse_u32(argv[2], &x) || !switch_ctl_parse_u32(argv[3], &y) || x > 65535u || y > 65535u) {
            fprintf(stderr, "switch-ctl touch up: invalid coordinates\n");
            return 2;
        }
        optStart = 4;
    }

    uint8_t coordSpace = kSwitchHidCoordLandscape;
    bool explicitEdge = false;
    for (int i = optStart; i < argc; ++i) {
        if (strcmp(argv[i], "--panel") == 0) {
            coordSpace = kSwitchHidCoordPanel;
        } else if (strcmp(argv[i], "--edge") == 0) {
            explicitEdge = true;
        } else {
            fprintf(stderr, "switch-ctl touch: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    HidConnection hid;
    if (openHid(hid) != 0)
        return 1;

    SwitchHIDInjectTouchContactReq req = {};
    req.coordSpace = coordSpace;
    req.flags = kSwitchHidFramePersistent;
    req.contact.id = static_cast<uint8_t>(id);
    req.contact.x = static_cast<uint16_t>(x);
    req.contact.y = static_cast<uint16_t>(y);
    if (isDown) {
        req.contact.flags = static_cast<uint8_t>(kSwitchHidContactDown | kSwitchHidContactAutoEdge |
                                                 (explicitEdge ? kSwitchHidContactEdge : 0u));
    }
    const kern_return_t kr = hid.touchContact(req);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "switch-ctl touch %s failed: %#x\n", argv[0], static_cast<unsigned>(kr));
        return 1;
    }
    return 0;
}

int switch_ctl_cmd_button(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "usage: switch-ctl button home|lock|wake|power|volup|voldown|screenshot|capture "
                        "[--hold-ms N] [--action click|down|up]\n");
        return 2;
    }
    uint8_t button = 0;
    bool isWake = false;
    bool isLock = false;
    if (!switch_ctl_parse_button(argv[0], &button, &isWake, &isLock)) {
        fprintf(stderr, "switch-ctl button: unknown button: %s\n", argv[0]);
        return 2;
    }
    uint8_t action = kSwitchHidActionClick;
    uint32_t holdMs = SWITCH_HID_INJECT_DEFAULT_HOLD_MS;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_u32(argv[++i], &holdMs) || holdMs > SWITCH_HID_INJECT_MAX_HOLD_MS) {
                fprintf(stderr, "switch-ctl button: invalid --hold-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--action") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_action(argv[++i], &action)) {
                fprintf(stderr, "switch-ctl button: invalid --action\n");
                return 2;
            }
        } else {
            fprintf(stderr, "switch-ctl button: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    HidConnection hid;
    if (openHid(hid) != 0)
        return 1;

    if (isWake || isLock) {
        SwitchHIDInjectInfo info = {};
        if (hid.info(&info) == KERN_SUCCESS) {
            if (isWake && info.displayOn != 0)
                return 0;
            if (isLock && info.displayOn == 0)
                return 0;
        }
    }

    SwitchHIDInjectButtonReq req = {};
    req.button = button;
    req.action = action;
    req.flags = (action == kSwitchHidActionDown) ? kSwitchHidFramePersistent : 0;
    req.holdMs = holdMs;
    const kern_return_t kr = hid.button(req);
    if (kr != KERN_SUCCESS) {
        if (button == kSwitchHidButtonCapture && kr == kIOReturnUnsupported) {
            fprintf(stderr, "switch-ctl button capture: flight recorder is not enabled in this kernel\n");
        } else {
            fprintf(stderr, "switch-ctl button %s failed: %#x\n", argv[0], static_cast<unsigned>(kr));
        }
        return 1;
    }
    return 0;
}

int switch_ctl_cmd_key(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "usage: switch-ctl key <usage|name> [--mod M] [--hold-ms N] [--action click|down|up]\n");
        return 2;
    }
    uint8_t usage = 0;
    if (!switch_ctl_parse_key(argv[0], &usage)) {
        fprintf(stderr, "switch-ctl key: invalid key usage or name: %s\n", argv[0]);
        return 2;
    }
    uint8_t modifiers = 0;
    uint8_t action = kSwitchHidActionClick;
    uint32_t holdMs = SWITCH_HID_INJECT_DEFAULT_KEY_MS;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--mod") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_modifiers(argv[++i], &modifiers)) {
                fprintf(stderr, "switch-ctl key: invalid --mod value\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_u32(argv[++i], &holdMs) || holdMs > SWITCH_HID_INJECT_MAX_HOLD_MS) {
                fprintf(stderr, "switch-ctl key: invalid --hold-ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--action") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_action(argv[++i], &action)) {
                fprintf(stderr, "switch-ctl key: invalid --action\n");
                return 2;
            }
        } else {
            fprintf(stderr, "switch-ctl key: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    HidConnection hid;
    if (openHid(hid) != 0)
        return 1;

    SwitchHIDInjectKeyReq req = {};
    req.usage = usage;
    req.modifiers = modifiers;
    req.action = action;
    req.flags = (action == kSwitchHidActionDown) ? kSwitchHidFramePersistent : 0;
    req.holdMs = holdMs;
    const kern_return_t kr = hid.key(req);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "switch-ctl key failed: %#x\n", static_cast<unsigned>(kr));
        return 1;
    }
    return 0;
}

int switch_ctl_cmd_text(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "usage: switch-ctl text \"<ascii>\" [--delay-ms N]\n");
        return 2;
    }
    const char *text = argv[0];
    uint32_t delayMs = 20;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--delay-ms") == 0 && i + 1 < argc) {
            if (!switch_ctl_parse_u32(argv[++i], &delayMs) || delayMs > 2000u) {
                fprintf(stderr, "switch-ctl text: invalid --delay-ms\n");
                return 2;
            }
        } else {
            fprintf(stderr, "switch-ctl text: unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    std::vector<SwitchCtlKeyChord> chords;
    for (const char *p = text; *p; ++p) {
        SwitchCtlKeyChord chord = {};
        if (!switch_ctl_ascii_to_hid(*p, &chord)) {
            fprintf(stderr, "switch-ctl text: unsupported character 0x%02x\n", static_cast<unsigned char>(*p));
            return 2;
        }
        chords.push_back(chord);
    }

    HidConnection hid;
    if (openHid(hid) != 0)
        return 1;

    for (size_t i = 0; i < chords.size(); ++i) {
        SwitchHIDInjectKeyReq req = {};
        req.usage = chords[i].usage;
        req.modifiers = chords[i].modifiers;
        req.action = kSwitchHidActionClick;
        req.holdMs = SWITCH_HID_INJECT_DEFAULT_KEY_MS;
        const kern_return_t kr = hid.key(req);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "switch-ctl text: key %zu failed: %#x\n", i, static_cast<unsigned>(kr));
            return 1;
        }
        if (i + 1 < chords.size())
            sleepMs(delayMs);
    }
    return 0;
}
