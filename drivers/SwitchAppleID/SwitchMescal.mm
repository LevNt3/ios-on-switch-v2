// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SwitchMescal.h"
#import "kits/SwitchObjC/SwitchObjCABI.h"
#import "drivers/SwitchFairPlay/SAPClient.h"

#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>

struct SwitchMescalHook {
    IMP original;
    BOOL hooked;
    BOOL loggedFailure;
};

static os_unfair_lock switch_mescal_lock = OS_UNFAIR_LOCK_INIT;
static SwitchMescalHook switch_mescal_sign_error;
static SwitchMescalHook switch_mescal_sign_promise;
static SwitchMescalHook switch_mescal_promise_from_data;
static SwitchMescalHook switch_mescal_fp_sign;
static SwitchMescalHook switch_mescal_fp_init;
static SwitchMescalHook switch_mescal_fp_complete;
static SwitchMescalHook switch_mescal_fairplay_session_sign;
static SwitchMescalHook switch_mescal_req_set_value;
static SwitchMescalHook switch_mescal_req_add_value;
static SwitchMescalHook switch_mescal_req_set_all;
static BOOL switch_mescal_logged_failure;

// Apple's MZAuth validates that the FairPlay SAP certificate platform embedded in
// X-Apple-ActionSignature matches the HTTP User-Agent platform, silently returning
// HTTP 200 with Content-Length: 0 on mismatch. Because sapd signs with macOS 27.0.1 CoreFP,
// MZAuth mints macOS-bound session cookies (mz_at0 / mz_at_ssl) and tokens (X-Token) that
// Apple's Store, Music, and Engagement services reject with InvalidToken/403 if presented with
// an iOS User-Agent. Align User-Agent on Apple requests carrying macOS FairPlay or MZAuth
// session material while leaving unauthenticated and non-Apple requests untouched.
static NSString *const kSwitchMescalSignedUASuffix = @"(Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1";

NSString *switch_mescal_user_agent_for_signed_request(NSString *existingUserAgent)
{
    if ([existingUserAgent isKindOfClass:NSString.class] && existingUserAgent.length) {
        if ([existingUserAgent containsString:@"(Macintosh; OS X 27."] && ![existingUserAgent containsString:@"iOS/"]) {
            return existingUserAgent;
        }
        NSCharacterSet *whitespace = NSCharacterSet.whitespaceAndNewlineCharacterSet;
        NSString *trimmed = [existingUserAgent stringByTrimmingCharactersInSet:whitespace];
        NSRange space = [trimmed rangeOfCharacterFromSet:whitespace];
        NSString *product = space.location == NSNotFound ? trimmed : [trimmed substringToIndex:space.location];
        if (product.length && [product containsString:@"/"])
            return [NSString stringWithFormat:@"%@ %@", product, kSwitchMescalSignedUASuffix];
    }
    return [NSString stringWithFormat:@"accountsd/1.0 %@", kSwitchMescalSignedUASuffix];
}

static BOOL switch_mescal_is_header(id field, NSString *expected)
{
    return [field isKindOfClass:NSString.class] && [(NSString *)field length] == expected.length &&
           [(NSString *)field caseInsensitiveCompare:expected] == NSOrderedSame;
}

static BOOL switch_mescal_is_apple_host(NSURL *url)
{
    if (!url)
        return YES;
    NSString *host = url.host;
    if (!host.length)
        return YES;
    static NSString *const kAppleDomain = @"apple.com";
    static NSString *const kAppleSuffix = @".apple.com";
    if (host.length == kAppleDomain.length)
        return [host caseInsensitiveCompare:kAppleDomain] == NSOrderedSame;
    if (host.length > kAppleSuffix.length) {
        NSRange tail = NSMakeRange(host.length - kAppleSuffix.length, kAppleSuffix.length);
        return [host compare:kAppleSuffix options:NSCaseInsensitiveSearch range:tail] == NSOrderedSame;
    }
    return NO;
}

static BOOL switch_mescal_cookie_has_store_token(id value)
{
    if (![value isKindOfClass:NSString.class])
        return NO;
    const char *cursor = [(NSString *)value UTF8String];
    if (!cursor)
        return NO;
    while (*cursor) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == ';' || *cursor == ',')
            ++cursor;
        if (!*cursor)
            break;
        const char *segmentEnd = cursor;
        while (*segmentEnd && *segmentEnd != ';' && *segmentEnd != ',')
            ++segmentEnd;
        const char *equals = static_cast<const char *>(memchr(cursor, '=', (size_t)(segmentEnd - cursor)));
        if (equals) {
            size_t nameLen = (size_t)(equals - cursor);
            BOOL match = (nameLen == 6 && !memcmp(cursor, "mz_at0", 6)) ||
                         (nameLen > 7 && !memcmp(cursor, "mz_at0-", 7)) ||
                         (nameLen == 9 && !memcmp(cursor, "mz_at_ssl", 9)) ||
                         (nameLen > 10 && !memcmp(cursor, "mz_at_ssl-", 10));
            if (match) {
                const char *val = equals + 1;
                while (val < segmentEnd && (*val == ' ' || *val == '\t'))
                    ++val;
                if (val < segmentEnd)
                    return YES;
            }
        }
        cursor = segmentEnd;
    }
    return NO;
}

