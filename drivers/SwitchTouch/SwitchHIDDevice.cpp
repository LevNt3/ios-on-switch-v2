// SPDX-License-Identifier: BSD-2-Clause-Patent
// The touch screen's and buttons' HID devices (see SwitchHID.h).
//
// SwitchHIDDevice subclasses the original IOHIDDevice through the qualified ABI and bindings of NativeHidInput
// (kits/SwitchABI: OriginalHidDeviceABI.h, hid-original-bindings.o). Those bind every IOHIDDevice slot except
// the ones NativeHidInput overrides, so this class overrides exactly that set: free, start, stop, getWorkLoop,
// newTransportString, newProductString, newReportDescriptor; plus slot 183, setReport, as ../SwitchJoyCon does (the
// motion sensors' Report Interval feature, SwitchHID.h). Its metaclass can only be registered once IOHIDFamily is
// loaded, so this file is a late object (Drivers.cmake switch_late_object) whose static initializer
// switch_hid_create() runs, as HidInputProbe.cpp does for NativeHidInput.
//
// Report descriptors are what IOHIDEventDriver (IOHIDFamily-2031.120.4, the 21H461 kext's version) turns into iOS
// events:
//  * Touch: Digitizer/Touch Screen with ten Finger collections. Touch Valid (0x47) = 1 makes each contact a finger
//    (createDigitizerTransducerEventForReport: otherwise "hand"); the Untouch usage (0x34) is present only because
//    it switches the driver to collection dispatch (parseDigitizerElement), one collection event with a child per
//    finger, which is what backboardd's touch processing takes. Contact Identifier is the slot number, so a lifted
//    finger's slot reports tip 0 once (the driver sends the lift) and is then dropped by the driver as a repeat.
//  * Buttons: Consumer/Consumer Control with Power (0x30), Volume Increment (0xE9), Volume Decrement (0xEA), Menu
//    (0x40, J120's Home button) and Snapshot (0x65, the screenshot key), the last two clicked by SwitchButtons for a
//    Bluetooth Nintendo controller's Home and Capture (SpringBoard takes them as from the rail's buttons device); the
//    driver's parseKeyboardElement takes every consumer usage and dispatches keyboard events with usage page 0x0C,
//    the pairs iOS's button handling uses (as AppleM68Buttons; ios-sweet SweetHIDButtons uses the same).
//
// Edge contacts: UIKit derives a touch's edge type only from kIOHIDDigitizerEventFromEdgeTip (0x800) in the finger
// event's mask (_UIEventHIDTouchEdgeTypeForHIDEvent); SpringBoard's home and switcher gestures fail without it. Apple's
// multitouch stack sets it; IOHIDEventDriver never does. As NativeHidInput's edge wrapper (int-163), the touch
// device's event driver gets a copy of its vtable whose dispatchEvent (IOHIDEventService slot 198, the eighth reserved
// slot of IOHIDEventService.h) adds the bit to the finger children whose contact the touch driver marked
// (switch_hid_set_edge_contacts) and to their collection, then calls the original. IOHIDEvent virtual slots of that
// version: getType 18, getIntegerValue 23, setIntegerValue 24; _children at +24 (IOHIDEvent.h).
#include "OriginalHidDeviceABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include "SwitchHID.h"
#include "SwitchHIDFastPath.h"
#if DEVELOPMENT || DEBUG
#include "SwitchHIDInject.h"
#include "SwitchHIDInjectABI.h"
#endif
#include "SwitchHIDMotionAccess.h"
#include "SwitchHIDTouchEvent.h"
#include "../SwitchPower/SwitchPower.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "../../kits/SwitchLock/SwitchLazyLock.h"

extern "C" OSReturn switch_kernel_classes(void (*initialize)());

// SwitchMotion (SwitchOrientationClient.cpp): the orientation device's AOP user client. Weak, so this archive links
// without it.
extern "C" __attribute__((weak)) IOReturn switch_motion_orientation_client(IOService *, task_t, void *, uint32_t,
                                                                           IOUserClient **)
{
    return kIOReturnUnsupported;
}

extern "C" void switch_hid_static_init(void) __asm__("__GLOBAL__sub_I_SwitchHIDDevice.cpp");

