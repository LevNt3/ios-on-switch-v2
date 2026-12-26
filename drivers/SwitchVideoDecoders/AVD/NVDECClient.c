// SPDX-License-Identifier: BSD-2-Clause-Patent
// See NVDECClient.h.
#include "NVDECClient.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <os/log.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include "NVDECListener.h"
#include "../../../kits/SwitchMediaClient/SwitchMediaClient.h"
#include "../../../kits/SwitchServiceWait/SwitchServiceWait.h"

enum {
    kServiceWaitMs = 20000,  // NVDEC's bring-up ends seconds into boot; only one that never ends waits this out
};

typedef struct {
    uint32_t magic;
    uint32_t method;
    TegraNVDECSubmit submit;
} SubmitPacket;

_Static_assert(offsetof(SubmitPacket, submit) == 8, "tunnel header must be 8 bytes");
_Static_assert(sizeof(SubmitPacket) == 8 + sizeof(TegraNVDECSubmit), "submit packet must have no padding");
_Static_assert(sizeof(TegraNVDECSubmit) <= SWITCH_MEDIA_TUNNEL_MAX_IN, "NVDEC submit fits tunnel buffer");
_Static_assert(offsetof(TegraNVDECInfo, abi_version) == 0, "abi_version must lead TegraNVDECInfo");

struct NVDECClient {
    SwitchMediaConnection conn;
    uint32_t codecs, features, jobs;
    SwitchMediaMap mappings;
    NVDECListener *listener;
    SubmitPacket submitPacket;
};

void *nvdec_buffer_va(const NVDECClient *c, uint32_t handle)
{
    return c ? switch_media_map_lookup(&c->mappings, handle) : NULL;
}

bool nvdec_service_wait(void)
{
    return switch_service_wait("TegraNVDEC", TEGRA_NVDEC_ABSENT_RESOURCE, kServiceWaitMs);
}

static bool serviceDecodes(const char *property)
{
    CFMutableDictionaryRef matching = IOServiceMatching("TegraNVDEC");
    if (!matching)
        return false;
    CFStringRef key = CFStringCreateWithCString(NULL, property, kCFStringEncodingASCII);
    const void *keys[] = {key}, *values[] = {kCFBooleanTrue};
    CFDictionaryRef match =
        CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(matching, CFSTR(kIOPropertyMatchKey), match);
    CFRelease(match);
    CFRelease(key);
    const io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (s)
        IOObjectRelease(s);
    return s != 0;
}

uint32_t nvdec_service_codecs(void)
{
    return (serviceDecodes(TEGRA_NVDEC_DECODES_H264) ? 1u << TEGRA_NVDEC_CODEC_H264 : 0) |
           (serviceDecodes(TEGRA_NVDEC_DECODES_VP9) ? 1u << TEGRA_NVDEC_CODEC_VP9 : 0) |
           (serviceDecodes(TEGRA_NVDEC_DECODES_HEVC) ? 1u << TEGRA_NVDEC_CODEC_HEVC : 0) |
           (serviceDecodes(TEGRA_NVDEC_DECODES_MPEG4) ? 1u << TEGRA_NVDEC_CODEC_MPEG4 : 0) |
           (serviceDecodes(TEGRA_NVDEC_DECODES_MPEG2) ? 1u << TEGRA_NVDEC_CODEC_MPEG12 : 0);
}

kern_return_t nvdec_tunnel(io_connect_t connection, uint32_t selector, uint32_t method, const void *in, size_t inSize,
                           void *out, size_t outSize)
{
    return switch_media_tunnel(connection, selector, TEGRA_NVDEC_TUNNEL_MAGIC, method, in, inSize, out, outSize);
}

static kern_return_t call(const NVDECClient *c, uint32_t method, const void *in, size_t inSize, void *out,
                          size_t outSize)
{
    return nvdec_tunnel(c->conn.connection, c->conn.selector, method, in, inSize, out, outSize);
}

NVDECClient *nvdec_open(int *error)
{
    static _Atomic uint32_t admitted = UINT32_MAX;
    NVDECClient *c = calloc(1, sizeof(*c));
    if (!c) {
        if (error)
            *error = kIOReturnNoMemory;
        return NULL;
    }
    const SwitchMediaOpenConfig cfg = {
        .serviceName = "TegraNVDEC",
        .openType = TEGRA_NVDEC_OPEN_TYPE,
        .tunnelMagic = TEGRA_NVDEC_TUNNEL_MAGIC,
        .probeMethod = TEGRA_NVDEC_TUNNEL_PROBE,
        .getInfoMethod = TegraNVDECMethodGetInfo,
        .abiVersion = TEGRA_NVDEC_ABI_VERSION,
        .admittedSelector = &admitted,
    };
    TegraNVDECInfo info;
    if (!switch_media_open(&cfg, &c->conn, &info, sizeof(info), error)) {
        free(c);
        return NULL;
    }
    c->codecs = info.codecs;
    c->features = info.features;
    c->jobs = info.jobs_in_flight;
    c->submitPacket.magic = TEGRA_NVDEC_TUNNEL_MAGIC;
    c->submitPacket.method = TegraNVDECMethodSubmit;
    return c;
}

