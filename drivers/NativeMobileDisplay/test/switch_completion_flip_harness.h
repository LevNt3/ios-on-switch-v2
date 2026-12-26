// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../../TegraDisplayFlip/TegraScanoutCopy.h"
#include "../../TegraDisplayFlip/TegraScanoutRing.h"
#include "../../TegraGM20B/SwitchGpuBacking.h"
#include "../../TegraHost1x/SwitchHost1xFence.h"
#include "../SwitchSwapStage.h"
#include "../SwitchTimedPresent.h"

inline unsigned gRmws = 0;

template <class T, class V> T countedFetchAdd(T *p, V v, int o)
{
    ++gRmws;
    return __atomic_fetch_add(p, v, o);
}

template <class T, class V> T countedFetchSub(T *p, V v, int o)
{
    ++gRmws;
    return __atomic_fetch_sub(p, v, o);
}

template <class T, class V> T countedFetchOr(T *p, V v, int o)
{
    ++gRmws;
    return __atomic_fetch_or(p, v, o);
}

template <class T, class V> T countedFetchAnd(T *p, V v, int o)
{
    ++gRmws;
    return __atomic_fetch_and(p, v, o);
}

template <class T, class V> T countedExchange(T *p, V v, int o)
{
    ++gRmws;
    return __atomic_exchange_n(p, static_cast<T>(v), o);
}

template <class T, class V> bool countedCompareExchange(T *p, T *expected, V desired, bool weak, int s, int f)
{
    ++gRmws;
    return __atomic_compare_exchange_n(p, expected, static_cast<T>(desired), weak, s, f);
}

#define __atomic_fetch_add(p, v, o)                   countedFetchAdd(p, v, o)
#define __atomic_fetch_sub(p, v, o)                   countedFetchSub(p, v, o)
#define __atomic_fetch_or(p, v, o)                    countedFetchOr(p, v, o)
#define __atomic_fetch_and(p, v, o)                   countedFetchAnd(p, v, o)
#define __atomic_exchange_n(p, v, o)                  countedExchange(p, v, o)
#define __atomic_compare_exchange_n(p, e, v, w, s, f) countedCompareExchange(p, e, v, w, s, f)
#include "../SwitchCompletionFlip.h"
#undef __atomic_compare_exchange_n
#undef __atomic_exchange_n
#undef __atomic_fetch_and
#undef __atomic_fetch_or
#undef __atomic_fetch_sub
#undef __atomic_fetch_add
#include "display_window_a_base.h"

class TegraDisplayColor;

namespace completion_flip_test {

using display_test::gHarnessSimpleLocks;
using display_test::gPreemptionOff;
using display_test::IOLockAlloc;
using display_test::IOLockLock;
using display_test::IOLockUnlock;
using display_test::IOMalloc;
using display_test::IORecursiveLockLock;
using display_test::IOSimpleLockAlloc;
using display_test::IOSimpleLockLockDisableInterrupt;
using display_test::IOSimpleLockUnlockEnableInterrupt;
using display_test::IOSleep;
using display_test::mayBlock;
using display_test::panic;
using display_test::switch_interrupt_describe;
using IOCommandGate = display_test::CommandGateStub;
using IOFilterInterruptEventSource = display_test::FilterInterruptStub;
using IOInterruptEventSource = display_test::InterruptEventStub;
using IOLock = display_test::LockStub;
using IOMemoryMap = display_test::MemoryMapStub;
using IORecursiveLock = display_test::RecursiveLockStub;
using IOSimpleLock = display_test::SimpleLockStub;
using IOTimerEventSource = display_test::TimerEventStub;
using IOWorkLoop = display_test::WorkLoopStub;
using DcModel = display_test::DcWindowAModel;
using Words = display_test::DcWords<DcModel>;
using display_test::event_t;
using display_test::IOInterruptState;
using display_test::IOReturn;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr uint32_t kIOTimeOptionsWithLeeway = 0x00000020u;

struct OSObject {};

inline void (*gGpuCallout)(void *, int) = nullptr;
inline void *gGpuContext = nullptr;
inline void (*gWaiterFn)(void *) = nullptr;
inline void *gWaiterContext = nullptr;
inline switch_gpu_backing_token gWaiterToken{};
inline int gWaitResult = 0, gVicStatus = 1;
inline unsigned gWaits = 0;
inline std::vector<switch_host1x_filter_handle> gCancelledHandles;

struct OriginalLegacySwapRequest {
    uint64_t seq;
};

inline std::vector<std::string> gLog;

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    mayBlock("IOLog");
    va_list ap;
    va_start(ap, format);
    display_test::logAppend(gLog, format, ap);
    va_end(ap);
}

