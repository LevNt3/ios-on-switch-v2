// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple ID, AMS, and iTunesCloud compatibility hooks for a passcode-free port without SEP.
// Hooks activate strictly by loaded Objective-C class presence rather than process name.
// Apple-side contracts identified by oosexgang/hakios-xnu-kernel.
#import "SwitchAppleID.h"
#import "SwitchAnisette.h"
#import "SwitchGrandSlam.h"
#import "SwitchITunesCloud.h"
#import "SwitchImageRebind.h"
#import "SwitchMescal.h"
#import "SwitchPushToken.h"
#import "AbsintheBag.h"
#import "kits/SwitchObjC/SwitchObjCHook.h"

#import <Security/Security.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

static os_unfair_lock switch_appleid_lock = OS_UNFAIR_LOCK_INIT;
static IMP switch_original_acd_add;
static IMP switch_original_acd_update;
static IMP switch_original_acd_mgr_add;
static IMP switch_original_acd_mgr_set;
static IMP switch_original_array_for_key;
static IMP switch_original_bag_value;
static Class switch_bag_value_class;
static Class switch_failing_bag_value_class;
static IMP switch_frozen_bag_value_imp;
static BOOL switch_acd_add_hooked;
static BOOL switch_acd_update_hooked;
static BOOL switch_acd_mgr_add_hooked;
static BOOL switch_acd_mgr_set_hooked;
static BOOL switch_bag_array_hooked;
static BOOL switch_bag_value_hooked;
static BOOL switch_fairplay_agent_hooked;

static constexpr NSUInteger kSwitchAMSBagValueTypeArray = 0;

static constexpr const char *kSwitchAppleIDDomain = "com.brunostjohn.switch.appleid";

CFDictionaryRef switch_appleid_downgrade_keychain_attributes(CFDictionaryRef attributes)
{
    if (!attributes)
        return NULL;
    if (CFDictionaryGetValue(attributes, kSecAttrAccessControl) != NULL) {
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, attributes);
        if (!copy)
            return NULL;
        CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
        CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
        return copy;
    }
    CFTypeRef accessible = CFDictionaryGetValue(attributes, kSecAttrAccessible);
    if (accessible != NULL && CFGetTypeID(accessible) == CFStringGetTypeID() &&
        CFEqual(accessible, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, attributes);
        if (!copy)
            return NULL;
        CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
        return copy;
    }
    return NULL;
}

static bool switch_appleid_software_key_scope(CFDictionaryRef attributes)
{
    if (CFDictionaryGetValue(attributes, kSecAttrTokenID) || CFDictionaryGetValue(attributes, kSecAttrAccessControl))
        return true;
    static const CFStringRef scopes[] = {kSecPrivateKeyAttrs, kSecPublicKeyAttrs};
    for (CFStringRef scope : scopes) {
        CFTypeRef nested = CFDictionaryGetValue(attributes, scope);
        if (nested && CFGetTypeID(nested) == CFDictionaryGetTypeID() &&
            switch_appleid_software_key_scope((CFDictionaryRef)nested))
            return true;
    }
    return false;
}

static void switch_appleid_remove_hardware_key_attributes(CFMutableDictionaryRef attributes)
{
    CFDictionaryRemoveValue(attributes, kSecAttrTokenID);
    if (CFDictionaryGetValue(attributes, kSecAttrAccessControl)) {
        CFDictionaryRemoveValue(attributes, kSecAttrAccessControl);
        CFDictionarySetValue(attributes, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
    }
    CFTypeRef accessible = CFDictionaryGetValue(attributes, kSecAttrAccessible);
    if (accessible && CFGetTypeID(accessible) == CFStringGetTypeID() &&
        CFEqual(accessible, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly))
        CFDictionarySetValue(attributes, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
    static const CFStringRef scopes[] = {kSecPrivateKeyAttrs, kSecPublicKeyAttrs};
    for (CFStringRef scope : scopes) {
        CFTypeRef nested = CFDictionaryGetValue(attributes, scope);
        if (!nested || CFGetTypeID(nested) != CFDictionaryGetTypeID())
            continue;
        CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)nested);
        if (!copy)
            continue;
        switch_appleid_remove_hardware_key_attributes(copy);
        CFDictionarySetValue(attributes, scope, copy);
        CFRelease(copy);
    }
}

