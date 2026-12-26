// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SwitchADI.h"

#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern NSErrorDomain const SwitchSAPErrorDomain;

static NSError *SwitchADIError(NSInteger code, NSString *description, NSError *underlying = nil)
{
    NSMutableDictionary *info = [@{NSLocalizedDescriptionKey : description} mutableCopy];
    if (underlying)
        info[NSUnderlyingErrorKey] = underlying;
    return [NSError errorWithDomain:SwitchSAPErrorDomain code:code userInfo:info];
}

static NSDictionary<NSString *, NSString *> *SwitchADICanonicalHeaders(NSDictionary *rawHeaders)
{
    NSMutableDictionary<NSString *, NSString *> *headers = [NSMutableDictionary new];
    for (NSString *key in rawHeaders) {
        if (![key isKindOfClass:NSString.class] || ![rawHeaders[key] isKindOfClass:NSString.class])
            continue;
        NSString *canonical = [key stringByReplacingOccurrencesOfString:@"-Amd" withString:@"-AMD"];
        canonical = [canonical stringByReplacingOccurrencesOfString:@"-Md" withString:@"-MD"];
        canonical = [canonical stringByReplacingOccurrencesOfString:@"-Rinfo" withString:@"-RINFO"];
        canonical = [canonical stringByReplacingOccurrencesOfString:@"-Lu" withString:@"-LU"];
        canonical = [canonical stringByReplacingOccurrencesOfString:@"-Srl-No" withString:@"-SRL-NO"];
        headers[canonical] = rawHeaders[key];
    }
    return headers;
}

static BOOL SwitchADIWriteAll(int fd, const uint8_t *bytes, size_t length)
{
    size_t written = 0;
    while (written < length) {
        ssize_t count = write(fd, bytes + written, length - written);
        if (count > 0) {
            written += (size_t)count;
        } else if (count < 0 && errno == EINTR) {
            continue;
        } else {
            return NO;
        }
    }
    return YES;
}

@implementation SwitchADI {
    NSString *_storageDirectory;
    os_unfair_lock _lock;
    pid_t _workerPid;
    int _workerWriteFd;
    int _workerReadFd;
    NSMutableData *_readBuffer;
}

- (instancetype)initWithStorageDirectory:(NSString *)storageDirectory error:(NSError **)error
{
    self = [super init];
    if (!self)
        return nil;
    _storageDirectory = [storageDirectory copy];
    _lock = OS_UNFAIR_LOCK_INIT;
    _workerPid = -1;
    _workerWriteFd = -1;
    _workerReadFd = -1;
    _readBuffer = [NSMutableData new];
    if (![[NSFileManager defaultManager] createDirectoryAtPath:_storageDirectory
                                   withIntermediateDirectories:YES
                                                    attributes:@{NSFilePosixPermissions : @0700}
                                                         error:error]) {
        return nil;
    }
    return self;
}

- (void)stopWorkerLocked:(BOOL)forceKill
{
    if (_workerWriteFd >= 0) {
        close(_workerWriteFd);
        _workerWriteFd = -1;
    }
    if (_workerReadFd >= 0) {
        close(_workerReadFd);
        _workerReadFd = -1;
    }
    [_readBuffer setLength:0];
    if (_workerPid > 0) {
        if (forceKill)
            kill(_workerPid, SIGKILL);
        int status = 0;
        while (waitpid(_workerPid, &status, 0) < 0 && errno == EINTR)
            ;
        _workerPid = -1;
    }
}

- (BOOL)ensureStoreStateLockedWithError:(NSError **)error
{
    NSString *statePath = [_storageDirectory stringByAppendingPathComponent:@"anisette.json"];
    if ([[NSFileManager defaultManager] fileExistsAtPath:statePath])
        return YES;
    const char *configuredState = getenv("SWITCH_MODERN_ADI_STATE");
    if (configuredState && configuredState[0]) {
        NSString *source = @(configuredState);
        if ([[NSFileManager defaultManager] fileExistsAtPath:source])
            return [[NSFileManager defaultManager] copyItemAtPath:source toPath:statePath error:error];
    }
    if (error)
        *error = SwitchADIError(120, @"No provisioned anisette state is available");
    return NO;
}

