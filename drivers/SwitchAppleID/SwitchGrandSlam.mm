// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SwitchGrandSlam.h"
#import "kits/SwitchObjC/SwitchObjCABI.h"
#import "drivers/SwitchFairPlay/SAPClient.h"

#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>

static os_unfair_lock switch_grandslam_lock = OS_UNFAIR_LOCK_INIT;
static IMP switch_grandslam_original;
static BOOL switch_grandslam_hooked;
static BOOL switch_grandslam_logged_abi_failure;

static id switch_grandslam_fetch(id self, SEL selector, BOOL provision, NSError **error)
{
    auto original = (id (*)(id, SEL, BOOL, NSError **))switch_grandslam_original;
    NSError *nativeError = nil;
    id native = original(self, selector, provision, &nativeError);
    if (native) {
        if (error)
            *error = nativeError;
        return native;
    }

    NSError *backendError = nil;
    NSDictionary *headers = switch_sap_client_grandslam(&backendError);
    Class dataClass = objc_getClass("AKAnisetteData");
    if (headers && dataClass) {
        id data = ((id (*)(id, SEL))objc_msgSend)((id)dataClass, sel_registerName("new"));
        if (data) {
            ((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setMachineID:"), headers[@"X-Apple-I-MD-M"]);
            ((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setOneTimePassword:"),
                                                  headers[@"X-Apple-I-MD"]);
            unsigned long long routing = [headers[@"X-Apple-I-MD-RINFO"] unsignedLongLongValue];
            ((void (*)(id, SEL, unsigned long long))objc_msgSend)(data, sel_registerName("setRoutingInfo:"), routing);
            if (error)
                *error = nil;
            return data;
        }
    }
    static BOOL loggedFailure;
    if (!loggedFailure) {
        loggedFailure = YES;
        os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: GrandSlam fallback unavailable (native=%{public}@): %{public}@",
                     nativeError, backendError);
    }
    if (error)
        *error = nativeError ?: backendError;
    return nil;
}

BOOL switch_appleid_activate_grandslam(NSError **error)
{
    if (__atomic_load_n(&switch_grandslam_hooked, __ATOMIC_ACQUIRE))
        return YES;
    Class controller = objc_getClass("AKAnisetteProvisioningController");
    if (!controller)
        return YES;
    os_unfair_lock_lock(&switch_grandslam_lock);
    if (switch_grandslam_hooked) {
        os_unfair_lock_unlock(&switch_grandslam_lock);
        return YES;
    }
    SEL selector = sel_registerName("fetchAnisetteDataAndProvisionIfNecessary:error:");
    Method method = class_getInstanceMethod(controller, selector);
    if (!method) {
        os_unfair_lock_unlock(&switch_grandslam_lock);
        return YES;
    }
    static const char *const kArgs[] = {"@", ":", "BOOL", "^@"};
    if (!switch_objc_method_matches(method, "@", kArgs, 4, NULL, NULL)) {
        if (!switch_grandslam_logged_abi_failure) {
            switch_grandslam_logged_abi_failure = YES;
            if (error)
                *error = [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                             code:4
                                         userInfo:@{NSLocalizedDescriptionKey : @"Unexpected AuthKit anisette ABI"}];
        }
        os_unfair_lock_unlock(&switch_grandslam_lock);
        return NO;
    }
    switch_grandslam_original = method_getImplementation(method);
    method_setImplementation(method, (IMP)switch_grandslam_fetch);
    __atomic_store_n(&switch_grandslam_hooked, YES, __ATOMIC_RELEASE);
    os_unfair_lock_unlock(&switch_grandslam_lock);
    return YES;
}
