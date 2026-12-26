// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchMescal.h"
#import "kits/SwitchObjC/SwitchObjCABI.h"

#include <cassert>
#include <objc/runtime.h>

static NSData *g_signature;
static int g_session_calls;
static int g_mescal_calls;
static int g_fairplay_calls;
static int g_fairplay_session_calls;

NSData *switch_sap_client_sign(NSData *data, NSError **error)
{
    (void)data;
    if (!g_signature && error) {
        *error = [NSError errorWithDomain:@"SwitchMescalTests" code:1 userInfo:nil];
    }
    return g_signature;
}

@interface AMSPromise : NSObject
@property (nonatomic, strong) id result;
+ (id)promiseWithResult:(id)result;
@end

@implementation AMSPromise

+ (id)promiseWithResult:(id)result
{
    AMSPromise *promise = [[self alloc] init];
    promise.result = result;
    return promise;
}

@end

@interface AMSMescalSession : NSObject
@end

@implementation AMSMescalSession

- (id)signData:(id)data bag:(id)bag error:(NSError **)error
{
    (void)data;
    (void)bag;
    (void)error;
    ++g_session_calls;
    return [NSData dataWithBytes:"original" length:8];
}

- (id)signData:(id)data bag:(id)bag
{
    (void)data;
    (void)bag;
    ++g_session_calls;
    return [AMSPromise promiseWithResult:@"original"];
}

@end

@interface AMSMescal : NSObject
@end

@implementation AMSMescal

+ (id)signaturePromiseFromData:(id)data type:(NSInteger)type bag:(id)bag
{
    (void)data;
    (void)type;
    (void)bag;
    ++g_mescal_calls;
    return [AMSPromise promiseWithResult:@"original"];
}

@end

@interface AMSMescalFairPlay : NSObject
@end

@implementation AMSMescalFairPlay

- (id)initWithMescalType:(NSInteger)type logKey:(id)logKey error:(NSError **)error
{
    (void)type;
    (void)logKey;
    (void)error;
    return nil;
}

- (BOOL)isComplete
{
    return NO;
}

- (id)signData:(id)data error:(NSError **)error
{
    (void)data;
    (void)error;
    ++g_fairplay_calls;
    return [NSData dataWithBytes:"original" length:8];
}

@end

@protocol AMSBagProtocol
@end

@interface AMSMescalFairplaySession : NSObject
@end

@interface AMSMescalFairplaySession (SwiftDynamic)
- (void)signData:(NSData *)data
                  bag:(id<AMSBagProtocol>)bag
               logKey:(NSString *)logKey
    completionHandler:(void (^)(NSData *, NSError *))completionHandler;
@end

static void swift_fairplay_session_original(id self, SEL _cmd, NSData *data, id<AMSBagProtocol> bag, NSString *logKey,
                                            void (^completionHandler)(NSData *, NSError *))
{
    (void)self;
    (void)_cmd;
    (void)data;
    (void)bag;
    (void)logKey;
    ++g_fairplay_session_calls;
    completionHandler([NSData dataWithBytes:"original" length:8], nil);
}

@implementation AMSMescalFairplaySession
@end

static void test_swift_objc_type_encodings(void)
{
    static const char *const kSwiftSignArgs[] = {"@", ":", "@", "@", "@", "BLOCK"};
    const char *swiftEncoding = "v48@0:8@\"NSData\"16@\"<AMSBagProtocol>\"24@\"NSString\"32"
                                "@?<v@?@\"NSData\"@\"NSError\">40";
    assert(switch_objc_encoding_matches(swiftEncoding, "v", kSwiftSignArgs, 6, NULL, NULL));

    static const char *const kErrorPtrArgs[] = {"@", ":", "INT", "^@", "^@", "^@"};
    const char *errorPtrEncoding = "B48@0:8Q16^@\"NSData\"24^@\"NSData\"32^@\"NSError\"40";
    assert(switch_objc_encoding_matches(errorPtrEncoding, "BOOL", kErrorPtrArgs, 6, NULL, NULL));

    const char *nestedBlock = "v32@0:8@\"NSData\"16@?<v@?@?<v@?@\"<Proto>\">>24";
    static const char *const kNestedArgs[] = {"@", ":", "@", "BLOCK"};
    assert(switch_objc_encoding_matches(nestedBlock, "v", kNestedArgs, 4, NULL, NULL));

    assert(!switch_objc_encoding_matches(swiftEncoding, "@", kSwiftSignArgs, 6, NULL, NULL));
    assert(!switch_objc_encoding_matches(swiftEncoding, "v", kSwiftSignArgs, 5, NULL, NULL));
    assert(!switch_objc_encoding_matches("v24@0:8i16", "v", kNestedArgs, 3, NULL, NULL));

    // Register AMSMescalFairplaySession's selector with Swift's exact extended encoding so
    // activation exercises the real libobjc Method where method_getNumberOfArguments miscounts.
    assert(class_addMethod([AMSMescalFairplaySession class], sel_registerName("signData:bag:logKey:completionHandler:"),
                           (IMP)swift_fairplay_session_original, swiftEncoding));
}

