// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

BOOL switch_activation_forced_answer(CFStringRef key, int *value);
CFTypeRef switch_activation_copy_answer(CFStringRef key, BOOL active, CFTypeRef (*fallback)(CFStringRef));
BOOL switch_activation_activate_class(Class deviceType, NSError **error);
BOOL switch_activation_activate_gestalt_class(Class gestaltClass, NSError **error);
BOOL switch_activation_activate(NSError **error);

#if SWITCH_APPLEID_TEST
void switch_activation_reset_for_test(void);
#endif
