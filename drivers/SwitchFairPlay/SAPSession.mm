// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SAPSession.h"
#import "SwitchADI.h"

#include <os/lock.h>
#include <stdint.h>

NSErrorDomain const SwitchSAPErrorDomain = @"com.brunostjohn.switch.fairplay";

static NSString *const kSwitchSAPUserAgent =
    @"accountsd/1.0 (Macintosh; OS X 27.2; 26B131) AppleWebKit/2625.2.8.11.9 AMS/1";

static NSError *SwitchSAPError(NSInteger code, NSString *description, NSError *underlying = nil)
{
    NSMutableDictionary *info = [@{NSLocalizedDescriptionKey : description} mutableCopy];
    if (underlying)
        info[NSUnderlyingErrorKey] = underlying;
    return [NSError errorWithDomain:SwitchSAPErrorDomain code:code userInfo:info];
}

static NSData *SwitchSAPHTTP(NSMutableURLRequest *request, NSInteger *status, NSError **error)
{
    dispatch_semaphore_t complete = dispatch_semaphore_create(0);
    __block NSData *body;
    __block NSURLResponse *response;
    __block NSError *failure;
    request.timeoutInterval = 30;
    [request setValue:kSwitchSAPUserAgent forHTTPHeaderField:@"User-Agent"];
    NSURLSessionDataTask *task =
        [[NSURLSession sharedSession] dataTaskWithRequest:request
                                        completionHandler:^(NSData *data, NSURLResponse *reply, NSError *requestError) {
                                            body = data;
                                            response = reply;
                                            failure = requestError;
                                            dispatch_semaphore_signal(complete);
                                        }];
    [task resume];
    if (dispatch_semaphore_wait(complete, dispatch_time(DISPATCH_TIME_NOW, 31 * NSEC_PER_SEC))) {
        [task cancel];
        if (error)
            *error = SwitchSAPError(1, @"Apple SAP request timed out");
        return nil;
    }
    if (failure) {
        if (error)
            *error = failure;
        return nil;
    }
    *status = [response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)response).statusCode : 0;
    return body;
}

@implementation SwitchSAPSession {
    os_unfair_lock _lock;
    BOOL _sapReady;
    SwitchADI *_adi;
}

- (instancetype)initWithLibraryDirectory:(NSString *)directory error:(NSError **)error
{
    return [self initWithLibraryDirectory:directory storageDirectory:@"/private/var/Switch/fairplay" error:error];
}

- (instancetype)initWithLibraryDirectory:(NSString *)directory
                        storageDirectory:(NSString *)storageDirectory
                                   error:(NSError **)error
{
    (void)directory;
    self = [super init];
    if (!self)
        return nil;
    _lock = OS_UNFAIR_LOCK_INIT;
    _adi = [[SwitchADI alloc] initWithStorageDirectory:storageDirectory error:error];
    if (!_adi)
        return nil;
    return self;
}

- (void)dropSessionLocked
{
    if (_sapReady) {
        [_adi sapTeardown];
        _sapReady = NO;
    }
}

