// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchExternalScreen.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <mach/mach_time.h>
#include "SwitchDPProperties.h"
#include "SwitchDisplayPortService.h"
#include "TegraDisplayB.h"
#include "../NativeMobileDisplay/NativeLegacyRequest.h"
#include "../NativeMobileDisplay/SwitchSurfaceUse.h"
#include "../TegraDisplayFlip/TegraScanoutCopy.h"
#include "../TegraGM20B/TegraGM20BGpu.h"
#include "../TegraGM20B/TegraGM20BLayout.h"
#include "../TegraSMMU/TegraSMMU.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchTime/SwitchTime.h"

extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *), native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *), native_legacy_surface_planes(OSObject *);

OSDefineMetaClassAndStructors(SwitchExternalScreen, IOMobileFramebufferLegacy);

namespace {
constexpr uint32_t kLocationAccessibility = 2u, kLocationHarmony = 9u;
constexpr int64_t kMatrixOne = static_cast<int64_t>(1ULL << 32);

void setIdentityMatrix(int64_t matrix[9])
{
    memset(matrix, 0, sizeof(int64_t) * 9);
    matrix[0] = matrix[4] = matrix[8] = kMatrixOne;
}

uint64_t periodTicks(uint64_t period)
{
    const uint64_t ns = (period >> 32) * 1000000000u + ((uint64_t(uint32_t(period)) * 1000000000u) >> 32);
    return switch_abs_from_ns(ns);
}

IOService *createPlatformNub()
{
    auto *node = IORegistryEntry::fromPath("/arm-io/display-external", gIODTPlane);
    auto *nub = OSTypeAlloc(IOPlatformDevice);
    auto *platform = IOService::getPlatform();
    const bool inited = node && nub && platform && nub->init(node, gIODTPlane);
    OSSafeReleaseNULL(node);
    if (!inited) {
        OSSafeReleaseNULL(nub);
        return nullptr;
    }
    if (!nub->attach(platform)) {
        OSSafeReleaseNULL(nub);
        return nullptr;
    }
    if (!nub->start(platform)) {
        nub->detach(platform);
        OSSafeReleaseNULL(nub);
        return nullptr;
    }
    return nub;
}

void teardownPlatformNub(IOService *&nub)
{
    if (!nub)
        return;
    if (IOService *platform = IOService::getPlatform()) {
        nub->stop(platform);
        nub->detach(platform);
    }
    OSSafeReleaseNULL(nub);
}

}  // namespace

void SwitchExternalScreen::setConnected(bool value)
{
    __atomic_store_n(&connected, value, __ATOMIC_RELEASE);
}

bool SwitchExternalScreen::isConnected() const
{
    return __atomic_load_n(&connected, __ATOMIC_ACQUIRE);
}

void SwitchExternalScreen::publishRefresh(uint64_t period, uint64_t ticks)
{
    const uint32_t seq = __atomic_load_n(&refreshSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&refreshSeq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&refreshPeriod, period, __ATOMIC_RELAXED);
    __atomic_store_n(&interval, ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&refreshSeq, seq + 2u, __ATOMIC_RELEASE);
}

void SwitchExternalScreen::readRefresh(uint64_t &period, uint64_t &ticks) const
{
    for (;;) {
        const uint32_t s1 = __atomic_load_n(&refreshSeq, __ATOMIC_ACQUIRE);
        if (s1 & 1u)
            continue;
        const uint64_t p = __atomic_load_n(&refreshPeriod, __ATOMIC_RELAXED);
        const uint64_t iv = __atomic_load_n(&interval, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&refreshSeq, __ATOMIC_RELAXED) == s1) {
            period = p;
            ticks = iv;
            return;
        }
    }
}

void SwitchExternalScreen::detachSmmu()
{
    if (!mapped)
        return;
    tegra_smmu_detach(TEGRA_SMMU_ASID_DISPLAY_B, TEGRA_SMMU_DCB_ASID);
    mapped = false;
}

void SwitchExternalScreen::releaseEventSources()
{
    if (callbackLock) {
        IOLockLock(callbackLock);
        __atomic_store_n(&fenceStopping, true, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&fenceStopping, true, __ATOMIC_RELEASE);
    }
    if (fenceCall) {
        if (thread_call_cancel_wait(fenceCall))
            release();
        thread_call_free(fenceCall);
        fenceCall = nullptr;
    }
    if (readySource) {
        readySource->disable();
        if (loop)
            loop->removeEventSource(readySource);
        OSSafeReleaseNULL(readySource);
    }
    if (powerSource) {
        powerSource->disable();
        if (loop)
            loop->removeEventSource(powerSource);
        OSSafeReleaseNULL(powerSource);
    }
    if (completion) {
        completion->disable();
        if (loop)
            loop->removeEventSource(completion);
        OSSafeReleaseNULL(completion);
    }
}

