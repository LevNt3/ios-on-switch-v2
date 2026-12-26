// SPDX-License-Identifier: BSD-2-Clause-Patent
// A planned frame's way to DC B: one fence over every window's producers, then all windows written in one request, and
// the swap retired at the frame end that shows it.
#include "SwitchExternalScreen.h"
#include <mach/mach_time.h>
#include "TegraDisplayB.h"
#include "../NativeMobileDisplay/NativeLegacyRequest.h"
#include "../TegraGM20B/SwitchGpuBridge.h"
#include "../TegraHost1x/SwitchHost1xTokenFence.h"

void SwitchExternalScreen::kickSwapQueue()
{
    if (dcb && switch_abi_load<const void *>(this, vsyncClientList))
        dcb->frameInterrupt(true);
    if (kicking || pending)
        return;
    if (!connected || device != 2 || selectedMode < 0) {
        kicking = true;
        drainSwapQueue();
        kicking = false;
        return;
    }
    if (!dcb)
        return;
    kicking = true;
    requestFrame();
    kicking = false;
}

namespace {
bool retryable(int error)
{
    return error == -16 || error == SWITCH_GPU_BACKING_STALE;
}

void fenced(void *context, int status)
{
    auto *screen = static_cast<SwitchExternalScreen *>(context);
    screen->gpuComplete(status, true);
    screen->release();
}
}  // namespace

bool SwitchExternalScreen::fenceCancelled() const
{
    return __atomic_load_n(&fenceStopping, __ATOMIC_ACQUIRE) || __atomic_load_n(&fenceQuiescing, __ATOMIC_ACQUIRE);
}

bool SwitchExternalScreen::beginExternalFence()
{
    if (!callbackLock)
        return !fenceCancelled();
    IOLockLock(callbackLock);
    const bool ok = !fenceCancelled();
    if (ok)
        ++externalFences;
    IOLockUnlock(callbackLock);
    return ok;
}

void SwitchExternalScreen::cancelExternalFence()
{
    if (!callbackLock)
        return;
    IOLockLock(callbackLock);
    if (externalFences > 0)
        --externalFences;
    IOLockUnlock(callbackLock);
}

// The producers still writing what the next frame's slots (fenceSlots) scan, into fenceTokens; media: VIC's and NVDEC's
// alone.
uint32_t SwitchExternalScreen::gatherFence(bool &media)
{
    uint32_t count = 0;
    media = true;
    for (unsigned w = 0; w < kWindows; ++w) {
        const int k = fenceSlots[w];
        bool seen = false;
        for (unsigned v = 0; v < w; ++v)
            seen = seen || fenceSlots[v] == k;
        if (k < 0 || seen)
            continue;
        const SwitchNativeScanout &read = slots[k].read;
        switch_gpu_backing_token own[3 + SWITCH_GPU_BACKING_PROMISES] = {};
        const uint32_t n = switch_native_scanout_dependencies(read, own, 3 + SWITCH_GPU_BACKING_PROMISES);
        for (uint32_t t = 0; t < n; ++t) {
            if (!own[t].engine || switch_gpu_backing_token_external_status(&own[t]) == 1)
                continue;
            media = media && (own[t].engine == SWITCH_GPU_ENGINE_VIC || own[t].engine == SWITCH_GPU_ENGINE_NVDEC);
            fenceTokens[count++] = own[t];
        }
    }
    fenceCount = count;
    return count;
}

void SwitchExternalScreen::failFence(int result)
{
    gpuPending = false;
    abandonDrawing();
    const auto *request = pending;
    pending = nullptr;
    if (retryable(result)) {
        retryWhenReady();
        return;
    }
#if DEVELOPMENT || DEBUG
    if (diagScanoutFailures < 8u) {
        ++diagScanoutFailures;
        IOLog("SwitchDisplayPort: frame fence failed err=%d tokens=%u\n", result, fenceCount);
    }
#endif
    dropFrame(request);
}

