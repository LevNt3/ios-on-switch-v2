// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#import <ImageIO/ImageIO.h>

#include "bootstrap/ctl/ctl_display.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <string>
#include <vector>

#include "bootstrap/ctl/ctl_codec.h"
#include "bootstrap/ctl/ctl_hid.h"
#include "drivers/TegraGM20B/TegraGM20BReadbackABI.h"

namespace {
constexpr uint8_t kSurfaceSentinel[4] = {0xde, 0xad, 0xbe, 0x00};

void fillSentinel(IOSurfaceRef surface, uint32_t width, uint32_t height)
{
    if (IOSurfaceLock(surface, 0, nullptr) != KERN_SUCCESS)
        return;
    auto *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
    const size_t stride = IOSurfaceGetBytesPerRow(surface);
    if (base && stride >= static_cast<size_t>(width) * 4u) {
        for (uint32_t y = 0; y < height; ++y) {
            uint8_t *row = base + y * stride;
            for (uint32_t x = 0; x < width; ++x)
                memcpy(row + static_cast<size_t>(x) * 4u, kSurfaceSentinel, 4u);
        }
    }
    IOSurfaceUnlock(surface, 0, nullptr);
}

bool surfaceChanged(const uint8_t *base, uint32_t width, uint32_t height, size_t stride)
{
    const uint32_t rows[3] = {0u, height / 2u, height > 0 ? height - 1u : 0u};
    for (uint32_t y : rows) {
        const uint8_t *row = base + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < width; ++x) {
            if (memcmp(row + static_cast<size_t>(x) * 4u, kSurfaceSentinel, 4u) != 0)
                return true;
        }
    }
    return false;
}

bool captureViaRenderServer(uint32_t width, uint32_t height, std::vector<uint8_t> *pixels, uint32_t *outW,
                            uint32_t *outH, uint32_t *outStride)
{
    void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
    if (!qc)
        return false;
    using GetPortFn = mach_port_t (*)(mach_port_t);
    using RenderDisplayFn = void (*)(mach_port_t, CFStringRef, IOSurfaceRef, int, int);
    const auto getPort = reinterpret_cast<GetPortFn>(dlsym(qc, "CARenderServerGetServerPort"));
    const auto renderDisplay = reinterpret_cast<RenderDisplayFn>(dlsym(qc, "CARenderServerRenderDisplay"));
    if (!getPort || !renderDisplay)
        return false;
    const mach_port_t port = getPort(0);
    if (port == MACH_PORT_NULL)
        return false;

    const uint32_t bytesPerRow = (width * 4u + 63u) & ~63u;
    const uint32_t allocSize = bytesPerRow * height;
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth : @(width),
        (__bridge NSString *)kIOSurfaceHeight : @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement : @(4),
        (__bridge NSString *)kIOSurfaceBytesPerRow : @(bytesPerRow),
        (__bridge NSString *)kIOSurfaceAllocSize : @(allocSize),
        (__bridge NSString *)kIOSurfacePixelFormat : @(0x42475241u),
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surface)
        return false;

    // CARenderServerRenderDisplay returns void; sentinel bytes detect silent rejection.
    fillSentinel(surface, width, height);

    bool ok = false;
    const CFStringRef names[2] = {CFSTR("LCD"), nullptr};
    for (CFStringRef displayName : names) {
        renderDisplay(port, displayName, surface, 0, 0);
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == KERN_SUCCESS) {
            const auto *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surface));
            const size_t stride = IOSurfaceGetBytesPerRow(surface);
            if (base && stride >= static_cast<size_t>(width) * 4u && surfaceChanged(base, width, height, stride)) {
                pixels->assign(base, base + stride * height);
                *outW = width;
                *outH = height;
                *outStride = static_cast<uint32_t>(stride);
                ok = true;
            }
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
        }
        if (ok)
            break;
    }
    CFRelease(surface);
    return ok;
}

class GpuReadbackClient {
    io_connect_t conn_ = IO_OBJECT_NULL;
    bool hasTunnel_ = false;
    uint32_t tunnel_ = 0;

    static constexpr uint32_t kOpenType = 0x4e56;
    static constexpr uint32_t kTunnelMagic = 0x4e56544e;
    static constexpr uint32_t kTunnelProbe = 0xffffffffu;
    static constexpr uint32_t kMapMethod = 12;
    static constexpr uint32_t kUnmapMethod = 13;

public:
    ~GpuReadbackClient()
    {
        if (conn_ != IO_OBJECT_NULL)
            IOServiceClose(conn_);
    }