namespace {
constexpr uint32_t kVendorID = 0x057e;   // Nintendo
constexpr uint32_t kProbeScore = 10000;  // over AppleUserHIDEventDriver's 1 and IOHIDEventDriver's own 0

// Logical maxima of X and Y, little endian: the report frame (SwitchHID.h kSwitchTouchReportWidth/Height). Physical
// maxima: the panel's 87 x 155 mm in hundredths of a centimetre (Unit 0x11, SI length in cm; Unit Exponent -2).
// IOHIDEventDriver publishes them as the service's SurfaceDimensions in millimetres (IOHIDFamily getFixedValue), and
// backboardd hands them on as each touch event's digitizer surface size; without a unit it published the logical
// ranges as raw 16.16 millimetres, 0.011 x 0.020 mm.
#if SWITCH_PORTRAIT_NATIVE
#define TOUCH_X_MAX  0xcf, 0x02 /* 719 */
#define TOUCH_Y_MAX  0xff, 0x04 /* 1279 */
#define TOUCH_X_SIZE 0x66, 0x03 /* 870: 87.0 mm */
#define TOUCH_Y_SIZE 0x0e, 0x06 /* 1550: 155.0 mm */
#else
#define TOUCH_X_MAX  0xff, 0x04 /* 1279 */
#define TOUCH_Y_MAX  0xcf, 0x02 /* 719 */
#define TOUCH_X_SIZE 0x0e, 0x06 /* 1550: 155.0 mm */
#define TOUCH_Y_SIZE 0x66, 0x03 /* 870: 87.0 mm */
#endif
static_assert(kSwitchTouchReportWidth == (SWITCH_PORTRAIT_NATIVE ? 720 : 1280), "touch descriptor X range");
// clang-format off: one line per descriptor item group, as kDeviceMotionDescriptor reads
#define FINGER                                                                                                          \
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02,                                /* Digitizer: Finger, Collection (Logical) */    \
        0x09, 0x42, 0x09, 0x47, 0x09, 0x34, 0x09, 0x32,                /* Tip Switch, Touch Valid, Untouch, In Range */ \
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x04, 0x81, 0x02,    /* 4 x 1 bit, Input (Data, Var, Abs) */          \
        0x95, 0x04, 0x81, 0x03,                                        /* 4 bits padding */                             \
        0x09, 0x51, 0x25, 0x09, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,    /* Contact Identifier, 0..9 */                   \
        0x05, 0x01, 0x09, 0x30, 0x26, TOUCH_X_MAX, 0x75, 0x10,         /* Generic Desktop X, 16 bits */                 \
        0x46, TOUCH_X_SIZE, 0x65, 0x11, 0x55, 0x0e, 0x81, 0x02,        /* 0 .. its millimetres, Input */                \
        0x09, 0x31, 0x26, TOUCH_Y_MAX, 0x46, TOUCH_Y_SIZE, 0x81, 0x02, /* Y */                                          \
        0x45, 0x00, 0x65, 0x00, 0x55, 0x00,                            /* the next finger's items: no unit */           \
        0xc0
const uint8_t kTouchDescriptor[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x01,  // Digitizer: Touch Screen, Collection (Application), Report ID 1
    FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER, FINGER,
    0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0a,  // Digitizer: Contact Count, 0..10
    0x75, 0x08, 0x95, 0x01, 0x81, 0x02,              // 8 bits, Input (Data, Var, Abs)
    0x09, 0x56, 0x15, 0x00, 0x27, 0xff, 0xff, 0x00,  // Relative Scan Time, 0..65535
    0x00, 0x66, 0x01, 0x10, 0x55, 0x0c,              // SI Time (s), exponent -4 (100 us)
    0x75, 0x10, 0x95, 0x01, 0x81, 0x02,              // 16 bits, Input (Data, Var, Abs)
    0xc0,
};
// clang-format on
#undef FINGER
#undef TOUCH_X_MAX
#undef TOUCH_Y_MAX
#undef TOUCH_X_SIZE
#undef TOUCH_Y_SIZE
static_assert(sizeof(SwitchTouchReport) == 1 + kSwitchTouchSlots * 6 + 3, "touch report layout");

const uint8_t kButtonsDescriptor[] = {
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x01,  // Consumer: Consumer Control, Collection (Application), Report ID 1
    0x09, 0x30, 0x09, 0xe9, 0x09, 0xea, 0x09, 0x40,  // Power, Volume Increment, Volume Decrement, Menu (Home)
    0x09, 0x65,                                      // Snapshot (the screenshot key)
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05, 0x81, 0x02, 0x95, 0x03, 0x81, 0x03, 0xc0,
};

// Ambient light sensor (SwitchHID.h): Apple vendor AmbientLightSensor, feature report 1 = Sensor Report Interval (0x030e),
// 32 bits, microseconds.
const uint8_t kLightDescriptor[] = {
    0x06, 0x00, 0xff, 0x09, 0x04, 0xa1, 0x01, 0x85, 0x01,  // Apple vendor: AmbientLightSensor, Collection (Application), ID 1
    0x05, 0x20, 0x0a, 0x0e, 0x03,                          // Sensor: Property Report Interval
    0x15, 0x00, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01, 0xb1, 0x02,  // 0..2^31-1, 32 bits, Feature
    0xc0,
};

// Temperature sensors (SwitchHID.h): Apple vendor TemperatureSensor (0x0005), the ALS's shape: one Sensor Report Interval
// feature, so IOHIDEventDriver starts; no input reports (thermalmonitord copies events, the copyEvent hook below).
const uint8_t kTemperatureDescriptor[] = {
    0x06, 0x00, 0xff, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x01,  // Apple vendor: TemperatureSensor, Collection (Application), ID 1
    0x05, 0x20, 0x0a, 0x0e, 0x03,                          // Sensor: Property Report Interval
    0x15, 0x00, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01, 0xb1, 0x02,  // 0..2^31-1, 32 bits, Feature
    0xc0,
};

// Motion sensors (SwitchHID.h): Apple vendor top-level collection, input report 1 = three Sensor-page values, 32-bit
// signed, in 10^-6 of the unit IOHIDEventDriver's event carries (physical range = logical range, unit exponent -6, so
// getScaledFixedValue gives g or rad/s in 16.16); feature report 1 = Sensor Report Interval (0x030e) and Report Latency
// (0x031b, the batch interval), microseconds, so the feature handler receives both (SwitchHID.h). The usages are the
// ones 21H461's IOHIDEventDriver::parseSensorPropertyElement compares (0x30e Report Interval, 0x31a Maximum FIFO
// Events, 0x31b Report Latency, in its IOHIDFamily kext): until r17 the latency was 0x0316, the Sensor page's Reporting
// State, which the driver does not know, so no element took BatchInterval and FIFO batching never ran (every r7z/r8a
// SwitchMotion line: "batch 0 us").
#define MOTION_DESCRIPTOR(usage, x)                                                                                  \
    0x06, 0x00, 0xff, 0x09, usage, 0xa1, 0x01, 0x85, 0x01, /* Apple vendor: usage, Collection (Application), ID 1 */ \
        0x05, 0x20, 0x0a, x, 0x04, 0x0a, (x) + 1, 0x04, 0x0a, (x) + 2, 0x04, /* Sensor: X, Y, Z */                   \
        0x17, 0x00, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f,          /* Logical -2^31 .. 2^31-1 */           \
        0x37, 0x00, 0x00, 0x00, 0x80, 0x47, 0xff, 0xff, 0xff, 0x7f,          /* Physical the same */                 \
        0x55, 0x0a, 0x75, 0x20, 0x95, 0x03, 0x81, 0x02,       /* Unit Exponent -6, 3 x 32 bits, Input */             \
        0x0a, 0x0e, 0x03, 0x15, 0x00, 0x35, 0x00, 0x55, 0x00, /* Report Interval, 0 .., exponent 0 */                \
        0x95, 0x01, 0xb1, 0x02,                               /* 1 x 32 bits, Feature */                             \
        0x0a, 0x1b, 0x03, 0xb1, 0x02,                         /* Report Latency: 1 x 32 bits, Feature */             \
        0xc0
const uint8_t kAccelerometerDescriptor[] = {
    MOTION_DESCRIPTOR(0x03, 0x53)};                                 // Accelerometer; Acceleration Axis X 0x0453
const uint8_t kGyroDescriptor[] = {MOTION_DESCRIPTOR(0x09, 0x57)};  // Gyro; Angular Velocity X 0x0457
#undef MOTION_DESCRIPTOR

// Device motion (SwitchHID.h): AppleVendorMotion 0xff0c / 5, the payload as one element of the build's length in an
// AppleVendor Message collection (IOHIDElementPrivate makes a single-usage element with a count above 1 one element of
// all its bits; IOHIDEventDriver::handleVendorMessageReport turns it into a vendor-defined event), then the motion
// sensors' Report Interval and Report Latency features.
constexpr uint8_t kDeviceMotionBytes = static_cast<uint8_t>(kSwitchDeviceMotionPayload);
// clang-format off: one line per descriptor item group, as the other descriptors read
const uint8_t kDeviceMotionDescriptor[] = {
    0x06, 0x0c, 0xff, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x01,  // AppleVendorMotion: 5, Collection (Application), ID 1
    0x06, 0x00, 0xff, 0x09, 0x23, 0xa1, 0x00,              // AppleVendor: Message, Collection (Physical)
    0x06, 0x0c, 0xff, 0x09, 0x05,                          // AppleVendorMotion 5: the payload
    0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08,              // 0..255, 8 bits
    0x95, kDeviceMotionBytes, 0x81, 0x02, 0xc0,            // the build's payload length, Input (Data, Var, Abs)
    0x05, 0x20, 0x0a, 0x0e, 0x03,                          // Sensor: Property Report Interval
    0x15, 0x00, 0x27, 0xff, 0xff, 0xff, 0x7f,              // 0..2^31-1
    0x75, 0x20, 0x95, 0x01, 0xb1, 0x02,                    // 32 bits, Feature
    0x0a, 0x1b, 0x03, 0xb1, 0x02,                          // Report Latency: the same
    0xc0,
};
// clang-format on
static_assert(kSwitchDeviceMotionPayload < 0x80, "one-byte Report Count");

#if DEVELOPMENT || DEBUG
// clang-format off
const uint8_t kKeyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,              // Generic Desktop: Keyboard, Collection (App), ID 1
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7,                          // Keyboard/Keypad: LeftControl .. RightGUI
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,  // 8 x 1 bit modifiers, Input (Data, Var, Abs)
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,                          // 1 reserved byte, Input (Const)
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00,        // 6 x 8-bit keycodes, Logical 0..255
    0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x81, 0x00,              // Keyboard/Keypad 0..255, Input (Data, Array, Abs)
    0xc0,
};
// clang-format on
#endif

struct Profile {
    const uint8_t *descriptor;
    size_t descriptorSize, reportSize;
    uint32_t productID, usagePage, usage;
    const char *product, *transport;
};

// Product IDs: 0x5104 is ../SwitchJoyCon's buttons device.
const Profile kProfiles[] = {
    {kTouchDescriptor, sizeof(kTouchDescriptor), sizeof(SwitchTouchReport), 0x5101, 0x0d, 0x04, "Switch Touch Screen",
     "SPI"},
    {kButtonsDescriptor, sizeof(kButtonsDescriptor), sizeof(SwitchButtonsReport), 0x5102, 0x0c, 0x01, "Switch Buttons",
     "GPIO"},
    {kLightDescriptor, sizeof(kLightDescriptor), 5, 0x5103, 0xff00, 0x04, "Switch Ambient Light Sensor", "I2C"},
    {kAccelerometerDescriptor, sizeof(kAccelerometerDescriptor), sizeof(SwitchMotionReport), 0x5105, 0xff00, 0x03,
     "Switch Accelerometer", "SPI"},
    {kGyroDescriptor, sizeof(kGyroDescriptor), sizeof(SwitchMotionReport), 0x5106, 0xff00, 0x09, "Switch Gyroscope",
     "SPI"},
    {kSwitchOrientationDescriptor, sizeof(kSwitchOrientationDescriptor), sizeof(SwitchOrientationReport), 0x5107, 0x20,
     0x8a, "Switch Device Orientation", "SPI"},
    // One profile for every temperature sensor; each instance has its own Product (thermalmonitord's matchName).
    {kTemperatureDescriptor, sizeof(kTemperatureDescriptor), 5, 0x5108, 0xff00, 0x05, "Switch Temperature Sensor",
     "I2C"},
    {kDeviceMotionDescriptor, sizeof(kDeviceMotionDescriptor), sizeof(SwitchDeviceMotionReport), 0x5109, 0xff0c, 0x05,
     "Switch Device Motion", "SPI"},
#if DEVELOPMENT || DEBUG
    {kKeyboardDescriptor, sizeof(kKeyboardDescriptor), sizeof(SwitchKeyboardReport), 0x510a, 0x01, 0x06,
     "Switch Dev Keyboard", "Virtual"},
#endif
};
#if DEVELOPMENT || DEBUG
static_assert(sizeof(kProfiles) / sizeof(kProfiles[0]) == kSwitchHIDKeyboard + 1, "one profile per SwitchHIDKind");
#else
static_assert(sizeof(kProfiles) / sizeof(kProfiles[0]) == kSwitchHIDDeviceMotion + 1, "one profile per SwitchHIDKind");
#endif
static_assert(sizeof(SwitchMotionReport) == 13 && sizeof(SwitchOrientationReport) == 11, "motion report layouts");