void SwitchExternalScreen::clearTransport()
{
    transport = nullptr;
}

void SwitchExternalScreen::stop(IOService *provider)
{
    if (callbackLock) {
        IOLockLock(callbackLock);
        __atomic_store_n(&fenceStopping, true, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&fenceStopping, true, __ATOMIC_RELEASE);
    }
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchExternalScreen *>(owner);
                self->transport = nullptr;
                switch_gpu_ready_cancel(&self->ready);
                self->quiesceFence();
                self->drainSwapQueue();
                return kIOReturnSuccess;
            },
            this);
    }
    if (isConnected()) {
        setConnected(false);
        tegra_gm20b_set_external_scanout(0);
    }
    if (logicalPM) {
        PMstop();
        logicalPM = false;
    }
    releaseEventSources();
    IOMobileFramebufferLegacy::stop(provider);
    teardownPlatformNub(platformNub);
}

void SwitchExternalScreen::free()
{
    switch_gpu_ready_cancel(&ready);
    if (isConnected()) {
        setConnected(false);
        tegra_gm20b_set_external_scanout(0);
    }
    if (logicalPM) {
        PMstop();
        logicalPM = false;
    }
    releaseEventSources();
    OSSafeReleaseNULL(platformNub);
    OSSafeReleaseNULL(loop);
    if (callbackLock) {
        IOLockFree(callbackLock);
        callbackLock = nullptr;
    }
    if (colorLock) {
        IOLockFree(colorLock);
        colorLock = nullptr;
    }
    clearLayerState();
    if (slots) {
        for (unsigned i = 0; i < kSlots; ++i)
            releaseSlot(i, false);
        IODelete(slots, Slot, kSlots);
        slots = nullptr;
    }
    if (validatedCache) {
        IODelete(validatedCache, ValidatedCacheEntry, kValidatedCache);
        validatedCache = nullptr;
    }
    detachSmmu();
    switch_dma_free(&tables);
    tables = {};
    IOMobileFramebufferLegacy::free();
}

