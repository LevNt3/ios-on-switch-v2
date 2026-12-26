// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>

CFDictionaryRef switch_appleid_downgrade_keychain_attributes(CFDictionaryRef attributes);
CFDictionaryRef switch_appleid_software_key_attributes(CFDictionaryRef attributes);
NSArray *switch_appleid_absinthe_requests(void);
BOOL switch_appleid_activate_keychain_classes(Class acdKeychain, Class acdKeychainManager, NSError **error);
BOOL switch_appleid_activate_bag_shim(Class bagShim, Class bagValueClass, Class failingBagValueClass, NSError **error);
BOOL switch_appleid_activate_fairplay_agent(Class userAgent, NSError **error);

#if SWITCH_APPLEID_TEST
void switch_appleid_reset_for_test(void);
#endif
