// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <CoreFoundation/CoreFoundation.h>
#include <gtest/gtest.h>
#include <cstring>
#include "kits/SwitchMediaClient/SwitchMediaClient.h"

namespace {
io_service_t gFakeService = 0x100;
kern_return_t gOpenResult = KERN_SUCCESS;
uint32_t gAdmittedSelector = 5;
uint32_t gAbiVersion = 12;
int gProbeCalls = 0;
int gCloseCalls = 0;
size_t gReplySizeOverride = 0;
bool gUseReplySizeOverride = false;
uint32_t gNextHandle = 1;
uint32_t gLastFreedHandle = 0;
}  // namespace

extern "C" {
const mach_port_t kIOMainPortDefault = MACH_PORT_NULL;

CFMutableDictionaryRef IOServiceMatching(const char *)
{
    return CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
}

io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef matching)
{
    if (matching)
        CFRelease(matching);
    return gFakeService;
}

kern_return_t IOObjectRelease(io_object_t)
{
    return KERN_SUCCESS;
}

kern_return_t IOServiceOpen(io_service_t, task_port_t, uint32_t, io_connect_t *connect)
{
    if (gOpenResult != KERN_SUCCESS)
        return gOpenResult;
    *connect = 0x42;
    return KERN_SUCCESS;
}

kern_return_t IOServiceClose(io_connect_t)
{
    gCloseCalls++;
    return KERN_SUCCESS;
}

kern_return_t IOConnectCallStructMethod(mach_port_t, uint32_t selector, const void *inputStruct, size_t inputStructCnt,
                                        void *outputStruct, size_t *outputStructCnt)
{
    if (inputStructCnt < 8)
        return kIOReturnBadArgument;
    uint32_t header[2];
    memcpy(header, inputStruct, sizeof(header));
    if (header[0] != 0x54455354u)
        return kIOReturnBadArgument;
    if (header[1] == 0xffffffffu) {
        gProbeCalls++;
        return selector == gAdmittedSelector ? KERN_SUCCESS : kIOReturnNotPermitted;
    }
    if (header[1] == 1u) {
        if (!outputStruct || !outputStructCnt || *outputStructCnt < sizeof(uint32_t))
            return kIOReturnBadArgument;
        memcpy(outputStruct, &gAbiVersion, sizeof(gAbiVersion));
        if (gUseReplySizeOverride)
            *outputStructCnt = gReplySizeOverride;
        return KERN_SUCCESS;
    }
    if (header[1] == 2u) {
        SwitchMediaBufferAlloc in = {};
        memcpy(&in, static_cast<const uint8_t *>(inputStruct) + 8, sizeof(in));
        SwitchMediaBufferReply reply = {gNextHandle++, 0, in.size, 0x10000000ull + in.size};
        memcpy(outputStruct, &reply, sizeof(reply));
        *outputStructCnt = sizeof(reply);
        return KERN_SUCCESS;
    }
    if (header[1] == 3u) {
        SwitchMediaBuffer in = {};
        memcpy(&in, static_cast<const uint8_t *>(inputStruct) + 8, sizeof(in));
        gLastFreedHandle = in.handle;
        return KERN_SUCCESS;
    }
    return kIOReturnUnsupported;
}
}  // extern "C"