bool SwitchExternalScreen::begin(SwitchDisplayPort *port, IOWorkLoop *workLoop)
{
    if (!workLoop || workLoop != getWorkLoop())
        return false;
    slots = IONewZero(Slot, kSlots);
    validatedCache = IONewZero(ValidatedCacheEntry, kValidatedCache);
    if (!slots || !validatedCache)
        return false;
    // DC B's page tables are one physically contiguous run, taken at boot: hours in, a dock finds memory too fragmented
    // for a run this long, and every swap would then search for it again.
    if (!switch_dma_alloc(&tables, kTablePages * 4096u) || !domain.init(tables.va, tables.pa, kTablePages) ||
        !domain.reserve(kSlotBase, kSlots * kSlotSpan)) {
        switch_dma_free(&tables);
        tables = {};
        IOLog("SwitchDisplayPort: external scanout: no %u KiB contiguous below 4 GiB for DC B's SMMU tables\n",
              kTablePages * 4u);
        return false;
    }
    transport = port;
    loop = workLoop;
    loop->retain();
    setIdentityMatrix(harmonyMatrix);
    setIdentityMatrix(accessibilityMatrix);
    colorLock = IOLockAlloc();
    callbackLock = IOLockAlloc();
    completion = IOInterruptEventSource::interruptEventSource(this, &completionFired);
    readySource = IOInterruptEventSource::interruptEventSource(this, &readyFired);
    powerSource = IOInterruptEventSource::interruptEventSource(this, &powerFired);
    fenceStopping = false;
    fenceQuiescing = false;
    completionPending = false;
    fenceCall = thread_call_allocate_with_options(
        [](thread_call_param_t owner, thread_call_param_t) {
            auto *self = static_cast<SwitchExternalScreen *>(owner);
            self->fenceWork();
            self->release();
        },
        this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (!colorLock || !callbackLock || !completion || !readySource || !powerSource || !fenceCall ||
        loop->addEventSource(completion) != kIOReturnSuccess || loop->addEventSource(readySource) != kIOReturnSuccess ||
        loop->addEventSource(powerSource) != kIOReturnSuccess) {
        releaseEventSources();
        return false;
    }
    IOService *nub = createPlatformNub();
    if (!nub) {
        releaseEventSources();
        return false;
    }
    setName("SwitchExternalDisplay");
    setProperty("external", kOSBooleanTrue);
    setProperty("IOMFBDisplayExternal", kOSBooleanTrue);
    setInternalDisplay(false);
    publishScanoutLimits();
    const bool attachedSelf = attach(nub);
    if (!attachedSelf || !IOMobileFramebufferLegacy::start(nub)) {
        if (attachedSelf)
            IOService::detach(nub);
        teardownPlatformNub(nub);
        releaseEventSources();
        return false;
    }
    static IOPMPowerState states[2] = {};
    states[0].version = states[1].version = 1;
    states[1].capabilityFlags = kIOPMDeviceUsable;
    PMinit();
    logicalPM = initialized;
    if (!logicalPM) {
        IOMobileFramebufferLegacy::stop(nub);
        IOService::detach(nub);
        teardownPlatformNub(nub);
        releaseEventSources();
        return false;
    }
    nub->joinPMtree(this);
    IOReturn status = registerPowerDriver(this, states, 2);
    if (status == kIOReturnSuccess)
        status = changePowerStateToPriv(1);
    if (status != kIOReturnSuccess) {
        PMstop();
        logicalPM = false;
        IOMobileFramebufferLegacy::stop(nub);
        IOService::detach(nub);
        teardownPlatformNub(nub);
        releaseEventSources();
        return false;
    }
    platformNub = nub;
    return true;
}

// Never call loop->runAction() here: IOPM calls setPowerState() under the PM lock, which would AB-BA deadlock with
// work-loop threads waiting on IOPM transitions (e.g. PMstop / begin).
IOReturn SwitchExternalScreen::setPowerState(unsigned long ordinal, IOService *whatDevice)
{
    if (ordinal > 1)
        return kIOReturnUnsupported;
    const IOReturn status = IOMobileFramebufferLegacy::setPowerState(ordinal, whatDevice);
    if (whatDevice != nullptr && status >= 0 && callbackLock != nullptr) {
        IOLockLock(callbackLock);
        if (!__atomic_load_n(&fenceStopping, __ATOMIC_ACQUIRE) && powerSource != nullptr) {
            __atomic_store_n(&pendingPowerState, ordinal == 0 ? 1u : 2u, __ATOMIC_RELEASE);
            powerSource->interruptOccurred(nullptr, nullptr, 0);
        }
        IOLockUnlock(callbackLock);
    }
    return status;
}

void SwitchExternalScreen::powerFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchExternalScreen *>(owner);
    const uint32_t state = __atomic_exchange_n(&self->pendingPowerState, 0u, __ATOMIC_ACQ_REL);
    if (state == 1u) {
        self->quiesceFence();
        self->drainSwapQueue();
    } else if (state == 2u && self->dcb != nullptr) {
        struct {
            uint32_t skipRequested, requested, skipPowered, powered;
            uint8_t changed;
            uint8_t pad[11];
        } power = {1, 0, 0, 1, 1, {}};

        self->setDisplayPowerState(&power, false);
        self->kickSwapQueue();
    }
}

void SwitchExternalScreen::quiesceFence()
{
    switch_gpu_ready_cancel(&ready);
    if (callbackLock) {
        IOLockLock(callbackLock);
        __atomic_store_n(&fenceQuiescing, true, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&fenceQuiescing, true, __ATOMIC_RELEASE);
    }
    if (fenceCall && thread_call_cancel_wait(fenceCall))
        release();
    if (callbackLock) {
        IOLockLock(callbackLock);
        staleExternalFences = externalFences;
        __atomic_store_n(&completionPending, false, __ATOMIC_RELEASE);
        __atomic_store_n(&fenceQuiescing, false, __ATOMIC_RELEASE);
        IOLockUnlock(callbackLock);
    } else {
        __atomic_store_n(&completionPending, false, __ATOMIC_RELEASE);
        __atomic_store_n(&fenceQuiescing, false, __ATOMIC_RELEASE);
    }
    if (gpuPending) {
        gpuPending = false;
        ++linkGeneration;
        const bool gone = !connected;
        for (unsigned w = 0; w < kWindows; ++w) {
            const int k = drawing[w];
            drawing[w] = -1;
            if (k < 0 || slotShown(k))
                continue;
            if (gone)
                releaseSlot(static_cast<unsigned>(k));
            else
                releaseRead(static_cast<unsigned>(k));
        }
        if (pending) {
            retire(pending, false);
            pending = nullptr;
        }
    }
}

namespace {
struct Limit {
    const char *key;
    uint64_t value;
};

bool publishLimits(IOService *screen, const char *name, const Limit *limits, unsigned count, unsigned bits)
{
    auto *dictionary = OSDictionary::withCapacity(count);
    bool ok = dictionary != nullptr;
    for (unsigned i = 0; ok && i < count; ++i) {
        auto *number = OSNumber::withNumber(limits[i].value, bits);
        ok = number && dictionary->setObject(limits[i].key, number);
        OSSafeReleaseNULL(number);
    }
    if (ok)
        ok = screen->setProperty(name, dictionary);
    OSSafeReleaseNULL(dictionary);
    return ok;
}
}

