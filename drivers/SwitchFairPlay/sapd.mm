// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SAPSession.h"

#include <dispatch/dispatch.h>
#include <os/log.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <xpc/xpc.h>

// libxpc exports the Mach service constructor on iOS, but its SDK declaration is macOS-only.
extern "C" xpc_connection_t switch_sap_mach_service(const char *, dispatch_queue_t,
                                                    uint64_t) __asm__("_xpc_connection_create_mach_service");

static NSString *const kSwitchSAPServiceName = @"com.brunostjohn.switch.sapd";

static void SwitchSAPHandleMessage(xpc_object_t message, xpc_object_t reply, SwitchSAPSession *session)
{
    uint64_t opcode = xpc_dictionary_get_uint64(message, "op");

    if (opcode == 2) {
        unsigned long type = (unsigned long)xpc_dictionary_get_uint64(message, "type");
        NSError *error = nil;
        NSDictionary<NSString *, NSData *> *anisette = [session anisetteWithType:type error:&error];
        if (!anisette) {
            os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: anisette type %lu failed: %{public}@", type, error);
            xpc_dictionary_set_uint64(reply, "status", 2);
            xpc_dictionary_set_string(reply, "error", error.localizedDescription.UTF8String ?: "anisette unavailable");
            return;
        }
        xpc_dictionary_set_uint64(reply, "status", 0);
        NSData *otp = anisette[@"otp"], *mid = anisette[@"mid"];
        xpc_dictionary_set_data(reply, "otp", otp.bytes, otp.length);
        xpc_dictionary_set_data(reply, "mid", mid.bytes, mid.length);
        return;
    }

    if (opcode == 3) {
        NSError *error = nil;
        NSDictionary<NSString *, NSString *> *headers = [session grandslamHeadersWithError:&error];
        if (!headers) {
            os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: GrandSlam request failed: %{public}@", error);
            xpc_dictionary_set_uint64(reply, "status", 2);
            xpc_dictionary_set_string(reply, "error", error.localizedDescription.UTF8String ?: "GrandSlam unavailable");
            return;
        }
        xpc_dictionary_set_uint64(reply, "status", 0);
        [headers enumerateKeysAndObjectsUsingBlock:^(NSString *key, NSString *value, BOOL *stop) {
            (void)stop;
            xpc_dictionary_set_string(reply, key.UTF8String, value.UTF8String);
        }];
        return;
    }

    if (opcode == 4) {
        size_t length = 0;
        const void *bytes = xpc_dictionary_get_data(message, "data", &length);
        if (!bytes || !length) {
            xpc_dictionary_set_uint64(reply, "status", 1);
            xpc_dictionary_set_string(reply, "error", "missing store provisioning challenge");
            return;
        }
        uint32_t sessionID = 0;
        NSError *error = nil;
        NSData *clientData = [session startStoreProvisioning:[NSData dataWithBytes:bytes length:length]
                                                   sessionID:&sessionID
                                                       error:&error];
        if (!clientData) {
            os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: store provisioning start failed: %{public}@", error);
            xpc_dictionary_set_uint64(reply, "status", 2);
            xpc_dictionary_set_string(reply, "error",
                                      error.localizedDescription.UTF8String ?: "store provisioning start failed");
            return;
        }
        xpc_dictionary_set_uint64(reply, "status", 0);
        xpc_dictionary_set_uint64(reply, "session", sessionID);
        xpc_dictionary_set_data(reply, "data", clientData.bytes, clientData.length);
        return;
    }

    if (opcode == 5) {
        uint32_t sessionID = (uint32_t)xpc_dictionary_get_uint64(message, "session");
        size_t settingLength = 0, transportLength = 0, keyBagLength = 0;
        const void *settingBytes = xpc_dictionary_get_data(message, "setting_info", &settingLength);
        const void *transportBytes = xpc_dictionary_get_data(message, "transport_key", &transportLength);
        const void *keyBagBytes = xpc_dictionary_get_data(message, "keybag", &keyBagLength);
        if (!settingBytes || !settingLength || !transportBytes || !transportLength) {
            xpc_dictionary_set_uint64(reply, "status", 1);
            xpc_dictionary_set_string(reply, "error", "missing store provisioning finish payload");
            return;
        }
        NSData *settingInfo = [NSData dataWithBytes:settingBytes length:settingLength];
        NSData *transportKey = [NSData dataWithBytes:transportBytes length:transportLength];
        NSData *keyBag = (keyBagBytes && keyBagLength) ? [NSData dataWithBytes:keyBagBytes length:keyBagLength] : nil;
        NSError *error = nil;
        if (![session finishStoreProvisioningWithSessionID:sessionID
                                               settingInfo:settingInfo
                                              transportKey:transportKey
                                                    keyBag:keyBag
                                                     error:&error]) {
            os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: store provisioning finish failed: %{public}@", error);
            xpc_dictionary_set_uint64(reply, "status", 2);
            xpc_dictionary_set_string(reply, "error",
                                      error.localizedDescription.UTF8String ?: "store provisioning finish failed");
            return;
        }
        os_log(OS_LOG_DEFAULT, "SwitchSAPD: provisioned store ADI state");
        xpc_dictionary_set_uint64(reply, "status", 0);
        return;
    }

    if (opcode == 6) {
        NSError *error = nil;
        if (![session eraseStoreProvisioningWithError:&error]) {
            os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: store provisioning erase failed: %{public}@", error);
            xpc_dictionary_set_uint64(reply, "status", 2);
            xpc_dictionary_set_string(reply, "error",
                                      error.localizedDescription.UTF8String ?: "store provisioning erase failed");
            return;
        }
        xpc_dictionary_set_uint64(reply, "status", 0);
        return;
    }

    if (opcode != 1) {
        xpc_dictionary_set_uint64(reply, "status", 1);
        xpc_dictionary_set_string(reply, "error", "unknown opcode");
        return;
    }

    size_t length = 0;
    const void *bytes = xpc_dictionary_get_data(message, "data", &length);
    if (!bytes && length) {
        xpc_dictionary_set_uint64(reply, "status", 1);
        xpc_dictionary_set_string(reply, "error", "missing payload");
        return;
    }

    NSData *body = length ? [NSData dataWithBytes:bytes length:length] : [NSData data];
    NSError *error = nil;
    NSData *signature = [session signData:body error:&error];
    if (!signature) {
        os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: signing %zu bytes failed: %{public}@", length, error);
        xpc_dictionary_set_uint64(reply, "status", 2);
        xpc_dictionary_set_string(reply, "error", error.localizedDescription.UTF8String ?: "SAP signer unavailable");
        return;
    }
    xpc_dictionary_set_uint64(reply, "status", 0);
    xpc_dictionary_set_data(reply, "data", signature.bytes, signature.length);
}

