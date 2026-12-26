// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SAPSession.h"
#include <os/log.h>

#include <dlfcn.h>
#include <signal.h>
#include <execinfo.h>

static void SwitchProbeCrash(int signal)
{
    void *frames[32];
    int count = backtrace(frames, 32);
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
    _exit(128 + signal);
}

int main(int argc, char **argv)
{
    signal(SIGBUS, SwitchProbeCrash);
    signal(SIGSEGV, SwitchProbeCrash);
    @autoreleasepool {
        NSString *directory = argc > 1 ? [NSString stringWithUTF8String:argv[1]] : @"/usr/lib";
        NSString *storage = argc > 2 ? [NSString stringWithUTF8String:argv[2]] : @"/private/var/Switch/fairplay";
        if (argc > 3 && !strcmp(argv[3], "--load-only")) {
            NSString *path = [directory stringByAppendingPathComponent:@"libSwitchCoreADI.dylib"];
            void *handle = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
            printf("load: %p (%s)\n", handle, dlerror());
            return handle ? 0 : 1;
        }
        NSError *error = nil;
        if (argc > 3 && !strcmp(argv[3], "--load-library")) {
            NSString *shim = [directory stringByAppendingPathComponent:@"libSwitchBionicShim.dylib"];
            void *shimHandle = dlopen(shim.fileSystemRepresentation, RTLD_NOW | RTLD_GLOBAL);
            auto setADIPath = (void (*)(const char *))dlsym(shimHandle, "switch_bionic_set_coreadi_path");
            NSString *adiPath = [directory stringByAppendingPathComponent:@"libCoreADI.so"];
            setADIPath(adiPath.fileSystemRepresentation);
            NSString *store = [directory stringByAppendingPathComponent:@"libSwitchStoreServicesCore.dylib"];
            void *handle = dlopen(store.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
            printf("store: %p (%s)\n", handle, dlerror());
            fflush(stdout);
            auto load = (int (*)(const char *))dlsym(handle, "kq56gsgHG6");
            auto setPath = (int (*)(const char *))dlsym(handle, "nf92ngaK92");
            auto setID = (int (*)(const char *, uint32_t))dlsym(handle, "Sph98paBcz");
            auto otp = (int (*)(uint64_t, uint8_t **, uint32_t *, uint8_t **, uint32_t *))dlsym(handle, "qi864985u0");
            auto dispose = (int (*)(void *))dlsym(handle, "jk24uiwqrg");
            static const char identifier[] = "0123456789abcdef";
            printf("exports: load=%p path=%p id=%p otp=%p dispose=%p\n", load, setPath, setID, otp, dispose);
            int result = setID(identifier, sizeof(identifier) - 1);
            printf("set-id: %d\n", result);
            if (result)
                return 3;
            result = setPath(storage.fileSystemRepresentation);
            printf("set-provisioning: %d\n", result);
            if (result)
                return 3;
            result = load(directory.fileSystemRepresentation);
            printf("load-library: %d\n", result);
            if (result)
                return 3;
            fflush(stdout);
            uint8_t *mid = NULL, *otpBytes = NULL;
            uint32_t midLength = 0, otpLength = 0;
            result = otp((uint64_t)-2, &mid, &midLength, &otpBytes, &otpLength);
            printf("otp: %d mid=%u otp=%u\n", result, midLength, otpLength);
            dispose(mid);
            dispose(otpBytes);
            if (result == -45061) {
                printf("unprovisioned\n");
                return 0;
            }
            return result ? 2 : 0;
        }
        SwitchSAPSession *session = [[SwitchSAPSession alloc] initWithLibraryDirectory:directory
                                                                      storageDirectory:storage
                                                                                 error:&error];
        if (!session) {
            fprintf(stderr, "init: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        error = nil;
        if (argc > 3 && !strcmp(argv[3], "--sign")) {
            if (![session prepareWithError:&error]) {
                fprintf(stderr, "prepare: %s\n", error.localizedDescription.UTF8String);
                return 3;
            }
            NSData *signature = [session signData:[NSData dataWithBytes:"switch" length:6] error:&error];
            if (!signature) {
                fprintf(stderr, "sign: %s\n", error.localizedDescription.UTF8String);
                return 4;
            }
            printf("signature: %lu\n", (unsigned long)signature.length);
            return 0;
        }
        if (argc > 3 && !strcmp(argv[3], "--grandslam")) {
            NSDictionary<NSString *, NSString *> *headers = [session grandslamHeadersWithError:&error];
            if (!headers) {
                fprintf(stderr, "grandslam: %s\n", error.localizedDescription.UTF8String);
                return 2;
            }
            printf("grandslam: headers=%lu routing=%s\n", (unsigned long)headers.count,
                   headers[@"X-Apple-I-MD-RINFO"].UTF8String);
            return headers[@"X-Apple-I-MD"] && headers[@"X-Apple-I-MD-M"] ? 0 : 3;
        }
        NSDictionary *result = [session anisetteWithType:0 error:&error];
        if (!result) {
            fprintf(stderr, "anisette: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        NSData *otp = result[@"otp"], *mid = result[@"mid"];
        printf("anisette: otp=%lu mid=%lu\n", (unsigned long)otp.length, (unsigned long)mid.length);
    }
    return 0;
}