#if SWITCH_IPSW_KIND_24B119
static_assert(switch_external::kPackedYuvUnsupported, "24B119 copies detached video to packed 10-bit without the key");
#endif

void SwitchExternalScreen::publishScanoutLimits()
{
    const auto &published = switch_external::kPublished;
    constexpr unsigned count = sizeof(published) / sizeof(published[0]);
    for (unsigned first = 0; first < count;) {
        unsigned end = first + 1;
        while (end < count && !strcmp(published[end].dictionary, published[first].dictionary))
            ++end;
        auto *dictionary = OSDictionary::withCapacity(end - first);
        bool ok = dictionary != nullptr;
        for (unsigned i = first; ok && i < end; ++i) {
            auto *number = OSNumber::withNumber(published[i].value, published[i].bits);
            ok = number && dictionary->setObject(published[i].key, number);
            OSSafeReleaseNULL(number);
        }
        if (ok)
            setProperty(published[first].dictionary, dictionary);
        OSSafeReleaseNULL(dictionary);
        first = end;
    }
    if (switch_external::kPackedYuvUnsupported)
        setProperty("IOMFBYUVPackedUnSupported", true);
    setProperty("IOMFBDisableFlip", true);
    publishSourceLimits(SWITCH_DP_MAX_PIXEL_KHZ * 1000u);
}

bool SwitchExternalScreen::publishSourceLimits(uint32_t clockHz)
{
    const Limit source[] = {{"MaxSrcRectWidth", SWITCH_DP_MAX_WIDTH},
                            {"MaxSrcRectTotal", uint64_t{SWITCH_DP_MAX_WIDTH} * SWITCH_DP_MAX_HEIGHT},
                            {"MaxSrcBufferWidth", SWITCH_DP_MAX_WIDTH},
                            {"MaxSrcBufferHeight", SWITCH_DP_MAX_HEIGHT},
                            {"MaxVideoSrcDownscalingWidth", SWITCH_DP_MAX_WIDTH},
                            {"VideoClock", clockHz},
                            {"PixelClock", clockHz},
                            {"IOMFBCompressionSupport", 0}};
    return publishLimits(this, "IOMFBMaxSrcPixels", source, 8, 64);
}

bool SwitchExternalScreen::publishModes(OSString *uuid)
{
    auto *timings = OSArray::withCapacity(modes.count);
    auto *preferred = OSArray::withCapacity(1);
    auto *colors = OSArray::withCapacity(1);
    auto *color = switch_dp_color_element();
    bool ok = timings && preferred && colors && color && colors->setObject(color);
    unsigned best = 0;
    for (unsigned i = 1; i < modes.count; ++i)
        if (switch_dp_prefer(&modes.modes[i], &modes.modes[best]))
            best = i;
    uint32_t clockKHz = 0;
    for (unsigned i = 0; ok && i < modes.count; ++i) {
        modes.modes[i].preferred = i == best;
        auto *timing = switch_dp_timing_element(&modes.modes[i], i + 1, colors);
        ok = timing && timings->setObject(timing);
        if (ok && i == best)
            ok = preferred->setObject(timing);
        if (clockKHz < modes.modes[i].pixel_khz)
            clockKHz = modes.modes[i].pixel_khz;
        OSSafeReleaseNULL(timing);
    }
    auto *wire = OSDictionary::withCapacity(1);
    auto *name = OSString::withCString("DP");
    ok = ok && timings->getCount() && wire && name && wire->setObject("Downstream", name);
    ok = ok && publishSourceLimits(clockKHz * 1000u) && setProperty("TimingElements", timings) &&
         setProperty("PreferredTimingElements", preferred) && setProperty("ColorElements", colors) &&
         setProperty("Transport", wire) && setProperty("IOMFBUUID", uuid);
    if (!ok)
        IOLog("SwitchDisplayPort: no publishable external display timings\n");
    OSSafeReleaseNULL(name);
    OSSafeReleaseNULL(wire);
    OSSafeReleaseNULL(color);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(preferred);
    OSSafeReleaseNULL(timings);
    return ok;
}

void SwitchExternalScreen::publishActiveGeometry()
{
    uint64_t geometry = 0;
    if (connected && device == 2 && selectedMode >= 0 && static_cast<unsigned>(selectedMode) < modes.count) {
        const auto &selected = modes.modes[selectedMode];
        geometry = (static_cast<uint64_t>(selected.hactive) << 32) | selected.vactive;
    }
    __atomic_store_n(&activeGeometry, geometry, __ATOMIC_RELEASE);
}