// The windows are written once every producer of every surface they will scan has finished: at once when none is
// pending, on the media engines' syncpoints when only VIC and NVDEC write them (switch_host1x_token_fence), otherwise
// directly through the non-blocking GPU bridge fence on the work loop. Only VIC conversions or a full bridge ring
// (-16) defer off the work loop to fenceCall.
void SwitchExternalScreen::fenceFrame()
{
    fenceConverts = false;
    for (unsigned w = 0; w < kWindows; ++w) {
        fenceSlots[w] = drawing[w];
        fenceConverts = fenceConverts || (drawing[w] >= 0 && slots[drawing[w]].convertPending);
    }
    gpuPending = true;
    if (!fenceConverts) {
        bool media = false;
        const uint32_t count = gatherFence(media);
        if (!count) {
            gpuPending = false;
            latchFrame();
            return;
        }
        if (media && count <= SWITCH_HOST1X_TOKEN_FENCE_MAX) {
            if (!beginExternalFence()) {
                failFence(-1);
                return;
            }
            retain();
            const int result = switch_host1x_token_fence(fenceTokens, count, fenced, this);
            if (!result)
                return;
            release();
            cancelExternalFence();
            if (result != -16 && result != -22) {
                failFence(result);
                return;
            }
        }
        if (!beginExternalFence()) {
            failFence(-1);
            return;
        }
        retain();
        const int result = switch_gpu_bridge_fence(fenceTokens, count, fenced, this);
        if (!result)
            return;
        release();
        cancelExternalFence();
        if (result != -16) {
            failFence(result);
            return;
        }
    }
    if (fenceCancelled()) {
        failFence(-1);
        return;
    }
    retain();
    if (thread_call_enter(fenceCall))
        release();
}

void SwitchExternalScreen::fenceWork()
{
    if (fenceCancelled())
        return;
    if (fenceConverts) {
        if (const int error = runConversions()) {
            if (!retryable(error) && __atomic_fetch_add(&unshownErrors, 1u, __ATOMIC_ACQ_REL) < 8u)
                IOLog("SwitchDisplayPort: VIC refused a layer's conversion (%d); the swap is not shown\n", error);
            gpuComplete(error);
            return;
        }
        if (fenceCancelled())
            return;
        bool media = false;
        const uint32_t count = gatherFence(media);
        if (!count) {
            gpuComplete(0);
            return;
        }
        if (media && count <= SWITCH_HOST1X_TOKEN_FENCE_MAX) {
            if (!beginExternalFence())
                return;
            retain();
            const int result = switch_host1x_token_fence(fenceTokens, count, fenced, this);
            if (!result)
                return;
            release();
            cancelExternalFence();
            if (result != -16 && result != -22) {
                gpuComplete(result);
                return;
            }
        }
    }
    int error = 0;
    for (;;) {
        if (!beginExternalFence())
            return;
        retain();
        error = switch_gpu_bridge_fence(fenceTokens, fenceCount, fenced, this);
        if (!error)
            return;
        release();
        cancelExternalFence();
        if (error != -16)
            break;
        error = switch_gpu_bridge_wait_room();
        if (error)
            break;
    }
    if (error && !fenceCancelled())
        gpuComplete(error);
}

void SwitchExternalScreen::gpuComplete(int status, bool fromExternal)
{
    if (!callbackLock)
        return;
    IOLockLock(callbackLock);
    if (fromExternal) {
        if (externalFences > 0)
            --externalFences;
        if (staleExternalFences > 0) {
            --staleExternalFences;
            IOLockUnlock(callbackLock);
            return;
        }
    }
    if (!fenceCancelled() && completion) {
        __atomic_store_n(&gpuStatus, status, __ATOMIC_RELEASE);
        __atomic_store_n(&completionPending, true, __ATOMIC_RELEASE);
        completion->interruptOccurred(nullptr, nullptr, 0);
    }
    IOLockUnlock(callbackLock);
}

