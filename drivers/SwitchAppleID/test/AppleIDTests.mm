// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchAppleID.h"

#import <Security/Security.h>
#include <cassert>

static int g_fairplay_calls;
static int g_super_bag_calls;
static NSDictionary *g_last_acd_add_options;
static NSDictionary *g_last_acd_update_values;
static NSDictionary *g_last_acd_update_options;
static NSString *g_last_mgr_add_accessibility;
static BOOL g_last_mgr_add_touch_id = YES;
static NSString *g_last_mgr_set_accessibility;
static BOOL g_last_mgr_set_touch_id = YES;
static NSDictionary *g_last_mgr_set_options;

@interface SwitchAppleIDFixtureBagValue : NSObject
@property (nonatomic, copy) NSString *key;
@property (nonatomic, strong) id value;
@property (nonatomic, assign) NSUInteger valueType;
+ (id)frozenBagValueWithKey:(id)key value:(id)value valueType:(NSUInteger)valueType;
@end

@implementation SwitchAppleIDFixtureBagValue

+ (id)frozenBagValueWithKey:(id)key value:(id)value valueType:(NSUInteger)valueType
{
    SwitchAppleIDFixtureBagValue *entry = [[SwitchAppleIDFixtureBagValue alloc] init];
    entry.key = key;
    entry.value = value;
    entry.valueType = valueType;
    return entry;
}

@end

@interface SwitchAppleIDFixtureFailingBagValue : SwitchAppleIDFixtureBagValue
@end

@implementation SwitchAppleIDFixtureFailingBagValue
@end

@interface SwitchAppleIDFixtureBadBagValue : NSObject
+ (int)frozenBagValueWithKey:(id)key value:(id)value valueType:(NSUInteger)valueType;
@end

@implementation SwitchAppleIDFixtureBadBagValue

+ (int)frozenBagValueWithKey:(id)key value:(id)value valueType:(NSUInteger)valueType
{
    (void)key;
    (void)value;
    (void)valueType;
    return 7;
}

@end

@interface SwitchAppleIDFixtureBag : NSObject
@property (nonatomic, copy) NSDictionary *values;
- (id)arrayForKey:(id)key;
- (id)_bagValueForKey:(id)key valueType:(NSUInteger)valueType;
@end

@implementation SwitchAppleIDFixtureBag

- (id)arrayForKey:(id)key
{
    return self.values[key];
}

- (id)_bagValueForKey:(id)key valueType:(NSUInteger)valueType
{
    (void)valueType;
    return self.values[key];
}

@end

@interface SwitchAppleIDFixtureBadBag : NSObject
- (void)arrayForKey:(int)key;
@end

@implementation SwitchAppleIDFixtureBadBag

- (void)arrayForKey:(int)key
{
    (void)key;
}

@end

@interface SwitchAppleIDFixtureBaseBag : NSObject
- (id)arrayForKey:(id)key;
@end

@implementation SwitchAppleIDFixtureBaseBag

- (id)arrayForKey:(id)key
{
    (void)key;
    ++g_super_bag_calls;
    return nil;
}

@end

@interface SwitchAppleIDFixtureDerivedBag : SwitchAppleIDFixtureBaseBag
@end

@implementation SwitchAppleIDFixtureDerivedBag
@end

@interface SwitchAppleIDFixtureAgent : NSObject
- (NSString *)_sharedComponentFairPlayDeviceType;
@end

@implementation SwitchAppleIDFixtureAgent

- (NSString *)_sharedComponentFairPlayDeviceType
{
    ++g_fairplay_calls;
    return @"fp-device";
}

@end

@interface SwitchAppleIDFixtureBadAgent : NSObject
- (int)_sharedComponentFairPlayDeviceType;
@end

@implementation SwitchAppleIDFixtureBadAgent

- (int)_sharedComponentFairPlayDeviceType
{
    return 42;
}

@end

@interface SwitchAppleIDFixtureACDKeychain : NSObject
+ (void)addItemWithServiceName:(id)service
                      username:(id)username
                   accessGroup:(id)group
                  passwordData:(id)data
                       options:(id)options
                         error:(NSError **)error;
+ (void)updateItemForServiceName:(id)service
                        username:(id)username
                     accessGroup:(id)group
                       newValues:(id)values
                         options:(id)options
                           error:(NSError **)error;
@end

@implementation SwitchAppleIDFixtureACDKeychain

+ (void)addItemWithServiceName:(id)service
                      username:(id)username
                   accessGroup:(id)group
                  passwordData:(id)data
                       options:(id)options
                         error:(NSError **)error
{
    (void)service;
    (void)username;
    (void)group;
    (void)data;
    (void)error;
    g_last_acd_add_options = options;
}

