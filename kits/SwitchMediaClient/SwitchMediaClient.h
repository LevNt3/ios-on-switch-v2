// SPDX-License-Identifier: BSD-2-Clause-Patent
// User-space IOKit media client transport: tunnelled IOConnectCallStructMethod calls, selector probing,
// connection open/close, buffer alloc/free, and an O(1) open-addressed handle-to-VA map.
#ifndef SWITCH_MEDIA_CLIENT_H
#define SWITCH_MEDIA_CLIENT_H
#include <IOKit/IOKitLib.h>
#ifndef __cplusplus
#include <stdatomic.h>
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SWITCH_MEDIA_MAP_CAP = 128,
    SWITCH_MEDIA_MAP_MASK = SWITCH_MEDIA_MAP_CAP - 1,
    SWITCH_MEDIA_TUNNEL_HEADER_BYTES = 8,
    SWITCH_MEDIA_TUNNEL_MAX_IN = 4096 - SWITCH_MEDIA_TUNNEL_HEADER_BYTES,
};

typedef struct {
    uint32_t handles[SWITCH_MEDIA_MAP_CAP];
    void *vas[SWITCH_MEDIA_MAP_CAP];
    uint32_t count;
} SwitchMediaMap;

typedef struct {
    io_connect_t connection;
    uint32_t selector;
} SwitchMediaConnection;

typedef struct {
    const char *serviceName;
    uint32_t openType;
    uint32_t tunnelMagic;
    uint32_t probeMethod;
    uint32_t getInfoMethod;
    uint32_t abiVersion;
    _Atomic uint32_t *admittedSelector;
} SwitchMediaOpenConfig;

typedef struct {
    uint64_t size;
} SwitchMediaBufferAlloc;

typedef struct {
    uint32_t handle, reserved;
    uint64_t size;
    uint64_t address;
} SwitchMediaBufferReply;

typedef struct {
    uint32_t handle, reserved;
} SwitchMediaBuffer;

static inline void *switch_media_map_lookup(const SwitchMediaMap *map, uint32_t handle)
{
    if (!map || !handle)
        return NULL;
    uint32_t idx = handle & SWITCH_MEDIA_MAP_MASK;
    while (map->handles[idx]) {
        if (map->handles[idx] == handle)
            return map->vas[idx];
        idx = (idx + 1) & SWITCH_MEDIA_MAP_MASK;
    }
    return NULL;
}

void switch_media_map_remember(SwitchMediaMap *map, uint32_t handle, void *va);
void switch_media_map_forget(SwitchMediaMap *map, uint32_t handle);

kern_return_t switch_media_call_packet(io_connect_t connection, uint32_t selector, const void *packet,
                                       size_t packetSize, void *out, size_t outSize);
kern_return_t switch_media_tunnel(io_connect_t connection, uint32_t selector, uint32_t magic, uint32_t method,
                                  const void *in, size_t inSize, void *out, size_t outSize);

bool switch_media_open(const SwitchMediaOpenConfig *config, SwitchMediaConnection *conn, void *infoOut, size_t infoSize,
                       int *error);
void switch_media_close(SwitchMediaConnection *conn);

kern_return_t switch_media_buffer_alloc(const SwitchMediaConnection *conn, SwitchMediaMap *map, uint32_t magic,
                                        uint32_t allocMethod, uint64_t size, uint32_t *handle, void **va);
void switch_media_buffer_free(const SwitchMediaConnection *conn, SwitchMediaMap *map, uint32_t magic,
                              uint32_t freeMethod, uint32_t handle);

#ifdef __cplusplus
}
#endif

#endif