static int SwitchSAPProbe(SwitchSAPSession *session)
{
    NSError *error = nil;
    NSDictionary<NSString *, NSData *> *result = [session anisetteWithType:2 error:&error];
    if (!result) {
        fprintf(stderr, "anisette: %s\n", error.localizedDescription.UTF8String);
        return 1;
    }
    NSData *otp = result[@"otp"], *mid = result[@"mid"];
    printf("anisette: otp=%lu mid=%lu\n", (unsigned long)otp.length, (unsigned long)mid.length);
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        NSString *directory = @"/usr/lib";
        BOOL probe = argc > 1 && !strcmp(argv[1], "--probe");
        if (probe)
            argc = 1;
        else if (argc > 1)
            directory = [NSString stringWithUTF8String:argv[1]];
        NSError *error = nil;
        SwitchSAPSession *session = [[SwitchSAPSession alloc] initWithLibraryDirectory:directory error:&error];
        if (!session) {
            os_log_error(OS_LOG_DEFAULT, "SwitchSAPD: %{public}@", error);
            return 1;
        }

        if (probe)
            return SwitchSAPProbe(session);

        dispatch_queue_t xpcQueue = dispatch_queue_create("com.brunostjohn.switch.sapd.xpc", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_t sapQueue = dispatch_queue_create("com.brunostjohn.switch.sapd.sap", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_t adiQueue = dispatch_queue_create("com.brunostjohn.switch.sapd.adi", DISPATCH_QUEUE_SERIAL);

        xpc_connection_t listener =
            switch_sap_mach_service(kSwitchSAPServiceName.UTF8String, xpcQueue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
        xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
            if (xpc_get_type(peer) != XPC_TYPE_CONNECTION)
                return;
            xpc_connection_set_target_queue(peer, xpcQueue);
            xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
                if (xpc_get_type(event) != XPC_TYPE_DICTIONARY)
                    return;
                xpc_object_t reply = xpc_dictionary_create_reply(event);
                if (!reply)
                    return;
                uint64_t opcode = xpc_dictionary_get_uint64(event, "op");
                dispatch_queue_t target = opcode == 1 ? sapQueue : adiQueue;
                dispatch_async(target, ^{
                    @autoreleasepool {
                        SwitchSAPHandleMessage(event, reply, session);
                        xpc_connection_send_message(peer, reply);
                    }
                });
            });
            xpc_connection_activate(peer);
        });
        xpc_connection_activate(listener);
        os_log(OS_LOG_DEFAULT, "SwitchSAPD: XPC service ready: %{public}@", kSwitchSAPServiceName);
        dispatch_main();
    }
}
