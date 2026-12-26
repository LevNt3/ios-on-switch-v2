// SPDX-License-Identifier: BSD-2-Clause-Patent
// See NVENCClient.h.
#include "NVENCClient.h"
#include <IOKit/IOKitLib.h>
#include <os/log.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include "AVEEmitter.h"
#include "NVENCListener.h"
#include "../../../kits/SwitchMediaClient/SwitchMediaClient.h"
#include "../../../kits/SwitchServiceWait/SwitchServiceWait.h"

extern os_log_t gLog;

typedef struct {
    uint32_t magic;
    uint32_t method;
    TegraNVENCSubmit submit;
} SubmitPacket;

_Static_assert(offsetof(SubmitPacket, submit) == 8, "tunnel header must be 8 bytes");
_Static_assert(sizeof(SubmitPacket) == 8 + sizeof(TegraNVENCSubmit), "submit packet must have no padding");
_Static_assert(sizeof(TegraNVENCSubmit) <= SWITCH_MEDIA_TUNNEL_MAX_IN, "NVENC submit fits tunnel buffer");
_Static_assert(offsetof(TegraNVENCInfo, abi_version) == 0, "abi_version must lead TegraNVENCInfo");

struct NVENCClient {
    SwitchMediaConnection conn;
    uint32_t features;
    SwitchMediaMap mappings;
    NVENCListener *listener;
    SubmitPacket submitPacket;
    SubmitPacket tilePackets[AVE_TILE_SLOTS];
};

void *nvenc_buffer_va(const NVENCClient *c, uint32_t handle)
{
    return c ? switch_media_map_lookup(&c->mappings, handle) : NULL;
}

bool nvenc_service_wait(void)
{
    return switch_service_wait("TegraNVENC", TEGRA_NVENC_ABSENT_RESOURCE, 20000);  // E3 comes seconds into boot
}

kern_return_t nvenc_tunnel(io_connect_t connection, uint32_t selector, uint32_t method, const void *in, size_t inSize,
                           void *out, size_t outSize)
{
    return switch_media_tunnel(connection, selector, TEGRA_NVENC_TUNNEL_MAGIC, method, in, inSize, out, outSize);
}

static kern_return_t call(const NVENCClient *c, uint32_t method, const void *in, size_t inSize, void *out,
                          size_t outSize)
{
    return nvenc_tunnel(c->conn.connection, c->conn.selector, method, in, inSize, out, outSize);
}

NVENCClient *nvenc_open(int *error)
{
    static _Atomic uint32_t admitted = UINT32_MAX;
    NVENCClient *c = calloc(1, sizeof(*c));
    if (!c) {
        if (error)
            *error = kIOReturnNoMemory;
        return NULL;
    }
    const SwitchMediaOpenConfig cfg = {
        .serviceName = "TegraNVENC",
        .openType = TEGRA_NVENC_OPEN_TYPE,
        .tunnelMagic = TEGRA_NVENC_TUNNEL_MAGIC,
        .probeMethod = TEGRA_NVENC_TUNNEL_PROBE,
        .getInfoMethod = TegraNVENCMethodGetInfo,
        .abiVersion = TEGRA_NVENC_ABI_VERSION,
        .admittedSelector = &admitted,
    };
    TegraNVENCInfo info;
    if (!switch_media_open(&cfg, &c->conn, &info, sizeof(info), error)) {
        free(c);
        return NULL;
    }
    c->features = info.features;
    c->submitPacket.magic = TEGRA_NVENC_TUNNEL_MAGIC;
    c->submitPacket.method = TegraNVENCMethodSubmit;
    for (unsigned i = 0; i < AVE_TILE_SLOTS; i++) {
        c->tilePackets[i].magic = TEGRA_NVENC_TUNNEL_MAGIC;
        c->tilePackets[i].method = TegraNVENCMethodSubmit;
    }
    return c;
}

bool nvenc_info(NVENCClient *c, TegraNVENCInfo *info)
{
    return call(c, TegraNVENCMethodGetInfo, NULL, 0, info, sizeof(*info)) == KERN_SUCCESS;
}