+ (void)updateItemForServiceName:(id)service
                        username:(id)username
                     accessGroup:(id)group
                       newValues:(id)values
                         options:(id)options
                           error:(NSError **)error
{
    (void)service;
    (void)username;
    (void)group;
    (void)error;
    g_last_acd_update_values = values;
    g_last_acd_update_options = options;
}

@end

@interface SwitchAppleIDFixtureBadACDKeychain : NSObject
+ (int)addItemWithServiceName:(id)service
                     username:(id)username
                  accessGroup:(id)group
                 passwordData:(id)data
                      options:(id)options
                        error:(NSError **)error;
@end

@implementation SwitchAppleIDFixtureBadACDKeychain

+ (int)addItemWithServiceName:(id)service
                     username:(id)username
                  accessGroup:(id)group
                 passwordData:(id)data
                      options:(id)options
                        error:(NSError **)error
{
    (void)service;
    (void)username;
    (void)group;
    (void)data;
    (void)options;
    (void)error;
    return 9;
}

@end

@interface SwitchAppleIDFixtureACDManager : NSObject
+ (void)_keychainLock_addItem:(id)item
               forServiceName:(id)service
                     username:(id)username
                  accessGroup:(id)group
                accessibility:(id)accessibility
                     syncable:(BOOL)syncable
              requiresTouchID:(BOOL)requiresTouchID
                        error:(NSError **)error;
+ (void)_setItem:(id)item
     forServiceName:(id)service
           username:(id)username
        accessGroup:(id)group
      accessibility:(id)accessibility
           syncable:(BOOL)syncable
    requiresTouchID:(BOOL)requiresTouchID
            options:(id)options
              error:(NSError **)error;
@end

@implementation SwitchAppleIDFixtureACDManager

+ (void)_keychainLock_addItem:(id)item
               forServiceName:(id)service
                     username:(id)username
                  accessGroup:(id)group
                accessibility:(id)accessibility
                     syncable:(BOOL)syncable
              requiresTouchID:(BOOL)requiresTouchID
                        error:(NSError **)error
{
    (void)item;
    (void)service;
    (void)username;
    (void)group;
    (void)syncable;
    (void)error;
    g_last_mgr_add_accessibility = accessibility;
    g_last_mgr_add_touch_id = requiresTouchID;
}

+ (void)_setItem:(id)item
     forServiceName:(id)service
           username:(id)username
        accessGroup:(id)group
      accessibility:(id)accessibility
           syncable:(BOOL)syncable
    requiresTouchID:(BOOL)requiresTouchID
            options:(id)options
              error:(NSError **)error
{
    (void)item;
    (void)service;
    (void)username;
    (void)group;
    (void)syncable;
    (void)error;
    g_last_mgr_set_accessibility = accessibility;
    g_last_mgr_set_touch_id = requiresTouchID;
    g_last_mgr_set_options = options;
}

@end

