// SPDX-License-Identifier: BSD-2-Clause-Patent
// Intercept AMSAnisette and AMSAnisetteProvisionTask for Store AMD (type 2) so Apple's
// public AMSAnisette flow performs bag domain filtering, SP/RP action dispatch, and finish
// HTTP requests while delegating ADI provisioning and OTP/MID minting to sapd.
#import "SwitchAnisette.h"
#import "kits/SwitchObjC/SwitchObjCABI.h"
#import "drivers/SwitchFairPlay/SAPClient.h"

#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

static constexpr long long kSwitchAMSAnisetteTypeStore = 2;

static os_unfair_lock switch_anisette_lock = OS_UNFAIR_LOCK_INIT;
static IMP switch_anisette_headers_original;
static IMP switch_anisette_erase_original;
static IMP switch_anisette_provision_start_original;
static IMP switch_anisette_provision_finish_original;
static BOOL switch_anisette_hooked;
static BOOL switch_anisette_logged_abi_failure;
static BOOL switch_anisette_logged_failure;

static NSData *switch_anisette_decode_data(id value)
{
    if ([value isKindOfClass:NSData.class])
        return value;
    if ([value isKindOfClass:NSString.class]) {
        NSString *trimmed =
            [(NSString *)value stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (trimmed.length)
            return [[NSData alloc] initWithBase64EncodedString:trimmed options:0];
    }
    return nil;
}

static long long switch_anisette_task_type(id task)
{
    SEL typeSel = sel_registerName("type");
    if (![task respondsToSelector:typeSel])
        return 0;
    return ((long long (*)(id, SEL))objc_msgSend)(task, typeSel);
}

static id switch_anisette_headers_impl(id self, SEL selector, id request, id account, long long type)
{
    auto original = (id (*)(id, SEL, id, id, long long))switch_anisette_headers_original;
    if (type != kSwitchAMSAnisetteTypeStore)
        return original(self, selector, request, account, type);

    NSError *error = nil;
    NSDictionary<NSString *, NSData *> *anisette = switch_sap_client_anisette((unsigned long)type, &error);
    if (anisette) {
        NSData *otp = anisette[@"otp"];
        NSData *mid = anisette[@"mid"];
        if (otp.length && mid.length) {
            return @{
                @"X-Apple-AMD" : [otp base64EncodedStringWithOptions:0],
                @"X-Apple-AMD-M" : [mid base64EncodedStringWithOptions:0],
            };
        }
    }
    if (!switch_anisette_logged_failure) {
        switch_anisette_logged_failure = YES;
        os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: Store AMD anisette unavailable, using Apple's path: %{public}@",
                     error);
    }
    return original(self, selector, request, account, type);
}

static id switch_anisette_erase_impl(id self, SEL selector, long long type, id account)
{
    auto original = (id (*)(id, SEL, long long, id))switch_anisette_erase_original;
    if (type != kSwitchAMSAnisetteTypeStore)
        return original(self, selector, type, account);

    NSError *error = nil;
    if (!switch_sap_client_store_erase(&error)) {
        os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: Store AMD erase failed: %{public}@", error);
        return nil;
    }

    Class actionClass = objc_getClass("AMSURLAction");
    SEL retrySel = sel_registerName("retryAction");
    if (!actionClass || ![actionClass respondsToSelector:retrySel])
        return nil;
    id action = ((id (*)(id, SEL))objc_msgSend)(actionClass, retrySel);
    SEL setReasonSel = sel_registerName("setReason:");
    if ([action respondsToSelector:setReasonSel])
        ((void (*)(id, SEL, id))objc_msgSend)(action, setReasonSel, @"anisette-RP");
    SEL setRetryIdSel = sel_registerName("setRetryIdentifier:");
    if ([action respondsToSelector:setRetryIdSel])
        ((void (*)(id, SEL, id))objc_msgSend)(action, setRetryIdSel, @"anisette-RP");
    return action;
}