void nvenc_close(NVENCClient *c)
{
    if (!c)
        return;
    nvenc_listener_stop(c->listener);
    c->listener = NULL;
    switch_media_close(&c->conn);  // the kernel waits for this connection's jobs and frees its buffers
    free(c);
}

// The first failure is logged: its IOReturn tells NVENC's memory running out from a mapping the kernel refused.
static void logOnce(int *flag, const char *what, kern_return_t kr, uint64_t size)
{
    if (__atomic_exchange_n(flag, 1, __ATOMIC_RELAXED))
        return;
    os_log_error(gLog ? gLog : OS_LOG_DEFAULT, "AVE: %{public}s %#x (%llu bytes)", what, kr, (unsigned long long)size);
}

int nvenc_alloc(void *ctx, uint64_t size, uint32_t *handle, void **va)
{
    static int allocLogged;
    NVENCClient *c = ctx;
    const kern_return_t kr = switch_media_buffer_alloc(&c->conn, &c->mappings, TEGRA_NVENC_TUNNEL_MAGIC,
                                                       TegraNVENCMethodBufferAlloc, size, handle, va);
    if (kr) {
        logOnce(&allocLogged, "NVENC buffer alloc failed", kr, size);
        return -1;
    }
    return 0;
}

void nvenc_free(void *ctx, uint32_t handle)
{
    NVENCClient *c = ctx;
    switch_media_buffer_free(&c->conn, &c->mappings, TEGRA_NVENC_TUNNEL_MAGIC, TegraNVENCMethodBufferFree, handle);
}

TegraNVENCSubmit *nvenc_submit_buffer(NVENCClient *c)
{
    return c ? &c->submitPacket.submit : NULL;
}

TegraNVENCSubmit *nvenc_tile_submit_buffer(NVENCClient *c, uint32_t slot)
{
    return c && slot < AVE_TILE_SLOTS ? &c->tilePackets[slot].submit : NULL;
}

int nvenc_submit(void *ctx, const TegraNVENCSubmit *submit, uint32_t *fence, uint32_t *input)
{
    NVENCClient *c = ctx;
    TegraNVENCFence reply;
    const SubmitPacket *packet = NULL;
    if (submit == &c->submitPacket.submit) {
        packet = &c->submitPacket;
    } else {
        for (unsigned i = 0; i < AVE_TILE_SLOTS; i++) {
            if (submit == &c->tilePackets[i].submit) {
                packet = &c->tilePackets[i];
                break;
            }
        }
    }
    const kern_return_t kr =
        packet ? switch_media_call_packet(c->conn.connection, c->conn.selector, packet, sizeof(*packet), &reply,
                                          sizeof(reply))
               : call(c, TegraNVENCMethodSubmit, submit, sizeof(*submit), &reply, sizeof(reply));
    if (kr)
        return kr;
    *fence = reply.fence;
    if (input)
        *input = reply.input;
    TegraNVENCRange status;
    if (c->listener && nvenc_status_range(submit, &status)) {
        const uint8_t *base = nvenc_buffer_va(c, status.handle);
        nvenc_listener_submitted(c->listener, reply.fence, status, base ? base + status.offset : NULL);
    }
    return 0;
}

int nvenc_wait(void *ctx, const TegraNVENCWait *wait)
{
    NVENCClient *c = ctx;
    return call(c, TegraNVENCMethodWait, wait, sizeof(*wait), NULL, 0) ? -1 : 0;
}

bool nvenc_listen(NVENCClient *c, dispatch_queue_t queue, NVENCDone done, void *context)
{
    if (!c || c->listener || !(c->features & TEGRA_NVENC_FEATURE_COMPLETION))
        return false;
    c->listener = nvenc_listener_start(c->conn.connection, c->conn.selector, queue, done, context);
    return c->listener != NULL;
}

void nvenc_stop_listening(NVENCClient *c)
{
    if (!c)
        return;
    nvenc_listener_stop(c->listener);
    c->listener = NULL;
}

bool nvenc_completions_on_port(const NVENCClient *c)
{
    return c && nvenc_listener_on_port(c->listener);
}
