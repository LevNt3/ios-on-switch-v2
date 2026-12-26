// SPDX-License-Identifier: BSD-2-Clause-Patent
// See NVDECListener.h.
#include "NVDECListener.h"
#include <string.h>
#include "../../TegraNVDEC/nvidia/nvdec_drv.h"
#include "../../../kits/SwitchMediaClient/SwitchMediaListener.h"

_Static_assert(sizeof(nvdec_status_s) == NVDEC_STATUS_BYTES, "NVDEC's status record");

typedef struct {
    NVDECDone done;
    void *context;
    io_connect_t connection;
    uint32_t selector;
} NVDECListenerExtra;

static void onMessage(void *extra, IOReturn result, const io_user_reference_t *args)
{
    const NVDECListenerExtra *ex = extra;
    ex->done(ex->context, (uint32_t)args[0], result ? -5 : 0, (uint32_t)args[1], (uint32_t)args[2]);
}

static void onWait(SwitchMediaListener *l, void *extra, uint32_t fence, SwitchMediaRange range, const void *status)
{
    const NVDECListenerExtra *ex = extra;
    TegraNVDECWait wait = {.fence = fence, .invalidate_count = 1};
    wait.invalidate[0] = (TegraNVDECRange){range.handle, range.offset, range.length, range.reserved};
    const kern_return_t kr =
        nvdec_tunnel(ex->connection, ex->selector, TegraNVDECMethodWait, &wait, sizeof(wait), NULL, 0);
    nvdec_status_s stat = {0};
    if (!kr && status)
        memcpy(&stat, status, sizeof(stat));
    if (!switch_media_listener_stopped(l))
        ex->done(ex->context, fence, kr ? -5 : 0, stat.error_status, stat.mbs_correctly_decoded);
}

NVDECListener *nvdec_listener_start(io_connect_t connection, uint32_t selector, dispatch_queue_t queue, NVDECDone done,
                                    void *context)
{
    const NVDECListenerExtra extra = {done, context, connection, selector};
    const SwitchMediaListenerConfig cfg = {
        .tag = "AVD",
        .engine = "NVDEC",
        .service = "TegraNVDEC",
        .portType = SWITCH_NVDEC_COMPLETION_PORT,
        .minArgs = SWITCH_NVDEC_COMPLETION_ARGS,
        .onMessage = onMessage,
        .onWait = onWait,
        .extraInit = &extra,
        .extraBytes = sizeof(extra),
    };
    return (NVDECListener *)switch_media_listener_start(connection, queue, &cfg);
}

void nvdec_listener_submitted(NVDECListener *l, uint32_t fence, TegraNVDECRange range, const void *status)
{
    const SwitchMediaRange r = {range.handle, range.offset, range.length, range.reserved};
    switch_media_listener_submitted((SwitchMediaListener *)l, fence, r, status);
}

bool nvdec_listener_on_port(const NVDECListener *l)
{
    return switch_media_listener_on_port((const SwitchMediaListener *)l);
}

void nvdec_listener_stop(NVDECListener *l)
{
    switch_media_listener_stop((SwitchMediaListener *)l);
}