namespace edge {
enum : unsigned {
    kSlots = 256,
    kDispatch = 198,
    kGetType = 18,
    kGetInteger = 23,
    kSetInteger = 24
};

enum : uint32_t {
    kDigitizer = 11,
    kIndex = 0xb0005,
    kMask = 0xb0007,
    kFromEdgeTip = 0x800
};

uintptr_t originalDispatch;
uint32_t contacts;

template <typename R, typename... A> R call(void *object, unsigned slot, A... args)
{
    return reinterpret_cast<R (*)(void *, A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object, args...);
}

bool isDigitizer(OSObject *event)
{
    return call<uint32_t>(event, kGetType) == kDigitizer;
}

void addEdge(OSObject *event)
{
    const int32_t mask = call<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kMask, 0);
    call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kMask,
                                                static_cast<int32_t>(static_cast<uint32_t>(mask) | kFromEdgeTip), 0);
}

// NOLINTNEXTLINE(misc-const-correctness): IOHIDEventService::dispatchEvent's slot, its parameters as declared
void dispatch(IOService *driver, OSObject *event, IOOptionBits options)
{
    const uint32_t marked = __atomic_load_n(&contacts, __ATOMIC_ACQUIRE);
    if (marked && event && event->metaCast("IOHIDEvent") && isDigitizer(event)) {
        const OSArray *children = *reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event) + 24);
        bool any = false;
        for (unsigned i = 0; children && i < children->getCount(); ++i) {
            OSObject *child = children->getObject(i);
            if (!child || !child->metaCast("IOHIDEvent") || !isDigitizer(child))
                continue;
            const uint32_t index =
                static_cast<uint32_t>(call<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kIndex, 0));
            if (index < 32 && (marked & (1u << index))) {
                addEdge(child);
                any = true;
            }
        }
        if (any)
            addEdge(event);  // a collection's mask is the union of its fingers'
    }
    const uintptr_t orig = __atomic_load_n(&originalDispatch, __ATOMIC_ACQUIRE);
    reinterpret_cast<void (*)(IOService *, OSObject *, IOOptionBits)>(orig)(driver, event, options);
}

// The IOHIDEventDriver that has opened this device's interface (device -> IOHIDInterface -> driver): its handleStart
// opens the interface, so an instance only attached for probing is never taken. Returned retained (+1).
IOService *findDriver(const IOService *device)
{
    IOService *found = nullptr;
    OSIterator *interfaces = device->getChildIterator(gIOServicePlane);
    while (interfaces && !found) {
        const auto *interface = OSDynamicCast(IOService, interfaces->getNextObject());
        if (!interface)
            break;
        OSIterator *drivers = interface->getChildIterator(gIOServicePlane);
        while (drivers && !found) {
            auto *driver = OSDynamicCast(IOService, drivers->getNextObject());
            if (!driver)
                break;
            if (driver->metaCast("IOHIDEventDriver") && interface->isOpen(driver) && !driver->isInactive()) {
                driver->retain();
                found = driver;
            }
        }
        OSSafeReleaseNULL(drivers);
    }
    OSSafeReleaseNULL(interfaces);
    return found;
}

// Gives the driver its own vtable copy with the wrapped dispatchEvent; every other event driver keeps the original.
bool install(IOService *driver)
{
    const uintptr_t *table = __atomic_load_n(reinterpret_cast<uintptr_t **>(driver), __ATOMIC_ACQUIRE);
    auto *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
    if (!copy)
        return false;
    memcpy(copy, table, kSlots * sizeof(uintptr_t));
    __atomic_store_n(&originalDispatch, copy[kDispatch], __ATOMIC_RELEASE);
    copy[kDispatch] = reinterpret_cast<uintptr_t>(&dispatch);
    __atomic_store_n(reinterpret_cast<uintptr_t **>(driver), copy, __ATOMIC_RELEASE);
    return true;
}
}  // namespace edge