CFDictionaryRef switch_appleid_software_key_attributes(CFDictionaryRef attributes)
{
    if (!attributes || !switch_appleid_software_key_scope(attributes))
        return NULL;
    CFMutableDictionaryRef fixed = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, attributes);
    if (!fixed)
        return NULL;
    switch_appleid_remove_hardware_key_attributes(fixed);
    return fixed;
}

static id switch_downgrade_dictionary_if_needed(id dictionary)
{
    if (![dictionary isKindOfClass:NSDictionary.class])
        return dictionary;
    CFDictionaryRef fixed = switch_appleid_downgrade_keychain_attributes((__bridge CFDictionaryRef)dictionary);
    return fixed ? CFBridgingRelease(fixed) : dictionary;
}

static id switch_downgrade_accessibility_if_needed(id accessibility)
{
    if ([accessibility isKindOfClass:NSString.class] &&
        CFEqual((__bridge CFTypeRef)accessibility, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
        return (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    }
    return accessibility;
}

NSArray *switch_appleid_absinthe_requests(void)
{
    static NSArray *cached;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSData *data = [NSData dataWithBytesNoCopy:const_cast<char *>(kSwitchAbsintheRequestsJson)
                                            length:strlen(kSwitchAbsintheRequestsJson)
                                      freeWhenDone:NO];
        id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if ([parsed isKindOfClass:NSArray.class])
            cached = parsed;
    });
    return cached;
}

static BOOL switch_is_absinthe_requests_key(id key)
{
    return [key isKindOfClass:NSString.class] && [key isEqualToString:@"absinthe-requests"];
}

static BOOL switch_bag_value_is_missing(id result)
{
    if (!result)
        return YES;
    return switch_failing_bag_value_class && [result isKindOfClass:switch_failing_bag_value_class];
}

static id switch_frozen_absinthe_bag_value(id key, NSUInteger valueType)
{
    if (valueType != kSwitchAMSBagValueTypeArray || !switch_bag_value_class || !switch_frozen_bag_value_imp)
        return nil;
    NSArray *requests = switch_appleid_absinthe_requests();
    if (!requests)
        return nil;
    SEL sel = sel_registerName("frozenBagValueWithKey:value:valueType:");
    auto fn = reinterpret_cast<id (*)(id, SEL, id, id, NSUInteger)>(switch_frozen_bag_value_imp);
    return fn(switch_bag_value_class, sel, key, requests, valueType);
}

static void switch_acd_add_item(id self, SEL selector, id serviceName, id username, id accessGroup, id passwordData,
                                id options, NSError *__autoreleasing *error)
{
    auto original =
        reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *)>(switch_original_acd_add);
    id fixedOptions = switch_downgrade_dictionary_if_needed(options);
    original(self, selector, serviceName, username, accessGroup, passwordData, fixedOptions, error);
}

static void switch_acd_update_item(id self, SEL selector, id serviceName, id username, id accessGroup, id newValues,
                                   id options, NSError *__autoreleasing *error)
{
    auto original =
        reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *)>(switch_original_acd_update);
    id fixedValues = switch_downgrade_dictionary_if_needed(newValues);
    id fixedOptions = switch_downgrade_dictionary_if_needed(options);
    original(self, selector, serviceName, username, accessGroup, fixedValues, fixedOptions, error);
}

static void switch_acd_mgr_add_item(id self, SEL selector, id item, id serviceName, id username, id accessGroup,
                                    id accessibility, BOOL syncable, BOOL requiresTouchID,
                                    NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSError *__autoreleasing *)>(
        switch_original_acd_mgr_add);
    id fixedAccessibility = switch_downgrade_accessibility_if_needed(accessibility);
    (void)requiresTouchID;
    original(self, selector, item, serviceName, username, accessGroup, fixedAccessibility, syncable, NO, error);
}

static void switch_acd_mgr_set_item(id self, SEL selector, id item, id serviceName, id username, id accessGroup,
                                    id accessibility, BOOL syncable, BOOL requiresTouchID, id options,
                                    NSError *__autoreleasing *error)
{
    auto original = reinterpret_cast<void (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, id, NSError *__autoreleasing *)>(
        switch_original_acd_mgr_set);
    id fixedAccessibility = switch_downgrade_accessibility_if_needed(accessibility);
    id fixedOptions = switch_downgrade_dictionary_if_needed(options);
    (void)requiresTouchID;
    original(self, selector, item, serviceName, username, accessGroup, fixedAccessibility, syncable, NO, fixedOptions,
             error);
}

