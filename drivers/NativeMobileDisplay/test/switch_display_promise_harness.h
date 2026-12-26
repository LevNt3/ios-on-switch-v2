// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../TegraDisplayFlip/TegraScanoutCopy.h"
#include "../../TegraDisplayFlip/TegraScanoutRing.h"
#include "../../TegraGM20B/SwitchGpuBacking.h"
#include "../../TegraGM20B/SwitchGpuPresentWatch.h"
#include "../../TegraGM20B/SwitchGpuPromiseGiveUp.h"
#include "../../TegraGM20B/TegraGM20BJobABI.h"
#include "../../TegraHost1x/SwitchHost1xFence.h"
#include "../../TegraVIC/SwitchNativeScanout.h"
#include "../SwitchCompletionFlip.h"
#include "../SwitchSwapStage.h"
#include "display_window_a_base.h"

struct switch_gpu_backing {
    unsigned refs = 1, holds = 0;
    int promises = 0;
};

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
namespace switch_gpu_refusal {
constexpr bool logged(uint32_t nth)
{
    return nth < 4 || nth % 256 == 0;
}
}  // namespace switch_gpu_refusal
#endif

namespace display_promise_test {

using display_test::panic;
using display_test::switch_interrupt_describe;
using IOInterruptEventSource = display_test::InterruptEventStub;
using IOMemoryMap = display_test::MemoryMapStub;
using IOTimerEventSource = display_test::TimerEventStub;
using IOWorkLoop = display_test::WorkLoopStub;
using DcModel = display_test::DcWindowAModel;
using Words = display_test::DcWords<DcModel>;
constexpr uint32_t kPromiseOffset = 2052, kPromiseOwner = 7, kIOTimeOptionsWithLeeway = 0x00000020u;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnAborted = -14;

struct OSObject {};

struct OriginalLegacySwapRequest {
    uint32_t swap = 0;
    uint64_t seq = 0;
};

inline uint64_t gNowNs = 1000000000ULL;
inline std::vector<std::string> gLog;
inline void (*gGpuCallout)(void *, int) = nullptr;
inline void *gGpuContext = nullptr;
inline std::function<int(const TegraScanoutCopy *)> gOffer;
inline int gExternalStatus = 1;

inline struct PanicRestore {
    bool armed = false, panicking = false;
} gPanicRestore;

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    display_test::logAppend(gLog, format, ap);
    va_end(ap);
}

inline uint64_t mach_absolute_time()
{
    return gNowNs;
}

struct Display : OSObject, display_test::WindowADisplayBase<Display> {
    static constexpr unsigned kSlots = TegraScanoutRing::kMaxEntries - TegraScanoutRing::kMaxBuffers;
    static constexpr unsigned kFlipDeadlineMS = 100, kGpuCopyDeadlineMS = 10000;
    static constexpr size_t swapId = offsetof(OriginalLegacySwapRequest, swap);

    struct Plane {
        uint64_t seq = 0;
        bool fenced = false;
    };

    struct DirectSlot {
        SwitchNativeScanout *read = nullptr;
        uint64_t used = 0;
    };

    struct {
        static bool requested()
        {
            return false;
        }
    } planeLatch;

    DirectSlot slots[kSlots]{};
    SwitchNativeScanout reads[kSlots]{};
    std::array<Plane, TegraScanoutRing::kMaxEntries> entryPlane{};
    Plane planeNext{}, planeTarget{};
    uint32_t stDirect = 0;
    unsigned observed = 0, unshownRetired = 0;
    uint64_t gpuLength = 0;
    const OriginalLegacySwapRequest *flipRequest = nullptr, *gpuRequest = nullptr;
    std::deque<OriginalLegacySwapRequest> swaps;
    std::vector<uint32_t> shownSwaps, unshownSwaps;
    std::vector<int> shownEntries;

    Display()
    {
        resetCompletionState(*this);
        for (unsigned k = 0; k < kSlots; ++k)
            slots[k].read = &reads[k];
    }

    void layoutOf(int i, uint32_t &kind, uint32_t &stride, uint32_t &hOffset) const
    {
        const bool tiled = i < kSlot0;
        kind = tiled ? kBlockSurfaceKind : 0;
        stride = tiled ? kBlockLineStride : 2944;
        hOffset = 0;
    }

#include "../SwitchScanoutAddress.h"