static void test_keychain_downgrade(void)
{
    assert(switch_appleid_downgrade_keychain_attributes(NULL) == NULL);

    NSDictionary *ordinary = @{
        (__bridge id)kSecAttrService : @"com.apple.gs.test",
        (__bridge id)kSecAttrAccessible : (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    assert(switch_appleid_downgrade_keychain_attributes((__bridge CFDictionaryRef)ordinary) == NULL);

    NSDictionary *akpu = @{
        (__bridge id)kSecAttrService : @"com.apple.gs.icloud.storage.buy",
        (__bridge id)kSecAttrAccessible : (__bridge id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly,
    };
    CFDictionaryRef fixed = switch_appleid_downgrade_keychain_attributes((__bridge CFDictionaryRef)akpu);
    assert(fixed != NULL);
    NSDictionary *fixedDict = (__bridge_transfer NSDictionary *)fixed;
    assert([fixedDict[(__bridge id)kSecAttrService] isEqualToString:@"com.apple.gs.icloud.storage.buy"]);
    assert([fixedDict[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);

    SecAccessControlRef acl =
        SecAccessControlCreateWithFlags(kCFAllocatorDefault, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, 0, NULL);
    assert(acl != NULL);
    NSDictionary *withAcl = @{
        (__bridge id)kSecAttrService : @"com.apple.gs.icloud.storage.buy",
        (__bridge id)kSecAttrAccessControl : (__bridge_transfer id)acl,
    };
    fixed = switch_appleid_downgrade_keychain_attributes((__bridge CFDictionaryRef)withAcl);
    assert(fixed != NULL);
    fixedDict = (__bridge_transfer NSDictionary *)fixed;
    assert(fixedDict[(__bridge id)kSecAttrAccessControl] == nil);
    assert([fixedDict[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);

    NSDictionary *sepKey = @{
        (__bridge id)kSecAttrKeyType : (__bridge id)kSecAttrKeyTypeECSECPrimeRandom,
        (__bridge id)kSecAttrTokenID : (__bridge id)kSecAttrTokenIDSecureEnclave,
        (__bridge id)kSecAttrAccessible : (__bridge id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly,
    };
    CFDictionaryRef software = switch_appleid_software_key_attributes((__bridge CFDictionaryRef)sepKey);
    assert(software != NULL);
    NSDictionary *softwareDict = (__bridge_transfer NSDictionary *)software;
    assert(softwareDict[(__bridge id)kSecAttrTokenID] == nil);
    assert([softwareDict[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);
    assert([softwareDict[(__bridge id)kSecAttrKeyType] isEqual:(__bridge id)kSecAttrKeyTypeECSECPrimeRandom]);
    assert(switch_appleid_software_key_attributes((__bridge CFDictionaryRef)ordinary) == NULL);

    SecAccessControlRef sepACL = SecAccessControlCreateWithFlags(
        kCFAllocatorDefault, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, kSecAccessControlPrivateKeyUsage, NULL);
    assert(sepACL != NULL);
    NSDictionary *nestedSEPKey = @{
        (__bridge id)kSecAttrKeyType : (__bridge id)kSecAttrKeyTypeECSECPrimeRandom,
        (__bridge id)kSecAttrKeySizeInBits : @256,
        (__bridge id)kSecPrivateKeyAttrs : @{
            (__bridge id)kSecAttrAccessControl : (__bridge_transfer id)sepACL,
            (__bridge id)kSecAttrIsPermanent : @NO,
        },
    };
    CFDictionaryRef nestedSoftware = switch_appleid_software_key_attributes((__bridge CFDictionaryRef)nestedSEPKey);
    assert(nestedSoftware != NULL);
    NSDictionary *nestedSoftwareDict = (__bridge_transfer NSDictionary *)nestedSoftware;
    NSDictionary *privateAttributes = nestedSoftwareDict[(__bridge id)kSecPrivateKeyAttrs];
    assert(privateAttributes[(__bridge id)kSecAttrAccessControl] == nil);
    assert(privateAttributes[(__bridge id)kSecAttrIsPermanent] != nil);

    NSError *error = nil;
    assert(!switch_appleid_activate_keychain_classes([SwitchAppleIDFixtureBadACDKeychain class], Nil, &error));
    assert(error != nil);

    switch_appleid_reset_for_test();
    error = nil;
    assert(switch_appleid_activate_keychain_classes([SwitchAppleIDFixtureACDKeychain class],
                                                    [SwitchAppleIDFixtureACDManager class], &error));
    assert(error == nil);

    SecAccessControlRef acl2 =
        SecAccessControlCreateWithFlags(kCFAllocatorDefault, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, 0, NULL);
    NSDictionary *addOpts = @{(__bridge id)kSecAttrAccessControl : (__bridge_transfer id)acl2};
    [SwitchAppleIDFixtureACDKeychain addItemWithServiceName:@"svc"
                                                   username:@"user"
                                                accessGroup:@"grp"
                                               passwordData:[NSData data]
                                                    options:addOpts
                                                      error:&error];
    assert(g_last_acd_add_options[(__bridge id)kSecAttrAccessControl] == nil);
    assert([g_last_acd_add_options[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);

    [SwitchAppleIDFixtureACDKeychain updateItemForServiceName:@"svc"
                                                     username:@"user"
                                                  accessGroup:@"grp"
                                                    newValues:akpu
                                                      options:akpu
                                                        error:&error];
    assert([g_last_acd_update_values[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);
    assert([g_last_acd_update_options[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);

    [SwitchAppleIDFixtureACDManager _keychainLock_addItem:@"tok"
                                           forServiceName:@"svc"
                                                 username:@"user"
                                              accessGroup:@"grp"
                                            accessibility:(__bridge id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly
                                                 syncable:NO
                                          requiresTouchID:YES
                                                    error:&error];
    assert([g_last_mgr_add_accessibility isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);
    assert(g_last_mgr_add_touch_id == NO);

    [SwitchAppleIDFixtureACDManager _setItem:@"tok"
                              forServiceName:@"svc"
                                    username:@"user"
                                 accessGroup:@"grp"
                               accessibility:(__bridge id)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly
                                    syncable:NO
                             requiresTouchID:YES
                                     options:akpu
                                       error:&error];
    assert([g_last_mgr_set_accessibility isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);
    assert(g_last_mgr_set_touch_id == NO);
    assert([g_last_mgr_set_options[(__bridge id)kSecAttrAccessible]
        isEqual:(__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]);
}

static void test_bag_and_fairplay_hooks(void)
{
    NSArray *rules = switch_appleid_absinthe_requests();
    assert(rules != nil && rules.count == 11);

    switch_appleid_reset_for_test();
    NSError *error = nil;
    assert(switch_appleid_activate_bag_shim([SwitchAppleIDFixtureDerivedBag class],
                                            [SwitchAppleIDFixtureBagValue class],
                                            [SwitchAppleIDFixtureFailingBagValue class], &error));
    assert(error == nil);
    SwitchAppleIDFixtureBaseBag *baseBag = [[SwitchAppleIDFixtureBaseBag alloc] init];
    assert([baseBag arrayForKey:@"absinthe-requests"] == nil);
    assert(g_super_bag_calls == 1);

    switch_appleid_reset_for_test();
    error = nil;
    assert(!switch_appleid_activate_bag_shim([SwitchAppleIDFixtureBag class], [SwitchAppleIDFixtureBadBagValue class],
                                             [SwitchAppleIDFixtureFailingBagValue class], &error));
    assert(error != nil);

    switch_appleid_reset_for_test();
    error = nil;
    assert(!switch_appleid_activate_bag_shim([SwitchAppleIDFixtureBadBag class], [SwitchAppleIDFixtureBagValue class],
                                             [SwitchAppleIDFixtureFailingBagValue class], &error));
    assert(error != nil);

    switch_appleid_reset_for_test();
    error = nil;
    assert(switch_appleid_activate_bag_shim([SwitchAppleIDFixtureBag class], [SwitchAppleIDFixtureBagValue class],
                                            [SwitchAppleIDFixtureFailingBagValue class], &error));
    assert(error == nil);

    SwitchAppleIDFixtureBag *bag = [[SwitchAppleIDFixtureBag alloc] init];
    SwitchAppleIDFixtureBagValue *kept = [SwitchAppleIDFixtureBagValue frozenBagValueWithKey:@"other"
                                                                                       value:@[ @"kept" ]
                                                                                   valueType:0];
    SwitchAppleIDFixtureFailingBagValue *failing = [[SwitchAppleIDFixtureFailingBagValue alloc] init];
    bag.values = @{@"other" : kept};

    SwitchAppleIDFixtureBagValue *synthesized = [bag arrayForKey:@"absinthe-requests"];
    assert([synthesized isKindOfClass:SwitchAppleIDFixtureBagValue.class]);
    assert([synthesized.key isEqualToString:@"absinthe-requests"]);
    assert([synthesized.value isEqualToArray:rules]);
    assert(synthesized.valueType == 0);

    synthesized = [bag _bagValueForKey:@"absinthe-requests" valueType:0];
    assert([synthesized isKindOfClass:SwitchAppleIDFixtureBagValue.class]);
    assert([synthesized.value isEqualToArray:rules]);
    assert([bag _bagValueForKey:@"absinthe-requests" valueType:5] == nil);

    bag.values = @{@"absinthe-requests" : failing, @"other" : kept};
    synthesized = [bag arrayForKey:@"absinthe-requests"];
    assert([synthesized isKindOfClass:SwitchAppleIDFixtureBagValue.class]);
    assert(![synthesized isKindOfClass:SwitchAppleIDFixtureFailingBagValue.class]);
    assert([synthesized.value isEqualToArray:rules]);
    assert([bag arrayForKey:@"other"] == kept);
    assert([bag arrayForKey:@"missing"] == nil);

    SwitchAppleIDFixtureBagValue *serverProvided =
        [SwitchAppleIDFixtureBagValue frozenBagValueWithKey:@"absinthe-requests"
                                                      value:@[ @"server-provided" ]
                                                  valueType:0];
    bag.values = @{@"absinthe-requests" : serverProvided};
    assert([bag arrayForKey:@"absinthe-requests"] == serverProvided);
    assert([bag _bagValueForKey:@"absinthe-requests" valueType:0] == serverProvided);

    switch_appleid_reset_for_test();
    error = nil;
    assert(!switch_appleid_activate_fairplay_agent([SwitchAppleIDFixtureBadAgent class], &error));
    assert(error != nil);
    SwitchAppleIDFixtureBadAgent *badAgent = [[SwitchAppleIDFixtureBadAgent alloc] init];
    assert([badAgent _sharedComponentFairPlayDeviceType] == 42);

    switch_appleid_reset_for_test();
    error = nil;
    assert(switch_appleid_activate_fairplay_agent([SwitchAppleIDFixtureAgent class], &error));
    assert(error == nil);
    SwitchAppleIDFixtureAgent *agent = [[SwitchAppleIDFixtureAgent alloc] init];
    assert([agent _sharedComponentFairPlayDeviceType] == nil);
    assert(g_fairplay_calls == 0);
}

int main(void)
{
    @autoreleasepool {
        test_keychain_downgrade();
        test_bag_and_fairplay_hooks();
    }
    return 0;
}
