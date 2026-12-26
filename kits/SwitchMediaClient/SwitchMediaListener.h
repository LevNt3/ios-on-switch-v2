// SPDX-License-Identifier: BSD-2-Clause-Patent
// Async IOKit completion listener over a Mach notification port on a caller's serial dispatch queue,
// with per-job Wait fallback when a sandbox refuses IOConnectSetNotificationPort.
#ifndef SWITCH_MEDIA_LISTENER_H
#define SWITCH_MEDIA_LISTENER_H
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SWITCH_MEDIA_MAX_COMPLETION_ARGS = 8,
};

typedef struct SwitchMediaListener SwitchMediaListener;

typedef struct {
    uint32_t handle, offset, length, reserved;
} SwitchMediaRange;

typedef void (*SwitchMediaMessageFn)(void *extra, IOReturn result, const io_user_reference_t *args);
typedef void (*SwitchMediaWaitFn)(SwitchMediaListener *listener, void *extra, uint32_t fence, SwitchMediaRange range,
                                  const void *status);

typedef struct {
    const char *tag;
    const char *engine;
    const char *service;
    uint32_t portType;
    uint32_t minArgs;
    SwitchMediaMessageFn onMessage;
    SwitchMediaWaitFn onWait;
    const void *extraInit;
    size_t extraBytes;
} SwitchMediaListenerConfig;

SwitchMediaListener *switch_media_listener_start(io_connect_t connection, dispatch_queue_t queue,
                                                 const SwitchMediaListenerConfig *config);
void switch_media_listener_submitted(SwitchMediaListener *listener, uint32_t fence, SwitchMediaRange range,
                                     const void *status);
void switch_media_listener_stop(SwitchMediaListener *listener);
bool switch_media_listener_on_port(const SwitchMediaListener *listener);
bool switch_media_listener_stopped(const SwitchMediaListener *listener);

#ifdef __cplusplus
}
#endif

#endif
