// SPDX-License-Identifier: MIT
#import "TegraGM20BMetalInternal.h"
#import "SwitchSharedEvent.h"
#include "vic_convert.h"

#include <IOKit/IOKitLib.h>
#include <atomic>

namespace {

gm20b::UnfairMutex gVicLock;
std::atomic<gm20b::SwitchVicSubmitHook> gVicTestHook{nullptr};
bool gVicProbed = false;
io_connect_t gVicConn = IO_OBJECT_NULL;
SwitchSharedEvent *gVicEvent = nil;
std::shared_ptr<gm20b::SharedEventLease> gVicLease;
uint64_t gVicSignal = 0;

bool ensureVicConnectionLocked()
{
    if (gVicTestHook.load(std::memory_order_acquire))
        return true;
    if (gVicProbed)
        return gVicConn != IO_OBJECT_NULL;
    gVicProbed = true;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleM2ScalerCSCDriver"));
    if (service == IO_OBJECT_NULL)
        return false;
    const kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &gVicConn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS)
        gVicConn = IO_OBJECT_NULL;
    return gVicConn != IO_OBJECT_NULL;
}

bool ensureVicEventLocked()
{
    if (!gRM || !gRM->sharedEvents)
        return false;
    if (gVicEvent && gVicLease && gVicLease->owner() == gRM->sharedEvents)
        return true;
    gVicEvent = [[SwitchSharedEvent alloc] initWithOptions:0];
    if (!gVicEvent)
        return false;
    gVicEvent.device = (id<MTLDevice>)gRM->device;
    gVicLease = sharedEventLease(gVicEvent);
    if (!gVicLease) {
        gVicEvent = nil;
        return false;
    }
    gVicSignal = 0;
    return true;
}

}  // namespace

namespace gm20b {

void setSwitchVicSubmitHookForTest(SwitchVicSubmitHook hook)
{
    std::lock_guard<UnfairMutex> hold(gVicLock);
    gVicTestHook.store(hook, std::memory_order_release);
    if (!hook) {
        gVicEvent = nil;
        gVicLease.reset();
        gVicSignal = 0;
    }
}

}  // namespace gm20b

bool gm20bVicAvailable()
{
    std::lock_guard<gm20b::UnfairMutex> hold(gVicLock);
    return (gVicTestHook.load(std::memory_order_acquire) != nullptr || ensureVicConnectionLocked()) &&
           ensureVicEventLocked();
}

bool gm20bVicConvertSurface(SwitchMetalTexture *t, SwitchMetalSharedEventWait &waitOut)
{
    if (!t || !t->_vicEligible || t->_vicFailed || !t->_vicDstSurface || !t->_vicSrcId || !t->_vicDstId)
        return false;
    std::lock_guard<gm20b::UnfairMutex> hold(gVicLock);
    gm20b::SwitchVicSubmitHook hook = gVicTestHook.load(std::memory_order_acquire);
    if (!hook && !ensureVicConnectionLocked())
        return false;
    if (!ensureVicEventLocked())
        return false;

    const uint64_t nextSignal = gVicSignal + 1;
    const mach_port_t eventPort = [gVicEvent eventPort];
    if (!eventPort)
        return false;

    const gm20b::SwitchVicRequest req =
        gm20b::makeVicConvertRequest(t->_vicSrcId, t->_vicDstId, uint32_t(t->_descriptor.width),
                                     uint32_t(t->_descriptor.height), eventPort, nextSignal);

    const kern_return_t kr = hook ? hook(req)
                                  : IOConnectCallStructMethod(gVicConn, gm20b::kSwitchVicSelectorTransform, &req,
                                                              sizeof req, nullptr, nullptr);
    if (kr != KERN_SUCCESS)
        return false;

    gVicSignal = nextSignal;
    waitOut = {};
    waitOut.event = (__bridge void *)gVicEvent;
    waitOut.lease = gVicLease;
    waitOut.value = nextSignal;
    return true;
}

bool gm20bVicFallbackToGpu(SwitchMetalTexture *t)
{
    if (!t || !t->_surface || !gRM || !gRM->raw)
        return false;
    gm20b::YcbcrPlan plan;
    if (ycbcrPlan(t->_descriptor, t->_surface, t->_plane, plan))
        return false;
    plan.nativePlanes = false;
    void *base = IOSurfaceGetBaseAddress(t->_surface);
    if (!gRM->raw->replaceYcbcrImageWithGpu(IOSurfaceGetID(t->_surface), base, IOSurfaceGetAllocSize(t->_surface),
                                            t->_surface, plan, uint32_t(t->_descriptor.width),
                                            uint32_t(t->_descriptor.height), t->_raw))
        return false;
    t->_vicEligible = false;
    t->_vicFailed = true;
    if (t->_vicDstSurface) {
        CFRelease(t->_vicDstSurface);
        t->_vicDstSurface = nullptr;
    }
    t->_vicDstId = 0;
    return true;
}