    void recordShownEntry(int entry)
    {
        shownEntries.push_back(entry);
    }

    uint64_t seqOf(const OriginalLegacySwapRequest *request) const
    {
        return request ? request->seq : 0;
    }

    const OriginalLegacySwapRequest *pendingSwapRequest() const
    {
        return swaps.empty() ? nullptr : &swaps.front();
    }

    const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *queued) const
    {
        for (size_t i = 0; i + 1 < swaps.size(); ++i)
            if (&swaps[i] == queued)
                return &swaps[i + 1];
        return nullptr;
    }

    bool retireSwap(const OriginalLegacySwapRequest *request, bool, uint64_t = 0)
    {
        if (request != pendingSwapRequest())
            throw std::runtime_error("out-of-order retirement");
        shownSwaps.push_back(request->swap);
        swaps.pop_front();
        return true;
    }

    void retireThrough(uint64_t seq, uint64_t)
    {
        while (const auto *head = pendingSwapRequest()) {
            if (head->seq > seq || (gpuScanout && head == gpuRequest))
                break;
            retireSwap(head, true);
        }
    }

    void retireSwapUnshown(const OriginalLegacySwapRequest *request, int directEntry)
    {
        if (directEntry == kNoBuffer)
            ring.release();
        if (request) {
            ++unshownRetired;
            unshownSwaps.push_back(request->swap);
            if (request == pendingSwapRequest())
                swaps.pop_front();
        }
        transferred = false;
    }

    void noteTaken(const OriginalLegacySwapRequest *, uint64_t)
    {}

    void native_legacy_transfer_observed(IOReturn, const OriginalLegacySwapRequest *, uint64_t)
    {
        ++observed;
    }

    void markFlip(int i)
    {
        marks.at(static_cast<size_t>(i)).ready = mach_absolute_time();
    }

    uint64_t planeNextAlsoWritten() const
    {
        return 0;
    }

    bool planeFenced(const Plane &p) const
    {
        return p.fenced;
    }

    uint64_t gpuDeadlineTicks() const
    {
        return static_cast<uint64_t>(kGpuCopyDeadlineMS) * 1000000ULL;
    }

    uint64_t flipDeadlineTicks() const
    {
        return static_cast<uint64_t>(kFlipDeadlineMS) * 1000000ULL;
    }

    uint64_t flipDeadlineLeewayTicks() const
    {
        return static_cast<uint64_t>(kFlipDeadlineLeewayMS) * 1000000ULL;
    }

    [[noreturn]] void gpuDeadlineCheck()
    {
        panic("SwitchDisplay: GPU present not completed in %u ms", kGpuCopyDeadlineMS);
    }

    void planeStage(const Plane &, uint32_t &, uint32_t &)
    {}

    void settleStopped()
    {}

    static bool frameEndPending(uint32_t)
    {
        return false;
    }

    void finishGpuSwap(int status)
    {
        const OriginalLegacySwapRequest *request = gpuRequest;
        cancelGpuDeadline();
        gpuScanout = false;
        gpuRequest = nullptr;
        if (copying) {
            copying = false;
            if (acceptedUnshown(status, request, "GPU copy")) {
                retireSwapUnshown(request, kNoBuffer);
                return;
            }
            flipRequest = request;
            if (!flippedByCompletion())
                presentEntry(ring.target());
            transferred = false;
            return;
        }
        const int entry = gpuDirect;
        gpuDirect = kNoBuffer;
        if (acceptedUnshown(status, request, "direct")) {
            retireSwapUnshown(request, entry);
            return;
        }
        flipRequest = request;
        presentEntry(entry);
        transferred = false;
    }

    const OriginalLegacySwapRequest *enqueueSwap()
    {
        const uint64_t seq = ++nextSwap;
        swaps.push_back({static_cast<uint32_t>(seq), seq});
        return &swaps.back();
    }

    bool offerDirectSwap(int entry, const OriginalLegacySwapRequest *request)
    {
        if (presentDirectVisible(request, entry, 1280, 720, mach_absolute_time()))
            return true;
        TegraScanoutCopy copy = {};
        copy.version = TEGRA_SCANOUT_COPY_VERSION;
        copy.sequence = gpuSequence + 1;
        copy.display = this;
        copy.flags = TEGRA_SCANOUT_COPY_FENCE_ONLY | producerWatch(entry);
        const int offered = offerWithCompletionFlip(copy, entry);
        if (offered) {
            if (sourceUnshown(offered, request, "direct")) {
                gpuSequence = copy.sequence;
                planeNextSet = false;
                native_legacy_transfer_observed(kIOReturnAborted, request, 0);
                retireSwapUnshown(request, entry);
                return true;
            }
            return false;
        }
        gpuSequence = copy.sequence;
        gpuScanout = true;
        armGpuDeadline();
        gpuRequest = request;
        gpuDirect = entry;
        transferred = true;
        return true;
    }

    bool offerCopySwap(const OriginalLegacySwapRequest *request)
    {
        const int target = ring.target();
        if (target == kNoBuffer)
            return false;
        TegraScanoutCopy copy = {};
        copy.version = TEGRA_SCANOUT_COPY_VERSION;
        copy.sequence = gpuSequence + 1;
        copy.display = this;
        const int offered = offerWithCompletionFlip(copy, target);
        if (offered) {
            if (sourceUnshown(offered, request, "GPU copy")) {
                gpuSequence = copy.sequence;
                retireSwapUnshown(request, kNoBuffer);
                return true;
            }
            return false;
        }
        ring.claim(target);
        gpuSequence = copy.sequence;
        gpuScanout = copying = transferred = true;
        armGpuDeadline();
        gpuRequest = request;
        return true;
    }

    void gpuFilter()
    {
        if (gGpuCallout)
            gGpuCallout(gGpuContext, 0);
    }

    void boundaryAndTick()
    {
        model.boundary();
        feStamp = mach_absolute_time();
        takeCompletionFlip();
        frameEnds = frameEnds + 1;
        if (rotated)
            checkRotation();
        checkOfferAge();
    }