    bool open()
    {
        const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));
        if (svc == IO_OBJECT_NULL)
            return false;
        const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), kOpenType, &conn_);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS)
            return false;
        const uint32_t probe[2] = {kTunnelMagic, kTunnelProbe};
        for (uint32_t sel = 0; sel < 256; ++sel) {
            if (IOConnectCallStructMethod(conn_, sel, probe, sizeof(probe), nullptr, nullptr) == KERN_SUCCESS) {
                hasTunnel_ = true;
                tunnel_ = sel;
                break;
            }
        }
        return true;
    }

    kern_return_t call(uint32_t method, const void *in, size_t inSize, void *out, size_t *outSize) const
    {
        if (!hasTunnel_)
            return IOConnectCallStructMethod(conn_, method, in, inSize, out, outSize);
        std::vector<uint8_t> buf(8 + inSize);
        const uint32_t hdr[2] = {kTunnelMagic, method};
        memcpy(buf.data(), hdr, 8);
        if (inSize > 0)
            memcpy(buf.data() + 8, in, inSize);
        return IOConnectCallStructMethod(conn_, tunnel_, buf.data(), buf.size(), out, outSize);
    }

    bool map(uint32_t token, uint64_t *addr, uint64_t *len) const
    {
        const uint32_t in[4] = {token, 1u, 0, 0};
        uint64_t reply[2] = {};
        size_t outSize = sizeof(reply);
        if (call(kMapMethod, in, sizeof(in), reply, &outSize) != KERN_SUCCESS || !reply[0])
            return false;
        *addr = reply[0];
        *len = reply[1];
        return true;
    }

    void unmap(uint32_t token, uint64_t addr) const
    {
        const uint32_t in[4] = {token, 0, static_cast<uint32_t>(addr & 0xffffffffu), static_cast<uint32_t>(addr >> 32)};
        (void)call(kUnmapMethod, in, sizeof(in), nullptr, nullptr);
    }
};

bool captureViaScanout(std::vector<uint8_t> *pixels, uint32_t *outW, uint32_t *outH, uint32_t *outStride)
{
    GpuReadbackClient gpu;
    if (!gpu.open())
        return false;
    TegraGM20BAbiReadback req = {TegraGM20BReadbackArm, 0};
    TegraGM20BAbiReadbackReply reply = {};
    size_t replySize = sizeof(reply);
    if (gpu.call(TegraGM20BMethodReadback, &req, sizeof(req), &reply, &replySize) != KERN_SUCCESS)
        return false;

    const auto disarm = [&] {
        TegraGM20BAbiReadback d = {TegraGM20BReadbackDisarm, 0};
        TegraGM20BAbiReadbackReply dr = {};
        size_t ds = sizeof(dr);
        (void)gpu.call(TegraGM20BMethodReadback, &d, sizeof(d), &dr, &ds);
    };

    for (unsigned i = 0;
         i < 60 && (reply.state == TegraGM20BReadbackArmed || reply.state == TegraGM20BReadbackInFlight); ++i) {
        const timespec ts = {0, 25000000L};
        nanosleep(&ts, nullptr);
        req = {TegraGM20BReadbackQuery, 0};
        replySize = sizeof(reply);
        if (gpu.call(TegraGM20BMethodReadback, &req, sizeof(req), &reply, &replySize) != KERN_SUCCESS) {
            disarm();
            return false;
        }
    }
    if (reply.state != TegraGM20BReadbackDone || reply.width == 0 || reply.height == 0) {
        disarm();
        return false;
    }
    const size_t bytes = static_cast<size_t>(reply.width) * static_cast<size_t>(reply.height) * 4u;
    const uint32_t token = reply.scanout_token ? reply.scanout_token : reply.framebuffer_token;
    uint64_t addr = 0;
    uint64_t len = 0;
    if (!gpu.map(token, &addr, &len) || len < bytes) {
        if (addr)
            gpu.unmap(token, addr);
        disarm();
        return false;
    }
    const auto *src = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(addr));
    pixels->assign(src, src + bytes);
    *outW = reply.width;
    *outH = reply.height;
    *outStride = reply.width * 4u;
    gpu.unmap(token, addr);
    disarm();
    return true;
}

bool encodePng(const std::vector<uint8_t> &bgra, uint32_t width, uint32_t height, NSData **outData)
{
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!space)
        return false;
    CGDataProviderRef provider = CGDataProviderCreateWithData(nullptr, bgra.data(), bgra.size(), nullptr);
    if (!provider) {
        CGColorSpaceRelease(space);
        return false;
    }
    const CGBitmapInfo info =
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) | static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst);
    CGImageRef image = CGImageCreate(width, height, 8, 32, static_cast<size_t>(width) * 4u, space, info, provider,
                                     nullptr, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(space);
    if (!image)
        return false;

    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef dest =
        CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, nullptr);
    bool ok = false;
    if (dest) {
        CGImageDestinationAddImage(dest, image, nullptr);
        ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    CGImageRelease(image);
    if (!ok)
        return false;
    *outData = png;
    return true;
}