TEST(SwitchMediaMap, HandlesCollisionsUpdatesAndBackwardShiftDeletion)
{
    SwitchMediaMap map = {};
    EXPECT_EQ(switch_media_map_lookup(&map, 0), nullptr);
    switch_media_map_remember(&map, 0, reinterpret_cast<void *>(0x1000));
    EXPECT_EQ(map.count, 0u);

    // Three keys that collide on the exact same bucket (mod 128).
    const uint32_t h1 = 7;
    const uint32_t h2 = 7 + 128;
    const uint32_t h3 = 7 + 256;
    const uint32_t h4 = 8;  // natural home sits directly inside the collision chain
    switch_media_map_remember(&map, h1, reinterpret_cast<void *>(0x1000));
    switch_media_map_remember(&map, h2, reinterpret_cast<void *>(0x2000));
    switch_media_map_remember(&map, h3, reinterpret_cast<void *>(0x3000));
    switch_media_map_remember(&map, h4, reinterpret_cast<void *>(0x4000));
    EXPECT_EQ(map.count, 4u);
    EXPECT_EQ(switch_media_map_lookup(&map, h1), reinterpret_cast<void *>(0x1000));
    EXPECT_EQ(switch_media_map_lookup(&map, h2), reinterpret_cast<void *>(0x2000));
    EXPECT_EQ(switch_media_map_lookup(&map, h3), reinterpret_cast<void *>(0x3000));
    EXPECT_EQ(switch_media_map_lookup(&map, h4), reinterpret_cast<void *>(0x4000));

    switch_media_map_remember(&map, h2, reinterpret_cast<void *>(0x2222));
    EXPECT_EQ(map.count, 4u);
    EXPECT_EQ(switch_media_map_lookup(&map, h2), reinterpret_cast<void *>(0x2222));

    switch_media_map_forget(&map, h1);
    EXPECT_EQ(map.count, 3u);
    EXPECT_EQ(switch_media_map_lookup(&map, h1), nullptr);
    EXPECT_EQ(switch_media_map_lookup(&map, h2), reinterpret_cast<void *>(0x2222));
    EXPECT_EQ(switch_media_map_lookup(&map, h3), reinterpret_cast<void *>(0x3000));
    EXPECT_EQ(switch_media_map_lookup(&map, h4), reinterpret_cast<void *>(0x4000));

    // Wrap-around collision at end of table (127, 127 + 128, 128).
    switch_media_map_remember(&map, 127, reinterpret_cast<void *>(0x7000));
    switch_media_map_remember(&map, 127 + 128, reinterpret_cast<void *>(0x7100));
    switch_media_map_remember(&map, 128, reinterpret_cast<void *>(0x8000));
    switch_media_map_forget(&map, 127);
    EXPECT_EQ(switch_media_map_lookup(&map, 127), nullptr);
    EXPECT_EQ(switch_media_map_lookup(&map, 127 + 128), reinterpret_cast<void *>(0x7100));
    EXPECT_EQ(switch_media_map_lookup(&map, 128), reinterpret_cast<void *>(0x8000));
}

TEST(SwitchMediaClient, ProbesSelectorCachesItAndTracksAllocFree)
{
    gFakeService = 0x100;
    gOpenResult = KERN_SUCCESS;
    gAdmittedSelector = 5;
    gAbiVersion = 12;
    gProbeCalls = 0;
    gCloseCalls = 0;
    gUseReplySizeOverride = false;
    gNextHandle = 1;
    gLastFreedHandle = 0;

    _Atomic uint32_t cachedSelector = UINT32_MAX;
    const SwitchMediaOpenConfig cfg = {"TestMedia", 1, 0x54455354u, 0xffffffffu, 1u, 12u, &cachedSelector};

    struct Info {
        uint32_t abi;
        uint32_t extra;
    } info = {};

    SwitchMediaConnection conn = {};
    int err = 0;
    ASSERT_TRUE(switch_media_open(&cfg, &conn, &info, sizeof(info), &err));
    EXPECT_EQ(conn.selector, 5u);
    EXPECT_EQ(gProbeCalls, 6);

    SwitchMediaMap map = {};
    uint32_t handle = 0;
    void *va = nullptr;
    ASSERT_EQ(switch_media_buffer_alloc(&conn, &map, 0x54455354u, 2u, 4096, &handle, &va), KERN_SUCCESS);
    EXPECT_EQ(handle, 1u);
    EXPECT_EQ(switch_media_map_lookup(&map, handle), va);

    switch_media_buffer_free(&conn, &map, 0x54455354u, 3u, handle);
    EXPECT_EQ(gLastFreedHandle, 1u);
    EXPECT_EQ(switch_media_map_lookup(&map, handle), nullptr);
    switch_media_close(&conn);
    EXPECT_EQ(gCloseCalls, 1);

    ASSERT_TRUE(switch_media_open(&cfg, &conn, &info, sizeof(info), &err));
    EXPECT_EQ(conn.selector, 5u);
    EXPECT_EQ(gProbeCalls, 6);
    switch_media_close(&conn);

    gUseReplySizeOverride = true;
    gReplySizeOverride = 2;
    EXPECT_FALSE(switch_media_open(&cfg, &conn, &info, sizeof(info), &err));
    EXPECT_EQ(err, kIOReturnIOError);

    uint8_t huge[SWITCH_MEDIA_TUNNEL_MAX_IN + 1] = {};
    EXPECT_EQ(switch_media_tunnel(1, 0, 0x54455354u, 1u, huge, sizeof(huge), nullptr, 0), kIOReturnBadArgument);
}