uint32_t nvdec_codecs(const NVDECClient *c)
{
    return c->codecs;
}

uint32_t nvdec_jobs_in_flight(const NVDECClient *c)
{
    return c->jobs;
}

bool nvdec_can_present(const NVDECClient *c)
{
    return c->features & TEGRA_NVDEC_FEATURE_PRESENT;
}

bool switch_nvdec_can_export(const NVDECClient *c)
{
    return (c->features & SWITCH_NVDEC_FEATURE_NATIVE_OUTPUT) != 0;
}

int switch_nvdec_export(NVDECClient *c, const TegraNVDECPresent *picture)
{
    return call(c, SwitchNVDECMethodExport, picture, sizeof(*picture), NULL, 0);
}

int switch_nvdec_recycle(void *context, uint32_t handle, uint64_t bytes, void **address)
{
    NVDECClient *client = context;
    if (!switch_nvdec_can_export(client))
        return 0;
    const TegraNVDECBuffer request = {handle, 0};
    TegraNVDECBufferReply reply = {0};
    const int error = call(client, SwitchNVDECMethodBufferRecycle, &request, sizeof(request), &reply, sizeof(reply));
    if (error || reply.handle != handle || reply.reserved || reply.size < bytes || !reply.address)
        return -1;
    *address = (void *)(uintptr_t)reply.address;
    switch_media_map_remember(&client->mappings, handle, *address);
    return 0;
}

int nvdec_present(NVDECClient *c, const TegraNVDECPresent *present)
{
    return call(c, TegraNVDECMethodPresent, present, sizeof(*present), NULL, 0);
}

void nvdec_close(NVDECClient *c)
{
    if (!c)
        return;
    nvdec_listener_stop(c->listener);
    switch_media_close(&c->conn);  // the kernel waits for this connection's jobs and frees its buffers
    free(c);
}

extern os_log_t gAVDLog;

// The first failure is logged: its IOReturn tells NVDEC's memory running out from a mapping the kernel refused.
static void logOnce(int *flag, const char *what, kern_return_t kr, uint64_t size)
{
    if (__atomic_exchange_n(flag, 1, __ATOMIC_RELAXED))
        return;
    os_log_error(gAVDLog ? gAVDLog : OS_LOG_DEFAULT, "AVD: %{public}s %#x (%llu bytes)", what, kr,
                 (unsigned long long)size);
}

int nvdec_alloc(void *ctx, uint64_t size, uint32_t *handle, void **va)
{
    static int allocLogged;
    NVDECClient *c = ctx;
    const kern_return_t kr = switch_media_buffer_alloc(&c->conn, &c->mappings, TEGRA_NVDEC_TUNNEL_MAGIC,
                                                       TegraNVDECMethodBufferAlloc, size, handle, va);
    if (kr) {
        logOnce(&allocLogged, "NVDEC buffer alloc failed", kr, size);
        return -1;
    }
    return 0;
}

void nvdec_free(void *ctx, uint32_t handle)
{
    NVDECClient *c = ctx;
    switch_media_buffer_free(&c->conn, &c->mappings, TEGRA_NVDEC_TUNNEL_MAGIC, TegraNVDECMethodBufferFree, handle);
}

TegraNVDECSubmit *nvdec_submit_buffer(NVDECClient *c)
{
    return c ? &c->submitPacket.submit : NULL;
}

int nvdec_submit(void *ctx, const TegraNVDECSubmit *submit, TegraNVDECFence *reply)
{
    NVDECClient *c = ctx;
    const kern_return_t kr =
        submit == &c->submitPacket.submit
            ? switch_media_call_packet(c->conn.connection, c->conn.selector, &c->submitPacket, sizeof(c->submitPacket),
                                       reply, sizeof(*reply))
            : call(c, TegraNVDECMethodSubmit, submit, sizeof(*submit), reply, sizeof(*reply));
    if (kr)
        return -1;
    TegraNVDECRange status;
    if (c->listener && nvdec_status_range(submit, &status))
        nvdec_listener_submitted(c->listener, reply->fence, status, nvdec_buffer_va(c, status.handle));
    return 0;
}

int nvdec_wait(void *ctx, const TegraNVDECWait *wait)
{
    NVDECClient *c = ctx;
    return call(c, TegraNVDECMethodWait, wait, sizeof(*wait), NULL, 0) ? -1 : 0;
}

bool nvdec_listen(NVDECClient *c, dispatch_queue_t queue, NVDECDone done, void *context)
{
    if (c->listener || !(c->features & TEGRA_NVDEC_FEATURE_COMPLETION))
        return false;
    c->listener = nvdec_listener_start(c->conn.connection, c->conn.selector, queue, done, context);
    return c->listener != NULL;
}

bool nvdec_completions_on_port(const NVDECClient *c)
{
    return nvdec_listener_on_port(c->listener);
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
bool nvdec_buffer_stats(const NVDECClient *c, SwitchNVDECBufferStats *stats)
{
    return c && call(c, SwitchNVDECMethodBufferStats, NULL, 0, stats, sizeof(*stats)) == KERN_SUCCESS;
}
#endif

void nvdec_stop_listening(NVDECClient *c)
{
    nvdec_listener_stop(c->listener);
    c->listener = NULL;
}