static BOOL switch_mescal_is_platform_bound_header(id field, id value)
{
    if (![value isKindOfClass:NSString.class] || ![(NSString *)value length])
        return NO;
    if (switch_mescal_is_header(field, @"X-Apple-ActionSignature") || switch_mescal_is_header(field, @"X-Apple-AMD") ||
        switch_mescal_is_header(field, @"X-Apple-AMD-M") || switch_mescal_is_header(field, @"X-Token")) {
        return YES;
    }
    if (switch_mescal_is_header(field, @"Cookie"))
        return switch_mescal_cookie_has_store_token(value);
    return NO;
}

static BOOL switch_mescal_is_user_agent_header(id field)
{
    return switch_mescal_is_header(field, @"User-Agent");
}

static BOOL switch_mescal_request_needs_aligned_ua(NSMutableURLRequest *request)
{
    if (!switch_mescal_is_apple_host(request.URL))
        return NO;
    static NSString *const kDirectHeaders[] = {
        @"X-Apple-ActionSignature",
        @"X-Apple-AMD",
        @"X-Apple-AMD-M",
        @"X-Token",
    };
    for (NSString *header : kDirectHeaders) {
        NSString *val = [request valueForHTTPHeaderField:header];
        if ([val isKindOfClass:NSString.class] && val.length > 0)
            return YES;
    }
    return switch_mescal_cookie_has_store_token([request valueForHTTPHeaderField:@"Cookie"]);
}

static NSError *switch_mescal_error(NSString *selector)
{
    return [NSError
        errorWithDomain:@"com.brunostjohn.switch.appleid"
                   code:2
               userInfo:@{NSLocalizedDescriptionKey : [NSString stringWithFormat:@"Unexpected %@ ABI", selector]}];
}

static BOOL switch_mescal_replace(Class target, const char *name, const char *result, const char *const *arguments,
                                  unsigned count, IMP replacement, SwitchMescalHook *hook, NSError **error)
{
    if (!target || hook->hooked)
        return YES;
    SEL selector = sel_registerName(name);
    Method method = class_getInstanceMethod(target, selector);
    if (!method)
        return YES;
    Class superclass = class_getSuperclass(target);
    if (superclass && method == class_getInstanceMethod(superclass, selector))
        return YES;
    const char *failure = NULL;
    unsigned failureIndex = 0;
    if (!switch_objc_method_matches(method, result, arguments, count, &failure, &failureIndex)) {
        if (!hook->loggedFailure) {
            hook->loggedFailure = YES;
            os_log_error(OS_LOG_DEFAULT,
                         "SwitchAppleID: unexpected Mescal ABI for %{public}s at %{public}s %u: %{public}s", name,
                         failure, failureIndex, method_getTypeEncoding(method));
        }
        if (error && !*error)
            *error = switch_mescal_error([NSString stringWithUTF8String:name]);
        return NO;
    }
    hook->original = method_getImplementation(method);
    method_setImplementation(method, replacement);
    hook->hooked = YES;
    return YES;
}

static NSData *switch_mescal_signature(id data)
{
    if (![data isKindOfClass:NSData.class])
        return nil;
    NSError *error = nil;
    NSData *signature = switch_sap_client_sign(data, &error);
    if (!signature && !switch_mescal_logged_failure) {
        switch_mescal_logged_failure = YES;
        os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: local SAP signing failed: %{public}@", error);
    }
    return signature;
}

static id switch_mescal_promise(id value)
{
    Class promise = objc_getClass("AMSPromise");
    if (!promise || !value)
        return nil;
    return ((id (*)(id, SEL, id))objc_msgSend)(promise, sel_registerName("promiseWithResult:"), value);
}

static id switch_mescal_sign_error_impl(id self, SEL selector, id data, id bag, NSError **error)
{
    NSData *signature = switch_mescal_signature(data);
    if (signature) {
        if (error)
            *error = nil;
        return signature;
    }
    auto original = (id (*)(id, SEL, id, id, NSError **))switch_mescal_sign_error.original;
    return original(self, selector, data, bag, error);
}

static id switch_mescal_sign_promise_impl(id self, SEL selector, id data, id bag)
{
    id promise = switch_mescal_promise(switch_mescal_signature(data));
    if (promise)
        return promise;
    auto original = (id (*)(id, SEL, id, id))switch_mescal_sign_promise.original;
    return original(self, selector, data, bag);
}

