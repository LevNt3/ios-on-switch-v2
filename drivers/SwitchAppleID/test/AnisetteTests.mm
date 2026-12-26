// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchAnisette.h"

#include <cassert>
#include <stdint.h>

static NSDictionary<NSString *, NSData *> *g_anisette;
static int g_sap_calls;
static int g_original_calls;
static long long g_last_original_type;
static int g_erase_calls;
static int g_provision_start_calls;
static int g_provision_finish_calls;
static uint32_t g_last_finish_session;
static NSData *g_last_setting_info;
static NSData *g_last_transport_key;
static NSData *g_last_keybag;

NSDictionary<NSString *, NSData *> *switch_sap_client_anisette(unsigned long type, NSError **error)
{
    (void)type;
    ++g_sap_calls;
    if (!g_anisette && error)
        *error = [NSError errorWithDomain:@"SwitchAnisetteTests" code:1 userInfo:nil];
    return g_anisette;
}

NSData *switch_sap_client_store_provision_start(NSData *spim, uint32_t *sessionID, NSError **error)
{
    (void)error;
    ++g_provision_start_calls;
    if (sessionID)
        *sessionID = 77;
    NSMutableData *out = [NSMutableData dataWithBytes:"cpim:" length:5];
    [out appendData:spim];
    return out;
}

BOOL switch_sap_client_store_provision_finish(uint32_t sessionID, NSData *settingInfo, NSData *transportKey,
                                              NSData *keyBag, NSError **error)
{
    (void)error;
    ++g_provision_finish_calls;
    g_last_finish_session = sessionID;
    g_last_setting_info = settingInfo;
    g_last_transport_key = transportKey;
    g_last_keybag = keyBag;
    return YES;
}

BOOL switch_sap_client_store_erase(NSError **error)
{
    (void)error;
    ++g_erase_calls;
    return YES;
}

@interface AMSURLAction : NSObject
@property (nonatomic, copy) NSString *reason;
@property (nonatomic, copy) NSString *retryIdentifier;
+ (instancetype)retryAction;
@end

@implementation AMSURLAction

+ (instancetype)retryAction
{
    return [AMSURLAction new];
}

@end

@interface AMSURLResult : NSObject
@property (nonatomic, strong) id object;
@end

@implementation AMSURLResult
@end

@interface AMSAnisette : NSObject
+ (NSDictionary *)_headersForRequest:(id)request account:(id)account type:(long long)type;
+ (id)_eraseProvisioningForType:(long long)type account:(id)account;
@end

@implementation AMSAnisette

+ (NSDictionary *)_headersForRequest:(id)request account:(id)account type:(long long)type
{
    (void)request;
    (void)account;
    ++g_original_calls;
    g_last_original_type = type;
    if (type == 1)
        return @{@"X-Apple-MD" : @"native-md", @"X-Apple-MD-M" : @"native-mdm"};
    return nil;
}

+ (id)_eraseProvisioningForType:(long long)type account:(id)account
{
    (void)account;
    ++g_original_calls;
    g_last_original_type = type;
    return @"native-erase";
}

@end

@interface AMSAnisetteProvisionTask : NSObject
@property (nonatomic) long long type;
@property (nonatomic, strong) NSData *data;
- (NSData *)_startProvisioningWithOutputSessionID:(uint32_t *)sessionID error:(NSError **)error;
- (BOOL)_processFinishProvisioningResult:(id)result sessionID:(uint32_t)sessionID error:(NSError **)error;
@end

@implementation AMSAnisetteProvisionTask

- (NSData *)_startProvisioningWithOutputSessionID:(uint32_t *)sessionID error:(NSError **)error
{
    (void)error;
    ++g_original_calls;
    g_last_original_type = self.type;
    if (sessionID)
        *sessionID = 9;
    return [NSData dataWithBytes:"native-cpim" length:11];
}

- (BOOL)_processFinishProvisioningResult:(id)result sessionID:(uint32_t)sessionID error:(NSError **)error
{
    (void)result;
    (void)sessionID;
    (void)error;
    ++g_original_calls;
    g_last_original_type = self.type;
    return YES;
}

@end