static id switch_anisette_provision_start_impl(id self, SEL selector, uint32_t *sessionOut, NSError **error)
{
    auto original = (id (*)(id, SEL, uint32_t *, NSError **))switch_anisette_provision_start_original;
    if (switch_anisette_task_type(self) != kSwitchAMSAnisetteTypeStore)
        return original(self, selector, sessionOut, error);

    SEL dataSel = sel_registerName("data");
    id rawData = [self respondsToSelector:dataSel] ? ((id (*)(id, SEL))objc_msgSend)(self, dataSel) : nil;
    NSData *spim = switch_anisette_decode_data(rawData);
    if (!spim.length) {
        if (error)
            *error = [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                         code:4
                                     userInfo:@{NSLocalizedDescriptionKey : @"Missing store provisioning challenge"}];
        return nil;
    }

    uint32_t sessionID = 0;
    NSData *clientData = switch_sap_client_store_provision_start(spim, &sessionID, error);
    if (!clientData)
        return nil;
    if (sessionOut)
        *sessionOut = sessionID;
    return clientData;
}

static BOOL switch_anisette_provision_finish_impl(id self, SEL selector, id result, uint32_t sessionID, NSError **error)
{
    auto original = (BOOL (*)(id, SEL, id, uint32_t, NSError **))switch_anisette_provision_finish_original;
    if (switch_anisette_task_type(self) != kSwitchAMSAnisetteTypeStore)
        return original(self, selector, result, sessionID, error);

    SEL objectSel = sel_registerName("object");
    id object = [result respondsToSelector:objectSel] ? ((id (*)(id, SEL))objc_msgSend)(result, objectSel) : result;
    NSDictionary *dict = [object isKindOfClass:NSDictionary.class] ? object : nil;
    NSData *settingInfo = dict ? switch_anisette_decode_data(dict[@"settingInfo"]) : nil;
    NSData *transportKey = dict ? switch_anisette_decode_data(dict[@"transportKey"]) : nil;
    NSData *keyBag = dict ? switch_anisette_decode_data(dict[@"keybag"]) : nil;
    if (!settingInfo.length || !transportKey.length) {
        if (error)
            *error =
                [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                    code:5
                                userInfo:@{NSLocalizedDescriptionKey : @"Invalid store finish provisioning response"}];
        return NO;
    }

    return switch_sap_client_store_provision_finish(sessionID, settingInfo, transportKey, keyBag, error);
}

static BOOL switch_anisette_abi_error(NSString *message, NSError **error)
{
    if (!switch_anisette_logged_abi_failure) {
        switch_anisette_logged_abi_failure = YES;
        if (error)
            *error = [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                         code:3
                                     userInfo:@{NSLocalizedDescriptionKey : message}];
    }
    return NO;
}