- (BOOL)startWorkerLockedWithError:(NSError **)error
{
    if (_workerPid > 0 && _workerWriteFd >= 0 && _workerReadFd >= 0)
        return YES;
    [self stopWorkerLocked:NO];

    __attribute__((objc_precise_lifetime)) NSString *statePath =
        [_storageDirectory stringByAppendingPathComponent:@"anisette.json"];
    const char *configuredHelper = getenv("SWITCH_MODERN_ADI_HELPER");
    __attribute__((objc_precise_lifetime)) NSString *helper =
        configuredHelper && configuredHelper[0] ? @(configuredHelper) : @"/usr/libexec/modern-adi";

    int toChild[2] = {-1, -1};
    int fromChild[2] = {-1, -1};
    if (pipe(toChild) != 0) {
        if (error)
            *error = SwitchADIError(121, @"Could not create ModernADI request pipe");
        return NO;
    }
    if (pipe(fromChild) != 0) {
        close(toChild[0]);
        close(toChild[1]);
        if (error)
            *error = SwitchADIError(121, @"Could not create ModernADI response pipe");
        return NO;
    }
    fcntl(toChild[1], F_SETFD, FD_CLOEXEC);
    fcntl(toChild[1], F_SETNOSIGPIPE, 1);
    fcntl(fromChild[0], F_SETFD, FD_CLOEXEC);

    const char *arguments[] = {helper.fileSystemRepresentation, "serve", statePath.fileSystemRepresentation, NULL};
    extern char **environ;
    const char *configuredCache = getenv("SWITCH_MODERN_ADI_CACHE");
    __attribute__((objc_precise_lifetime)) NSString *cacheEntry =
        configuredCache && configuredCache[0]
            ? [NSString stringWithFormat:@"SWITCH_MODERN_ADI_CACHE=%s", configuredCache]
            : @"SWITCH_MODERN_ADI_CACHE=/usr/share/Switch/fairplay/cache";
    const char *environment[64];
    size_t envCount = 0;
    for (char **entry = environ; *entry && envCount + 3 < sizeof(environment) / sizeof(environment[0]); ++entry) {
        if (strncmp(*entry, "HOME=", 5) && strncmp(*entry, "SWITCH_MODERN_ADI_CACHE=", 24))
            environment[envCount++] = *entry;
    }
    environment[envCount++] = "HOME=/private/var/Switch";
    environment[envCount++] = cacheEntry.UTF8String;
    environment[envCount] = NULL;

    posix_spawn_file_actions_t actions;
    int actionResult = posix_spawn_file_actions_init(&actions);
    if (actionResult == 0)
        actionResult = posix_spawn_file_actions_addclose(&actions, toChild[1]);
    if (actionResult == 0)
        actionResult = posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
    if (actionResult == 0)
        actionResult = posix_spawn_file_actions_addclose(&actions, toChild[0]);
    if (actionResult == 0)
        actionResult = posix_spawn_file_actions_addclose(&actions, fromChild[0]);
    if (actionResult == 0)
        actionResult = posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
    if (actionResult == 0)
        actionResult = posix_spawn_file_actions_addclose(&actions, fromChild[1]);

    pid_t child = -1;
    int spawnResult = actionResult
                          ?: posix_spawn(&child, arguments[0], &actions, NULL, const_cast<char *const *>(arguments),
                                         const_cast<char *const *>(environment));
    posix_spawn_file_actions_destroy(&actions);
    close(toChild[0]);
    close(fromChild[1]);
    if (spawnResult != 0) {
        close(toChild[1]);
        close(fromChild[0]);
        if (error)
            *error =
                SwitchADIError(121, [NSString stringWithFormat:@"Could not launch ModernADI worker (%d)", spawnResult]);
        return NO;
    }

    _workerPid = child;
    _workerWriteFd = toChild[1];
    _workerReadFd = fromChild[0];
    [_readBuffer setLength:0];
    return YES;
}