static id switch_array_for_key(id self, SEL selector, id key)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id)>(switch_original_array_for_key);
    id result = original(self, selector, key);
    if (switch_is_absinthe_requests_key(key) && switch_bag_value_is_missing(result)) {
        id frozen = switch_frozen_absinthe_bag_value(key, kSwitchAMSBagValueTypeArray);
        if (frozen)
            return frozen;
    }
    return result;
}

static id switch_bag_value_for_key(id self, SEL selector, id key, NSUInteger valueType)
{
    auto original = reinterpret_cast<id (*)(id, SEL, id, NSUInteger)>(switch_original_bag_value);
    id result = original(self, selector, key, valueType);
    if (valueType == kSwitchAMSBagValueTypeArray && switch_is_absinthe_requests_key(key) &&
        switch_bag_value_is_missing(result)) {
        id frozen = switch_frozen_absinthe_bag_value(key, valueType);
        if (frozen)
            return frozen;
    }
    return result;
}

static id switch_fairplay_device_type(id self, SEL selector)
{
    (void)self;
    (void)selector;
    return nil;
}

static BOOL switch_replace_method(Class target, const char *selectorName, const char *expectedRet,
                                  const char *const *expectedArgs, unsigned argCount, IMP replacement, IMP *originalOut,
                                  BOOL *hookedFlag, const char *label, NSError **error)
{
    const SwitchObjCMethodSpec spec = {
        selectorName, expectedRet, expectedArgs,         argCount, replacement,
        originalOut,  hookedFlag,  kSwitchAppleIDDomain, label,
    };
    return switch_objc_replace_method(target, spec, error);
}

BOOL switch_appleid_activate_keychain_classes(Class acdKeychain, Class acdKeychainManager, NSError **error)
{
    if (!acdKeychain && !acdKeychainManager)
        return YES;
    if ((!acdKeychain || (__atomic_load_n(&switch_acd_add_hooked, __ATOMIC_ACQUIRE) &&
                          __atomic_load_n(&switch_acd_update_hooked, __ATOMIC_ACQUIRE))) &&
        (!acdKeychainManager || (__atomic_load_n(&switch_acd_mgr_add_hooked, __ATOMIC_ACQUIRE) &&
                                 __atomic_load_n(&switch_acd_mgr_set_hooked, __ATOMIC_ACQUIRE))))
        return YES;
    static const char *const kAcdItemArgs[] = {"@", ":", "@", "@", "@", "@", "@", "^@"};
    static const char *const kAcdMgrAddArgs[] = {"@", ":", "@", "@", "@", "@", "@", "BOOL", "BOOL", "^@"};
    static const char *const kAcdMgrSetArgs[] = {"@", ":", "@", "@", "@", "@", "@", "BOOL", "BOOL", "@", "^@"};
    os_unfair_lock_lock(&switch_appleid_lock);
    BOOL ok = YES;
    if (acdKeychain) {
        Class meta = object_getClass(acdKeychain);
        ok = switch_replace_method(
            meta, "addItemWithServiceName:username:accessGroup:passwordData:options:error:", "v", kAcdItemArgs,
            sizeof(kAcdItemArgs) / sizeof(kAcdItemArgs[0]), reinterpret_cast<IMP>(switch_acd_add_item),
            &switch_original_acd_add, &switch_acd_add_hooked,
            "+[ACDKeychain addItemWithServiceName:username:accessGroup:passwordData:options:error:]", error);
        if (ok) {
            ok = switch_replace_method(
                meta, "updateItemForServiceName:username:accessGroup:newValues:options:error:", "v", kAcdItemArgs,
                sizeof(kAcdItemArgs) / sizeof(kAcdItemArgs[0]), reinterpret_cast<IMP>(switch_acd_update_item),
                &switch_original_acd_update, &switch_acd_update_hooked,
                "+[ACDKeychain updateItemForServiceName:username:accessGroup:newValues:options:error:]", error);
        }
    }
    if (ok && acdKeychainManager) {
        Class meta = object_getClass(acdKeychainManager);
        ok = switch_replace_method(
            meta,
            "_keychainLock_addItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:error:",
            "v", kAcdMgrAddArgs, sizeof(kAcdMgrAddArgs) / sizeof(kAcdMgrAddArgs[0]),
            reinterpret_cast<IMP>(switch_acd_mgr_add_item), &switch_original_acd_mgr_add, &switch_acd_mgr_add_hooked,
            "+[ACDKeychainManager _keychainLock_addItem:...]", error);
        if (ok) {
            ok = switch_replace_method(
                meta,
                "_setItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:options:error:",
                "v", kAcdMgrSetArgs, sizeof(kAcdMgrSetArgs) / sizeof(kAcdMgrSetArgs[0]),
                reinterpret_cast<IMP>(switch_acd_mgr_set_item), &switch_original_acd_mgr_set,
                &switch_acd_mgr_set_hooked, "+[ACDKeychainManager _setItem:...]", error);
        }
    }
    os_unfair_lock_unlock(&switch_appleid_lock);
    return ok;
}

