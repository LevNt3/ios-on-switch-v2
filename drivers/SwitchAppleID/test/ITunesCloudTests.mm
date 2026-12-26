// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchITunesCloud.h"

#include <cassert>
#include <dispatch/dispatch.h>
#include <stdint.h>

static NSDictionary<NSString *, NSData *> *g_anisette;
static NSData *g_signature;
static int g_sap_anisette_calls;
static int g_sap_sign_calls;
static int g_orig_adi_calls;
static int g_orig_sap_calls;
static unsigned long long g_last_orig_account_id;

NSDictionary<NSString *, NSData *> *switch_sap_client_anisette(unsigned long type, NSError **error)
{
    assert(type == 2);
    ++g_sap_anisette_calls;
    if (!g_anisette && error)
        *error = [NSError errorWithDomain:@"SwitchITunesCloudTests" code:1 userInfo:nil];
    return g_anisette;
}

NSData *switch_sap_client_sign(NSData *data, NSError **error)
{
    (void)data;
    ++g_sap_sign_calls;
    if (!g_signature && error)
        *error = [NSError errorWithDomain:@"SwitchITunesCloudTests" code:2 userInfo:nil];
    return g_signature;
}

@interface ICADIUtilities : NSObject
+ (BOOL)generateMachineDataForAccountID:(unsigned long long)accountID
                 returningMachineIDData:(NSData **)midOut
                                otpData:(NSData **)otpOut
                                  error:(NSError **)error;
@end

@implementation ICADIUtilities

+ (BOOL)generateMachineDataForAccountID:(unsigned long long)accountID
                 returningMachineIDData:(NSData **)midOut
                                otpData:(NSData **)otpOut
                                  error:(NSError **)error
{
    ++g_orig_adi_calls;
    g_last_orig_account_id = accountID;
    if (accountID == 12345ULL) {
        if (midOut)
            *midOut = [NSData dataWithBytes:"orig-mid" length:8];
        if (otpOut)
            *otpOut = [NSData dataWithBytes:"orig-otp" length:8];
        return YES;
    }
    if (error)
        *error = [NSError errorWithDomain:@"ICFairPlayError" code:-45061 userInfo:nil];
    return NO;
}

@end

@interface ICSAPSession : NSObject
- (void)signData:(NSData *)data withCompletionHandler:(void (^)(NSData *, NSError *))handler;
@end

@implementation ICSAPSession

- (void)signData:(NSData *)data withCompletionHandler:(void (^)(NSData *, NSError *))handler
{
    (void)data;
    ++g_orig_sap_calls;
    if (handler)
        handler([NSData dataWithBytes:"orig-sig" length:8], nil);
}

@end

int main(void)
{
    @autoreleasepool {
        NSError *error = nil;
        assert(switch_appleid_activate_itunescloud(&error));
        assert(error == nil);

        NSData *mid = [NSData dataWithBytes:"mid-data" length:8];
        NSData *otp = [NSData dataWithBytes:"otp-data" length:8];
        g_anisette = @{@"mid" : mid, @"otp" : otp};

        NSData *gotMid = nil;
        NSData *gotOtp = nil;
        error = [NSError errorWithDomain:@"stale" code:9 userInfo:nil];
        assert([ICADIUtilities generateMachineDataForAccountID:UINT64_MAX
                                        returningMachineIDData:&gotMid
                                                       otpData:&gotOtp
                                                         error:&error]);
        assert(g_sap_anisette_calls == 1);
        assert(g_orig_adi_calls == 0);
        assert([gotMid isEqualToData:mid]);
        assert([gotOtp isEqualToData:otp]);
        assert(error == nil);

        gotMid = nil;
        gotOtp = nil;
        assert([ICADIUtilities generateMachineDataForAccountID:12345ULL
                                        returningMachineIDData:&gotMid
                                                       otpData:&gotOtp
                                                         error:&error]);
        assert(g_sap_anisette_calls == 1);
        assert(g_orig_adi_calls == 1);
        assert(g_last_orig_account_id == 12345ULL);
        assert([gotMid isEqualToData:[NSData dataWithBytes:"orig-mid" length:8]]);

        g_anisette = nil;
        error = nil;
        assert(![ICADIUtilities generateMachineDataForAccountID:UINT64_MAX
                                         returningMachineIDData:&gotMid
                                                        otpData:&gotOtp
                                                          error:&error]);
        assert(g_sap_anisette_calls == 2);
        assert(g_orig_adi_calls == 2);
        assert(error.code == -45061);

        ICSAPSession *sap = [[ICSAPSession alloc] init];
        NSData *payload = [NSData dataWithBytes:"body" length:4];
        g_signature = [NSData dataWithBytes:"sap-sig" length:7];

        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSData *signedOut = nil;
        __block NSError *signedErr = nil;
        [sap signData:payload
            withCompletionHandler:^(NSData *sig, NSError *err) {
                signedOut = sig;
                signedErr = err;
                dispatch_semaphore_signal(done);
            }];
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(g_sap_sign_calls == 1);
        assert(g_orig_sap_calls == 0);
        assert([signedOut isEqualToData:g_signature]);
        assert(signedErr == nil);

        g_signature = nil;
        signedOut = nil;
        [sap signData:payload
            withCompletionHandler:^(NSData *sig, NSError *err) {
                signedOut = sig;
                signedErr = err;
                dispatch_semaphore_signal(done);
            }];
        assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(g_sap_sign_calls == 2);
        assert(g_orig_sap_calls == 1);
        assert([signedOut isEqualToData:[NSData dataWithBytes:"orig-sig" length:8]]);
        assert(signedErr == nil);

        switch_itunescloud_reset_for_test();
    }
    return 0;
}