void SwitchExternalScreen::drainSwapQueue()
{
    if (!gpuPending) {
        for (const auto *request = pendingSwapRequest(); request; request = pendingSwapRequest()) {
            // Unplugged, the records would hold the clone's surfaces until free(): detach cleared them.
            if (connected)
                recordLayers(reinterpret_cast<const uint8_t *>(request));
            if (!retire(request, false))
                break;
        }
    }
}

bool SwitchExternalScreen::publish(const struct switch_dp_mode_list &list, const uint8_t *edid, unsigned bytes)
{
    selectedMode = -1;
    publishActiveGeometry();
    auto *uuid = switch_dp_edid_uuid(edid);
    modes = list;
    const bool published = uuid && publishModes(uuid) && setProperty("EDID", const_cast<uint8_t *>(edid), bytes);
    OSSafeReleaseNULL(uuid);
    if (!published) {
        setConnected(false);
        publishActiveGeometry();
        clearSinkProperties();
        return false;
    }
    setConnected(true);
    publishActiveGeometry();
    unsigned best = 0;
    for (unsigned i = 0; i < modes.count; ++i)
        if (modes.modes[i].preferred) {
            best = i;
            break;
        }
    if (modes.count) {
        const uint64_t period = switch_dp_refresh_period(&modes.modes[best]);
        publishRefresh(period, periodTicks(period));
        if (!native_legacy_set_display_refresh_properties(this))
            IOLog("SwitchDisplayPort: could not publish the preferred refresh interval\n");
    }
    tegra_gm20b_set_external_scanout(1);
    setProperty("IOMFBHotplugKeysChangedKey", kOSBooleanTrue);
    IOMobileFramebufferLegacy::hotPlugNotify(1);
    return true;
}

void SwitchExternalScreen::clearLayerState()
{
    for (auto &record : layerRecords) {
        OSSafeReleaseNULL(record.surface);
        record = {};
    }
}

void SwitchExternalScreen::linkUp(const struct switch_dp_mode &timing, TegraDisplayB *controller)
{
    if (mode.hactive != timing.hactive || mode.vactive != timing.vactive) {
        for (unsigned i = 0; i < kSlots; ++i)
            if (slots[i].surface && !slotShown(static_cast<int>(i)))
                releaseSlot(i);
        clearLayerState();
    }
    __atomic_store_n(&unshownErrors, 0u, __ATOMIC_RELEASE);
#if DEVELOPMENT || DEBUG
    __atomic_store_n(&diagValidateRejects, 0u, __ATOMIC_RELAXED);
    diagScanoutFailures = 0;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_DISPLAY) && SWITCH_STATS_DISPLAY
    diagShapeLogs = 0;
    diagShape = 0;
#endif
#endif
    mode = timing;
    __atomic_store_n(&dcb, controller, __ATOMIC_RELEASE);
    setDisplayWidth(mode.hactive);
    setDisplayHeight(mode.vactive);
    const uint64_t period = switch_dp_refresh_period(&mode);
    publishRefresh(period, periodTicks(period));
    if (!native_legacy_set_display_refresh_properties(this))
        IOLog("SwitchDisplayPort: could not publish the selected refresh interval\n");
    dcb->frameInterrupt(true);

    struct {
        uint32_t skipRequested, requested, skipPowered, powered;
        uint8_t changed;
        uint8_t pad[11];
    } power = {1, 0, 0, 1, 1, {}};

    setDisplayPowerState(&power, false);
    kickSwapQueue();
}

void SwitchExternalScreen::linkDown()
{
    if (!dcb)
        return;
    __atomic_store_n(&dcb, nullptr, __ATOMIC_RELEASE);
    ++linkGeneration;
    switch_gpu_ready_cancel(&ready);
    latched = false;
    for (auto &shown : front) {
        const int k = shown;
        shown = -1;
        if (k >= 0 && !slotShown(k))
            releaseRead(static_cast<unsigned>(k));
    }
    if (!gpuPending) {
        abandonDrawing();
        retire(pending, false);
        pending = nullptr;
    }

    struct {
        uint32_t skipRequested, requested, skipPowered, powered;
        uint8_t changed;
        uint8_t pad[11];
    } power = {1, 0, 0, 0, 1, {}};

    setDisplayPowerState(&power, false);
}

void SwitchExternalScreen::detach()
{
    for (auto &shown : front)
        shown = -1;
    for (unsigned i = 0; i < kSlots; ++i)
        if (!gpuPending || !slotShown(static_cast<int>(i)))
            releaseSlot(i);
    clearLayerState();
    const bool wasConnected = isConnected();
    ++selectionGeneration;
    setConnected(false);
    selectedMode = -1;
    device = 0;
    publishRefresh(0, 0);
    setDisplayWidth(0);
    setDisplayHeight(0);
    publishActiveGeometry();
    clearSinkProperties();
    drainSwapQueue();
    if (wasConnected) {
        IOMobileFramebufferLegacy::hotPlugNotify(0);
        tegra_gm20b_set_external_scanout(0);
    }
}