- (NSData *)readLineLockedWithTimeoutMs:(int)timeoutMs timedOut:(BOOL *)timedOut
{
    *timedOut = NO;
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) + (uint64_t)timeoutMs * 1000000ULL;
    for (;;) {
        const uint8_t *bytes = static_cast<const uint8_t *>(_readBuffer.bytes);
        const uint8_t *newline = static_cast<const uint8_t *>(memchr(bytes, '\n', _readBuffer.length));
        if (newline) {
            NSUInteger lineLength = (NSUInteger)(newline - bytes);
            NSData *line = [NSData dataWithBytes:bytes length:lineLength];
            [_readBuffer replaceBytesInRange:NSMakeRange(0, lineLength + 1) withBytes:NULL length:0];
            return line;
        }
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (now >= deadline) {
            *timedOut = YES;
            return nil;
        }
        int remaining = (int)((deadline - now) / 1000000ULL);
        if (remaining <= 0)
            remaining = 1;
        struct pollfd pfd = {_workerReadFd, POLLIN, 0};
        int ready = poll(&pfd, 1, remaining);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            return nil;
        }
        if (ready == 0) {
            *timedOut = YES;
            return nil;
        }
        uint8_t chunk[4096];
        ssize_t count = read(_workerReadFd, chunk, sizeof(chunk));
        if (count > 0) {
            [_readBuffer appendBytes:chunk length:(NSUInteger)count];
        } else if (count < 0 && errno == EINTR) {
            continue;
        } else {
            return nil;
        }
    }
}

- (NSDictionary *)sendLocked:(NSDictionary *)request
                   timeoutMs:(int)timeoutMs
                  allowRetry:(BOOL)allowRetry
                       error:(NSError **)error
{
    NSData *encoded = [NSJSONSerialization dataWithJSONObject:request options:0 error:error];
    if (!encoded)
        return nil;
    NSMutableData *wire = [NSMutableData dataWithCapacity:encoded.length + 1];
    [wire appendData:encoded];
    const uint8_t lf = '\n';
    [wire appendBytes:&lf length:1];

    for (int attempt = 0; attempt < (allowRetry ? 2 : 1); ++attempt) {
        if (![self startWorkerLockedWithError:error])
            return nil;
        BOOL wrote = SwitchADIWriteAll(_workerWriteFd, static_cast<const uint8_t *>(wire.bytes), wire.length);
        BOOL timedOut = NO;
        NSData *line = wrote ? [self readLineLockedWithTimeoutMs:timeoutMs timedOut:&timedOut] : nil;
        if (!line) {
            [self stopWorkerLocked:timedOut];
            if (timedOut) {
                if (error)
                    *error = SwitchADIError(122, @"ModernADI worker timed out");
                return nil;
            }
            if (attempt == 0 && allowRetry)
                continue;
            if (error)
                *error = SwitchADIError(122, @"ModernADI worker exited unexpectedly");
            return nil;
        }
        id parsed = [NSJSONSerialization JSONObjectWithData:line options:0 error:error];
        if (![parsed isKindOfClass:NSDictionary.class]) {
            [self stopWorkerLocked:YES];
            if (error && !*error)
                *error = SwitchADIError(123, @"ModernADI returned an invalid response");
            return nil;
        }
        if (![parsed[@"ok"] boolValue]) {
            NSString *detail = [parsed[@"error"] isKindOfClass:NSString.class] ? parsed[@"error"] : @"ModernADI error";
            if (error)
                *error = SwitchADIError(122, detail);
            return nil;
        }
        return parsed;
    }
    return nil;
}

