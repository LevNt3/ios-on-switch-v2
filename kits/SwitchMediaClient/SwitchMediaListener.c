// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchMediaListener.h"
#include <IOKit/OSMessageNotification.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../SwitchRefusal/SwitchRefusal.h"

struct SwitchMediaListener {
    atomic_int references;
    atomic_bool stopped;
    const char *tag;
    const char *engine;
    uint32_t minArgs;
    SwitchMediaMessageFn onMessage;
    SwitchMediaWaitFn onWait;
    dispatch_queue_t queue;
    dispatch_source_t source;  // NULL: Wait fallback route
    mach_port_t port;
    _Alignas(16) uint8_t extra[];
};

typedef struct __attribute__((packed)) {
    mach_msg_header_t header;
    mach_msg_size_t size;
    natural_t type;
    io_user_reference_t reference[kOSAsyncRef64Count];
    IOReturn result;
} CompletionPrefix;

typedef struct {
    SwitchMediaListener *listener;
    uint32_t fence;
    SwitchMediaRange range;
    const void *status;
} PendingWait;

static const char kOnQueue = 0;

static void retain(SwitchMediaListener *l)
{
    atomic_fetch_add_explicit(&l->references, 1, memory_order_relaxed);
}

static void release(SwitchMediaListener *l)
{
    if (atomic_fetch_sub_explicit(&l->references, 1, memory_order_acq_rel) != 1)
        return;
    if (l->port != MACH_PORT_NULL)
        mach_port_mod_refs(mach_task_self(), l->port, MACH_PORT_RIGHT_RECEIVE, -1);
    dispatch_release(l->queue);
    free(l);
}

bool switch_media_listener_stopped(const SwitchMediaListener *l)
{
    return !l || atomic_load_explicit(&l->stopped, memory_order_acquire);
}

static void deliver(SwitchMediaListener *l, const uint8_t *bytes)
{
    CompletionPrefix prefix;
    memcpy(&prefix, bytes, sizeof(prefix));
    const uint32_t minSize = (uint32_t)(sizeof(prefix) + l->minArgs * sizeof(io_user_reference_t));
    const uint32_t count =
        prefix.size >= sizeof(IOReturn) ? (prefix.size - (uint32_t)sizeof(IOReturn)) / sizeof(io_user_reference_t) : 0;
    if (prefix.header.msgh_size < minSize || prefix.header.msgh_id != kOSNotificationMessageID ||
        prefix.type != kIOAsyncCompletionNotificationType || count < l->minArgs) {
        switch_refusal(l->tag, "media completion message not understood",
                       "%s size %u id %d type %u arguments %u: its picture is never answered", l->engine,
                       prefix.header.msgh_size, prefix.header.msgh_id, prefix.type, count);
        return;
    }
    io_user_reference_t args[SWITCH_MEDIA_MAX_COMPLETION_ARGS];
    memcpy(args, bytes + sizeof(prefix), l->minArgs * sizeof(io_user_reference_t));
    l->onMessage(l->extra, prefix.result, args);
}

static void received(void *context)
{
    SwitchMediaListener *l = context;

    union {
        mach_msg_header_t header;
        uint8_t bytes[sizeof(CompletionPrefix) + SWITCH_MEDIA_MAX_COMPLETION_ARGS * sizeof(io_user_reference_t) + 128 +
                      sizeof(mach_msg_max_trailer_t)];
    } m;

    while (!switch_media_listener_stopped(l)) {
        const mach_msg_return_t kr =
            mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), l->port, 0, MACH_PORT_NULL);
        if (kr == MACH_RCV_TIMED_OUT)
            return;
        if (kr != MACH_MSG_SUCCESS) {
            switch_refusal(l->tag, "media completion message lost",
                           "%s mach_msg %#x: a completion was dropped and its picture is never answered", l->engine, kr);
            return;
        }
        deliver(l, m.bytes);
    }
}

static void cancelled(void *context)
{
    release(context);
}

static void waited(void *context)
{
    PendingWait *p = context;
    SwitchMediaListener *l = p->listener;
    if (!switch_media_listener_stopped(l) && l->onWait)
        l->onWait(l, l->extra, p->fence, p->range, p->status);
    release(l);
    free(p);
}

static void nothing(void *context)
{
    (void)context;
}

SwitchMediaListener *switch_media_listener_start(io_connect_t connection, dispatch_queue_t queue,
                                                 const SwitchMediaListenerConfig *config)
{
    if (!queue || !config || !config->onMessage || config->minArgs > SWITCH_MEDIA_MAX_COMPLETION_ARGS)
        return NULL;
    SwitchMediaListener *l = calloc(1, sizeof(*l) + config->extraBytes);
    if (!l)
        return NULL;
    atomic_init(&l->references, 1);
    l->tag = config->tag ? config->tag : "SwitchMedia";
    l->engine = config->engine ? config->engine : "media";
    l->minArgs = config->minArgs;
    l->onMessage = config->onMessage;
    l->onWait = config->onWait;
    l->queue = queue;
    dispatch_retain(queue);
    if (config->extraInit && config->extraBytes)
        memcpy(l->extra, config->extraInit, config->extraBytes);
    dispatch_queue_set_specific(queue, &kOnQueue, l, NULL);

    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr == KERN_SUCCESS)
        kr = IOConnectSetNotificationPort(connection, config->portType, port, 0);
    dispatch_source_t source =
        kr == KERN_SUCCESS ? dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, queue) : NULL;
    if (source) {
        l->port = port;
        l->source = source;
        retain(l);
        dispatch_set_context(source, l);
        dispatch_source_set_event_handler_f(source, received);
        dispatch_source_set_cancel_handler_f(source, cancelled);
        dispatch_resume(source);
    } else {
        if (port != MACH_PORT_NULL)
            mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
        if (kr == KERN_SUCCESS)
            kr = kIOReturnNoMemory;
        switch_refusal(l->tag, "media completion port refused",
                       "%s error %#x: each %s job's Wait runs on the session's queue instead",
                       config->service ? config->service : l->engine, kr, l->engine);
    }
    return l;
}

void switch_media_listener_submitted(SwitchMediaListener *l, uint32_t fence, SwitchMediaRange range, const void *status)
{
    if (!l || l->source)
        return;
    PendingWait *p = malloc(sizeof(*p));
    if (!p)
        return;
    *p = (PendingWait){l, fence, range, status};
    retain(l);
    dispatch_async_f(l->queue, p, waited);
}

bool switch_media_listener_on_port(const SwitchMediaListener *l)
{
    return l && l->source;
}

void switch_media_listener_stop(SwitchMediaListener *l)
{
    if (!l)
        return;
    atomic_store_explicit(&l->stopped, true, memory_order_release);
    if (l->source) {
        dispatch_source_cancel(l->source);
        dispatch_release(l->source);
    }
    if (dispatch_get_specific(&kOnQueue) != l)
        dispatch_sync_f(l->queue, NULL, nothing);
    release(l);
}