void SwitchExternalScreen::completionFired(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchExternalScreen *>(owner);
    if (!__atomic_exchange_n(&self->completionPending, false, __ATOMIC_ACQ_REL) || !self->gpuPending)
        return;
    self->gpuPending = false;
    const int status = __atomic_load_n(&self->gpuStatus, __ATOMIC_ACQUIRE);
    if (!self->dcb || self->gpuGeneration != self->linkGeneration || status != 0) {
#if DEVELOPMENT || DEBUG
        if (status != 0 && self->diagScanoutFailures < 8u) {
            ++self->diagScanoutFailures;
            IOLog("SwitchDisplayPort: gpuComplete failed status=%d\n", status);
        }
#endif
        const bool gone = !self->connected || self->gpuGeneration != self->linkGeneration;
        for (unsigned w = 0; w < kWindows; ++w) {
            const int k = self->drawing[w];
            self->drawing[w] = -1;
            if (k < 0 || self->slotShown(k))
                continue;
            if (gone)
                self->releaseSlot(static_cast<unsigned>(k));
            else
                self->releaseRead(static_cast<unsigned>(k));
        }
        const bool showing = self->connected && self->selectedMode >= 0 && self->device == 2;
        if (showing && !gone && self->dcb && retryable(status)) {
            self->pending = nullptr;
            self->retryWhenReady();
            return;
        }
        self->retire(self->pending, false);
        self->pending = nullptr;
        if (!showing)
            self->drainSwapQueue();
        else
            self->kickSwapQueue();
        return;
    }
    self->latchFrame();
}

void SwitchExternalScreen::latchFrame()
{
    dcb->present(pendingFrame);
    latched = true;
}

// The next frame is not shown: its reads go back, the frame on the screen stays.
void SwitchExternalScreen::abandonDrawing()
{
    int taken[kWindows];
    for (unsigned w = 0; w < kWindows; ++w) {
        taken[w] = drawing[w];
        drawing[w] = -1;
    }
    for (const int k : taken)
        if (k >= 0 && !slotShown(k))
            releaseRead(static_cast<unsigned>(k));
}

// The next frame is on the screen: the reads of what it replaced go back.
void SwitchExternalScreen::promoteDrawing()
{
    int replaced[kWindows];
    for (unsigned w = 0; w < kWindows; ++w) {
        replaced[w] = front[w];
        front[w] = drawing[w];
        drawing[w] = -1;
    }
    for (const int k : replaced)
        if (k >= 0 && !slotShown(k))
            releaseRead(static_cast<unsigned>(k));
    for (const int k : front)
        if (k >= 0 && slots[k].nextKey.valid) {
            slots[k].key = slots[k].nextKey;
            slots[k].nextKey = {};
        }
}

void SwitchExternalScreen::dropFrame(const OriginalLegacySwapRequest *request)
{
    if (retire(request, false) && pendingSwapRequest())
        readySource->interruptOccurred(nullptr, nullptr, 0);
}

bool SwitchExternalScreen::retire(const OriginalLegacySwapRequest *request, bool shown)
{
    if (!activateOnlyPendingSwap(request))
        return false;
    switch_external_complete_current(this, shown);
    return true;
}

bool SwitchExternalScreen::frameEnd(uint64_t stamp, uint64_t continuous)
{
    if (!dcb)
        return true;
    if (latched && dcb->latch()) {
        latched = false;
        promoteDrawing();
        retire(pending, true);
        pending = nullptr;
        for (const int k : front)
            if (k >= 0)
                switch_native_scanout_deliver(&slots[k].read);
    }
    const auto *clients = switch_abi_load<const void *>(this, vsyncClientList);
    if (clients)
        native_legacy_vsync_notify(this, stamp ? stamp : mach_absolute_time(),
                                   continuous ? continuous : mach_continuous_time(), interval);
    kickSwapQueue();
    if (dcb) {
        const bool needFrameEnd = latched || switch_abi_load<const void *>(this, vsyncClientList) != nullptr ||
                                  (device == 2 && !pending && !ready && pendingSwapRequest() != nullptr);
        dcb->frameInterrupt(needFrameEnd);
    }
    return true;
}

#if ((defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)) && defined(SWITCH_STATS_DISPLAY) && \
    SWITCH_STATS_DISPLAY