- (NSDictionary<NSString *, NSData *> *)anisetteWithType:(unsigned long)type error:(NSError **)error
{
    (void)type;
    os_unfair_lock_lock(&_lock);
    if (![self ensureStoreStateLockedWithError:error]) {
        os_unfair_lock_unlock(&_lock);
        return nil;
    }
    NSDictionary *response = [self sendLocked:@{@"op" : @"store"} timeoutMs:120000 allowRetry:YES error:error];
    os_unfair_lock_unlock(&_lock);
    if (!response)
        return nil;
    NSDictionary *rawHeaders = [response[@"headers"] isKindOfClass:NSDictionary.class] ? response[@"headers"] : nil;
    NSDictionary<NSString *, NSString *> *headers = SwitchADICanonicalHeaders(rawHeaders);
    NSString *otpString = headers[@"X-Apple-AMD"];
    NSString *midString = headers[@"X-Apple-AMD-M"];
    NSData *otp = otpString.length ? [[NSData alloc] initWithBase64EncodedString:otpString options:0] : nil;
    NSData *mid = midString.length ? [[NSData alloc] initWithBase64EncodedString:midString options:0] : nil;
    if (!otp.length || !mid.length) {
        if (error)
            *error = SwitchADIError(124, @"ModernADI returned empty anisette headers");
        return nil;
    }
    return @{@"otp" : otp, @"mid" : mid};
}

- (NSData *)startStoreProvisioning:(NSData *)spim sessionID:(uint32_t *)sessionOut error:(NSError **)error
{
    if (!spim.length) {
        if (error)
            *error = SwitchADIError(127, @"Store provisioning challenge is empty");
        return nil;
    }
    NSDictionary *request = @{
        @"op" : @"store_provision_start",
        @"data" : [spim base64EncodedStringWithOptions:0],
    };
    os_unfair_lock_lock(&_lock);
    NSDictionary *response = [self sendLocked:request timeoutMs:120000 allowRetry:YES error:error];
    os_unfair_lock_unlock(&_lock);
    if (!response)
        return nil;
    NSString *encoded = [response[@"data"] isKindOfClass:NSString.class] ? response[@"data"] : nil;
    NSData *cpim = encoded.length ? [[NSData alloc] initWithBase64EncodedString:encoded options:0] : nil;
    if (!cpim.length) {
        if (error)
            *error = SwitchADIError(127, @"ModernADI returned empty store provisioning client data");
        return nil;
    }
    if (sessionOut)
        *sessionOut = [response[@"session"] unsignedIntValue];
    return cpim;
}

- (BOOL)finishStoreProvisioningWithSessionID:(uint32_t)sessionID
                                 settingInfo:(NSData *)settingInfo
                                transportKey:(NSData *)transportKey
                                      keyBag:(NSData *)keyBag
                                       error:(NSError **)error
{
    if (!settingInfo.length || !transportKey.length) {
        if (error)
            *error = SwitchADIError(128, @"Store provisioning finish inputs are incomplete");
        return NO;
    }
    NSMutableDictionary *request = [@{
        @"op" : @"store_provision_finish",
        @"session" : @(sessionID),
        @"setting_info" : [settingInfo base64EncodedStringWithOptions:0],
        @"transport_key" : [transportKey base64EncodedStringWithOptions:0],
    } mutableCopy];
    if (keyBag.length)
        request[@"keybag"] = [keyBag base64EncodedStringWithOptions:0];
    os_unfair_lock_lock(&_lock);
    NSDictionary *response = [self sendLocked:request timeoutMs:120000 allowRetry:NO error:error];
    os_unfair_lock_unlock(&_lock);
    return response != nil;
}

- (BOOL)eraseStoreProvisioningWithError:(NSError **)error
{
    os_unfair_lock_lock(&_lock);
    BOOL ok = YES;
    if (_workerPid > 0) {
        ok = [self sendLocked:@{@"op" : @"store_erase"} timeoutMs:30000 allowRetry:NO error:error] != nil;
    } else {
        NSString *statePath = [_storageDirectory stringByAppendingPathComponent:@"anisette.json"];
        NSError *removeError = nil;
        if ([[NSFileManager defaultManager] fileExistsAtPath:statePath] &&
            ![[NSFileManager defaultManager] removeItemAtPath:statePath error:&removeError]) {
            ok = NO;
            if (error)
                *error = removeError;
        }
    }
    os_unfair_lock_unlock(&_lock);
    return ok;
}

