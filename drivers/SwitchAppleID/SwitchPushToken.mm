// SPDX-License-Identifier: BSD-2-Clause-Patent
// akd's -[AKAppleIDPushHelperService _publicAPSToken] blocks _pushServiceQueue for 30s
// waiting on _apsTokenSemaphore whenever _apsConnection exists with a nil publicToken.
// Without APNs activation certs that token never arrives, stalling auth requests for 30-60s.
// Short-circuit to nil while no token is present, and defer to Apple's implementation if
// apsd ever delivers one.
#import "SwitchPushToken.h"
#import "kits/SwitchObjC/SwitchObjCABI.h"

#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>

static os_unfair_lock switch_push_lock = OS_UNFAIR_LOCK_INIT;
static IMP switch_push_public_token_original;
static IMP switch_push_did_receive_original;
static BOOL switch_push_public_token_hooked;
static BOOL switch_push_did_receive_hooked;
static BOOL switch_push_logged_abi_failure;
static bool switch_push_token_received;

static BOOL switch_push_connection_has_token(id self)
{
    if (__atomic_load_n(&switch_push_token_received, __ATOMIC_ACQUIRE))
        return YES;

    Class cls = object_getClass(self);
    Ivar connIvar = class_getInstanceVariable(cls, "_apsConnection");
    if (!connIvar)
        return NO;

    __block BOOL hasToken = NO;
    void (^check)(void) = ^{
        id conn = object_getIvar(self, connIvar);
        SEL tokenSel = sel_registerName("publicToken");
        if (conn && [conn respondsToSelector:tokenSel]) {
            id token = ((id (*)(id, SEL))objc_msgSend)(conn, tokenSel);
            hasToken = [token isKindOfClass:NSData.class] && [(NSData *)token length] > 0;
        }
    };

    Ivar queueIvar = class_getInstanceVariable(cls, "_pushServiceQueue");
    id queueObj = queueIvar ? object_getIvar(self, queueIvar) : nil;
    Class queueClass = objc_getClass("OS_dispatch_queue");
    if (queueObj && queueClass && [queueObj isKindOfClass:queueClass]) {
        dispatch_sync((dispatch_queue_t)queueObj, check);
    } else {
        check();
    }
    return hasToken;
}

static id switch_push_public_token_impl(id self, SEL selector)
{
    if (!switch_push_connection_has_token(self))
        return nil;
    auto original = (id (*)(id, SEL))switch_push_public_token_original;
    return original(self, selector);
}

static void switch_push_did_receive_impl(id self, SEL selector, id connection, id token)
{
    bool valid = [token isKindOfClass:NSData.class] && [(NSData *)token length] > 0;
    __atomic_store_n(&switch_push_token_received, valid, __ATOMIC_RELEASE);
    auto original = (void (*)(id, SEL, id, id))switch_push_did_receive_original;
    original(self, selector, connection, token);
}

BOOL switch_appleid_activate_push_token(NSError **error)
{
    if (__atomic_load_n(&switch_push_public_token_hooked, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&switch_push_did_receive_hooked, __ATOMIC_ACQUIRE))
        return YES;
    Class service = objc_getClass("AKAppleIDPushHelperService");
    if (!service)
        return YES;

    os_unfair_lock_lock(&switch_push_lock);
    BOOL ok = YES;

    if (!switch_push_public_token_hooked) {
        SEL sel = sel_registerName("_publicAPSToken");
        Method method = class_getInstanceMethod(service, sel);
        if (method) {
            static const char *const kArgs[] = {"@", ":"};
            if (!switch_objc_method_matches(method, "@", kArgs, 2, NULL, NULL)) {
                ok = NO;
                if (!switch_push_logged_abi_failure) {
                    switch_push_logged_abi_failure = YES;
                    if (error)
                        *error =
                            [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                                code:5
                                            userInfo:@{
                                                NSLocalizedDescriptionKey : @"Unexpected AKAppleIDPushHelperService ABI"
                                            }];
                }
            } else {
                switch_push_public_token_original = method_getImplementation(method);
                method_setImplementation(method, (IMP)switch_push_public_token_impl);
                __atomic_store_n(&switch_push_public_token_hooked, YES, __ATOMIC_RELEASE);
            }
        }
    }

    if (!switch_push_did_receive_hooked) {
        SEL sel = sel_registerName("connection:didReceivePublicToken:");
        Method method = class_getInstanceMethod(service, sel);
        if (method) {
            static const char *const kArgs[] = {"@", ":", "@", "@"};
            if (!switch_objc_method_matches(method, "v", kArgs, 4, NULL, NULL)) {
                ok = NO;
                if (!switch_push_logged_abi_failure) {
                    switch_push_logged_abi_failure = YES;
                    if (error)
                        *error =
                            [NSError errorWithDomain:@"com.brunostjohn.switch.appleid"
                                                code:5
                                            userInfo:@{
                                                NSLocalizedDescriptionKey : @"Unexpected AKAppleIDPushHelperService ABI"
                                            }];
                }
            } else {
                switch_push_did_receive_original = method_getImplementation(method);
                method_setImplementation(method, (IMP)switch_push_did_receive_impl);
                __atomic_store_n(&switch_push_did_receive_hooked, YES, __ATOMIC_RELEASE);
            }
        }
    }

    os_unfair_lock_unlock(&switch_push_lock);
    return ok;
}

#if SWITCH_APPLEID_TEST
void switch_push_token_reset_for_test(void)
{
    os_unfair_lock_lock(&switch_push_lock);
    Class service = objc_getClass("AKAppleIDPushHelperService");
    if (service && switch_push_public_token_hooked && switch_push_public_token_original) {
        Method method = class_getInstanceMethod(service, sel_registerName("_publicAPSToken"));
        if (method)
            method_setImplementation(method, switch_push_public_token_original);
    }
    if (service && switch_push_did_receive_hooked && switch_push_did_receive_original) {
        Method method = class_getInstanceMethod(service, sel_registerName("connection:didReceivePublicToken:"));
        if (method)
            method_setImplementation(method, switch_push_did_receive_original);
    }
    switch_push_public_token_original = NULL;
    switch_push_did_receive_original = NULL;
    __atomic_store_n(&switch_push_public_token_hooked, NO, __ATOMIC_RELEASE);
    __atomic_store_n(&switch_push_did_receive_hooked, NO, __ATOMIC_RELEASE);
    switch_push_logged_abi_failure = NO;
    __atomic_store_n(&switch_push_token_received, false, __ATOMIC_RELEASE);
    os_unfair_lock_unlock(&switch_push_lock);
}
#endif