// One line for each layer shape a clone swap brings: the layers, their formats, layouts and rectangles, and the windows.
void SwitchExternalScreen::noteShape(uint32_t updated, const native_planes::Layer layers[], const bool present[],
                                     const switch_external::Plan &plan, const int slotOf[])
{
    uint64_t key = 1469598103934665603ULL;
    const auto mix = [&key](uint64_t value) {
        key = (key ^ value) * 1099511628211ULL;
    };
    int blockLog2[kLayers] = {-1, -1, -1, -1};
    for (unsigned i = 0; i < kLayers; ++i) {
        if (!present[i])
            continue;
        const auto &l = layers[i];
        if (const tgm_layout *block = slotOf[i] >= 0 ? slotBlock(slots[slotOf[i]]) : nullptr)
            blockLog2[i] = block->y_log2;
        mix(i);
        mix(l.surface.format);
        mix(static_cast<uint64_t>(l.surface.width) << 32 | l.surface.height);
        mix(uint64_t(blockLog2[i] + 1));
        mix(static_cast<uint64_t>(uint32_t(l.src.x)) << 32 | uint32_t(l.src.y));
        mix(static_cast<uint64_t>(uint32_t(l.src.w)) << 32 | uint32_t(l.src.h));
        mix(static_cast<uint64_t>(uint32_t(l.dst.x)) << 32 | uint32_t(l.dst.y));
        mix(static_cast<uint64_t>(uint32_t(l.dst.w)) << 32 | uint32_t(l.dst.h));
    }
    for (const auto &p : plan.window)
        mix(p.on ? static_cast<uint64_t>(p.layer) << 8 | p.depth : 0xffu);
    mix(plan.unshown);
    mix(plan.convert);
    if (key == diagShape || diagShapeLogs >= 32u)
        return;
    diagShape = key;
    ++diagShapeLogs;
    char line[640];
    int at = snprintf(line, sizeof(line), "updated %#x, windows A:%d B:%d C:%d, converted %#x, unshown %#x", updated,
                      plan.window[0].on ? plan.window[0].layer : -1, plan.window[1].on ? plan.window[1].layer : -1,
                      plan.window[2].on ? plan.window[2].layer : -1, plan.convert, plan.unshown);
    for (unsigned i = 0; i < kLayers && at > 0 && static_cast<size_t>(at) < sizeof(line); ++i) {
        if (!present[i])
            continue;
        const auto &l = layers[i];
        const uint32_t f = l.surface.format;
        at += snprintf(line + at, sizeof(line) - static_cast<size_t>(at),
                       "; layer %u '%c%c%c%c' %ux%u %s %d src (%d,%d %dx%d) dst (%d,%d %dx%d)", i,
                       static_cast<char>(f >> 24), static_cast<char>(f >> 16), static_cast<char>(f >> 8),
                       static_cast<char>(f), l.surface.width, l.surface.height, blockLog2[i] < 0 ? "rows" : "block",
                       blockLog2[i], l.src.x, l.src.y, l.src.w, l.src.h, l.dst.x, l.dst.y, l.dst.w, l.dst.h);
    }
    IOLog("SwitchDisplayPort: clone swap %s\n", line);
}
#endif

// A swap retired unshown, the screen keeping its frame, for one layer: eight lines a link. why: -2 its inherited
// surface has no record, otherwise the error mapping or converting it.
void SwitchExternalScreen::noteUnshown(unsigned layer, int why)
{
    if (__atomic_load_n(&unshownErrors, __ATOMIC_ACQUIRE) >= 8u ||
        __atomic_fetch_add(&unshownErrors, 1u, __ATOMIC_ACQ_REL) >= 8u)
        return;
    if (why == -2) {
        IOLog("SwitchDisplayPort: swap not shown: layer %u's inherited surface has no record\n", layer);
        return;
    }
#if DEVELOPMENT || DEBUG
    const auto &l = layerRecords[layer].layer;
    const uint32_t f = l.surface.format;
    IOLog("SwitchDisplayPort: swap not shown: layer %u (%d) '%c%c%c%c' %ux%u planes %u strides %u/%u src (%d,%d "
          "%dx%d) dst (%d,%d %dx%d)\n",
          layer, why, static_cast<char>(f >> 24), static_cast<char>(f >> 16), static_cast<char>(f >> 8),
          static_cast<char>(f), l.surface.width, l.surface.height, l.surface.planes, l.surface.stride[0],
          l.surface.stride[1], l.src.x, l.src.y, l.src.w, l.src.h, l.dst.x, l.dst.y, l.dst.w, l.dst.h);
#else
    IOLog("SwitchDisplayPort: swap not shown: layer %u (%d)\n", layer, why);
#endif
}