- (NSDictionary<NSString *, NSString *> *)grandslamHeadersWithError:(NSError **)error
{
    NSString *statePath = [_storageDirectory stringByAppendingPathComponent:@"grandslam.json"];
    os_unfair_lock_lock(&_lock);
    NSDictionary *response = [self sendLocked:@{@"op" : @"grandslam", @"state_path" : statePath}
                                    timeoutMs:180000
                                   allowRetry:YES
                                        error:error];
    os_unfair_lock_unlock(&_lock);
    if (!response)
        return nil;
    NSDictionary *rawHeaders = [response[@"headers"] isKindOfClass:NSDictionary.class] ? response[@"headers"] : nil;
    NSDictionary<NSString *, NSString *> *headers = SwitchADICanonicalHeaders(rawHeaders);
    if (!headers[@"X-Apple-I-MD"] || !headers[@"X-Apple-I-MD-M"]) {
        if (error)
            *error = SwitchADIError(124, @"ModernADI returned incomplete GrandSlam headers");
        return nil;
    }
    return headers;
}

- (NSData *)sapExchange:(NSData *)input reset:(BOOL)reset state:(int32_t *)stateOut error:(NSError **)error
{
    if (!input.length) {
        if (error)
            *error = SwitchADIError(125, @"SAP exchange input is empty");
        return nil;
    }
    NSDictionary *request = @{
        @"op" : @"sap_exchange",
        @"reset" : @(reset),
        @"data" : [input base64EncodedStringWithOptions:0],
    };
    os_unfair_lock_lock(&_lock);
    NSDictionary *response = [self sendLocked:request timeoutMs:(reset ? 120000 : 60000)allowRetry:reset error:error];
    os_unfair_lock_unlock(&_lock);
    if (!response)
        return nil;
    if (stateOut)
        *stateOut = [response[@"state"] intValue];
    NSString *encoded = [response[@"data"] isKindOfClass:NSString.class] ? response[@"data"] : @"";
    if (!encoded.length)
        return [NSData data];
    NSData *output = [[NSData alloc] initWithBase64EncodedString:encoded options:0];
    if (!output) {
        if (error)
            *error = SwitchADIError(125, @"ModernADI returned invalid SAP exchange data");
        return nil;
    }
    return output;
}

- (NSData *)sapSign:(NSData *)data error:(NSError **)error
{
    NSDictionary *request = @{
        @"op" : @"sap_sign",
        @"data" : [data base64EncodedStringWithOptions:0],
    };
    os_unfair_lock_lock(&_lock);
    NSDictionary *response = [self sendLocked:request timeoutMs:60000 allowRetry:NO error:error];
    os_unfair_lock_unlock(&_lock);
    if (!response)
        return nil;
    NSString *encoded = [response[@"signature"] isKindOfClass:NSString.class] ? response[@"signature"] : nil;
    NSData *signature = encoded.length ? [[NSData alloc] initWithBase64EncodedString:encoded options:0] : nil;
    if (!signature.length) {
        if (error)
            *error = SwitchADIError(126, @"ModernADI returned an empty SAP signature");
        return nil;
    }
    return signature;
}

- (void)sapTeardown
{
    os_unfair_lock_lock(&_lock);
    if (_workerPid > 0)
        (void)[self sendLocked:@{@"op" : @"sap_teardown"} timeoutMs:5000 allowRetry:NO error:nil];
    os_unfair_lock_unlock(&_lock);
}

- (void)dealloc
{
    os_unfair_lock_lock(&_lock);
    [self stopWorkerLocked:NO];
    os_unfair_lock_unlock(&_lock);
}

@end
