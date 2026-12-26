// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#include <xpc/xpc.h>

extern "C" xpc_connection_t switch_probe_mach_service(const char *, dispatch_queue_t,
                                                      uint64_t) __asm__("_xpc_connection_create_mach_service");

int main(void)
{
    @autoreleasepool {
        xpc_connection_t connection = switch_probe_mach_service("com.brunostjohn.switch.sapd", NULL, 0);
        if (!connection) {
            fprintf(stderr, "no connection\n");
            return 1;
        }
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block xpc_object_t reply = NULL;
        xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
            (void)event;
        });
        xpc_connection_activate(connection);
        xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(message, "op", 2);
        xpc_dictionary_set_uint64(message, "type", 0);
        xpc_connection_send_message_with_reply(connection, message, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                               ^(xpc_object_t response) {
                                                   reply = response;
                                                   dispatch_semaphore_signal(done);
                                               });
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 65 * NSEC_PER_SEC)) || !reply) {
            fprintf(stderr, "no reply\n");
            return 2;
        }
        printf("%s\n", xpc_copy_description(reply));
        size_t otpLength = 0, midLength = 0;
        xpc_dictionary_get_data(reply, "otp", &otpLength);
        xpc_dictionary_get_data(reply, "mid", &midLength);
        printf("status=%llu otp=%zu mid=%zu error=%s\n", xpc_dictionary_get_uint64(reply, "status"), otpLength,
               midLength, xpc_dictionary_get_string(reply, "error") ?: "");
    }
    return 0;
}