BOOL switch_appleid_activate_bag_shim(Class bagShim, Class bagValueClass, Class failingBagValueClass, NSError **error)
{
    if (!bagShim)
        return YES;
    if (__atomic_load_n(&switch_bag_array_hooked, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&switch_bag_value_hooked, __ATOMIC_ACQUIRE))
        return YES;
    static const char *const kArrayForKeyArgs[] = {"@", ":", "@"};
    static const char *const kBagValueForKeyArgs[] = {"@", ":", "@", "INT"};
    static const char *const kFrozenBagValueArgs[] = {"@", ":", "@", "@", "INT"};
    os_unfair_lock_lock(&switch_appleid_lock);
    BOOL ok = YES;
    if (bagValueClass) {
        Class meta = object_getClass(bagValueClass);
        SEL frozenSel = sel_registerName("frozenBagValueWithKey:value:valueType:");
        Method frozenMethod = class_getInstanceMethod(meta, frozenSel);
        if (frozenMethod) {
            if (!switch_objc_method_matches(frozenMethod, "@", kFrozenBagValueArgs,
                                            sizeof(kFrozenBagValueArgs) / sizeof(kFrozenBagValueArgs[0]), NULL, NULL)) {
                if (error)
                    *error = switch_objc_hook_error(
                        kSwitchAppleIDDomain, @"Unexpected +[AMSBagValue frozenBagValueWithKey:value:valueType:] ABI");
                ok = NO;
            } else {
                switch_bag_value_class = bagValueClass;
                switch_frozen_bag_value_imp = method_getImplementation(frozenMethod);
            }
        }
    }
    if (failingBagValueClass)
        switch_failing_bag_value_class = failingBagValueClass;
    if (ok) {
        ok = switch_replace_method(bagShim, "arrayForKey:", "@", kArrayForKeyArgs,
                                   sizeof(kArrayForKeyArgs) / sizeof(kArrayForKeyArgs[0]),
                                   reinterpret_cast<IMP>(switch_array_for_key), &switch_original_array_for_key,
                                   &switch_bag_array_hooked, "-[ISAMSBagShim arrayForKey:]", error);
    }
    if (ok) {
        ok = switch_replace_method(bagShim, "_bagValueForKey:valueType:", "@", kBagValueForKeyArgs,
                                   sizeof(kBagValueForKeyArgs) / sizeof(kBagValueForKeyArgs[0]),
                                   reinterpret_cast<IMP>(switch_bag_value_for_key), &switch_original_bag_value,
                                   &switch_bag_value_hooked, "-[ISAMSBagShim _bagValueForKey:valueType:]", error);
    }
    os_unfair_lock_unlock(&switch_appleid_lock);
    return ok;
}

BOOL switch_appleid_activate_fairplay_agent(Class userAgent, NSError **error)
{
    if (!userAgent || __atomic_load_n(&switch_fairplay_agent_hooked, __ATOMIC_ACQUIRE))
        return YES;
    static const char *const kFairPlayArgs[] = {"@", ":"};
    os_unfair_lock_lock(&switch_appleid_lock);
    BOOL ok = switch_replace_method(
        userAgent, "_sharedComponentFairPlayDeviceType", "@", kFairPlayArgs,
        sizeof(kFairPlayArgs) / sizeof(kFairPlayArgs[0]), reinterpret_cast<IMP>(switch_fairplay_device_type), NULL,
        &switch_fairplay_agent_hooked, "-[AMSUserAgent _sharedComponentFairPlayDeviceType]", error);
    os_unfair_lock_unlock(&switch_appleid_lock);
    return ok;
}