inline unsigned gThreadWakeups = 0, gPanelFrameEnds = 0;
inline uint32_t gFrameEndHolds = 0;
inline uint64_t gClock = 1000, gPanelStepTicks = 0;

inline void thread_wakeup(event_t)
{
    ++gThreadWakeups;
}

inline void tegra_panel_frame_end_filter()
{
    ++gPanelFrameEnds;
    gClock += gPanelStepTicks;
}

inline uint64_t mach_absolute_time()
{
    return ++gClock;
}

inline uint64_t mach_continuous_time()
{
    return gClock;
}

struct PanicRestore {
    bool armed = false, panicking = false, hwClocked = true, hwSuspended = false;
};

inline PanicRestore gPanicRestore;
inline std::function<int(const TegraScanoutCopy *)> gOffer;

struct Display : OSObject, display_test::WindowADisplayBase<Display> {
    struct Plane {
        uint64_t seq = 0;
    };

    unsigned settles = 0;
    std::array<Plane, TegraScanoutRing::kMaxEntries> entryPlane{};
    Plane planeNext, planeTarget;
    bool deferred = false, deferredCopy = false;
    uint64_t flipRequest = 0;
    std::vector<std::pair<int, uint64_t>> shown;
    std::function<void()> midTick;
    std::vector<OriginalLegacySwapRequest> swaps;
    std::vector<uint64_t> retired;
    IOSimpleLock intMaskLockStore;
    IOSimpleLock *intMaskLock = &intMaskLockStore;
    bool intMaskLive = true, scanoutQuiescing = false, tapeAttached = false, vsyncArmed = false;
    uint32_t stFeFolded = 0, stVblanks = 0, stVsyncFolded = 0, fePeriodN = 0;
    uint64_t vblankTime = 0, vblankContinuous = 0, scanoutStopFrames = 0;
    uint64_t tapeFrames = 0, feLast = 0, vsyncInterval = 0, fePeriodSum = 0, fePeriodMin = UINT64_MAX, fePeriodMax = 0;
    TegraDisplayColor *color = nullptr;
    IOFilterInterruptEventSource vblankSource;
    std::vector<std::pair<uint64_t, uint64_t>> timelineVsyncs;
    unsigned frameEndWakes = 0;
    static constexpr unsigned kFlipDeadlineMS = 100, kGpuCopyDeadlineMS = 1000;
    IOTimerEventSource gpuDeadlineStore;
    IOTimerEventSource *gpuDeadline = &gpuDeadlineStore;
    bool planeHeldSet = false;

    void settleStopped()
    {
        ++settles;
    }

    uint64_t refreshTicks() const
    {
        return vsyncInterval ? vsyncInterval : 16667;
    }

    void noteTimelineVsync(uint64_t stamp, uint64_t interval)
    {
        timelineVsyncs.emplace_back(stamp, interval);
    }

    void noteFrameEndWake()
    {
        ++frameEndWakes;
    }

    static uint64_t gpuDeadlineTicks()
    {
        return 1000000;
    }

    static uint64_t flipDeadlineTicks()
    {
        return static_cast<uint64_t>(kFlipDeadlineMS) * 1000000ULL;
    }

    static uint64_t flipDeadlineLeewayTicks()
    {
        return static_cast<uint64_t>(kFlipDeadlineLeewayMS) * 1000000ULL;
    }

    [[noreturn]] void gpuDeadlineCheck()
    {
        throw std::runtime_error("an offer's completion looked for past its deadline");
    }

    template <class Colour = TegraDisplayColor> bool frameEndInterrupt(bool strict = true)
    {
        model.general[DcModel::kIntStatus] |= kFrameEndInt;
        const int filtering = gInFilter;
        gInFilter = strict ? filtering + 1 : filtering;
        ++gPreemptionOff;
        static_assert(sizeof(Colour) > 0);
        bool handled = false;
        try {
            handled = vblankFilter<Display *>(this, &vblankSource);
        } catch (...) {
            gInFilter = filtering;
            --gPreemptionOff;
            throw;
        }
        gInFilter = filtering;
        --gPreemptionOff;
        return handled;
    }