- (BOOL)prepareLockedWithError:(NSError **)error
{
    if (_sapReady)
        return YES;

    NSInteger status = 0;
    NSError *requestError = nil;
    NSMutableURLRequest *certificateRequest =
        [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://s.mzstatic.com/sap/setupCert.plist"]];
    NSData *certificatePlist = SwitchSAPHTTP(certificateRequest, &status, &requestError);
    if (status != 200 || !certificatePlist) {
        if (error)
            *error = requestError
                         ?: SwitchSAPError(9, [NSString stringWithFormat:@"SAP certificate HTTP %ld", (long)status]);
        return NO;
    }
    NSDictionary *certificateDictionary = [NSPropertyListSerialization propertyListWithData:certificatePlist
                                                                                    options:0
                                                                                     format:nil
                                                                                      error:&requestError];
    NSData *certificate =
        [certificateDictionary isKindOfClass:NSDictionary.class] ? certificateDictionary[@"sign-sap-setup-cert"] : nil;
    if (![certificate isKindOfClass:NSData.class] || !certificate.length) {
        if (error)
            *error = requestError ?: SwitchSAPError(10, @"SAP certificate response has no setup certificate");
        return NO;
    }

    int32_t exchangeState = -1;
    NSData *hello = [_adi sapExchange:certificate reset:YES state:&exchangeState error:error];
    if (!hello.length || exchangeState != 1) {
        if (error && !*error)
            *error = SwitchSAPError(11, [NSString stringWithFormat:@"SAP exchange step 1 state %d", exchangeState]);
        return NO;
    }

    NSDictionary *setupDictionary = @{@"sign-sap-setup-buffer" : hello};
    NSData *setupBody = [NSPropertyListSerialization dataWithPropertyList:setupDictionary
                                                                   format:NSPropertyListXMLFormat_v1_0
                                                                  options:0
                                                                    error:&requestError];
    if (!setupBody) {
        if (error)
            *error = requestError ?: SwitchSAPError(12, @"Could not encode SAP setup request");
        return NO;
    }
    NSMutableURLRequest *setupRequest =
        [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://fpinit.itunes.apple.com/v1/signSapSetup"]];
    setupRequest.HTTPMethod = @"POST";
    setupRequest.HTTPBody = setupBody;
    [setupRequest setValue:@"application/x-plist" forHTTPHeaderField:@"Content-Type"];
    NSData *setupResponse = SwitchSAPHTTP(setupRequest, &status, &requestError);
    if (status != 200 || !setupResponse) {
        if (error)
            *error =
                requestError ?: SwitchSAPError(12, [NSString stringWithFormat:@"SAP setup HTTP %ld", (long)status]);
        return NO;
    }
    NSDictionary *responseDictionary = [NSPropertyListSerialization propertyListWithData:setupResponse
                                                                                 options:0
                                                                                  format:nil
                                                                                   error:&requestError];
    NSData *serverBytes =
        [responseDictionary isKindOfClass:NSDictionary.class] ? responseDictionary[@"sign-sap-setup-buffer"] : nil;
    if (![serverBytes isKindOfClass:NSData.class] || !serverBytes.length) {
        if (error)
            *error = requestError ?: SwitchSAPError(13, @"SAP setup response has no server buffer");
        return NO;
    }

    exchangeState = -1;
    NSData *finalOut = [_adi sapExchange:serverBytes reset:NO state:&exchangeState error:error];
    if (!finalOut || exchangeState != 0) {
        if (error && !*error)
            *error = SwitchSAPError(14, [NSString stringWithFormat:@"SAP exchange step 2 state %d", exchangeState]);
        return NO;
    }
    _sapReady = YES;
    return YES;
}

- (BOOL)prepareWithError:(NSError **)error
{
    os_unfair_lock_lock(&_lock);
    BOOL prepared = [self prepareLockedWithError:error];
    if (!prepared)
        [self dropSessionLocked];
    os_unfair_lock_unlock(&_lock);
    return prepared;
}

- (NSData *)signOnceLocked:(NSData *)data error:(NSError **)error
{
    if (![self prepareLockedWithError:error])
        return nil;
    return [_adi sapSign:data error:error];
}

- (NSData *)signData:(NSData *)data error:(NSError **)error
{
    if (!data) {
        if (error)
            *error = SwitchSAPError(16, @"Cannot sign a nil payload");
        return nil;
    }
    os_unfair_lock_lock(&_lock);
    NSError *firstError = nil;
    NSData *signature = [self signOnceLocked:data error:&firstError];
    if (!signature) {
        [self dropSessionLocked];
        signature = [self signOnceLocked:data error:error];
        if (!signature && error && !*error)
            *error = firstError;
    }
    os_unfair_lock_unlock(&_lock);
    return signature;
}

- (NSDictionary<NSString *, NSData *> *)anisetteWithType:(unsigned long)type error:(NSError **)error
{
    return [_adi anisetteWithType:type error:error];
}

- (NSData *)startStoreProvisioning:(NSData *)spim sessionID:(uint32_t *)sessionOut error:(NSError **)error
{
    return [_adi startStoreProvisioning:spim sessionID:sessionOut error:error];
}

- (BOOL)finishStoreProvisioningWithSessionID:(uint32_t)sessionID
                                 settingInfo:(NSData *)settingInfo
                                transportKey:(NSData *)transportKey
                                      keyBag:(NSData *)keyBag
                                       error:(NSError **)error
{
    return [_adi finishStoreProvisioningWithSessionID:sessionID
                                          settingInfo:settingInfo
                                         transportKey:transportKey
                                               keyBag:keyBag
                                                error:error];
}

- (BOOL)eraseStoreProvisioningWithError:(NSError **)error
{
    return [_adi eraseStoreProvisioningWithError:error];
}

- (NSDictionary<NSString *, NSString *> *)grandslamHeadersWithError:(NSError **)error
{
    return [_adi grandslamHeadersWithError:error];
}

- (void)dealloc
{
    [self dropSessionLocked];
}

@end
