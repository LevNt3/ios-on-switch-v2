// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchPushToken.h"

#include <cassert>
#include <dispatch/dispatch.h>

static int g_original_token_calls;
static int g_original_delegate_calls;

@interface SwitchFakeAPSConnection : NSObject
@property (nonatomic, copy) NSData *publicToken;
@end

@implementation SwitchFakeAPSConnection
@end

@interface AKAppleIDPushHelperService : NSObject {
    SwitchFakeAPSConnection *_apsConnection;
    dispatch_queue_t _pushServiceQueue;
}
- (instancetype)initWithConnection:(SwitchFakeAPSConnection *)connection queue:(dispatch_queue_t)queue;
- (NSData *)_publicAPSToken;
- (void)connection:(id)connection didReceivePublicToken:(NSData *)token;
@end

@implementation AKAppleIDPushHelperService

- (instancetype)initWithConnection:(SwitchFakeAPSConnection *)connection queue:(dispatch_queue_t)queue
{
    self = [super init];
    if (self) {
        _apsConnection = connection;
        _pushServiceQueue = queue;
    }
    return self;
}

- (NSData *)_publicAPSToken
{
    ++g_original_token_calls;
    __block NSData *token = nil;
    if (_pushServiceQueue) {
        dispatch_sync(_pushServiceQueue, ^{
            token = _apsConnection.publicToken;
        });
    } else {
        token = _apsConnection.publicToken;
    }
    return token ?: [NSData dataWithBytes:"blocked-30s" length:11];
}

- (void)connection:(id)connection didReceivePublicToken:(NSData *)token
{
    (void)connection;
    ++g_original_delegate_calls;
    _apsConnection.publicToken = token;
}

@end

int main(void)
{
    @autoreleasepool {
        NSError *error = nil;
        assert(switch_appleid_activate_push_token(&error));
        assert(error == nil);

        SwitchFakeAPSConnection *conn = [[SwitchFakeAPSConnection alloc] init];
        dispatch_queue_t queue = dispatch_queue_create("com.brunostjohn.switch.test.push", DISPATCH_QUEUE_SERIAL);
        AKAppleIDPushHelperService *service = [[AKAppleIDPushHelperService alloc] initWithConnection:conn queue:queue];

        assert([service _publicAPSToken] == nil);
        assert(g_original_token_calls == 0);

        conn.publicToken = [NSData data];
        assert([service _publicAPSToken] == nil);
        assert(g_original_token_calls == 0);

        NSData *realToken = [NSData dataWithBytes:"apns-token" length:10];
        conn.publicToken = realToken;
        assert([[service _publicAPSToken] isEqualToData:realToken]);
        assert(g_original_token_calls == 1);

        conn.publicToken = nil;
        NSData *pushedToken = [NSData dataWithBytes:"pushed-tok" length:10];
        [service connection:conn didReceivePublicToken:pushedToken];
        assert(g_original_delegate_calls == 1);
        assert([[service _publicAPSToken] isEqualToData:pushedToken]);
        assert(g_original_token_calls == 2);

        [service connection:conn didReceivePublicToken:nil];
        assert(g_original_delegate_calls == 2);
        assert([service _publicAPSToken] == nil);
        assert(g_original_token_calls == 2);

        AKAppleIDPushHelperService *noQueueService = [[AKAppleIDPushHelperService alloc] initWithConnection:conn
                                                                                                      queue:nil];
        assert([noQueueService _publicAPSToken] == nil);
        assert(g_original_token_calls == 2);

        switch_push_token_reset_for_test();
    }
    return 0;
}
