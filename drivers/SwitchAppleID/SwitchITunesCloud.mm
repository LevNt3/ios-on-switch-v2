// SPDX-License-Identifier: BSD-2-Clause-Patent
// Route iTunesCloud's Store AMD (ICADIUtilities with accountID == UINT64_MAX) and
// SAP/Mescal signing (ICSAPSession) through sapd so Apple Music and itunescloudd work
// without an unprovisioned local adid or hardware FairPlay context.
#import "SwitchITunesCloud.h"
#import "kits/SwitchObjC/SwitchObjCABI.h"
#import "drivers/SwitchFairPlay/SAPClient.h"

#include <dispatch/dispatch.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdint.h>

static constexpr unsigned long kSwitchITunesCloudAnisetteTypeStore = 2;

static os_unfair_lock switch_ic_lock = OS_UNFAIR_LOCK_INIT;
static IMP switch_ic_adi_original;
static IMP switch_ic_sap_sign_original;
static BOOL switch_ic_adi_hooked;
static BOOL switch_ic_sap_sign_hooked;
static BOOL switch_ic_adi_logged_abi;
static BOOL switch_ic_sap_logged_abi;
static BOOL switch_ic_adi_logged_failure;
static BOOL switch_ic_sap_logged_failure;

static dispatch_queue_t switch_ic_sap_queue(void)
{
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("com.brunostjohn.switch.appleid.itunescloud.sap", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

static BOOL switch_ic_adi_generate_impl(id self, SEL selector, unsigned long long accountID,
                                        NSData *__autoreleasing *midOut, NSData *__autoreleasing *otpOut,
                                        NSError *__autoreleasing *error)
{
    if (accountID == UINT64_MAX) {
        NSError *sapError = nil;
        NSDictionary<NSString *, NSData *> *anisette =
            switch_sap_client_anisette(kSwitchITunesCloudAnisetteTypeStore, &sapError);
        if (anisette) {
            NSData *mid = anisette[@"mid"];
            NSData *otp = anisette[@"otp"];
            if (mid.length && otp.length) {
                if (midOut)
                    *midOut = mid;
                if (otpOut)
                    *otpOut = otp;
                if (error)
                    *error = nil;
                return YES;
            }
        }
        if (!switch_ic_adi_logged_failure) {
            switch_ic_adi_logged_failure = YES;
            os_log_error(OS_LOG_DEFAULT,
                         "SwitchAppleID: iTunesCloud Store AMD unavailable, using Apple's path: %{public}@", sapError);
        }
    }
    auto original = (BOOL (*)(id, SEL, unsigned long long, NSData *__autoreleasing *, NSData *__autoreleasing *,
                              NSError *__autoreleasing *))switch_ic_adi_original;
    return original(self, selector, accountID, midOut, otpOut, error);
}

static void switch_ic_sap_sign_impl(id self, SEL selector, id data, id completionHandler)
{
    auto original = (void (*)(id, SEL, id, id))switch_ic_sap_sign_original;
    if (![data isKindOfClass:NSData.class] || !completionHandler) {
        original(self, selector, data, completionHandler);
        return;
    }

    NSData *payload = [(NSData *)data copy];
    void (^handler)(NSData *, NSError *) = [completionHandler copy];
    dispatch_async(switch_ic_sap_queue(), ^{
        @autoreleasepool {
            NSError *sapError = nil;
            NSData *signature = switch_sap_client_sign(payload, &sapError);
            if (signature) {
                handler(signature, nil);
                return;
            }
            if (!switch_ic_sap_logged_failure) {
                switch_ic_sap_logged_failure = YES;
                os_log_error(OS_LOG_DEFAULT,
                             "SwitchAppleID: iTunesCloud SAP signing failed, using Apple's path: %{public}@", sapError);
            }
            original(self, selector, payload, handler);
        }
    });
}

BOOL switch_appleid_activate_itunescloud(NSError **error)
{
    if (__atomic_load_n(&switch_ic_adi_hooked, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&switch_ic_sap_sign_hooked, __ATOMIC_ACQUIRE))
        return YES;

    Class adiClass = objc_getClass("ICADIUtilities");
    Class sapClass = objc_getClass("ICSAPSession");
    if (!adiClass && !sapClass)
        return YES;

    os_unfair_lock_lock(&switch_ic_lock);
    BOOL ok = YES;

    if (adiClass && !switch_ic_adi_hooked) {
        Class meta = object_getClass(adiClass);
        SEL sel = sel_registerName("generateMachineDataForAccountID:returningMachineIDData:otpData:error:");
        Method method = meta ? class_getInstanceMethod(meta, sel) : NULL;
        if (method) {
            static const char *const kArgs[] = {"@", ":", "INT", "^@", "^@", "^@"};
            if (!switch_objc_method_matches(method, "BOOL", kArgs, 6, NULL, NULL)) {
                ok = NO;
                if (!switch_ic_adi_logged_abi) {
                    switch_ic_adi_logged_abi = YES;
                    if (error && !*error)
                        *error =
                            [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                                code:6
                                            userInfo:@{NSLocalizedDescriptionKey : @"Unexpected ICADIUtilities ABI"}];
                }
            } else {
                switch_ic_adi_original = method_getImplementation(method);
                method_setImplementation(method, (IMP)switch_ic_adi_generate_impl);
                __atomic_store_n(&switch_ic_adi_hooked, YES, __ATOMIC_RELEASE);
            }
        }
    }

    if (sapClass && !switch_ic_sap_sign_hooked) {
        SEL sel = sel_registerName("signData:withCompletionHandler:");
        Method method = class_getInstanceMethod(sapClass, sel);
        if (method) {
            static const char *const kArgs[] = {"@", ":", "@", "BLOCK"};
            if (!switch_objc_method_matches(method, "v", kArgs, 4, NULL, NULL)) {
                ok = NO;
                if (!switch_ic_sap_logged_abi) {
                    switch_ic_sap_logged_abi = YES;
                    if (error && !*error)
                        *error =
                            [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                                code:6
                                            userInfo:@{NSLocalizedDescriptionKey : @"Unexpected ICSAPSession ABI"}];
                }
            } else {
                switch_ic_sap_sign_original = method_getImplementation(method);
                method_setImplementation(method, (IMP)switch_ic_sap_sign_impl);
                __atomic_store_n(&switch_ic_sap_sign_hooked, YES, __ATOMIC_RELEASE);
            }
        }
    }

    os_unfair_lock_unlock(&switch_ic_lock);
    return ok;
}

#if SWITCH_APPLEID_TEST
void switch_itunescloud_reset_for_test(void)
{
    os_unfair_lock_lock(&switch_ic_lock);
    Class adiClass = objc_getClass("ICADIUtilities");
    if (adiClass && switch_ic_adi_hooked && switch_ic_adi_original) {
        Class meta = object_getClass(adiClass);
        Method method =
            meta ? class_getInstanceMethod(
                       meta, sel_registerName("generateMachineDataForAccountID:returningMachineIDData:otpData:error:"))
                 : NULL;
        if (method)
            method_setImplementation(method, switch_ic_adi_original);
    }
    Class sapClass = objc_getClass("ICSAPSession");
    if (sapClass && switch_ic_sap_sign_hooked && switch_ic_sap_sign_original) {
        Method method = class_getInstanceMethod(sapClass, sel_registerName("signData:withCompletionHandler:"));
        if (method)
            method_setImplementation(method, switch_ic_sap_sign_original);
    }
    switch_ic_adi_original = NULL;
    switch_ic_sap_sign_original = NULL;
    __atomic_store_n(&switch_ic_adi_hooked, NO, __ATOMIC_RELEASE);
    __atomic_store_n(&switch_ic_sap_sign_hooked, NO, __ATOMIC_RELEASE);
    switch_ic_adi_logged_abi = NO;
    switch_ic_sap_logged_abi = NO;
    switch_ic_adi_logged_failure = NO;
    switch_ic_sap_logged_failure = NO;
    os_unfair_lock_unlock(&switch_ic_lock);
}
#endif