// Temperature events (SwitchHID.h switch_hid_temperature_event). IOHIDEvent slots as SwitchALS has them (21H461
// IOHIDFamily, the order of IOHIDEvent.h's virtuals): 17 setTimeStamp, 18 getType, 19 setType (= initWithType, which
// allocates the event data at +0x10), 25 getFixedValue, 26 setFixedValue. kIOHIDEventTypeTemperature 15; its one field,
// kIOHIDEventFieldTemperatureLevel (0xf0000), is the IOFixed degrees C that IOHIDEventGetFloatValue returns as a float.
namespace temperature {
enum : unsigned {
    kSetTimeStamp = 17,
    kGetType = 18,
    kSetType = 19,
    kGetFixed = 25,
    kSetFixed = 26
};

enum : uint32_t {
    kType = 15,
    kFieldLevel = 0xf0000
};

constexpr uint32_t kAmbientLightType = 12;

// IOHIDEventDriver (an IOHIDEventService) slots: 199 getPrimaryUsagePage, 200 getPrimaryUsage, 201 copyEvent
// (IOHIDEventService.h reserved slots 9, 10 and 11, declared right after dispatchEvent, slot 198, reserved 8: the edge
// wrapper's slot, proven on hardware). Before a driver's copyEvent is replaced, 199 and 200 must answer the temperature
// device's 0xff00 / 0x0005, which confirms where the reserved slots are in this IOHIDFamily.
enum : unsigned {
    kSlots = 256,
    kPrimaryUsagePage = 199,
    kPrimaryUsage = 200,
    kCopyEvent = 201
};

constexpr unsigned kMaxDevices = 64;

bool broken;  // a self-check failed: no more events this boot (one line said why)
bool checked;

OSObject *event(uint64_t timestamp, int32_t fixed)
{
    if (__atomic_load_n(&broken, __ATOMIC_ACQUIRE))
        return nullptr;
    OSObject *e = OSMetaClass::allocClassWithName("IOHIDEvent");
    if (!e) {
        IOLog("SwitchHID: temperature events off: no IOHIDEvent class (IOHIDFamily not loaded?)\n");
        __atomic_store_n(&broken, true, __ATOMIC_RELEASE);
        return nullptr;
    }
    edge::call<void, uint32_t>(e, kSetType, kType);
    if (!*reinterpret_cast<void *const *>(reinterpret_cast<const uint8_t *>(e) + 0x10)) {
        e->release();
        return nullptr;  // no memory for the event data (initWithType failed); this read fails, the next may not
    }
    edge::call<void, uint64_t>(e, kSetTimeStamp, timestamp);
    edge::call<void, uint32_t, int32_t, IOOptionBits>(e, kSetFixed, kFieldLevel, fixed, 0);
    if (!__atomic_load_n(&checked, __ATOMIC_ACQUIRE)) {
        const uint32_t type = edge::call<uint32_t>(e, kGetType);
        const int32_t back = edge::call<int32_t, uint32_t, IOOptionBits>(e, kGetFixed, kFieldLevel, 0);
        if (type != kType || back != fixed) {
            IOLog(
                "SwitchHID: temperature events off: IOHIDEvent reads back type %u level %#x, set %u %#x (wrong vtable "
                "slots)\n",
                type, static_cast<uint32_t>(back), kType, static_cast<uint32_t>(fixed));
            __atomic_store_n(&broken, true, __ATOMIC_RELEASE);
            e->release();
            return nullptr;
        }
        __atomic_store_n(&checked, true, __ATOMIC_RELEASE);
    }
    return e;
}

struct Entry {
    IOService *driver;  // retained while in entries[]
    void *device;       // SwitchHIDDevice (unretained; removed on stop/willTerminate/free)
    uint32_t eventType;
};

Entry entries[kMaxDevices];
uint32_t entryCount;  // protected by `lock`
uintptr_t *table;     // the event drivers' shared vtable copy with copyEvent replaced
uintptr_t original, originalTable;
IOLock *lock;
IONotifier *notifier;
IONotifier *terminatedNotifier;

// The device's handler, given that driver (any thread: the event service's user client).
void retainDevice(void *device);
void releaseDevice(void *device);
void clearDeviceHooked(void *device);
OSObject *answer(void *device);
void ensureLightHooked(IOService *driver, void *device);
void removeDevice(void *device);

// NOLINTNEXTLINE(misc-const-correctness): IOHIDEventService::copyEvent's slot, its parameters as declared
OSObject *copyEvent(IOService *driver, uint32_t type, OSObject *matching, IOOptionBits options)
{
    if (type == kType || type == kAmbientLightType) {
        void *matched = nullptr;
        if (IOLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE)) {
            IOLockLock(l);
            for (uint32_t i = 0; i < entryCount; ++i) {
                if (entries[i].driver == driver && entries[i].eventType == type) {
                    matched = entries[i].device;
                    retainDevice(matched);
                    break;
                }
            }
            IOLockUnlock(l);
        }
        if (matched) {
            OSObject *result = answer(matched);
            releaseDevice(matched);
            return result;
        }
    }
    const uintptr_t orig = __atomic_load_n(&original, __ATOMIC_ACQUIRE);
    return reinterpret_cast<OSObject *(*)(IOService *, uint32_t, OSObject *, IOOptionBits)>(orig)(driver, type,
                                                                                                  matching, options);
}
}  // namespace temperature
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchHIDDevice : public IOHIDDevice {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchHIDDevice) IOWorkLoop *loop = nullptr;
    IOWorkLoop *sharedLoop = nullptr;
    IOBufferMemoryDescriptor *buffer = nullptr;
    const Profile *profile = nullptr;
    IOService *eventDriver = nullptr;  // retained under driverLock, cleared on termination/close/stop
    IONotifier *eventDriverNotifier = nullptr;
    IOLock *driverLock = nullptr;
    IOLock *handlerLock = nullptr;
    bool edgeInstalled = false;
    SwitchHIDTouchState touchState = {};
    uint32_t edgeContacts = 0;
    SwitchHIDFeatureHandler featureHandler = nullptr;
    void *featureContext = nullptr;
    // Temperature and light sensors: custom Product/LocationID and copyEvent state (SwitchHID.h).
    const char *product = nullptr;
    uint32_t locationID = 0;
    SwitchHIDCopyEventHandler copyHandler = nullptr;
    void *copyContext = nullptr;
    IOSimpleLock *lightLock = nullptr;
    OSObject *cachedEvent = nullptr;
    bool hooked = false;
    bool hookedAtPublish = false;
    bool stopping = false;

    static bool eventDriverTerminated(void *target, void *, IOService *service, IONotifier *)
    {
        if (auto *self = static_cast<SwitchHIDDevice *>(target))
            self->clearEventDriver(service);
        return true;
    }

    void clearEventDriver(IOService *onlyIf = nullptr, bool markStopping = false)
    {
        if (!driverLock)
            return;
        IOService *oldDriver = nullptr;
        IONotifier *oldWatch = nullptr;
        IOLockLock(driverLock);
        if (markStopping)
            stopping = true;
        if (!onlyIf || eventDriver == onlyIf) {
            oldDriver = eventDriver;
            eventDriver = nullptr;
            oldWatch = eventDriverNotifier;
            eventDriverNotifier = nullptr;
        }
        IOLockUnlock(driverLock);
        if (oldWatch)
            oldWatch->remove();
        OSSafeReleaseNULL(oldDriver);
    }

    IOService *acquireEventDriver()
    {
        if (isInactive() || !driverLock)
            return nullptr;
        IOLockLock(driverLock);
        if (stopping) {
            IOLockUnlock(driverLock);
            return nullptr;
        }
        if (eventDriver && !eventDriver->isInactive()) {
            IOService *d = eventDriver;
            d->retain();
            IOLockUnlock(driverLock);
            return d;
        }
        IOLockUnlock(driverLock);

        IOService *found = edge::findDriver(this);
        if (!found)
            return nullptr;
        OSDictionary *matching = IOService::registryEntryIDMatching(found->getRegistryEntryID());
        IONotifier *watch = matching ? IOService::addMatchingNotification(gIOTerminatedNotification, matching,
                                                                          &SwitchHIDDevice::eventDriverTerminated, this)
                                     : nullptr;
        OSSafeReleaseNULL(matching);

        IOLockLock(driverLock);
        if (stopping || isInactive() || found->isInactive()) {
            IOLockUnlock(driverLock);
            if (watch)
                watch->remove();
            found->release();
            return nullptr;
        }
        if (eventDriver && !eventDriver->isInactive()) {
            IOService *existing = eventDriver;
            existing->retain();
            IOLockUnlock(driverLock);
            if (watch)
                watch->remove();
            found->release();
            return existing;
        }
        IOService *staleDriver = eventDriver;
        IONotifier *staleWatch = eventDriverNotifier;
        eventDriver = found;
        eventDriverNotifier = watch;
        found->retain();
        IOLockUnlock(driverLock);
        if (staleWatch)
            staleWatch->remove();
        OSSafeReleaseNULL(staleDriver);
        return found;
    }