    Display()
    {
        gPreemptionOff = 0;
        gPanicRestore = {false, false, true, false};
        gCancelledHandles.clear();
        intMaskState = {true, true, false, false, 0};
        frameEndUnmasked = false;
        vblankSeq = 0;
        feDropGen = feSeenDropGen = 0;
        intMaskTakes = feTaken = vblankTaken = feHandled = vblankHandled = 0;
        resetCompletionState(*this);
    }

    void layoutOf(int i, uint32_t &kind, uint32_t &stride, uint32_t &hOffset) const
    {
        const bool tiled = i < kSlot0 || i == kSlot0 + 3;
        kind = tiled ? kBlockSurfaceKind : 0;
        stride = tiled ? kBlockLineStride : 2944;
        hOffset = 0;
    }

#include "../SwitchScanoutAddress.h"

    void recordShownEntry(int entry)
    {
        shown.emplace_back(entry, feStamp);
    }

    uint64_t seqOf(uint64_t request) const
    {
        return request;
    }

    uint64_t seqOf(const OriginalLegacySwapRequest *request) const
    {
        return request->seq;
    }

    const OriginalLegacySwapRequest *pendingSwapRequest() const
    {
        return swaps.empty() ? nullptr : &swaps.front();
    }

    bool retireSwap(const OriginalLegacySwapRequest *request, bool, uint64_t = 0)
    {
        if (request != pendingSwapRequest())
            throw std::runtime_error("a retirement out of order");
        retired.push_back(request->seq);
        swaps.erase(swaps.begin());
        return true;
    }

    void markFlip(int i)
    {
        marks.at(static_cast<size_t>(i)).ready = mach_absolute_time();
    }

    void planeStage(const Plane &, uint32_t &, uint32_t &)
    {
        throw std::runtime_error("no planes here");
    }

    void retireThrough(uint64_t seq, uint64_t)
    {
        while (const auto *head = pendingSwapRequest()) {
            if (head->seq > seq || (gpuScanout && head->seq == flipRequest))
                break;
            retireSwap(head, true);
        }
    }

    int offer(int entry)
    {
        TegraScanoutCopy copy = {};
        copy.display = this;
        const int offered = offerWithCompletionFlip(copy, entry);
        if (offered)
            return offered;
        gpuScanout = transferred = true;
        armGpuDeadline();
        gpuDirect = entry;
        flipRequest = ++nextSwap;
        swaps.push_back({flipRequest});
        return 0;
    }

    int offerCopy()
    {
        const int target = ring.target();
        if (target == kNoBuffer)
            return -1;
        TegraScanoutCopy copy = {};
        copy.display = this;
        const int offered = offerWithCompletionFlip(copy, target);
        if (offered)
            return offered;
        ring.claim(target);
        gpuScanout = transferred = copying = true;
        armGpuDeadline();
        flipRequest = ++nextSwap;
        swaps.push_back({flipRequest});
        return 0;
    }

    void armWaiter(uint32_t threshold)
    {
        armCompletionFlipWaiter(switch_gpu_backing_token{threshold, 1, SWITCH_GPU_ENGINE_VIC, 161},
                                completionFlip.generation());
    }

    void gpuFilter()
    {
        const FilterContext filter;
        ++gPreemptionOff;
        if (gGpuCallout)
            gGpuCallout(gGpuContext, 0);
        --gPreemptionOff;
    }

    void vicFilter()
    {
        const FilterContext filter;
        ++gPreemptionOff;
        if (auto *fn = gWaiterFn) {
            gWaiterFn = nullptr;
            fn(gWaiterContext);
        }
        --gPreemptionOff;
    }

    void complete(int status)
    {
        gpuComplete(status);
    }

    void finishGpuSwap(int status)
    {
        cancelGpuDeadline();
        gpuScanout = false;
        if (copying) {
            copying = false;
            if (!status && hwSuspended) {
                deferredCopy = true;
                return;
            }
            if (status)
                ring.release();
            else if (!flippedByCompletion())
                presentEntry(ring.target());
            transferred = false;
            return;
        }
        const int entry = gpuDirect;
        gpuDirect = kNoBuffer;
        if (status) {
            transferred = false;
            return;
        }
        if (hwSuspended) {
            deferred = true;
            gpuDirect = entry;
            return;
        }
        presentEntry(entry);
        transferred = false;
    }

