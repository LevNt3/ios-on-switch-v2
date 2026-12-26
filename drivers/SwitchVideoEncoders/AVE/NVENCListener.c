// SPDX-License-Identifier: BSD-2-Clause-Patent
// See NVENCListener.h.
#include "NVENCListener.h"
#include <string.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "../../TegraNVENC/nvidia/nvenc_drv.h"
#pragma clang diagnostic pop
#include "../../../kits/SwitchMediaClient/SwitchMediaListener.h"

_Static_assert(sizeof(nvenc_pic_stat_s) == NVENC_STATUS_BYTES, "NVENC's status record");

typedef struct {
    NVENCDone done;
    void *context;
    io_connect_t connection;
    uint32_t selector;
} NVENCListenerExtra;

static void onMessage(void *extra, IOReturn result, const io_user_reference_t *args)
{
    const NVENCListenerExtra *ex = extra;
    ex->done(ex->context, (uint32_t)args[0], result ? -5 : 0, (uint32_t)args[1], (uint32_t)args[2],
             (uint32_t)args[3]);
}

static void onWait(SwitchMediaListener *l, void *extra, uint32_t fence, SwitchMediaRange range, const void *status)
{
    const NVENCListenerExtra *ex = extra;
    TegraNVENCWait wait = {.fence = fence, .timeout_us = 1000000, .invalidate_count = 1};
    wait.invalidate[0] = (TegraNVENCRange){range.handle, range.offset, range.length, range.reserved};
    const kern_return_t kr =
        nvenc_tunnel(ex->connection, ex->selector, TegraNVENCMethodWait, &wait, sizeof(wait), NULL, 0);
    nvenc_pic_stat_s stat = {0};
    if (!kr && status)
        memcpy(&stat, status, sizeof(stat));
    if (!switch_media_listener_stopped(l))
        ex->done(ex->context, fence, kr ? -5 : 0, stat.error_status, stat.ucode_error_status, stat.total_bit_count);
}

NVENCListener *nvenc_listener_start(io_connect_t connection, uint32_t selector, dispatch_queue_t queue, NVENCDone done,
                                    void *context)
{
    const NVENCListenerExtra extra = {done, context, connection, selector};
    const SwitchMediaListenerConfig cfg = {
        .tag = "AVE",
        .engine = "NVENC",
        .service = "TegraNVENC",
        .portType = SWITCH_NVENC_COMPLETION_PORT,
        .minArgs = SWITCH_NVENC_COMPLETION_ARGS,
        .onMessage = onMessage,
        .onWait = onWait,
        .extraInit = &extra,
        .extraBytes = sizeof(extra),
    };
    return (NVENCListener *)switch_media_listener_start(connection, queue, &cfg);
}

void nvenc_listener_submitted(NVENCListener *l, uint32_t fence, TegraNVENCRange range, const void *status)
{
    const SwitchMediaRange r = {range.handle, range.offset, range.length, range.reserved};
    switch_media_listener_submitted((SwitchMediaListener *)l, fence, r, status);
}

bool nvenc_listener_on_port(const NVENCListener *l)
{
    return switch_media_listener_on_port((const SwitchMediaListener *)l);
}

void nvenc_listener_stop(NVENCListener *l)
{
    switch_media_listener_stop((SwitchMediaListener *)l);
}