int main(void)
{
    @autoreleasepool {
        NSError *error = nil;
        assert(switch_appleid_activate_anisette(&error));
        assert(error == nil);

        NSData *otp = [NSData dataWithBytes:"otp-bytes" length:9];
        NSData *mid = [NSData dataWithBytes:"mid-bytes" length:9];
        g_anisette = @{@"otp" : otp, @"mid" : mid};

        NSDictionary *storeHeaders = [AMSAnisette _headersForRequest:nil account:nil type:2];
        assert(g_sap_calls == 1);
        assert(g_original_calls == 0);
        assert([storeHeaders[@"X-Apple-AMD"] isEqualToString:[otp base64EncodedStringWithOptions:0]]);
        assert([storeHeaders[@"X-Apple-AMD-M"] isEqualToString:[mid base64EncodedStringWithOptions:0]]);
        assert(storeHeaders.count == 2);

        NSDictionary *accountHeaders = [AMSAnisette _headersForRequest:nil account:nil type:1];
        assert(g_sap_calls == 1);
        assert(g_original_calls == 1);
        assert(g_last_original_type == 1);
        assert([accountHeaders[@"X-Apple-MD"] isEqualToString:@"native-md"]);

        NSDictionary *noneHeaders = [AMSAnisette _headersForRequest:nil account:nil type:0];
        assert(g_sap_calls == 1);
        assert(g_original_calls == 2);
        assert(g_last_original_type == 0);
        assert(noneHeaders == nil);

        g_anisette = nil;
        NSDictionary *fallback = [AMSAnisette _headersForRequest:nil account:nil type:2];
        assert(g_sap_calls == 2);
        assert(g_original_calls == 3);
        assert(g_last_original_type == 2);
        assert(fallback == nil);

        AMSURLAction *eraseAction = [AMSAnisette _eraseProvisioningForType:2 account:nil];
        assert(g_erase_calls == 1);
        assert([eraseAction isKindOfClass:AMSURLAction.class]);
        assert([eraseAction.reason isEqualToString:@"anisette-RP"]);
        assert([eraseAction.retryIdentifier isEqualToString:@"anisette-RP"]);
        assert([[AMSAnisette _eraseProvisioningForType:1 account:nil] isEqual:@"native-erase"]);
        assert(g_erase_calls == 1);

        AMSAnisetteProvisionTask *storeTask = [AMSAnisetteProvisionTask new];
        storeTask.type = 2;
        storeTask.data = [NSData dataWithBytes:"spim!" length:5];
        uint32_t sessionID = 0;
        NSData *cpim = [storeTask _startProvisioningWithOutputSessionID:&sessionID error:&error];
        assert(error == nil && sessionID == 77);
        assert(g_provision_start_calls == 1);
        assert([cpim isEqualToData:[NSData dataWithBytes:"cpim:spim!" length:10]]);

        AMSURLResult *finishResult = [AMSURLResult new];
        finishResult.object = @{
            @"settingInfo" : [[NSData dataWithBytes:"set" length:3] base64EncodedStringWithOptions:0],
            @"transportKey" : [[NSData dataWithBytes:"key" length:3] base64EncodedStringWithOptions:0],
            @"keybag" : [NSData dataWithBytes:"bag" length:3],
        };
        assert([storeTask _processFinishProvisioningResult:finishResult sessionID:sessionID error:&error]);
        assert(error == nil && g_provision_finish_calls == 1 && g_last_finish_session == 77);
        assert([g_last_setting_info isEqualToData:[NSData dataWithBytes:"set" length:3]]);
        assert([g_last_transport_key isEqualToData:[NSData dataWithBytes:"key" length:3]]);
        assert([g_last_keybag isEqualToData:[NSData dataWithBytes:"bag" length:3]]);

        AMSAnisetteProvisionTask *accountTask = [AMSAnisetteProvisionTask new];
        accountTask.type = 1;
        uint32_t nativeSession = 0;
        NSData *nativeCpim = [accountTask _startProvisioningWithOutputSessionID:&nativeSession error:&error];
        assert(nativeSession == 9 && g_provision_start_calls == 1);
        assert([nativeCpim isEqualToData:[NSData dataWithBytes:"native-cpim" length:11]]);

        switch_anisette_reset_for_test();
    }
    return 0;
}