#define SWITCH_FRAME_TIMELINE 0
#define KDBG(...)
#include "../SwitchDirectVisibleDisplay.h"
#include "../SwitchUnshownSource.h"
#include "../SwitchScanoutStart.h"
#include "../SwitchCompletionFlipDisplay.h"
#include "../SwitchCompletionFlipFilter.h"
#include "../SwitchGpuDoneDisplay.h"
#include "../SwitchFlipDeadlineDisplay.h"
#undef KDBG
#undef SWITCH_FRAME_TIMELINE
};

}  // namespace display_promise_test

#include "switch_display_promise_kernel.h"

extern "C" inline void switch_gpu_backing_retain(switch_gpu_backing *b)
{
    ++b->refs;
}

extern "C" inline void switch_gpu_backing_release(switch_gpu_backing *b)
{
    --b->refs;
}

extern "C" inline void switch_gpu_backing_scanout(switch_gpu_backing *b, int add)
{
    add ? ++b->holds : --b->holds;
}

extern "C" inline int switch_gpu_backing_promised(switch_gpu_backing *b)
{
    return b ? b->promises : 0;
}

extern "C" inline int switch_gpu_backing_token_external_status(const switch_gpu_backing_token *)
{
    return display_promise_test::gExternalStatus;
}

extern "C" inline int switch_gpu_backing_tokens_failure(const switch_gpu_backing_token *, unsigned)
{
    return 0;
}

extern "C" inline int tegra_gm20b_scanout_copy(const TegraScanoutCopy *copy)
{
    return display_promise_test::gOffer ? display_promise_test::gOffer(copy) : 0;
}

extern "C" inline void tgm_present_filter_owner(const void *)
{}

extern "C" inline void tgm_present_filter_callout(void (*fn)(void *, int), void *ctx)
{
    display_promise_test::gGpuCallout = fn;
    display_promise_test::gGpuContext = ctx;
}

extern "C" inline int switch_host1x_filter_wait(uint32_t, uint32_t, void (*)(void *), void *,
                                                switch_host1x_filter_handle *)
{
    return -1;
}

extern "C" inline bool switch_host1x_filter_cancel(switch_host1x_filter_handle)
{
    return false;
}

extern "C" inline int switch_gpu_backing_token_filter_status(const switch_gpu_backing_token *)
{
    return 1;
}
