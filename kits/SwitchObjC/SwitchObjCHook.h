// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

#import "SwitchObjCABI.h"

struct SwitchObjCMethodSpec {
    const char *selectorName;
    const char *expectedRet;
    const char *const *expectedArgs;
    unsigned argCount;
    IMP replacement;
    IMP *originalOut;
    BOOL *hookedFlag;
    const char *domain;
    const char *label;
};

static inline NSError *switch_objc_hook_error(const char *domain, NSString *reason)
{
    return [NSError errorWithDomain:@(domain) code:1 userInfo:@{NSLocalizedDescriptionKey : reason}];
}

static inline BOOL switch_objc_is_own_method(Class cls, Method method, SEL selector)
{
    Class superclass = class_getSuperclass(cls);
    return !superclass || method != class_getInstanceMethod(superclass, selector);
}

static inline BOOL switch_objc_replace_method(Class target, const SwitchObjCMethodSpec &spec, NSError **error)
{
    if (spec.hookedFlag && *spec.hookedFlag)
        return YES;
    SEL selector = sel_registerName(spec.selectorName);
    Method method = class_getInstanceMethod(target, selector);
    if (!method || !switch_objc_is_own_method(target, method, selector))
        return YES;
    if (!switch_objc_method_matches(method, spec.expectedRet, spec.expectedArgs, spec.argCount, NULL, NULL)) {
        if (error) {
            *error = switch_objc_hook_error(spec.domain, [NSString stringWithFormat:@"Unexpected %s ABI", spec.label]);
        }
        return NO;
    }
    if (spec.originalOut)
        *spec.originalOut = method_getImplementation(method);
    class_replaceMethod(target, selector, spec.replacement, method_getTypeEncoding(method));
    if (spec.hookedFlag)
        __atomic_store_n(spec.hookedFlag, YES, __ATOMIC_RELEASE);
    return YES;
}