BOOL switch_appleid_activate_anisette(NSError **error)
{
    if (__atomic_load_n(&switch_anisette_hooked, __ATOMIC_ACQUIRE))
        return YES;
    Class anisette = objc_getClass("AMSAnisette");
    if (!anisette)
        return YES;
    os_unfair_lock_lock(&switch_anisette_lock);
    if (switch_anisette_hooked) {
        os_unfair_lock_unlock(&switch_anisette_lock);
        return YES;
    }

    Class meta = object_getClass(anisette);
    Method headersMethod =
        meta ? class_getInstanceMethod(meta, sel_registerName("_headersForRequest:account:type:")) : NULL;
    if (!headersMethod) {
        os_unfair_lock_unlock(&switch_anisette_lock);
        return YES;
    }
    static const char *const kHeadersArgs[] = {"@", ":", "@", "@", "INT"};
    if (!switch_objc_method_matches(headersMethod, "@", kHeadersArgs, 5, NULL, NULL)) {
        BOOL ok = switch_anisette_abi_error(@"Unexpected AMSAnisette headers ABI", error);
        os_unfair_lock_unlock(&switch_anisette_lock);
        return ok;
    }

    Method eraseMethod =
        meta ? class_getInstanceMethod(meta, sel_registerName("_eraseProvisioningForType:account:")) : NULL;
    if (eraseMethod) {
        static const char *const kEraseArgs[] = {"@", ":", "INT", "@"};
        if (!switch_objc_method_matches(eraseMethod, "@", kEraseArgs, 4, NULL, NULL)) {
            BOOL ok = switch_anisette_abi_error(@"Unexpected AMSAnisette erase ABI", error);
            os_unfair_lock_unlock(&switch_anisette_lock);
            return ok;
        }
    }

    Class provisionTask = objc_getClass("AMSAnisetteProvisionTask");
    Method startMethod =
        provisionTask
            ? class_getInstanceMethod(provisionTask, sel_registerName("_startProvisioningWithOutputSessionID:error:"))
            : NULL;
    Method finishMethod =
        provisionTask ? class_getInstanceMethod(provisionTask,
                                                sel_registerName("_processFinishProvisioningResult:sessionID:error:"))
                      : NULL;
    if (startMethod) {
        static const char *const kStartArgs[] = {"@", ":", "^I", "^@"};
        if (!switch_objc_method_matches(startMethod, "@", kStartArgs, 4, NULL, NULL)) {
            BOOL ok = switch_anisette_abi_error(@"Unexpected AMSAnisetteProvisionTask start ABI", error);
            os_unfair_lock_unlock(&switch_anisette_lock);
            return ok;
        }
    }
    if (finishMethod) {
        static const char *const kFinishArgs[] = {"@", ":", "@", "I", "^@"};
        if (!switch_objc_method_matches(finishMethod, "BOOL", kFinishArgs, 5, NULL, NULL)) {
            BOOL ok = switch_anisette_abi_error(@"Unexpected AMSAnisetteProvisionTask finish ABI", error);
            os_unfair_lock_unlock(&switch_anisette_lock);
            return ok;
        }
    }

    switch_anisette_headers_original = method_getImplementation(headersMethod);
    method_setImplementation(headersMethod, (IMP)switch_anisette_headers_impl);
    if (eraseMethod) {
        switch_anisette_erase_original = method_getImplementation(eraseMethod);
        method_setImplementation(eraseMethod, (IMP)switch_anisette_erase_impl);
    }
    if (startMethod) {
        switch_anisette_provision_start_original = method_getImplementation(startMethod);
        method_setImplementation(startMethod, (IMP)switch_anisette_provision_start_impl);
    }
    if (finishMethod) {
        switch_anisette_provision_finish_original = method_getImplementation(finishMethod);
        method_setImplementation(finishMethod, (IMP)switch_anisette_provision_finish_impl);
    }

    __atomic_store_n(&switch_anisette_hooked, YES, __ATOMIC_RELEASE);
    os_unfair_lock_unlock(&switch_anisette_lock);
    return YES;
}

#if SWITCH_APPLEID_TEST
void switch_anisette_reset_for_test(void)
{
    os_unfair_lock_lock(&switch_anisette_lock);
    if (switch_anisette_hooked) {
        Class anisette = objc_getClass("AMSAnisette");
        Class meta = anisette ? object_getClass(anisette) : Nil;
        if (meta && switch_anisette_headers_original) {
            Method method = class_getInstanceMethod(meta, sel_registerName("_headersForRequest:account:type:"));
            if (method)
                method_setImplementation(method, switch_anisette_headers_original);
        }
        if (meta && switch_anisette_erase_original) {
            Method method = class_getInstanceMethod(meta, sel_registerName("_eraseProvisioningForType:account:"));
            if (method)
                method_setImplementation(method, switch_anisette_erase_original);
        }
        Class provisionTask = objc_getClass("AMSAnisetteProvisionTask");
        if (provisionTask && switch_anisette_provision_start_original) {
            Method method = class_getInstanceMethod(provisionTask,
                                                    sel_registerName("_startProvisioningWithOutputSessionID:error:"));
            if (method)
                method_setImplementation(method, switch_anisette_provision_start_original);
        }
        if (provisionTask && switch_anisette_provision_finish_original) {
            Method method = class_getInstanceMethod(
                provisionTask, sel_registerName("_processFinishProvisioningResult:sessionID:error:"));
            if (method)
                method_setImplementation(method, switch_anisette_provision_finish_original);
        }
    }
    switch_anisette_headers_original = NULL;
    switch_anisette_erase_original = NULL;
    switch_anisette_provision_start_original = NULL;
    switch_anisette_provision_finish_original = NULL;
    __atomic_store_n(&switch_anisette_hooked, NO, __ATOMIC_RELEASE);
    switch_anisette_logged_abi_failure = NO;
    switch_anisette_logged_failure = NO;
    os_unfair_lock_unlock(&switch_anisette_lock);
}
#endif
