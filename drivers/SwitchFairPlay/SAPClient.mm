// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SAPClient.h"

#include <dispatch/dispatch.h>
#include <xpc/xpc.h>

// libxpc exports the Mach service constructor on iOS, but its SDK declaration is macOS-only.
extern "C" xpc_connection_t switch_sap_mach_service(const char *, dispatch_queue_t,
                                                    uint64_t) __asm__("_xpc_connection_create_mach_service");

static NSString *const kSwitchSAPServiceName = @"com.brunostjohn.switch.sapd";

static NSError *switch_sap_client_error(NSString *description)
{
    return [NSError errorWithDomain:@"com.brunostjohn.switch.fairplay.client"
                               code:1
                           userInfo:@{NSLocalizedDescriptionKey : description}];
}

static xpc_object_t switch_sap_client_send_message(xpc_object_t message, NSTimeInterval timeout, NSError **error)
{
    xpc_connection_t connection = switch_sap_mach_service(kSwitchSAPServiceName.UTF8String, NULL, 0);
    if (!connection) {
        if (error)
            *error = switch_sap_client_error(@"Could not create SAP XPC connection");
        return NULL;
    }
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        (void)event;
    });
    xpc_connection_activate(connection);

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block xpc_object_t reply = NULL;
    xpc_connection_send_message_with_reply(connection, message, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                           ^(xpc_object_t response) {
                                               reply = response;
                                               dispatch_semaphore_signal(done);
                                           });

    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout * NSEC_PER_SEC)))) {
        xpc_connection_cancel(connection);
        if (error)
            *error = switch_sap_client_error(@"SAP daemon did not answer");
        return NULL;
    }
    xpc_connection_cancel(connection);
    if (!reply || xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        if (error) {
            if (reply && xpc_get_type(reply) == XPC_TYPE_ERROR)
                *error = switch_sap_client_error(@(xpc_dictionary_get_string(reply, XPC_ERROR_KEY_DESCRIPTION)));
            else
                *error = switch_sap_client_error(@"SAP daemon connection failed");
        }
        return NULL;
    }
    return reply;
}

static xpc_object_t switch_sap_client_send_with_timeout(uint32_t opcode, NSData *data, uint64_t type,
                                                        NSTimeInterval timeout, NSError **error)
{
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(message, "op", opcode);
    if (data)
        xpc_dictionary_set_data(message, "data", data.bytes ?: "", data.length);
    xpc_dictionary_set_uint64(message, "type", type);
    return switch_sap_client_send_message(message, timeout, error);
}

static xpc_object_t switch_sap_client_send(uint32_t opcode, NSData *data, uint64_t type, NSError **error)
{
    return switch_sap_client_send_with_timeout(opcode, data, type, 125, error);
}

NSData *switch_sap_client_request(uint32_t opcode, NSData *data, NSError **error)
{
    if (!data)
        return nil;
    xpc_object_t reply = switch_sap_client_send(opcode, data, 0, error);
    if (!reply)
        return nil;
    uint64_t status = xpc_dictionary_get_uint64(reply, "status");
    size_t length = 0;
    const void *bytes = xpc_dictionary_get_data(reply, "data", &length);
    if (status == 0) {
        if (!bytes || !length) {
            if (error)
                *error = switch_sap_client_error(@"SAP daemon returned an empty result");
            return nil;
        }
        return [NSData dataWithBytes:bytes length:length];
    }
    if (error) {
        const char *message = xpc_dictionary_get_string(reply, "error");
        *error = switch_sap_client_error(message ? @(message) : @"SAP request failed");
    }
    return nil;
}

NSDictionary<NSString *, NSData *> *switch_sap_client_anisette(unsigned long type, NSError **error)
{
    xpc_object_t reply = switch_sap_client_send(2, nil, type, error);
    if (!reply)
        return nil;
    uint64_t status = xpc_dictionary_get_uint64(reply, "status");
    if (status != 0) {
        if (error) {
            const char *message = xpc_dictionary_get_string(reply, "error");
            *error = switch_sap_client_error(message ? @(message) : @"anisette request failed");
        }
        return nil;
    }
    size_t otpLength = 0, midLength = 0;
    const void *otp = xpc_dictionary_get_data(reply, "otp", &otpLength);
    const void *mid = xpc_dictionary_get_data(reply, "mid", &midLength);
    if (!otp || !otpLength || !mid || !midLength) {
        if (error)
            *error = switch_sap_client_error(@"SAP daemon returned empty anisette data");
        return nil;
    }
    return @{
        @"otp" : [NSData dataWithBytes:otp length:otpLength],
        @"mid" : [NSData dataWithBytes:mid length:midLength],
    };
}