#if SWITCH_APPLEID_TEST
void switch_appleid_reset_for_test(void)
{
    os_unfair_lock_lock(&switch_appleid_lock);
    switch_original_acd_add = NULL;
    switch_original_acd_update = NULL;
    switch_original_acd_mgr_add = NULL;
    switch_original_acd_mgr_set = NULL;
    switch_original_array_for_key = NULL;
    switch_original_bag_value = NULL;
    switch_bag_value_class = Nil;
    switch_failing_bag_value_class = Nil;
    switch_frozen_bag_value_imp = NULL;
    switch_acd_add_hooked = NO;
    switch_acd_update_hooked = NO;
    switch_acd_mgr_add_hooked = NO;
    switch_acd_mgr_set_hooked = NO;
    switch_bag_array_hooked = NO;
    switch_bag_value_hooked = NO;
    switch_fairplay_agent_hooked = NO;
    os_unfair_lock_unlock(&switch_appleid_lock);
}
#else
static SecKeyRef (*switch_original_sec_key_create_random)(CFDictionaryRef, CFErrorRef *);
static OSStatus (*switch_original_sec_item_add)(CFDictionaryRef, CFTypeRef *);
static OSStatus (*switch_original_sec_item_update)(CFDictionaryRef, CFDictionaryRef);

static SecKeyRef switch_sec_key_create_random(CFDictionaryRef parameters, CFErrorRef *error)
{
    auto original = switch_original_sec_key_create_random ?: SecKeyCreateRandomKey;
    SecKeyRef key = original(parameters, error);
    if (key)
        return key;
    CFDictionaryRef software = switch_appleid_software_key_attributes(parameters);
    if (!software)
        return key;
    key = original(software, error);
    CFRelease(software);
    static bool logged;
    if (!logged) {
        logged = true;
        if (key)
            os_log(OS_LOG_DEFAULT,
                   "SwitchAppleID: using a software reference keypair because Secure Enclave is unavailable");
        else
            os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: software reference keypair creation also failed");
    }
    return key;
}

static OSStatus switch_sec_item_add(CFDictionaryRef attributes, CFTypeRef *result)
{
    auto original = switch_original_sec_item_add ?: SecItemAdd;
    CFDictionaryRef fixed = switch_appleid_downgrade_keychain_attributes(attributes);
    if (fixed) {
        OSStatus status = original(fixed, result);
        CFRelease(fixed);
        return status;
    }
    return original(attributes, result);
}

static OSStatus switch_sec_item_update(CFDictionaryRef query, CFDictionaryRef attributesToUpdate)
{
    auto original = switch_original_sec_item_update ?: SecItemUpdate;
    CFDictionaryRef fixed = switch_appleid_downgrade_keychain_attributes(attributesToUpdate);
    if (fixed) {
        OSStatus status = original(query, fixed);
        CFRelease(fixed);
        return status;
    }
    return original(query, attributesToUpdate);
}

// Rebind Security GOT slots in non-cache images only (SwitchImageRebind.h skips MH_DYLIB_IN_CACHE)
// so dyld shared-cache __DATA_CONST pages are never unnested by __DATA,__interpose.
static void switch_appleid_rebind_image(const struct mach_header *header, intptr_t slide)
{
    if (!header || (header->flags & kSwitchMachHeaderInCacheFlag) != 0u)
        return;
    Dl_info selfInfo{};
    if (dladdr(reinterpret_cast<const void *>(switch_appleid_rebind_image), &selfInfo) && selfInfo.dli_fbase == header)
        return;
    if (switch_original_sec_key_create_random) {
        (void)switch_rebind_image_got(header, slide,
                                      reinterpret_cast<const void *>(switch_original_sec_key_create_random),
                                      reinterpret_cast<void *>(switch_sec_key_create_random), nullptr);
    }
    if (switch_original_sec_item_add) {
        (void)switch_rebind_image_got(header, slide, reinterpret_cast<const void *>(switch_original_sec_item_add),
                                      reinterpret_cast<void *>(switch_sec_item_add), nullptr);
    }
    if (switch_original_sec_item_update) {
        (void)switch_rebind_image_got(header, slide, reinterpret_cast<const void *>(switch_original_sec_item_update),
                                      reinterpret_cast<void *>(switch_sec_item_update), nullptr);
    }
}