    void tick()
    {
        takeCompletionFlip();
        (void)takeFrameEndStatus();
        if (midTick)
            midTick();
        frameEnds = frameEnds + 1;
        if (rotated)
            checkRotation();
    }

    void boundary()
    {
        model.boundary();
        feStamp = mach_absolute_time();
    }

    struct {
        int armed = -2, superseded = -2;
        bool armedRequested = true;

        static bool requested()
        {
            return false;
        }
    } planeLatch;

    Plane planeSetOf(int) const
    {
        return {};
    }

    void suspend()
    {
        suspendCompletionFlip();
        const uint64_t shown = suspendShownSeq();
        ring.settle();
        hwSuspended = true;
        model.clocked = false;
        retireSuspendShown(shown);
    }

    void resume()
    {
        model.clocked = true;
        hwSuspended = false;
        dc[kDcStateControl] = kGeneralUpdate | kWinAUpdate;
        dc[kDcStateControl] = kGeneralActReq | kWinAActReq;
        if (deferred) {
            deferred = false;
            const int entry = gpuDirect;
            gpuDirect = kNoBuffer;
            presentEntry(entry);
            transferred = false;
        }
        if (deferredCopy) {
            deferredCopy = false;
            if (!flippedByCompletion())
                presentEntry(ring.target());
            transferred = false;
        }
        if (const int held = ring.flipHeld(); held != kNoBuffer)
            writeFlip(held);
    }

#define SWITCH_FRAME_TIMELINE 0
#define KDBG(...)
#define __atomic_fetch_add(p, v, o)                   countedFetchAdd(p, v, o)
#define __atomic_fetch_sub(p, v, o)                   countedFetchSub(p, v, o)
#define __atomic_fetch_or(p, v, o)                    countedFetchOr(p, v, o)
#define __atomic_fetch_and(p, v, o)                   countedFetchAnd(p, v, o)
#define __atomic_exchange_n(p, v, o)                  countedExchange(p, v, o)
#define __atomic_compare_exchange_n(p, e, v, w, s, f) countedCompareExchange(p, e, v, w, s, f)
#include "../SwitchScanoutStart.h"
#include "../SwitchCompletionFlipDisplay.h"
#include "../SwitchCompletionFlipFilter.h"
#include "../SwitchSuspendRetire.h"
#include "../SwitchFrameEndDisplay.h"
#include "../SwitchGpuDoneDisplay.h"
#include "../SwitchFlipDeadlineDisplay.h"
#undef __atomic_compare_exchange_n
#undef __atomic_exchange_n
#undef __atomic_fetch_and
#undef __atomic_fetch_or
#undef __atomic_fetch_sub
#undef __atomic_fetch_add
#undef KDBG
#undef SWITCH_FRAME_TIMELINE
};

}  // namespace completion_flip_test

extern "C" inline int tegra_gm20b_scanout_copy(const TegraScanoutCopy *copy)
{
    return completion_flip_test::gOffer ? completion_flip_test::gOffer(copy) : 0;
}

extern "C" inline void tgm_present_filter_owner(const void *)
{}

extern "C" inline void tgm_present_filter_callout(void (*fn)(void *, int), void *ctx)
{
    completion_flip_test::gGpuCallout = fn;
    completion_flip_test::gGpuContext = ctx;
}

extern "C" inline int switch_host1x_filter_wait(uint32_t, uint32_t threshold, void (*fn)(void *), void *ctx,
                                                switch_host1x_filter_handle *handle)
{
    using namespace completion_flip_test;
    ++gWaits;
    *handle = threshold;
    if (gWaitResult == 0) {
        gWaiterFn = fn;
        gWaiterContext = ctx;
    }
    return gWaitResult;
}

extern "C" inline bool switch_host1x_filter_cancel(switch_host1x_filter_handle handle)
{
    using namespace completion_flip_test;
    if (!handle)
        return false;
    gCancelledHandles.push_back(handle);
    gWaiterFn = nullptr;
    gWaiterContext = nullptr;
    return true;
}

extern "C" inline int switch_gpu_backing_token_filter_status(const switch_gpu_backing_token *token)
{
    completion_flip_test::gWaiterToken = *token;
    return completion_flip_test::gVicStatus;
}