public:
    bool initWithProfile(const Profile *p, IOWorkLoop *shared = nullptr)
    {
        profile = p;
        sharedLoop = shared;
        if (!init())
            return false;
        driverLock = IOLockAlloc();
        handlerLock = IOLockAlloc();
        return driverLock != nullptr && handlerLock != nullptr;
    }

    bool initTemperature(const char *name, uint32_t location, SwitchHIDCopyEventHandler handler, void *context)
    {
        product = name;
        locationID = location;
        if (!initWithProfile(&kProfiles[kSwitchHIDTemperature]))
            return false;
        setCopyHandler(handler, context);
        return true;
    }

    bool isTemperature() const
    {
        return profile == &kProfiles[kSwitchHIDTemperature];
    }

    bool isLight() const
    {
        return profile == &kProfiles[kSwitchHIDLight];
    }

    uint32_t usagePage() const
    {
        return profile->usagePage;
    }

    uint32_t usage() const
    {
        return profile->usage;
    }

    bool isHooked() const
    {
        return __atomic_load_n(&hooked, __ATOMIC_ACQUIRE);
    }

    bool isHookedAtPublish() const
    {
        return __atomic_load_n(&hookedAtPublish, __ATOMIC_ACQUIRE);
    }

    void setHooked(bool atPublish)
    {
        __atomic_store_n(&hookedAtPublish, atPublish, __ATOMIC_RELEASE);
        __atomic_store_n(&hooked, true, __ATOMIC_RELEASE);
    }

    void clearHooked()
    {
        __atomic_store_n(&hookedAtPublish, false, __ATOMIC_RELEASE);
        __atomic_store_n(&hooked, false, __ATOMIC_RELEASE);
    }

    void cacheEvent(OSObject *event)
    {
        if (!lightLock)
            return;
        if (event)
            event->retain();
        IOSimpleLockLock(lightLock);
        OSObject *replaced = cachedEvent;
        cachedEvent = event;
        IOSimpleLockUnlock(lightLock);
        OSSafeReleaseNULL(replaced);
    }

    void setCopyHandler(SwitchHIDCopyEventHandler handler, void *context)
    {
        if (handlerLock)
            IOLockLock(handlerLock);
        copyContext = context;
        __atomic_store_n(&copyHandler, handler, __ATOMIC_RELEASE);
        if (handlerLock)
            IOLockUnlock(handlerLock);
    }

    OSObject *answer()
    {
        if (isInactive())
            return nullptr;
        if (isLight()) {
            OSObject *fresh = nullptr;
            if (handlerLock) {
                IOLockLock(handlerLock);
                if (copyHandler)
                    fresh = copyHandler(copyContext);
                IOLockUnlock(handlerLock);
            }
            if (fresh)
                return fresh;
            OSObject *cached = nullptr;
            if (lightLock) {
                IOSimpleLockLock(lightLock);
                cached = cachedEvent;
                if (cached)
                    cached->retain();
                IOSimpleLockUnlock(lightLock);
            }
            return cached;
        }
        OSObject *result = nullptr;
        if (handlerLock) {
            IOLockLock(handlerLock);
            if (copyHandler)
                result = copyHandler(copyContext);
            IOLockUnlock(handlerLock);
        }
        return result;
    }

    IOWorkLoop *getWorkLoop() const override
    {
        return loop;
    }

    OSString *newTransportString() const override
    {
        return OSString::withCString(profile->transport);
    }

    OSString *newManufacturerString() const override
    {
        return OSString::withCString("Nintendo");
    }

    OSString *newProductString() const override
    {
        return OSString::withCString(product ? product : profile->product);
    }

    OSNumber *newVendorIDNumber() const override
    {
        return OSNumber::withNumber(kVendorID, 32);
    }

    OSNumber *newProductIDNumber() const override
    {
        return OSNumber::withNumber(profile->productID, 32);
    }

    OSNumber *newLocationIDNumber() const override
    {
        return locationID ? OSNumber::withNumber(locationID, 32) : nullptr;
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override
    {
        *out = IOBufferMemoryDescriptor::withBytes(profile->descriptor, profile->descriptorSize, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    bool start(IOService *provider) override
    {
        if (sharedLoop) {
            sharedLoop->retain();
            loop = sharedLoop;
        } else if (isTemperature()) {
            // The 38 sensors share one work loop: they post no reports, and copyEvent runs on the caller's thread.
            static IOWorkLoop *shared;
            if (!shared)
                shared = IOWorkLoop::workLoop();
            if (shared)
                shared->retain();
            loop = shared;
            setProperty("LocationID", static_cast<unsigned long long>(locationID), 32);
        } else {
            loop = IOWorkLoop::workLoop();
        }
        if (isLight())
            lightLock = IOSimpleLockAlloc();
        buffer = IOBufferMemoryDescriptor::withCapacity(profile->reportSize, kIODirectionNone);
        if (!loop || !buffer || (isLight() && !lightLock))
            return false;
        // Matched by this module's personality; Built-In reaches the interface and the event service (backboardd's
        // built-in touch screen filter). DisplayIntegrated comes from the Touch Screen usage (IOHIDEventService).
        setProperty("VendorID", static_cast<unsigned long long>(kVendorID), 32);
        setProperty("ProductID", static_cast<unsigned long long>(profile->productID), 32);
        setProperty("Manufacturer", "Nintendo");
#if DEVELOPMENT || DEBUG
        if (profile != &kProfiles[kSwitchHIDKeyboard])
#endif
            setProperty("Built-In", true);
        if (profile == &kProfiles[kSwitchHIDTouch])
            setProperty("ReportInterval", static_cast<unsigned long long>(kSwitchTouchReportIntervalUs), 32);
        if (isLight())
            setProperty("ReportInterval", static_cast<unsigned long long>(kSwitchLightReportIntervalUs), 32);
        if (profile == &kProfiles[kSwitchHIDOrientation])
            addAopPlugIn();
#if DEVELOPMENT || DEBUG
        if (profile == &kProfiles[kSwitchHIDTouch]) {
            setProperty(SWITCH_HID_INJECT_PROPERTY, true);
            setProperty("NativeSandboxGrantProcess", "switch-ctl");
        }
#endif
        if (!IOHIDDevice::start(provider))
            return false;
#if DEVELOPMENT || DEBUG
        if (profile == &kProfiles[kSwitchHIDTouch]) {
            switch_hid_inject_register_device(kSwitchHIDTouch, this);
        } else if (profile == &kProfiles[kSwitchHIDButtons]) {
            switch_hid_inject_register_device(kSwitchHIDButtons, this);
        } else if (profile == &kProfiles[kSwitchHIDKeyboard]) {
            switch_hid_inject_register_device(kSwitchHIDKeyboard, this);
        }
#endif
        return true;
    }

    // CoreMotion's orientation notifier opens this device, the event service's grandparent, with AppleSPULib's
    // AppleSPUHIDDevice plug-in type (J120's AppleSPUHIDDevice personality) to ask the current orientation; the
    // plug-in's user client type is 'ashd' (newUserClient). Its processes' profiles name no class of ours.
    void addAopPlugIn()
    {
        OSDictionary *types = OSDictionary::withCapacity(1);
        const OSString *plugIn = OSString::withCString("AppleSPU.kext/PlugIns/AppleSPULib.plugin");
        if (types && plugIn && types->setObject("7ACF5332-1A35-4893-87CB-BA64E1887FAE", plugIn))
            setProperty("IOCFPlugInTypes", types);
        OSSafeReleaseNULL(types);
        OSSafeReleaseNULL(plugIn);
        setProperty("NativeSandboxGrantProcess", "backboardd,SpringBoard,locationd,audiomxd");
    }

    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override
    {
        if (isInactive())
            return kIOReturnOffline;
        constexpr UInt32 kAopUserClient = 0x61736864;  // 'ashd'
        if (type == kAopUserClient && profile == &kProfiles[kSwitchHIDOrientation])
            return switch_motion_orientation_client(this, task, security, type, handler);
#if DEVELOPMENT || DEBUG
        if (type == SWITCH_HID_INJECT_OPEN_TYPE && profile == &kProfiles[kSwitchHIDTouch])
            return switch_hid_inject_open(this, task, security, type, handler);
#endif
        return IOHIDDevice::newUserClient(task, security, type, properties, handler);
    }

    bool willTerminate(IOService *provider, IOOptionBits options) override
    {
#if DEVELOPMENT || DEBUG
        switch_hid_inject_unregister_device(this);
#endif
        clearEventDriver(nullptr, true);
        temperature::removeDevice(this);
        return IOHIDDevice::willTerminate(provider, options);
    }

    void handleClose(IOService *client, IOOptionBits options) override
    {
        clearEventDriver();
        IOHIDDevice::handleClose(client, options);
    }

    void stop(IOService *provider) override
    {
#if DEVELOPMENT || DEBUG
        switch_hid_inject_unregister_device(this);
#endif
        clearEventDriver(nullptr, true);
        temperature::removeDevice(this);
        IOHIDDevice::stop(provider);
    }

    void free() override
    {
#if DEVELOPMENT || DEBUG
        switch_hid_inject_unregister_device(this);
#endif
        clearEventDriver(nullptr, true);
        temperature::removeDevice(this);
        OSSafeReleaseNULL(cachedEvent);
        if (lightLock) {
            IOSimpleLockFree(lightLock);
            lightLock = nullptr;
        }
        if (driverLock) {
            IOLockFree(driverLock);
            driverLock = nullptr;
        }
        if (handlerLock) {
            IOLockFree(handlerLock);
            handlerLock = nullptr;
        }
        OSSafeReleaseNULL(buffer);
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }

    // The touch device's event driver gets the edge wrapper (file comment) once it has opened the device; until then
    // IOHIDFamily drops the reports anyway. Both post paths, so the time a report carries never costs the edge gestures.
    void installEdge()
    {
        if (profile == &kProfiles[kSwitchHIDTouch] && !edgeInstalled) {
            if (IOService *driver = edge::findDriver(this)) {
                edgeInstalled = edge::install(driver);
                driver->release();
            }
        }
    }

    void setEdgeContacts(uint32_t contacts)
    {
        __atomic_store_n(&edgeContacts, contacts, __ATOMIC_RELEASE);
    }

#if DEVELOPMENT || DEBUG
    bool hasEventDriver()
    {
        IOService *driver = acquireEventDriver();
        if (!driver)
            return false;
        driver->release();
        return true;
    }
#endif

    // Dispatches a digitizer collection directly to IOHIDEventDriver::dispatchEvent, bypassing handleReportWithTime's
    // 60-element HID report parsing and this device's second work-loop gate. Returns false when called off-gate or if
    // the one-time IOHIDEvent self-check fails, so postAt/post fall back to gated dispatch.
    bool postTouchDirect(const SwitchTouchReport &report, uint64_t timestamp, IOReturn *result)
    {
        if (!loop || !loop->inGate() || isInactive() || touchState.broken)
            return false;
        IOService *driver = acquireEventDriver();
        if (!driver) {
            *result = kIOReturnNotReady;
            return true;
        }
        const uint32_t edges = __atomic_load_n(&edgeContacts, __ATOMIC_ACQUIRE);
        OSObject *event = switch_hid_touch_build_event(report, edges, timestamp, touchState);
        if (!event) {
            driver->release();
            if (touchState.broken)
                return false;
            *result = kIOReturnSuccess;
            return true;
        }
        edge::call<void, OSObject *, IOOptionBits>(driver, edge::kDispatch, event, 0);
        event->release();
        driver->release();
        *result = kIOReturnSuccess;
        return true;
    }

    IOReturn post(const void *report, size_t length)
    {
        if (length != profile->reportSize)
            return kIOReturnBadArgument;
        if (isInactive())
            return kIOReturnOffline;
        IOReturn directResult = kIOReturnSuccess;
        if (profile == &kProfiles[kSwitchHIDTouch] &&
            postTouchDirect(*static_cast<const SwitchTouchReport *>(report), mach_absolute_time(), &directResult)) {
            return directResult;
        }
        installEdge();
        memcpy(buffer->getBytesNoCopy(), report, length);
        return handleReport(buffer, 0 /* kIOHIDReportTypeInput */, 0);
    }

    // IOHIDDevice::handleReport (not overridden here) is clock_get_uptime, the _readyForInputReports test, WORKLOOP_LOCK
    // (its event source's lock: the gate of getWorkLoop(), our `loop`), handleReportWithTime and WORKLOOP_UNLOCK
    // (IOHIDFamily-2031 IOHIDDevice.cpp:1291-1311). postAt is the same with the caller's time; handleReportWithTime makes
    // the readiness test itself (IOHIDDevice.cpp:2111). Its slot is each kind's table's (kits/SwitchABI/kinds/<kind>/
    // IOHIDDevice.json, read from that kernelcache), so both iOS builds take it.
    IOReturn postAt(const void *report, size_t length, uint64_t timestamp)
    {
        if (length != profile->reportSize)
            return kIOReturnBadArgument;
        if (isInactive())
            return kIOReturnOffline;
        IOReturn directResult = kIOReturnSuccess;
        if (profile == &kProfiles[kSwitchHIDTouch] &&
            postTouchDirect(*static_cast<const SwitchTouchReport *>(report), timestamp, &directResult)) {
            return directResult;
        }
        installEdge();

        struct PostRequest {
            const void *report;
            size_t length;
            uint64_t timestamp;
        } req = {report, length, timestamp};

        // Under the work loop's gate, as handleReport's WORKLOOP_LOCK takes it (runAction closes and opens it).
        return loop->runAction(
            [](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchHIDDevice *>(owner);
                const auto *post = static_cast<const PostRequest *>(arg);
                IOReturn gatedDirect = kIOReturnSuccess;
                if (self->profile == &kProfiles[kSwitchHIDTouch] &&
                    self->postTouchDirect(*static_cast<const SwitchTouchReport *>(post->report), post->timestamp,
                                          &gatedDirect)) {
                    return gatedDirect;
                }
                memcpy(self->buffer->getBytesNoCopy(), post->report, post->length);
                return self->handleReportWithTime(post->timestamp, self->buffer, 0 /* kIOHIDReportTypeInput */, 0);
            },
            this, &req);
    }

    IOReturn deliver(OSObject *event)
    {
        if (!event || !event->metaCast("IOHIDEvent"))
            return kIOReturnBadArgument;
        if (isInactive())
            return kIOReturnOffline;
        if (isLight())
            cacheEvent(event);
        IOService *eventDriver = acquireEventDriver();
        if (!eventDriver)
            return kIOReturnNotReady;
        if (isLight() && !isHooked())
            temperature::ensureLightHooked(eventDriver, this);
        edge::call<void, OSObject *, IOOptionBits>(eventDriver, edge::kDispatch, event, 0);
        eventDriver->release();
        return kIOReturnSuccess;
    }

    void setFeatureHandler(SwitchHIDFeatureHandler handler, void *context)
    {
        if (handlerLock)
            IOLockLock(handlerLock);
        featureContext = context;
        __atomic_store_n(&featureHandler, handler, __ATOMIC_RELEASE);
        if (handlerLock)
            IOLockUnlock(handlerLock);
    }

    // Slot 183 is IOHIDDevice::setReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits) (../SwitchJoyCon's
    // SwitchJoyConDevice::opaque183 has the evidence); the generated ABI only knows it as opaque183. Its definition
    // (after the class) is one branch to switch_hid_set_report with the argument registers untouched.
    void opaque183() override;

    IOReturn setReport(IOMemoryDescriptor *report, uint32_t type, IOOptionBits options)
    {
        if (isInactive())
            return kIOReturnOffline;
        constexpr uint32_t kFeature = 2;  // kIOHIDReportTypeFeature
        // A temperature sensor streams nothing (thermalmonitord copies its value), so its Report Interval has nothing
        // to pace.
        if (!__atomic_load_n(&featureHandler, __ATOMIC_ACQUIRE) && type == kFeature && isTemperature())
            return kIOReturnSuccess;
        if (!handlerLock)
            return kIOReturnUnsupported;
        IOLockLock(handlerLock);
        const SwitchHIDFeatureHandler handler = featureHandler;
        if (!handler || type != kFeature) {
            IOLockUnlock(handlerLock);
            switch_refusal_k(switch_refusal_key_with(switch_refusal_key("hid", "set-report"), profile->productID),
                             "hid", "set-report", "%s refuses a type %u report: it takes none", profile->product, type);
            return kIOReturnUnsupported;
        }
        uint8_t bytes[16];
        const size_t length = report ? report->getLength() : 0;
        if (!length || length > sizeof(bytes) || report->readBytes(0, bytes, length) != length) {
            IOLockUnlock(handlerLock);
            return kIOReturnBadArgument;
        }
        handler(featureContext, bytes, length);
        IOLockUnlock(handlerLock);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(SwitchHIDDevice, IOHIDDevice)

    namespace
{
    // The ambient light sensor's service properties for CoreBrightness (21H461 -[CBALSNode initALSProperties], read with
    // IOHIDServiceClientCopyProperty from the event service, i.e. this IOHIDEventDriver, which IOKit gives its
    // personality's keys; IOHIDEventService copies none of these from its provider):
    //   * Placement 1, kIOHIDPlacementTypeTop (IOHIDFamily AppleEmbeddedHIDKeys.h): the front of the device. CoreBrightness
    //     takes 2 (Bottom) for its rear ALS (-[CBABModuleiOS addHIDServiceClient:]) and anything else for the front.
    //   * Orientation 8, kIOHIDOrientationTypeSouthWest: where the sensor sits on the screen iOS is given. The BH1730 is
    //     behind the top-left of the bezel in handheld (landscape) use; the portrait panel (SwitchPortrait.h) shows
    //     landscape (x, y) at (y, 1279 - x), so the landscape top left is the portrait bottom left. Used only to place
    //     CBDigitizerFilter's hotspot, which needs the device tree's digitizer-filter-window-type (not set here).
    //   * ALSFastIntegrationTime, ALSSuperFastIntegrationTime, ALSSlowIntegrationTime: microseconds (its defaults 99000,
    //     100000, 250000). The BH1730 has one, 102600 (38 cycles of 2.7 us; SwitchALSMath.h), whatever the mode.
    //   * ALSSensorType 0 (non-color lux sensor; color SPU types 1..11 set color/display-wake paths) and initial
    //     ReportInterval 116662 us (7 frames at 60 Hz; otherwise IOHIDEventDriver defaults to 8000 us).
    void addLightProperties(OSDictionary * dict)
    {
        const struct {
            const char *key;
            uint32_t value;
        } entries[] = {
            {"Placement", 1},
            {"Orientation", 8},
            {"ALSSensorType", 0},
            {"ALSFastIntegrationTime", 102600},
            {"ALSSuperFastIntegrationTime", 102600},
            {"ALSSlowIntegrationTime", 102600},
            {"ReportInterval", kSwitchLightReportIntervalUs},
        };

        for (const auto &entry : entries) {
            const OSNumber *number = OSNumber::withNumber(entry.value, 32);
            if (!number || !dict->setObject(entry.key, number))
                panic("SwitchHID: no memory for the ALS properties");
            number->release();
        }
    }

    void addTouchProperties(OSDictionary * dict)
    {
        const OSNumber *interval = OSNumber::withNumber(kSwitchTouchReportIntervalUs, 32);
        if (!interval || !dict->setObject("ReportInterval", interval))
            panic("SwitchHID: no memory for the touch properties");
        interval->release();
    }

    // IOHIDEventDriver for one of our devices only: IOHIDFamily's MatchPropertyTable compares VendorID, ProductID and the
    // DeviceUsagePairs against the device.
    OSDictionary *personality(const Profile &p)
    {
        OSDictionary *dict = OSDictionary::withCapacity(8);
        OSDictionary *pair = OSDictionary::withCapacity(2);
        OSArray *pairs = OSArray::withCapacity(1);
        const OSNumber *page = OSNumber::withNumber(p.usagePage, 32);
        const OSNumber *usage = OSNumber::withNumber(p.usage, 32);
        const OSNumber *vendor = OSNumber::withNumber(kVendorID, 32);
        const OSNumber *product = OSNumber::withNumber(p.productID, 32);
        const OSNumber *score = OSNumber::withNumber(kProbeScore, 32);
        const OSString *ioClass = OSString::withCString("IOHIDEventDriver");
        const OSString *provider = OSString::withCString("IOHIDInterface");
        const OSString *bundle = OSString::withCString("com.apple.iokit.IOHIDFamily");
        bool const ok = (dict != nullptr) && (pair != nullptr) && (pairs != nullptr) && (page != nullptr) &&
                        (usage != nullptr) && (vendor != nullptr) && (product != nullptr) && (score != nullptr) &&
                        (ioClass != nullptr) && (provider != nullptr) && (bundle != nullptr);
        if (ok) {
            pair->setObject("DeviceUsagePage", page);
            pair->setObject("DeviceUsage", usage);
            pairs->setObject(pair);
            dict->setObject("IOClass", ioClass);
            dict->setObject("IOProviderClass", provider);
            dict->setObject("CFBundleIdentifier", bundle);
            dict->setObject("IOProbeScore", score);
            dict->setObject("VendorID", vendor);
            dict->setObject("ProductID", product);
            dict->setObject("DeviceUsagePairs", pairs);
            if (&p == &kProfiles[kSwitchHIDLight])
                addLightProperties(dict);
            if (&p == &kProfiles[kSwitchHIDTouch])
                addTouchProperties(dict);
        }
        OSSafeReleaseNULL(pair);
        OSSafeReleaseNULL(pairs);
        OSSafeReleaseNULL(page);
        OSSafeReleaseNULL(usage);
        OSSafeReleaseNULL(vendor);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(score);
        OSSafeReleaseNULL(ioClass);
        OSSafeReleaseNULL(provider);
        OSSafeReleaseNULL(bundle);
        if (!ok)
            OSSafeReleaseNULL(dict);
        return dict;
    }

    // IOHIDFamily loaded, our class registered, our personalities in the catalogue. Callers are serialized by
    // createLock().
    void prepare()
    {
        static bool ready;
        if (ready)
            return;
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
        if (loaded != kOSReturnSuccess)
            panic("SwitchHID: loading com.apple.iokit.IOHIDFamily failed: %#x", loaded);
        const OSReturn registered = switch_kernel_classes(switch_hid_static_init);
        if (registered != kOSReturnSuccess)
            panic("SwitchHID: registering SwitchHIDDevice failed: %#x", registered);

        OSArray *personalities = OSArray::withCapacity(sizeof(kProfiles) / sizeof(kProfiles[0]));
        for (const Profile &p : kProfiles) {
            const OSDictionary *dict = personality(p);
            if (!personalities || !dict)
                panic("SwitchHID: no memory for the IOHIDEventDriver personalities");
            personalities->setObject(dict);
            dict->release();
        }
        if (!gIOCatalogue->addDrivers(personalities, true))
            panic("SwitchHID: IOCatalogue::addDrivers refused the personalities");
        personalities->release();
        ready = true;
    }
}  // namespace

namespace {
namespace temperature {
void retainDevice(void *device)
{
    static_cast<SwitchHIDDevice *>(device)->retain();
}

void releaseDevice(void *device)
{
    static_cast<SwitchHIDDevice *>(device)->release();
}

void clearDeviceHooked(void *device)
{
    static_cast<SwitchHIDDevice *>(device)->clearHooked();
}

OSObject *answer(void *device)
{
    return static_cast<SwitchHIDDevice *>(device)->answer();
}

void removeDevice(void *device)
{
    IOLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (!l)
        return;
    IOService *dropped[kMaxDevices];
    unsigned dropCount = 0;
    IOLockLock(l);
    uint32_t i = 0;
    while (i < entryCount) {
        if (entries[i].device == device) {
            dropped[dropCount++] = entries[i].driver;
            entries[i] = entries[--entryCount];
            entries[entryCount] = {};
        } else {
            ++i;
        }
    }
    IOLockUnlock(l);
    clearDeviceHooked(device);
    for (unsigned k = 0; k < dropCount; ++k)
        OSSafeReleaseNULL(dropped[k]);
}

void removeDriver(IOService *driver)
{
    IOLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (!l || !driver)
        return;
    IOService *dropped[kMaxDevices];
    unsigned dropCount = 0;
    IOLockLock(l);
    uint32_t i = 0;
    while (i < entryCount) {
        if (entries[i].driver == driver) {
            clearDeviceHooked(entries[i].device);
            dropped[dropCount++] = entries[i].driver;
            entries[i] = entries[--entryCount];
            entries[entryCount] = {};
        } else {
            ++i;
        }
    }
    IOLockUnlock(l);
    for (unsigned k = 0; k < dropCount; ++k)
        OSSafeReleaseNULL(dropped[k]);
}

bool terminated(void *, void *, IOService *driver, IONotifier *)
{
    removeDriver(driver);
    return true;
}

// Gives a temperature device's IOHIDEventDriver the shared vtable copy whose copyEvent is ours. Under `lock`. A driver
// that does not look like the one this was written against stays unhooked (one line for the first of each kind).
// The driver may already be published: both tables are complete and the pointer store is single-copy atomic, so a
// concurrent virtual call takes one table or the other.
SwitchHIDHook install(IOService *driver, SwitchHIDDevice *device, bool atPublish)
{
    static bool slotsLogged;
    static bool vtableLogged;
    if (!driver || driver->isInactive() || device->isInactive())
        return kSwitchHIDHookNoDriver;
    const uint32_t page = edge::call<uint32_t>(driver, kPrimaryUsagePage);
    const uint32_t usage = edge::call<uint32_t>(driver, kPrimaryUsage);
    const uint32_t wantPage = device->usagePage();
    const uint32_t wantUsage = device->usage();
    const uintptr_t *vtable = __atomic_load_n(reinterpret_cast<uintptr_t **>(driver), __ATOMIC_ACQUIRE);
    if (page != wantPage || usage != wantUsage) {
        if (!slotsLogged) {
            IOLog("SwitchHID: %s sensor not hooked: event driver slots 199/200 answer %#x/%#x, not %#x/%#x "
                  "(IOHIDEventService's reserved slots moved)\n",
                  device->isLight() ? "light" : "temperature", page, usage, wantPage, wantUsage);
        }
        slotsLogged = true;
        return kSwitchHIDHookWrongSlots;
    }
    if (!table) {
        auto *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
        if (!copy)
            return kSwitchHIDHookNoMemory;
        memcpy(copy, vtable, kSlots * sizeof(uintptr_t));
        originalTable = reinterpret_cast<uintptr_t>(vtable);
        __atomic_store_n(&original, copy[kCopyEvent], __ATOMIC_RELEASE);
        copy[kCopyEvent] = reinterpret_cast<uintptr_t>(&copyEvent);
        table = copy;
    } else if (reinterpret_cast<uintptr_t>(vtable) != originalTable && vtable != table) {
        if (!vtableLogged) {
            IOLog("SwitchHID: %s sensor not hooked: its event driver has another vtable (%p, first %p)\n",
                  device->isLight() ? "light" : "temperature", vtable, reinterpret_cast<void *>(originalTable));
        }
        vtableLogged = true;
        return kSwitchHIDHookOtherVtable;
    }
    const uint32_t eventType = device->isLight() ? kAmbientLightType : kType;
    bool present = false;
    for (uint32_t i = 0; i < entryCount; ++i) {
        if (entries[i].driver == driver && entries[i].device == device) {
            entries[i].eventType = eventType;
            present = true;
            break;
        }
    }
    if (!present) {
        if (entryCount >= kMaxDevices)
            return kSwitchHIDHookNoMemory;
        driver->retain();
        entries[entryCount++] = {driver, device, eventType};
    }
    __atomic_store_n(reinterpret_cast<uintptr_t **>(driver), table, __ATOMIC_RELEASE);
    device->setHooked(atPublish);
    return kSwitchHIDHooked;
}

void ensureLightHooked(IOService *driver, void *device)
{
    IOLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (!l)
        return;
    auto *hid = static_cast<SwitchHIDDevice *>(device);
    IOLockLock(l);
    if (!hid->isHooked())
        (void)install(driver, hid, false);
    IOLockUnlock(l);
}

// IOKit's first-publish notification for every IOHIDEventDriver (the matching thread, before the event system learns of
// the service from the same publish). Temperature and light devices are told apart by their provider: an IOPropertyMatch
// on the driver's VendorID/ProductID never fired for them on hardware.
bool published(void *, void *, IOService *driver, IONotifier *)
{
    const IOService *interface = driver ? driver->getProvider() : nullptr;
    auto *device = interface ? OSDynamicCast(SwitchHIDDevice, interface->getProvider()) : nullptr;
    if (!device || (!device->isTemperature() && !device->isLight()))
        return true;
    IOLock *l = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (!l)
        return true;
    IOLockLock(l);
    const bool done = device->isHooked() || install(driver, device, true) == kSwitchHIDHooked;
    IOLockUnlock(l);
    if (done && device->isTemperature())
        switch_sensors_note();
    return true;
}

// Once, before the first temperature device: the notification above. Callers serialized by createLock().
void prepare()
{
    if (__atomic_load_n(&lock, __ATOMIC_ACQUIRE))
        return;
    IOLock *fresh = IOLockAlloc();
    if (!fresh)
        return;
    __atomic_store_n(&lock, fresh, __ATOMIC_RELEASE);
    OSDictionary *matching = IOService::serviceMatching("IOHIDEventDriver");
    if (matching)
        notifier = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, &published, nullptr);
    OSSafeReleaseNULL(matching);
    OSDictionary *termMatch = IOService::serviceMatching("IOHIDEventDriver");
    if (termMatch)
        terminatedNotifier =
            IOService::addMatchingNotification(gIOTerminatedNotification, termMatch, &terminated, nullptr);
    OSSafeReleaseNULL(termMatch);
    if (!notifier)
        IOLog("SwitchHID: temperature sensors: no publish notification for their event drivers\n");
}
}  // namespace temperature
}  // namespace

extern "C" __attribute__((used)) IOReturn switch_hid_set_report(SwitchHIDDevice *device, IOMemoryDescriptor *report,
                                                                uint32_t type, IOOptionBits options)
{
    return device->setReport(report, type, options);
}

// SwitchHIDDevice::opaque183(), see the declaration. Darwin assembler: one statement per line.
__asm__(".text\n"
        ".globl __ZN15SwitchHIDDevice9opaque183Ev\n"
        ".p2align 2\n"
        "__ZN15SwitchHIDDevice9opaque183Ev:\n"
        "  b _switch_hid_set_report\n");

// The lock that serializes prepare() and temperature::prepare() for every creator.
static IOLock *createLock()
{
    static IOLock *lock = nullptr;
    return switch_lazy_lock(lock);
}

IOService *switch_hid_create(SwitchHIDKind kind, IOWorkLoop *sharedLoop, SwitchHIDFeatureHandler featureHandler,
                             void *featureContext, SwitchHIDCopyEventHandler copyHandler, void *copyContext)
{
    IOLock *lock = createLock();
#if DEVELOPMENT || DEBUG
    constexpr unsigned kMaxKind = kSwitchHIDKeyboard;
#else
    constexpr unsigned kMaxKind = kSwitchHIDDeviceMotion;
#endif
    if (!lock || kind == kSwitchHIDTemperature || kind > kMaxKind)
        panic("SwitchHID: bad device kind %u or no memory", kind);
    IOLockLock(lock);
    prepare();
    if (kind == kSwitchHIDLight)
        temperature::prepare();
    IOLockUnlock(lock);

    const Profile &profile = kProfiles[kind];
    IOService *resources = IOService::getResourceService();
    auto *device = OSTypeAlloc(SwitchHIDDevice);
    if (!resources || !device || !device->initWithProfile(&profile, sharedLoop) || !device->attach(resources)) {
        panic("SwitchHID: %s: attach failed", profile.product);
    }
    if (featureHandler)
        device->setFeatureHandler(featureHandler, featureContext);
    if (copyHandler)
        device->setCopyHandler(copyHandler, copyContext);
    if (kind == kSwitchHIDDeviceMotion)
        switch_hid_fastpath_watch(device);
#if SWITCH_IPSW_KIND_24B119
    if (kind == kSwitchHIDAccelerometer || kind == kSwitchHIDGyro || kind == kSwitchHIDDeviceMotion)
        switch_hid_motion_restrict(device);
#endif
    if (!device->start(resources))
        panic("SwitchHID: %s: IOHIDDevice::start failed", profile.product);
    device->release();  // the attachment keeps it
    // NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): the caller gets the device unretained, as SwitchHID.h says
    return device;
}

IOService *switch_hid_create(SwitchHIDKind kind, IOWorkLoop *sharedLoop)
{
    return switch_hid_create(kind, sharedLoop, nullptr, nullptr, nullptr, nullptr);
}

IOService *switch_hid_create(SwitchHIDKind kind)
{
    return switch_hid_create(kind, nullptr, nullptr, nullptr, nullptr, nullptr);
}

IOService *switch_hid_create_temperature(const char *product, uint32_t locationID, SwitchHIDCopyEventHandler handler,
                                         void *context)
{
    IOLock *lock = createLock();
    if (!lock)
        return nullptr;
    IOLockLock(lock);
    prepare();
    temperature::prepare();
    IOLockUnlock(lock);
    if (!__atomic_load_n(&temperature::lock, __ATOMIC_ACQUIRE))
        return nullptr;  // without the notifier, switch_hid_temperature_hook still hooks

    IOService *resources = IOService::getResourceService();
    auto *device = OSTypeAlloc(SwitchHIDDevice);
    if (!resources || !device || !device->initTemperature(product, locationID, handler, context) ||
        !device->attach(resources)) {
        IOLog("SwitchHID: %s: attach failed\n", product);
        OSSafeReleaseNULL(device);
        return nullptr;
    }
    if (!device->start(resources)) {
        IOLog("SwitchHID: %s: IOHIDDevice::start failed\n", product);
        device->detach(resources);
        device->release();
        return nullptr;
    }
    device->release();  // the attachment keeps it
    return device;
}

// NOLINTBEGIN(misc-const-correctness): SwitchHID.h's API takes the device it changes through the HID device it casts to
bool switch_hid_temperature_hooked(IOService *device)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    return (hid != nullptr) && hid->isHooked();
}

SwitchHIDHook switch_hid_temperature_hook(IOService *device)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    IOLock *l = __atomic_load_n(&temperature::lock, __ATOMIC_ACQUIRE);
    if (!hid || !hid->isTemperature() || !l)
        return kSwitchHIDHookNoDriver;
    if (hid->isHooked())
        return hid->isHookedAtPublish() ? kSwitchHIDHookedAtPublish : kSwitchHIDHooked;
    IOService *driver = edge::findDriver(hid);
    if (!driver)
        return kSwitchHIDHookNoDriver;
    IOLockLock(l);
    SwitchHIDHook result = kSwitchHIDHooked;
    if (hid->isHooked()) {
        result = hid->isHookedAtPublish() ? kSwitchHIDHookedAtPublish : kSwitchHIDHooked;
    } else {
        result = temperature::install(driver, hid, false);
    }
    IOLockUnlock(l);
    driver->release();
    return result;
}

OSObject *switch_hid_temperature_event(uint64_t timestamp, int32_t fixed)
{
    return temperature::event(timestamp, fixed);
}

IOReturn switch_hid_post(IOService *device, const void *report, size_t length)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    return hid ? hid->post(report, length) : kIOReturnBadArgument;
}