void SwitchExternalScreen::modeFailed()
{
    selectedMode = -1;
    publishActiveGeometry();
    drainSwapQueue();
}

void SwitchExternalScreen::clearSinkProperties()
{
    removeProperty("IOMFBDisplayRefresh");
    removeProperty("IOMFBHotplugKeysChangedKey");
    removeProperty("TimingElements");
    removeProperty("PreferredTimingElements");
    removeProperty("ColorElements");
    removeProperty("Transport");
    removeProperty("IOMFBUUID");
    removeProperty("EDID");
    publishSourceLimits(SWITCH_DP_MAX_PIXEL_KHZ * 1000u);
}

bool SwitchExternalScreen::getRefreshAttributes(uint64_t *periods, uint32_t internal)
{
    uint64_t period = 0;
    uint64_t ticks = 0;
    readRefresh(period, ticks);
    if (!period)
        return IOMobileFramebufferLegacy::getRefreshAttributes(periods, internal);
    constexpr uint64_t externalLongest = (1ULL << 32) / 24;
    periods[0] = period;
    periods[1] = ticks;
    periods[2] = internal || period >= externalLongest ? period : externalLongest;
    periods[3] = periods[2] == period ? ticks : periodTicks(externalLongest);
    periods[4] = periods[5] = 0;
    return true;
}

IOReturn SwitchExternalScreen::getDotPitch(uint32_t *pitch)
{
    if (!pitch)
        return kIOReturnBadArgument;
    *pitch = 0;
    return kIOReturnSuccess;
}

IOReturn SwitchExternalScreen::getDigitalOutState(uint32_t *state)
{
    if (!state)
        return kIOReturnBadArgument;
    *state = isConnected() ? 1 : 0;
    return kIOReturnSuccess;
}

IOReturn SwitchExternalScreen::getMatrix(uint32_t location, void *matrix)
{
    if (!matrix || (location != kLocationHarmony && location != kLocationAccessibility))
        return kIOReturnBadArgument;
    if (!colorLock)
        return kIOReturnNotReady;
    IOLockLock(colorLock);
    memcpy(matrix, location == kLocationHarmony ? harmonyMatrix : accessibilityMatrix, sizeof(harmonyMatrix));
    IOLockUnlock(colorLock);
    return kIOReturnSuccess;
}

IOReturn SwitchExternalScreen::setMatrix(uint32_t location, const void *matrix)
{
    if (!matrix || (location != kLocationHarmony && location != kLocationAccessibility))
        return kIOReturnBadArgument;
    if (!colorLock)
        return kIOReturnNotReady;
    int64_t value[9];
    memcpy(value, matrix, sizeof(value));
    IOLockLock(colorLock);
    memcpy(location == kLocationHarmony ? harmonyMatrix : accessibilityMatrix, value, sizeof(value));
    IOLockUnlock(colorLock);
    return kIOReturnSuccess;
}

IOReturn SwitchExternalScreen::swapSetColorMatrix(const void *matrix, uint32_t location, uint32_t)
{
    if (location != kLocationAccessibility)
        return kIOReturnBadArgument;
    if (!colorLock)
        return kIOReturnNotReady;
    int64_t value[9];
    setIdentityMatrix(value);
    if (matrix) {
        int64_t words[15];
        memcpy(words, matrix, sizeof(words));
        if (words[0] || words[1] || words[2] || words[12] || words[13] || words[14])
            return kIOReturnUnsupported;
        memcpy(value, &words[3], sizeof(value));
    }
    IOLockLock(colorLock);
    memcpy(accessibilityMatrix, value, sizeof(value));
    IOLockUnlock(colorLock);
    return kIOReturnSuccess;
}

IOReturn SwitchExternalScreen::setAccessibilityScale(uint32_t)
{
    return kIOReturnSuccess;
}

IOReturn SwitchExternalScreen::setDisplayDevice(uint32_t requested)
{
    if (requested > 2)
        return kIOReturnBadArgument;
    return selectOutput(false, requested);
}

IOReturn SwitchExternalScreen::setDigitalOutMode(uint32_t color, uint32_t timing)
{
    if (color != 1 || !timing)
        return kIOReturnUnsupported;
    return selectOutput(true, timing - 1);
}