bool writeAllFd(int fd, const uint8_t *data, size_t len)
{
    size_t written = 0;
    while (written < len) {
        const ssize_t n = write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return true;
}

bool writeFileAtomic(const char *path, NSData *data)
{
    const auto *bytes = static_cast<const uint8_t *>(data.bytes);
    const size_t len = data.length;
    if (strcmp(path, "-") == 0)
        return writeAllFd(STDOUT_FILENO, bytes, len);
    const std::string tmp = std::string(path) + ".tmp." + std::to_string(getpid());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    const bool ok = writeAllFd(fd, bytes, len) && close(fd) == 0;
    if (!ok) {
        unlink(tmp.c_str());
        return false;
    }
    if (rename(tmp.c_str(), path) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}
}  // namespace

bool switch_ctl_query_display_size(uint32_t *width, uint32_t *height)
{
    void *lib = dlopen("/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer", RTLD_NOW);
    if (!lib)
        return false;
    using GetMainFn = kern_return_t (*)(void **);
    using GetSizeFn = kern_return_t (*)(void *, CGSize *);
    const auto getMain = reinterpret_cast<GetMainFn>(dlsym(lib, "IOMobileFramebufferGetMainDisplay"));
    const auto getSize = reinterpret_cast<GetSizeFn>(dlsym(lib, "IOMobileFramebufferGetDisplaySize"));
    if (!getMain || !getSize)
        return false;
    void *conn = nullptr;
    CGSize sz = CGSizeZero;
    if (getMain(&conn) != KERN_SUCCESS || !conn || getSize(conn, &sz) != KERN_SUCCESS)
        return false;
    if (sz.width <= 0 || sz.height <= 0)
        return false;
    *width = static_cast<uint32_t>(sz.width);
    *height = static_cast<uint32_t>(sz.height);
    return true;
}

int switch_ctl_cmd_screenshot(int argc, char **argv)
{
    if (argc < 1) {
        fprintf(stderr, "usage: switch-ctl screenshot <path.png|-> [--rotate auto|none|90|180|270] "
                        "[--source auto|render|scanout]\n");
        return 2;
    }
    const char *outPath = argv[0];
    std::string rotateMode = "auto";
    std::string sourceMode = "auto";
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--rotate") == 0 && i + 1 < argc) {
            rotateMode = switch_ctl_lower(argv[++i]);
        } else if (strcmp(argv[i], "--source") == 0 && i + 1 < argc) {
            sourceMode = switch_ctl_lower(argv[++i]);
        } else {
            fprintf(stderr, "switch-ctl screenshot: unknown option: %s\n", argv[i]);
            return 2;
        }
    }
    if (sourceMode != "auto" && sourceMode != "render" && sourceMode != "scanout") {
        fprintf(stderr, "switch-ctl screenshot: invalid --source: %s\n", sourceMode.c_str());
        return 2;
    }

    @autoreleasepool {
        SwitchHIDInjectInfo info = {};
        const bool haveInfo = switch_ctl_query_info(&info);
        uint32_t panelW = haveInfo && info.reportWidth ? info.reportWidth : 720u;
        uint32_t panelH = haveInfo && info.reportHeight ? info.reportHeight : 1280u;
        const bool portraitNative = haveInfo ? (info.portraitNative != 0) : (panelW < panelH);
        const uint8_t orientation = haveInfo ? info.orientation : 4u;
        (void)switch_ctl_query_display_size(&panelW, &panelH);

        unsigned degrees = 0;
        if (rotateMode == "auto") {
            degrees = switch_ctl_auto_rotation(portraitNative, orientation);
        } else if (rotateMode == "none" || rotateMode == "0") {
            degrees = 0;
        } else if (rotateMode == "90") {
            degrees = 90;
        } else if (rotateMode == "180") {
            degrees = 180;
        } else if (rotateMode == "270") {
            degrees = 270;
        } else {
            fprintf(stderr, "switch-ctl screenshot: invalid --rotate: %s\n", rotateMode.c_str());
            return 2;
        }

        std::vector<uint8_t> raw;
        uint32_t capW = 0;
        uint32_t capH = 0;
        uint32_t capStride = 0;
        bool captured = false;
        if (sourceMode == "auto" || sourceMode == "render")
            captured = captureViaRenderServer(panelW, panelH, &raw, &capW, &capH, &capStride);
        if (!captured && (sourceMode == "auto" || sourceMode == "scanout"))
            captured = captureViaScanout(&raw, &capW, &capH, &capStride);
        if (!captured) {
            fprintf(stderr, "switch-ctl screenshot: failed to capture display (source=%s)\n", sourceMode.c_str());
            return 1;
        }

        std::vector<uint8_t> rotated;
        uint32_t outW = 0;
        uint32_t outH = 0;
        if (!switch_ctl_rotate_bgra(raw.data(), capW, capH, capStride, degrees, &rotated, &outW, &outH)) {
            fprintf(stderr, "switch-ctl screenshot: pixel rotation failed\n");
            return 1;
        }
        NSData *png = nil;
        if (!encodePng(rotated, outW, outH, &png) || !png) {
            fprintf(stderr, "switch-ctl screenshot: PNG encoding failed\n");
            return 1;
        }
        if (!writeFileAtomic(outPath, png)) {
            fprintf(stderr, "switch-ctl screenshot: failed writing %s: %s\n", outPath, strerror(errno));
            return 1;
        }
        return 0;
    }
}