static NSData *signature(void)
{
    return [NSData dataWithBytes:"signature" length:9];
}

int main(void)
{
    @autoreleasepool {
        test_swift_objc_type_encodings();
        NSError *error = nil;
        assert(switch_appleid_activate_mescal(&error));
        assert(error == nil);
        g_signature = signature();
        NSData *input = [NSData dataWithBytes:"input" length:5];
        AMSMescalSession *session = [[AMSMescalSession alloc] init];

        error = nil;
        assert([session signData:input bag:nil error:&error] == g_signature);
        assert(error == nil);
        assert(g_session_calls == 0);
        AMSPromise *promise = [session signData:input bag:nil];
        assert([promise isKindOfClass:AMSPromise.class]);
        assert(promise.result == g_signature);
        assert(g_session_calls == 0);

        promise = [AMSMescal signaturePromiseFromData:input type:1 bag:nil];
        assert(promise.result == g_signature);
        assert(g_mescal_calls == 0);

        AMSMescalFairPlay *fairplay = [[AMSMescalFairPlay alloc] initWithMescalType:1 logKey:nil error:&error];
        assert(fairplay != nil);
        assert(error == nil);
        assert(fairplay.isComplete);
        error = nil;
        assert([fairplay signData:input error:&error] == g_signature);
        assert(error == nil);
        assert(g_fairplay_calls == 0);

        __block id fairplaySessionResult = nil;
        AMSMescalFairplaySession *fairplaySession = [[AMSMescalFairplaySession alloc] init];
        [fairplaySession signData:input
                              bag:nil
                           logKey:nil
                completionHandler:^(id result, id resultError) {
                    assert(resultError == nil);
                    fairplaySessionResult = result;
                }];
        assert(fairplaySessionResult == g_signature);
        assert(g_fairplay_session_calls == 0);

        g_signature = nil;
        NSData *original = [session signData:input bag:nil error:nil];
        assert(original.length == 8);
        assert(g_session_calls == 1);
        promise = [AMSMescal signaturePromiseFromData:input type:1 bag:nil];
        assert([promise.result isEqual:@"original"]);
        assert(g_mescal_calls == 1);
        original = [fairplay signData:input error:nil];
        assert(original.length == 8);
        assert(g_fairplay_calls == 1);
        [fairplaySession signData:input
                              bag:nil
                           logKey:nil
                completionHandler:^(id result, id resultError) {
                    assert(resultError == nil);
                    fairplaySessionResult = result;
                }];
        assert([fairplaySessionResult length] == 8);
        assert(g_fairplay_session_calls == 1);

        NSString *iosUA = @"accountsd/1.0 iOS/27.2 model/iPad12,1 hwp/t8030 build/24B119 (5; dt:256) AMS/1";
        NSString *rewritten = switch_mescal_user_agent_for_signed_request(iosUA);
        assert([rewritten
            isEqualToString:@"accountsd/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1"]);
        assert([switch_mescal_user_agent_for_signed_request(rewritten) isEqualToString:rewritten]);
        assert([switch_mescal_user_agent_for_signed_request(nil)
            isEqualToString:@"accountsd/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1"]);

        NSMutableURLRequest *unsignedReq =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://bag.itunes.apple.com/bag.xml"]];
        [unsignedReq setValue:iosUA forHTTPHeaderField:@"User-Agent"];
        assert([[unsignedReq valueForHTTPHeaderField:@"User-Agent"] isEqualToString:iosUA]);

        NSMutableURLRequest *signedAfter =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://auth.itunes.apple.com/auth/v1/native"]];
        [signedAfter setValue:iosUA forHTTPHeaderField:@"User-Agent"];
        [signedAfter setValue:@"AAAA" forHTTPHeaderField:@"X-Apple-ActionSignature"];
        assert([[signedAfter valueForHTTPHeaderField:@"X-Apple-ActionSignature"] isEqualToString:@"AAAA"]);
        assert([[signedAfter valueForHTTPHeaderField:@"User-Agent"] isEqualToString:rewritten]);

        NSMutableURLRequest *signedBefore =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://buy.itunes.apple.com/buyProduct"]];
        [signedBefore setValue:@"BBBB" forHTTPHeaderField:@"x-apple-actionsignature"];
        [signedBefore setValue:@"appstored/1.0 iOS/27.2 model/iPad12,1 AMS/1" forHTTPHeaderField:@"User-Agent"];
        assert([[signedBefore valueForHTTPHeaderField:@"User-Agent"]
            isEqualToString:@"appstored/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1"]);

        NSMutableURLRequest *allSigned =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://auth.itunes.apple.com/auth/v1/native"]];
        allSigned.allHTTPHeaderFields = @{
            @"User-Agent" : iosUA,
            @"X-Apple-ActionSignature" : @"CCCC",
        };
        assert([[allSigned valueForHTTPHeaderField:@"User-Agent"] isEqualToString:rewritten]);
        NSMutableURLRequest *allUnsigned =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://amp-api.apps.apple.com/v1/catalog"]];
        allUnsigned.allHTTPHeaderFields = @{@"User-Agent" : iosUA};
        assert([[allUnsigned valueForHTTPHeaderField:@"User-Agent"] isEqualToString:iosUA]);

        NSMutableURLRequest *addedSig =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://auth.itunes.apple.com/auth/v1/native"]];
        [addedSig setValue:iosUA forHTTPHeaderField:@"User-Agent"];
        [addedSig addValue:@"DDDD" forHTTPHeaderField:@"X-Apple-ActionSignature"];
        assert([[addedSig valueForHTTPHeaderField:@"User-Agent"] isEqualToString:rewritten]);

        NSString *icUA = @"itunescloudd/1.0 iOS/27.2 model/iPad12,1 hwp/t8030 build/24B119";
        NSString *icRewritten = @"itunescloudd/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1";

        NSMutableURLRequest *musicStatus = [NSMutableURLRequest
            requestWithURL:[NSURL URLWithString:@"https://musicstatus.itunes.apple.com/v1/status"]];
        [musicStatus setValue:icUA forHTTPHeaderField:@"User-Agent"];
        [musicStatus setValue:@"itspod=42; mz_at_ssl-19116417685=tok; X-Dsid=19116417685" forHTTPHeaderField:@"Cookie"];
        assert([[musicStatus valueForHTTPHeaderField:@"User-Agent"] isEqualToString:icRewritten]);

        NSMutableURLRequest *cookieBeforeUA = [NSMutableURLRequest
            requestWithURL:[NSURL URLWithString:@"https://entitlements.itunes.apple.com/inApps/v1/subsEntitlements"]];
        [cookieBeforeUA setValue:@"mz_at0=weak-token" forHTTPHeaderField:@"cookie"];
        [cookieBeforeUA setValue:@"appstored/1.0 iOS/27.2 model/iPad12,1 AMS/1" forHTTPHeaderField:@"User-Agent"];
        assert([[cookieBeforeUA valueForHTTPHeaderField:@"User-Agent"]
            isEqualToString:@"appstored/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1"]);

        NSMutableURLRequest *amdReq = [NSMutableURLRequest
            requestWithURL:[NSURL URLWithString:@"https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/familyInfo"]];
        [amdReq setValue:icUA forHTTPHeaderField:@"User-Agent"];
        [amdReq setValue:@"OTP==" forHTTPHeaderField:@"X-Apple-AMD"];
        assert([[amdReq valueForHTTPHeaderField:@"User-Agent"] isEqualToString:icRewritten]);

        NSMutableURLRequest *tokenReq = [NSMutableURLRequest
            requestWithURL:[NSURL URLWithString:@"https://amp-api.media.apple.com/v1/engagement/us/engagement-data"]];
        tokenReq.allHTTPHeaderFields = @{
            @"User-Agent" : @"amsengagementd/1.0 iOS/27.2 model/iPad12,1 AMS/1",
            @"X-Token" : @"strong-token",
        };
        assert([[tokenReq valueForHTTPHeaderField:@"User-Agent"]
            isEqualToString:@"amsengagementd/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1"]);

        NSMutableURLRequest *emptyTokenCookie =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://bag.itunes.apple.com/bag.xml"]];
        [emptyTokenCookie setValue:iosUA forHTTPHeaderField:@"User-Agent"];
        [emptyTokenCookie setValue:@"mz_at0=; other_mz_at0=val; session=abc" forHTTPHeaderField:@"Cookie"];
        assert([[emptyTokenCookie valueForHTTPHeaderField:@"User-Agent"] isEqualToString:iosUA]);

        NSMutableURLRequest *addedCookieBeforeUA = [NSMutableURLRequest
            requestWithURL:[NSURL URLWithString:@"https://musicstatus.itunes.apple.com/v1/status"]];
        [addedCookieBeforeUA setValue:@"itspod=42" forHTTPHeaderField:@"Cookie"];
        [addedCookieBeforeUA addValue:@"mz_at_ssl=tok" forHTTPHeaderField:@"Cookie"];
        [addedCookieBeforeUA setValue:icUA forHTTPHeaderField:@"User-Agent"];
        assert([[addedCookieBeforeUA valueForHTTPHeaderField:@"User-Agent"] isEqualToString:icRewritten]);

        NSMutableURLRequest *nonAppleHost =
            [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://example.com/api"]];
        [nonAppleHost setValue:iosUA forHTTPHeaderField:@"User-Agent"];
        [nonAppleHost setValue:@"mz_at0=tok" forHTTPHeaderField:@"Cookie"];
        assert([[nonAppleHost valueForHTTPHeaderField:@"User-Agent"] isEqualToString:iosUA]);
    }
    return 0;
}