IOReturn SwitchExternalScreen::selectOutput(bool timing, uint32_t value)
{
    if (!loop)
        return kIOReturnNotReady;

    struct Selection {
        bool timing;
        uint32_t value;
        bool needTransport;
        int index;
        uint32_t device;
        int prevMode;
        uint32_t prevDevice;
        uint32_t prevWidth;
        uint32_t prevHeight;
        uint64_t selGen;
        SwitchDisplayPort *port;
        IOReturn result;
    } selection = {timing, value, false, -1, 0, -1, 0, 0, 0, 0, nullptr, kIOReturnSuccess};

    const IOReturn prepared = loop->runAction(
        [](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchExternalScreen *>(owner);
            auto &s = *static_cast<Selection *>(argument);
            if (!self->transport || __atomic_load_n(&self->fenceStopping, __ATOMIC_ACQUIRE))
                return kIOReturnNotReady;
            if (s.timing && (!self->connected || s.value >= self->modes.count))
                return kIOReturnUnsupported;
            s.index = s.timing ? static_cast<int>(s.value) : self->selectedMode;
            s.device = s.timing ? self->device : s.value;
            if (s.device == 2 && !self->connected)
                return kIOReturnNotReady;
            s.prevMode = self->selectedMode;
            s.prevDevice = self->device;
            self->getDisplayDimensions(&s.prevWidth, &s.prevHeight);
            s.selGen = ++self->selectionGeneration;
            self->selectedMode = s.index;
            self->device = s.device;
            if (s.device == 2 && s.index >= 0) {
                self->setDisplayWidth(self->modes.modes[s.index].hactive);
                self->setDisplayHeight(self->modes.modes[s.index].vactive);
            }
            self->publishActiveGeometry();
            s.needTransport = !(s.index < 0 && s.device == 2);
            if (s.needTransport) {
                s.port = self->transport;
                s.port->retain();
            }
            return kIOReturnSuccess;
        },
        this, &selection);
    if (prepared != kIOReturnSuccess)
        return prepared;

    // Wait for link training off the work-loop gate so vsync, swaps and interrupts keep running.
    selection.result =
        selection.port ? selection.port->selectMode(selection.index, selection.device == 2) : kIOReturnSuccess;
    OSSafeReleaseNULL(selection.port);

    loop->runAction(
        [](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchExternalScreen *>(owner);
            const auto &s = *static_cast<const Selection *>(argument);
            if (self->selectionGeneration != s.selGen)
                return kIOReturnSuccess;
            if (s.result == kIOReturnSuccess) {
                if (s.device != 2)
                    self->drainSwapQueue();
                return kIOReturnSuccess;
            }
            self->device = s.prevDevice;
            if (!self->dcb) {
                self->selectedMode = -1;
                self->setDisplayWidth(0);
                self->setDisplayHeight(0);
            } else {
                self->selectedMode = s.prevMode;
                self->setDisplayWidth(s.prevWidth);
                self->setDisplayHeight(s.prevHeight);
            }
            self->publishActiveGeometry();
            if (!self->dcb)
                self->drainSwapQueue();
            return kIOReturnSuccess;
        },
        this, &selection);
    return selection.result;
}