IOReturn switch_hid_post_at(IOService *device, const void *report, size_t length, uint64_t timestamp)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    return hid ? hid->postAt(report, length, timestamp) : kIOReturnBadArgument;
}

bool switch_hid_supports_timestamps(IOService *device)
{
    return OSDynamicCast(SwitchHIDDevice, device) != nullptr;
}

IOReturn switch_hid_dispatch_event(IOService *device, OSObject *event)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    return hid ? hid->deliver(event) : kIOReturnBadArgument;
}

void switch_hid_set_light_copy_handler(IOService *device, SwitchHIDCopyEventHandler handler, void *context)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    if (!hid || !hid->isLight())
        panic("SwitchHID: light copy handler for a device that is not the light sensor");
    hid->setCopyHandler(handler, context);
}

void switch_hid_set_feature_handler(IOService *device, SwitchHIDFeatureHandler handler, void *context)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    if (!hid)
        panic("SwitchHID: feature handler for a device that is not ours");
    hid->setFeatureHandler(handler, context);
}

void switch_hid_set_edge_contacts(IOService *device, uint32_t contacts)
{
    __atomic_store_n(&edge::contacts, contacts, __ATOMIC_RELEASE);
    if (auto *hid = OSDynamicCast(SwitchHIDDevice, device))
        hid->setEdgeContacts(contacts);
}

#if DEVELOPMENT || DEBUG
bool switch_hid_has_event_driver(IOService *device)
{
    auto *hid = OSDynamicCast(SwitchHIDDevice, device);
    return (hid != nullptr) && hid->hasEventDriver();
}
#endif

// NOLINTEND(misc-const-correctness)