NSData *switch_sap_client_store_provision_start(NSData *spim, uint32_t *sessionID, NSError **error)
{
    if (!spim.length) {
        if (error)
            *error = switch_sap_client_error(@"Store provisioning challenge is empty");
        return nil;
    }
    xpc_object_t reply = switch_sap_client_send(4, spim, 0, error);
    if (!reply)
        return nil;
    uint64_t status = xpc_dictionary_get_uint64(reply, "status");
    if (status != 0) {
        if (error) {
            const char *message = xpc_dictionary_get_string(reply, "error");
            *error = switch_sap_client_error(message ? @(message) : @"store provisioning start failed");
        }
        return nil;
    }
    size_t length = 0;
    const void *bytes = xpc_dictionary_get_data(reply, "data", &length);
    if (!bytes || !length) {
        if (error)
            *error = switch_sap_client_error(@"SAP daemon returned empty store provisioning data");
        return nil;
    }
    if (sessionID)
        *sessionID = (uint32_t)xpc_dictionary_get_uint64(reply, "session");
    return [NSData dataWithBytes:bytes length:length];
}

BOOL switch_sap_client_store_provision_finish(uint32_t sessionID, NSData *settingInfo, NSData *transportKey,
                                              NSData *keyBag, NSError **error)
{
    if (!settingInfo.length || !transportKey.length) {
        if (error)
            *error = switch_sap_client_error(@"Store provisioning finish payload is incomplete");
        return NO;
    }
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(message, "op", 5);
    xpc_dictionary_set_uint64(message, "session", sessionID);
    xpc_dictionary_set_data(message, "setting_info", settingInfo.bytes, settingInfo.length);
    xpc_dictionary_set_data(message, "transport_key", transportKey.bytes, transportKey.length);
    if (keyBag.length)
        xpc_dictionary_set_data(message, "keybag", keyBag.bytes, keyBag.length);
    xpc_object_t reply = switch_sap_client_send_message(message, 125, error);
    if (!reply)
        return NO;
    if (xpc_dictionary_get_uint64(reply, "status") != 0) {
        if (error) {
            const char *detail = xpc_dictionary_get_string(reply, "error");
            *error = switch_sap_client_error(detail ? @(detail) : @"store provisioning finish failed");
        }
        return NO;
    }
    return YES;
}

BOOL switch_sap_client_store_erase(NSError **error)
{
    xpc_object_t reply = switch_sap_client_send_with_timeout(6, nil, 0, 35, error);
    if (!reply)
        return NO;
    if (xpc_dictionary_get_uint64(reply, "status") != 0) {
        if (error) {
            const char *detail = xpc_dictionary_get_string(reply, "error");
            *error = switch_sap_client_error(detail ? @(detail) : @"store provisioning erase failed");
        }
        return NO;
    }
    return YES;
}

NSData *switch_sap_client_sign(NSData *data, NSError **error)
{
    return switch_sap_client_request(1, data, error);
}

NSDictionary<NSString *, NSString *> *switch_sap_client_grandslam(NSError **error)
{
    xpc_object_t reply = switch_sap_client_send_with_timeout(3, nil, 0, 185, error);
    if (!reply)
        return nil;
    uint64_t status = xpc_dictionary_get_uint64(reply, "status");
    if (status != 0) {
        if (error) {
            const char *message = xpc_dictionary_get_string(reply, "error");
            *error = switch_sap_client_error(message ? @(message) : @"GrandSlam request failed");
        }
        return nil;
    }
    NSMutableDictionary *headers = [NSMutableDictionary new];
    xpc_dictionary_apply(reply, ^bool(const char *key, xpc_object_t value) {
        if (xpc_get_type(value) == XPC_TYPE_STRING)
            headers[@(key)] = @(xpc_string_get_string_ptr(value));
        return true;
    });
    if (!headers[@"X-Apple-I-MD"] || !headers[@"X-Apple-I-MD-M"]) {
        if (error)
            *error = switch_sap_client_error(@"SAP daemon returned incomplete GrandSlam data");
        return nil;
    }
    return headers;
}