// Refuses only what the published limits keep out (Core Animation sends a refused swap again every frame): a layer no
// window takes (SwitchExternalPlanes.h checkSwap) and a compressed surface (IOMFBMaxSrcPixels' IOMFBCompressionSupport
// is 0). A surface whose memory cannot be wired here is left to the frame, which does not show it.
bool SwitchExternalScreen::validateSwap(const OriginalLegacySwapRequest *request)
{
    const uint64_t geometry = __atomic_load_n(&activeGeometry, __ATOMIC_ACQUIRE);
    if (!request)
        return false;
    const auto *bytes = reinterpret_cast<const uint8_t *>(request);
    const uint32_t updated = native_planes::wordAt(bytes, swapUpdated);
    const uint32_t background = native_planes::wordAt(bytes, swapBackground);
    OSObject *surfaces[kLayers] = {};
    memcpy(surfaces, bytes + swapSurfaces, sizeof(surfaces));
    bool hasSurface[kLayers] = {};
    native_planes::Layer layers[kLayers];
    bool badObject = false, compressedSurface = false;
    for (unsigned i = 0; i < kLayers; ++i) {
        if ((updated & (1u << i)) == 0u || !surfaces[i])
            continue;
        if (!geometry)
            return false;
        hasSurface[i] = true;
        if (!surfaces[i]->metaCast("IOSurface")) {
            badObject = true;
            continue;
        }
        auto *rawMemory = native_legacy_surface_descriptor(surfaces[i]);
        auto *memory = rawMemory && rawMemory->metaCast("IOMemoryDescriptor") ? rawMemory : nullptr;
        if (memory) {
            addr64_t firstPa = cachedFirstPa(memory);
            if (!firstPa && memory->prepare(kIODirectionOut) == kIOReturnSuccess) {
                IOByteCount segLen = 0;
                firstPa = memory->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
                memory->complete(kIODirectionOut);
            }
            compressedSurface = compressedSurface || (firstPa && tegra_gm20b_surface_compressed(firstPa & ~0xfffULL));
        }
        layers[i] = layerOf(bytes, i, surfaces[i]);
    }
    const uint32_t width = static_cast<uint32_t>(geometry >> 32), height = static_cast<uint32_t>(geometry);
    const unsigned reason = badObject || compressedSurface
                                ? native_planes::kSurface
                                : switch_external::checkSwap(updated, background, hasSurface, layers, width, height);
    if (reason == native_planes::kAccepted) {
        uint32_t id = 0;
        memcpy(&id, bytes + swapId, sizeof(id));
        cacheValidatedLayers(request, id, updated, hasSurface, surfaces, layers);
        tegra_gm20b_external_swap();
        return true;
    }
#if DEVELOPMENT || DEBUG
    if (__atomic_fetch_add(&diagValidateRejects, 1u, __ATOMIC_RELAXED) < 8u) {
        char line[512];
        int at = snprintf(line, sizeof(line), "reason %u%s updated %#x bg %#x mode %ux%u", reason,
                          badObject           ? " (non-IOSurface)"
                          : compressedSurface ? " (compressed)"
                                              : "",
                          updated, background, width, height);
        for (unsigned i = 0; i < kLayers && at > 0 && static_cast<size_t>(at) < sizeof(line); ++i) {
            if (!hasSurface[i])
                continue;
            const auto &l = layers[i];
            at +=
                snprintf(line + at, sizeof(line) - static_cast<size_t>(at),
                         "; layer %u fmt %#x planes %u xform %u %ux%u strides %u/%u src (%d,%d %dx%d) dst "
                         "(%d,%d %dx%d) check %u",
                         i, l.surface.format, l.surface.planes, l.transform, l.surface.width, l.surface.height,
                         l.surface.stride[0], l.surface.stride[1], l.src.x, l.src.y, l.src.w, l.src.h, l.dst.x, l.dst.y,
                         l.dst.w, l.dst.h, native_planes::checkDetached(l, width, height, switch_external::kScan));
        }
        IOLog("SwitchDisplayPort: validateSwap rejected %s\n", line);
    }
#endif
    return false;
}

IOReturn SwitchExternalScreen::collectCompletionReports(uint32_t, void *, uint32_t *count, uint32_t)
{
    if (count)
        *count = 0;
    return kIOReturnUnsupported;
}

IOReturn SwitchExternalScreen::supportedFrameInfo(uint32_t, uint32_t *count, char *, uint32_t *)
{
    if (count)
        *count = 0;
    return kIOReturnUnsupported;
}

void SwitchExternalScreen::retryWhenReady()
{
    if (ready)
        return;
    retain();
    if (switch_gpu_ready_observe(readyQuery, readyComplete, this, &ready)) {
        release();
        dropFrame(pendingSwapRequest());
    }
}

void SwitchExternalScreen::readyComplete(void *context, int)
{
    static_cast<SwitchExternalScreen *>(context)->release();
}

int SwitchExternalScreen::readyQuery(void *owner)
{
    auto *self = static_cast<SwitchExternalScreen *>(owner);
    IOWorkLoop *wl = nullptr;
    if (self->callbackLock) {
        IOLockLock(self->callbackLock);
        if (!__atomic_load_n(&self->fenceStopping, __ATOMIC_ACQUIRE) && self->loop) {
            wl = self->loop;
            wl->retain();
        }
        IOLockUnlock(self->callbackLock);
    }
    if (!wl)
        return 1;
    const IOReturn result = wl->runAction(
        [](OSObject *target, void *, void *, void *, void *) -> IOReturn {
            auto *screen = static_cast<SwitchExternalScreen *>(target);
            if (__atomic_load_n(&screen->fenceStopping, __ATOMIC_ACQUIRE)) {
                switch_gpu_ready_cancel(&screen->ready);
                return 1;
            }
            const auto *request = screen->pendingSwapRequest();
            if (screen->dcb && request) {
                screen->kickSwapQueue();
                if (!screen->pending && screen->pendingSwapRequest() == request)
                    return 0;
            }
            // Disarm on the display loop. A delayed GPU callback could otherwise cancel a new attachment's watch.
            switch_gpu_ready_cancel(&screen->ready);
            return 1;
        },
        self);
    wl->release();
    return result;
}

void SwitchExternalScreen::readyFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchExternalScreen *>(owner);
    self->kickSwapQueue();
}
