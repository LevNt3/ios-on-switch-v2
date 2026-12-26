// SPDX-License-Identifier: BSD-2-Clause-Patent
// mobileactivationd queries development-fuse MobileGestalt keys and -[DeviceType should_hactivate]
// to short-circuit activation state to "Activated" when no Secure Enclave fuse is present.
// Leave -[MobileActivationDaemon getActivationStateWithCompletionBlock:] untouched so Apple's
// own dealwith_activation produces the NSDictionary reply format MadGate expects.
// Hook GestaltHlpr/GestaltHlprMobileActivation via ObjC and rebind MGCopyAnswer in image 0
// only so dyld shared-cache __DATA_CONST pages are never unnested.
#import "SwitchActivation.h"
#import "SwitchImageRebind.h"
#import "kits/SwitchObjC/SwitchObjCHook.h"

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

static constexpr const char *kSwitchActivationDomain = "com.brunostjohn.switch.activation";
static constexpr size_t kSwitchGestaltSlotCount = 2;

struct SwitchGestaltSlot {
    Class cls;
    IMP copyImp;
    IMP boolImp;
    BOOL copyHooked;
    BOOL boolHooked;
};

static os_unfair_lock switch_activation_lock = OS_UNFAIR_LOCK_INIT;
static BOOL switch_device_type_hooked;
static SwitchGestaltSlot switch_gestalt_slots[kSwitchGestaltSlotCount];

#if !SWITCH_APPLEID_TEST
extern "C" CFTypeRef MGCopyAnswer(CFStringRef key);
static BOOL switch_activation_is_target;
static CFTypeRef (*switch_original_mg_copy_answer)(CFStringRef);
#endif

BOOL switch_activation_forced_answer(CFStringRef key, int *value)
{
    char name[64];
    if (!key || !value || CFGetTypeID(key) != CFStringGetTypeID() ||
        !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
        return NO;
    }
    if (!strcmp(name, "CertificateProductionStatus") || !strcmp(name, "EffectiveProductionStatusAp")) {
        *value = 0;
        return YES;
    }
    if (!strcmp(name, "CertificateSecurityMode") || !strcmp(name, "EffectiveSecurityModeSEP")) {
        *value = 1;
        return YES;
    }
    return NO;
}

CFTypeRef switch_activation_copy_answer(CFStringRef key, BOOL active, CFTypeRef (*fallback)(CFStringRef))
{
    int forced = 0;
    if (active && switch_activation_forced_answer(key, &forced))
        return CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &forced);
    return fallback ? fallback(key) : nullptr;
}

static BOOL switch_should_hactivate(id self, SEL selector)
{
    (void)self;
    (void)selector;
    return YES;
}

// Return CFTypeRef (not id) so ARC does not adjust the +1 ownership of copyAnswer:.
template <size_t Slot> static CFTypeRef switch_gestalt_copy_answer(id self, SEL selector, CFStringRef key)
{
    int forced = 0;
    if (switch_activation_forced_answer(key, &forced))
        return CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &forced);
    auto original = reinterpret_cast<CFTypeRef (*)(id, SEL, CFStringRef)>(switch_gestalt_slots[Slot].copyImp);
    return original ? original(self, selector, key) : nullptr;
}

template <size_t Slot> static BOOL switch_gestalt_get_bool_answer(id self, SEL selector, CFStringRef key)
{
    int forced = 0;
    if (switch_activation_forced_answer(key, &forced))
        return forced != 0 ? YES : NO;
    auto original = reinterpret_cast<BOOL (*)(id, SEL, CFStringRef)>(switch_gestalt_slots[Slot].boolImp);
    return original ? original(self, selector, key) : NO;
}

static IMP const kSwitchGestaltCopyImps[kSwitchGestaltSlotCount] = {
    reinterpret_cast<IMP>(switch_gestalt_copy_answer<0>),
    reinterpret_cast<IMP>(switch_gestalt_copy_answer<1>),
};

static IMP const kSwitchGestaltBoolImps[kSwitchGestaltSlotCount] = {
    reinterpret_cast<IMP>(switch_gestalt_get_bool_answer<0>),
    reinterpret_cast<IMP>(switch_gestalt_get_bool_answer<1>),
};

static size_t switch_find_gestalt_slot_locked(Class gestaltClass)
{
    for (size_t i = 0; i < kSwitchGestaltSlotCount; ++i) {
        if (switch_gestalt_slots[i].cls == gestaltClass)
            return i;
    }
    for (size_t i = 0; i < kSwitchGestaltSlotCount; ++i) {
        if (switch_gestalt_slots[i].cls == Nil)
            return i;
    }
    return kSwitchGestaltSlotCount;
}