static id switch_mescal_promise_from_data_impl(id self, SEL selector, id data, NSInteger type, id bag)
{
    id promise = switch_mescal_promise(switch_mescal_signature(data));
    if (promise)
        return promise;
    auto original = (id (*)(id, SEL, id, NSInteger, id))switch_mescal_promise_from_data.original;
    return original(self, selector, data, type, bag);
}

static id switch_mescal_fp_sign_impl(id self, SEL selector, id data, NSError **error)
{
    NSData *signature = switch_mescal_signature(data);
    if (signature) {
        if (error)
            *error = nil;
        return signature;
    }
    auto original = (id (*)(id, SEL, id, NSError **))switch_mescal_fp_sign.original;
    return original(self, selector, data, error);
}

// IMP replacement does not inherit init's method-family return convention from this C name.
static id switch_mescal_fp_init_impl(id self, SEL selector, NSInteger type, id logKey, NSError **error)
    __attribute__((ns_returns_retained));

static id switch_mescal_fp_init_impl(id self, SEL selector, NSInteger type, id logKey, NSError **error)
{
    auto original = (id (*)(id, SEL, NSInteger, id, NSError **))switch_mescal_fp_init.original;
    NSError *originalError = nil;
    id result = original(self, selector, type, logKey, &originalError);
    static bool loggedNativeResult;
    if (!loggedNativeResult) {
        loggedNativeResult = true;
        if (result)
            os_log(OS_LOG_DEFAULT, "SwitchAppleID: native Mescal FairPlay initialization succeeded");
        else
            os_log_error(OS_LOG_DEFAULT, "SwitchAppleID: native Mescal FairPlay initialization failed: %{public}@",
                         originalError);
    }
    if (result) {
        if (error)
            *error = originalError;
        return result;
    }
    if (error)
        *error = nil;
    return class_createInstance(objc_getClass("AMSMescalFairPlay"), 0);
}

static BOOL switch_mescal_fp_complete_impl(id self, SEL selector)
{
    (void)self;
    (void)selector;
    return YES;
}

static void switch_mescal_fairplay_session_sign_impl(id self, SEL selector, id data, id bag, id logKey,
                                                     id completionHandler)
{
    NSData *signature = switch_mescal_signature(data);
    if (signature) {
        if (completionHandler)
            ((void (^)(id, id))completionHandler)(signature, nil);
        return;
    }
    auto original = (void (*)(id, SEL, id, id, id, id))switch_mescal_fairplay_session_sign.original;
    original(self, selector, data, bag, logKey, completionHandler);
}

static void switch_mescal_req_set_value_impl(id self, SEL selector, id value, id field)
{
    auto original = (void (*)(id, SEL, id, id))switch_mescal_req_set_value.original;
    if (switch_mescal_is_user_agent_header(field) && switch_mescal_request_needs_aligned_ua(self)) {
        original(self, selector, switch_mescal_user_agent_for_signed_request(value), field);
        return;
    }
    original(self, selector, value, field);
    if (switch_mescal_is_apple_host([(NSURLRequest *)self URL]) &&
        switch_mescal_is_platform_bound_header(field, value)) {
        NSString *existing = [(NSMutableURLRequest *)self valueForHTTPHeaderField:@"User-Agent"];
        original(self, selector, switch_mescal_user_agent_for_signed_request(existing), @"User-Agent");
    }
}

static void switch_mescal_req_add_value_impl(id self, SEL selector, id value, id field)
{
    auto originalAdd = (void (*)(id, SEL, id, id))switch_mescal_req_add_value.original;
    auto originalSet = (void (*)(id, SEL, id, id))switch_mescal_req_set_value.original;
    if (switch_mescal_is_user_agent_header(field) && switch_mescal_request_needs_aligned_ua(self) && originalSet) {
        originalSet(self, sel_registerName("setValue:forHTTPHeaderField:"),
                    switch_mescal_user_agent_for_signed_request(value), field);
        return;
    }
    originalAdd(self, selector, value, field);
    if (originalSet && switch_mescal_is_apple_host([(NSURLRequest *)self URL]) &&
        switch_mescal_is_platform_bound_header(field, value)) {
        NSString *existing = [(NSMutableURLRequest *)self valueForHTTPHeaderField:@"User-Agent"];
        originalSet(self, sel_registerName("setValue:forHTTPHeaderField:"),
                    switch_mescal_user_agent_for_signed_request(existing), @"User-Agent");
    }
}