static void switch_appleid_init_sec_rebinds(void)
{
    void *fn = dlsym(RTLD_DEFAULT, "SecKeyCreateRandomKey");
    switch_original_sec_key_create_random = reinterpret_cast<SecKeyRef (*)(CFDictionaryRef, CFErrorRef *)>(
        fn ?: reinterpret_cast<void *>(SecKeyCreateRandomKey));
    fn = dlsym(RTLD_DEFAULT, "SecItemAdd");
    switch_original_sec_item_add =
        reinterpret_cast<OSStatus (*)(CFDictionaryRef, CFTypeRef *)>(fn ?: reinterpret_cast<void *>(SecItemAdd));
    fn = dlsym(RTLD_DEFAULT, "SecItemUpdate");
    switch_original_sec_item_update =
        reinterpret_cast<OSStatus (*)(CFDictionaryRef, CFDictionaryRef)>(fn ?: reinterpret_cast<void *>(SecItemUpdate));

    const uint32_t imageCount = _dyld_image_count();
    for (uint32_t i = 0; i < imageCount; ++i)
        switch_appleid_rebind_image(_dyld_get_image_header(i), _dyld_get_image_vmaddr_slide(i));
}

static void switch_appleid_log_once(bool *logged, NSError *error)
{
    if (!error || *logged)
        return;
    *logged = true;
    os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: %{public}@", error);
}

static void switch_appleid_apply(void)
{
    @autoreleasepool {
        static bool loggedKeychain, loggedBag, loggedAgent, loggedMescal;
        static bool loggedAnisette, loggedITunesCloud, loggedGrandSlam, loggedPushToken;

        NSError *error = nil;
        if (!switch_appleid_activate_keychain_classes(objc_getClass("ACDKeychain"), objc_getClass("ACDKeychainManager"),
                                                      &error)) {
            switch_appleid_log_once(&loggedKeychain, error);
        }
        error = nil;
        if (!switch_appleid_activate_bag_shim(objc_getClass("ISAMSBagShim"), objc_getClass("AMSBagValue"),
                                              objc_getClass("AMSFailingBagValue"), &error)) {
            switch_appleid_log_once(&loggedBag, error);
        }
        error = nil;
        if (!switch_appleid_activate_fairplay_agent(objc_getClass("AMSUserAgent"), &error)) {
            switch_appleid_log_once(&loggedAgent, error);
        }
        error = nil;
        if (!switch_appleid_activate_mescal(&error))
            switch_appleid_log_once(&loggedMescal, error);
        error = nil;
        if (!switch_appleid_activate_anisette(&error))
            switch_appleid_log_once(&loggedAnisette, error);
        error = nil;
        if (!switch_appleid_activate_itunescloud(&error))
            switch_appleid_log_once(&loggedITunesCloud, error);
        error = nil;
        if (!switch_appleid_activate_grandslam(&error))
            switch_appleid_log_once(&loggedGrandSlam, error);
        error = nil;
        if (!switch_appleid_activate_push_token(&error))
            switch_appleid_log_once(&loggedPushToken, error);
    }
}

static bool switch_appleid_registering;

static void switch_appleid_image_added(const struct mach_header *header, intptr_t slide)
{
    if (__atomic_load_n(&switch_appleid_registering, __ATOMIC_ACQUIRE))
        return;
    switch_appleid_rebind_image(header, slide);
    switch_appleid_apply();
}

__attribute__((constructor)) static void switch_appleid_start(void)
{
    switch_appleid_init_sec_rebinds();
    // Collapse dyld's synchronous per-image callbacks for already-loaded images into one pass.
    __atomic_store_n(&switch_appleid_registering, true, __ATOMIC_RELEASE);
    _dyld_register_func_for_add_image(switch_appleid_image_added);
    __atomic_store_n(&switch_appleid_registering, false, __ATOMIC_RELEASE);
    switch_appleid_apply();
}
#endif