BOOL switch_activation_activate_class(Class deviceType, NSError **error)
{
    if (!deviceType)
        return YES;
    static const char *const kShouldHactivateArgs[] = {"@", ":"};
    os_unfair_lock_lock(&switch_activation_lock);
    const SwitchObjCMethodSpec spec = {
        "should_hactivate",
        "BOOL",
        kShouldHactivateArgs,
        2,
        reinterpret_cast<IMP>(switch_should_hactivate),
        nullptr,
        &switch_device_type_hooked,
        kSwitchActivationDomain,
        "-[DeviceType should_hactivate]",
    };
    const BOOL ok = switch_objc_replace_method(deviceType, spec, error);
    os_unfair_lock_unlock(&switch_activation_lock);
    return ok;
}

BOOL switch_activation_activate_gestalt_class(Class gestaltClass, NSError **error)
{
    if (!gestaltClass)
        return YES;
    static const char *const kGestaltArgs[] = {"@", ":", "CFOBJ"};
    os_unfair_lock_lock(&switch_activation_lock);
    const size_t index = switch_find_gestalt_slot_locked(gestaltClass);
    if (index == kSwitchGestaltSlotCount) {
        os_unfair_lock_unlock(&switch_activation_lock);
        return YES;
    }
    SwitchGestaltSlot &slot = switch_gestalt_slots[index];
    const SwitchObjCMethodSpec copySpec = {
        "copyAnswer:",
        "CFOBJ",
        kGestaltArgs,
        3,
        kSwitchGestaltCopyImps[index],
        &slot.copyImp,
        &slot.copyHooked,
        kSwitchActivationDomain,
        "-[GestaltHlpr copyAnswer:]",
    };
    BOOL ok = switch_objc_replace_method(gestaltClass, copySpec, error);
    if (ok) {
        const SwitchObjCMethodSpec boolSpec = {
            "getBoolAnswer:",
            "BOOL",
            kGestaltArgs,
            3,
            kSwitchGestaltBoolImps[index],
            &slot.boolImp,
            &slot.boolHooked,
            kSwitchActivationDomain,
            "-[GestaltHlpr getBoolAnswer:]",
        };
        ok = switch_objc_replace_method(gestaltClass, boolSpec, error);
    }
    if (slot.copyHooked || slot.boolHooked)
        slot.cls = gestaltClass;
    os_unfair_lock_unlock(&switch_activation_lock);
    return ok;
}

BOOL switch_activation_activate(NSError **error)
{
    if (!switch_activation_activate_class(objc_getClass("DeviceType"), error))
        return NO;
    if (!switch_activation_activate_gestalt_class(objc_getClass("GestaltHlpr"), error))
        return NO;
    return switch_activation_activate_gestalt_class(objc_getClass("GestaltHlprMobileActivation"), error);
}

#if SWITCH_APPLEID_TEST
void switch_activation_reset_for_test(void)
{
    os_unfair_lock_lock(&switch_activation_lock);
    switch_device_type_hooked = NO;
    for (auto &slot : switch_gestalt_slots)
        slot = {};
    os_unfair_lock_unlock(&switch_activation_lock);
}
#else
static CFTypeRef switch_mg_copy_answer(CFStringRef key)
{
    return switch_activation_copy_answer(key, switch_activation_is_target, switch_original_mg_copy_answer);
}

static void switch_activation_apply(void)
{
    @autoreleasepool {
        NSError *error = nil;
        if (!switch_activation_activate(&error)) {
            os_log_error(OS_LOG_DEFAULT, "SwitchActivation: %{public}@", error);
        }
    }
}

static void switch_activation_image_added(const struct mach_header *header, intptr_t slide)
{
    (void)header;
    (void)slide;
    switch_activation_apply();
}

__attribute__((constructor)) static void switch_activation_start(void)
{
    const char *name = getprogname();
    switch_activation_is_target = name != nullptr && strcmp(name, "mobileactivationd") == 0;
    if (!switch_activation_is_target)
        return;

    void *mg = dlsym(RTLD_DEFAULT, "MGCopyAnswer");
    if (!mg)
        mg = reinterpret_cast<void *>(MGCopyAnswer);
    switch_original_mg_copy_answer = reinterpret_cast<CFTypeRef (*)(CFStringRef)>(mg);

    size_t failed = 0;
    const uint32_t imageCount = _dyld_image_count();
    for (uint32_t i = 0; i < imageCount; ++i) {
        const struct mach_header *header = _dyld_get_image_header(i);
        if (header && header->filetype == MH_EXECUTE) {
            (void)switch_rebind_image_got(header, _dyld_get_image_vmaddr_slide(i), mg,
                                          reinterpret_cast<void *>(switch_mg_copy_answer), &failed);
            break;
        }
    }
    if (failed != 0) {
        os_log_error(OS_LOG_DEFAULT, "SwitchActivation: failed to rebind %zu MGCopyAnswer GOT slot(s)", failed);
    }
    _dyld_register_func_for_add_image(switch_activation_image_added);
}
#endif