static void switch_mescal_req_set_all_impl(id self, SEL selector, id fields)
{
    auto original = (void (*)(id, SEL, id))switch_mescal_req_set_all.original;
    if (![fields isKindOfClass:NSDictionary.class] || !switch_mescal_is_apple_host([(NSURLRequest *)self URL])) {
        original(self, selector, fields);
        return;
    }
    BOOL needsAlignedUA = NO;
    NSString *uaKey = nil;
    NSString *uaValue = nil;
    for (id key in (NSDictionary *)fields) {
        id value = ((NSDictionary *)fields)[key];
        if (switch_mescal_is_platform_bound_header(key, value)) {
            needsAlignedUA = YES;
        } else if (switch_mescal_is_user_agent_header(key)) {
            uaKey = key;
            if ([value isKindOfClass:NSString.class])
                uaValue = value;
        }
    }
    if (!needsAlignedUA) {
        original(self, selector, fields);
        return;
    }
    NSMutableDictionary *updated = [(NSDictionary *)fields mutableCopy];
    updated[uaKey ?: @"User-Agent"] = switch_mescal_user_agent_for_signed_request(uaValue);
    original(self, selector, updated);
}

BOOL switch_appleid_activate_mescal(NSError **error)
{
    Class session = objc_getClass("AMSMescalSession");
    Class mescal = objc_getClass("AMSMescal");
    Class fairplay = objc_getClass("AMSMescalFairPlay");
    Class fairplaySession = objc_getClass("AMSMescalFairplaySession");
    Class icSapSession = objc_getClass("ICSAPSession");
    if (!session && !mescal && !fairplay && !fairplaySession && !icSapSession)
        return YES;

    static const char *const kObjects[] = {"@", ":"};
    static const char *const kSignError[] = {"@", ":", "@", "@", "^@"};
    static const char *const kSignPromise[] = {"@", ":", "@", "@"};
    static const char *const kPromiseFromData[] = {"@", ":", "@", "INT", "@"};
    static const char *const kFPSign[] = {"@", ":", "@", "^@"};
    static const char *const kFPInit[] = {"@", ":", "INT", "@", "^@"};
    static const char *const kFairplaySessionSign[] = {"@", ":", "@", "@", "@", "BLOCK"};
    static const char *const kSetHeader[] = {"@", ":", "@", "@"};
    static const char *const kSetAllHeaders[] = {"@", ":", "@"};

    os_unfair_lock_lock(&switch_mescal_lock);
    BOOL ok = YES;
    if (!switch_mescal_replace(session, "signData:bag:error:", "@", kSignError, 5, (IMP)switch_mescal_sign_error_impl,
                               &switch_mescal_sign_error, error))
        ok = NO;
    if (!switch_mescal_replace(session, "signData:bag:", "@", kSignPromise, 4, (IMP)switch_mescal_sign_promise_impl,
                               &switch_mescal_sign_promise, error))
        ok = NO;
    Class meta = mescal ? object_getClass(mescal) : Nil;
    if (!switch_mescal_replace(meta, "signaturePromiseFromData:type:bag:", "@", kPromiseFromData, 5,
                               (IMP)switch_mescal_promise_from_data_impl, &switch_mescal_promise_from_data, error))
        ok = NO;
    if (!switch_mescal_replace(fairplay, "signData:error:", "@", kFPSign, 4, (IMP)switch_mescal_fp_sign_impl,
                               &switch_mescal_fp_sign, error))
        ok = NO;
    if (!switch_mescal_replace(fairplay, "initWithMescalType:logKey:error:", "@", kFPInit, 5,
                               (IMP)switch_mescal_fp_init_impl, &switch_mescal_fp_init, error))
        ok = NO;
    if (!switch_mescal_replace(fairplay, "isComplete", "BOOL", kObjects, 2, (IMP)switch_mescal_fp_complete_impl,
                               &switch_mescal_fp_complete, error))
        ok = NO;
    if (!switch_mescal_replace(fairplaySession, "signData:bag:logKey:completionHandler:", "v", kFairplaySessionSign, 6,
                               (IMP)switch_mescal_fairplay_session_sign_impl, &switch_mescal_fairplay_session_sign,
                               error))
        ok = NO;
    Class mutableRequest = objc_getClass("NSMutableURLRequest");
    if (!switch_mescal_replace(mutableRequest, "setValue:forHTTPHeaderField:", "v", kSetHeader, 4,
                               (IMP)switch_mescal_req_set_value_impl, &switch_mescal_req_set_value, error))
        ok = NO;
    if (!switch_mescal_replace(mutableRequest, "addValue:forHTTPHeaderField:", "v", kSetHeader, 4,
                               (IMP)switch_mescal_req_add_value_impl, &switch_mescal_req_add_value, error))
        ok = NO;
    if (!switch_mescal_replace(mutableRequest, "setAllHTTPHeaderFields:", "v", kSetAllHeaders, 3,
                               (IMP)switch_mescal_req_set_all_impl, &switch_mescal_req_set_all, error))
        ok = NO;
    os_unfair_lock_unlock(&switch_mescal_lock);
    return ok;
}
