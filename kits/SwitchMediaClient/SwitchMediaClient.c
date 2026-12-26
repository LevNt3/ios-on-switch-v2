// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchMediaClient.h"
#include <mach/mach.h>
#include <string.h>

void switch_media_map_remember(SwitchMediaMap *map, uint32_t handle, void *va)
{
    if (!map || !handle)
        return;
    uint32_t idx = handle & SWITCH_MEDIA_MAP_MASK;
    while (map->handles[idx]) {
        if (map->handles[idx] == handle) {
            map->vas[idx] = va;
            return;
        }
        idx = (idx + 1) & SWITCH_MEDIA_MAP_MASK;
    }
    if (map->count >= SWITCH_MEDIA_MAP_CAP - 1)
        return;
    map->handles[idx] = handle;
    map->vas[idx] = va;
    map->count++;
}

void switch_media_map_forget(SwitchMediaMap *map, uint32_t handle)
{
    if (!map || !handle)
        return;
    uint32_t idx = handle & SWITCH_MEDIA_MAP_MASK;
    while (map->handles[idx] && map->handles[idx] != handle)
        idx = (idx + 1) & SWITCH_MEDIA_MAP_MASK;
    if (!map->handles[idx])
        return;

    uint32_t hole = idx;
    uint32_t cur = (hole + 1) & SWITCH_MEDIA_MAP_MASK;
    while (map->handles[cur]) {
        const uint32_t natural = map->handles[cur] & SWITCH_MEDIA_MAP_MASK;
        if (((cur - natural) & SWITCH_MEDIA_MAP_MASK) >= ((cur - hole) & SWITCH_MEDIA_MAP_MASK)) {
            map->handles[hole] = map->handles[cur];
            map->vas[hole] = map->vas[cur];
            hole = cur;
        }
        cur = (cur + 1) & SWITCH_MEDIA_MAP_MASK;
    }
    map->handles[hole] = 0;
    map->vas[hole] = NULL;
    map->count--;
}

kern_return_t switch_media_call_packet(io_connect_t connection, uint32_t selector, const void *packet,
                                       size_t packetSize, void *out, size_t outSize)
{
    size_t size = outSize;
    const kern_return_t kr =
        IOConnectCallStructMethod(connection, selector, packet, packetSize, out, out ? &size : NULL);
    if (kr != KERN_SUCCESS)
        return kr;
    if (out && size != outSize)
        return kIOReturnIOError;
    return KERN_SUCCESS;
}

kern_return_t switch_media_tunnel(io_connect_t connection, uint32_t selector, uint32_t magic, uint32_t method,
                                  const void *in, size_t inSize, void *out, size_t outSize)
{
    uint8_t buffer[SWITCH_MEDIA_TUNNEL_HEADER_BYTES + SWITCH_MEDIA_TUNNEL_MAX_IN];
    const uint32_t header[2] = {magic, method};
    if (inSize > SWITCH_MEDIA_TUNNEL_MAX_IN)
        return kIOReturnBadArgument;
    memcpy(buffer, header, SWITCH_MEDIA_TUNNEL_HEADER_BYTES);
    if (inSize)
        memcpy(buffer + SWITCH_MEDIA_TUNNEL_HEADER_BYTES, in, inSize);
    return switch_media_call_packet(connection, selector, buffer, SWITCH_MEDIA_TUNNEL_HEADER_BYTES + inSize, out,
                                    outSize);
}

bool switch_media_open(const SwitchMediaOpenConfig *config, SwitchMediaConnection *conn, void *infoOut, size_t infoSize,
                       int *error)
{
    if (!config || !conn || !infoOut || infoSize < sizeof(uint32_t)) {
        if (error)
            *error = kIOReturnBadArgument;
        return false;
    }
    memset(conn, 0, sizeof(*conn));
    const io_service_t service =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(config->serviceName));
    kern_return_t kr = service ? IOServiceOpen(service, mach_task_self(), config->openType, &conn->connection)
                               : kIOReturnNotFound;
    if (service)
        IOObjectRelease(service);
    if (kr == KERN_SUCCESS) {
        kr = kIOReturnNotPermitted;
        const uint32_t cached =
            config->admittedSelector ? atomic_load_explicit(config->admittedSelector, memory_order_acquire) : UINT32_MAX;
        if (cached != UINT32_MAX) {
            conn->selector = cached;
            kr = KERN_SUCCESS;
        }
        for (uint32_t sel = 0; sel < 64 && kr != KERN_SUCCESS; sel++) {
            if (switch_media_tunnel(conn->connection, sel, config->tunnelMagic, config->probeMethod, NULL, 0, NULL,
                                    0) == KERN_SUCCESS) {
                if (config->admittedSelector)
                    atomic_store_explicit(config->admittedSelector, sel, memory_order_release);
                conn->selector = sel;
                kr = KERN_SUCCESS;
            }
        }
    }
    if (kr == KERN_SUCCESS) {
        kr = switch_media_tunnel(conn->connection, conn->selector, config->tunnelMagic, config->getInfoMethod, NULL, 0,
                                 infoOut, infoSize);
        uint32_t abiVersion = 0;
        if (kr == KERN_SUCCESS) {
            memcpy(&abiVersion, infoOut, sizeof(abiVersion));
            if (abiVersion != config->abiVersion)
                kr = kIOReturnUnsupported;
        }
    }
    if (kr != KERN_SUCCESS) {
        switch_media_close(conn);
        if (error)
            *error = kr;
        return false;
    }
    return true;
}

void switch_media_close(SwitchMediaConnection *conn)
{
    if (!conn || !conn->connection)
        return;
    IOServiceClose(conn->connection);
    conn->connection = 0;
}

kern_return_t switch_media_buffer_alloc(const SwitchMediaConnection *conn, SwitchMediaMap *map, uint32_t magic,
                                        uint32_t allocMethod, uint64_t size, uint32_t *handle, void **va)
{
    const SwitchMediaBufferAlloc in = {size};
    SwitchMediaBufferReply reply;
    const kern_return_t kr =
        switch_media_tunnel(conn->connection, conn->selector, magic, allocMethod, &in, sizeof(in), &reply, sizeof(reply));
    if (kr != KERN_SUCCESS)
        return kr;
    *handle = reply.handle;
    *va = (void *)(uintptr_t)reply.address;
    switch_media_map_remember(map, reply.handle, *va);
    return KERN_SUCCESS;
}

void switch_media_buffer_free(const SwitchMediaConnection *conn, SwitchMediaMap *map, uint32_t magic,
                              uint32_t freeMethod, uint32_t handle)
{
    const SwitchMediaBuffer b = {handle, 0};
    switch_media_tunnel(conn->connection, conn->selector, magic, freeMethod, &b, sizeof(b), NULL, 0);
    switch_media_map_forget(map, handle);
}
