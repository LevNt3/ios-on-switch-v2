// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <array>
#include <cstdint>

#include "../../TegraDisplayFlip/TegraScanoutRing.h"
#include "../SwitchDisplayCde.h"
#include "display_dc_test_model.h"

namespace display_test {

struct WindowADisplayStubs : DcRegConstants {
    static constexpr int kNoBuffer = TegraScanoutRing::kNone, kSlot0 = TegraScanoutRing::kMaxBuffers;
    static constexpr const char *kBlockScanName = "row scan";

    struct Mark {
        uint64_t ready = 0;
    };

    struct Probe {
        bool onIova = false;

        bool active() const
        {
            return false;
        }
    } probe;

    DcWindowAModel model;
    DcWords<DcWindowAModel> dc{&model};
    TegraScanoutRing ring;
    std::array<uint64_t, TegraScanoutRing::kMaxEntries> entrySeq{}, entryPendingSeq{}, entryShownAt{};
    std::array<bool, TegraScanoutRing::kMaxEntries> entryPlaneSet{};
    std::array<Mark, TegraScanoutRing::kMaxEntries> marks{};
    MemoryMapStub bootMap{kBootFramebuffer};
    MemoryMapStub *bootMapping = &bootMap;
    uint64_t scanAddresses[TegraScanoutRing::kMaxBuffers] = {kBootFramebuffer, kBootFramebuffer + 0x1000000,
                                                             kBootFramebuffer + 0x2000000};
    InterruptEventStub gpuDoneStore;
    InterruptEventStub *gpuDoneSource = &gpuDoneStore;
    TimerEventStub flipTimerStore;
    TimerEventStub *flipTimer = &flipTimerStore;
    WorkLoopStub loop;
    bool planeNextSet = false, rotated = true, rotationLatched = true, rotationAnnounced = true, doubleBuffer = true;
    bool directAttached = true, directOn = true, stats = false, probeUnderflow = false, probeRequest = false;
    bool hwSuspended = false, gpuDonePending = false, gpuScanout = false, transferred = false, latchRetire = true;
    bool copying = false, scanoutStopped = false, settleArmed = false, planesOn = false;
    int gpuStatus = 0, gpuDirect = kNoBuffer, probeSurface = 0;
    uint32_t pitchActControl = 0, pitchOptions = 0x40000000, underflowCounts[3] = {};
    unsigned underflowRun = 0, donePasses = 0;
    uint64_t frameEnds = 10, feStamp = 0, rotationRequested = 0, flipRequested = 0, nextSwap = 40;
    uint64_t stReplaced = 0, stUnderflows = 0, gpuDoneAt = 0, gpuSequence = 0;

    void initWindowAModel(uint32_t surface0)
    {
        ring.reset(3);
        model.general[DcWindowAModel::kHeader] = kWindowASelect;
        model.assembly[kWinbufStartAddr] = surface0;
        model.armed = model.active = model.assembly;
    }

    template <class Self> static bool sameLayoutImpl(const Self &self, int a, int b)
    {
        uint32_t ka = 0, sa = 0, ha = 0, kb = 0, sb = 0, hb = 0;
        self.layoutOf(a, ka, sa, ha);
        self.layoutOf(b, kb, sb, hb);
        return ka == kb && sa == sb && ha == hb &&
               switch_display_cde::sameCdeGeometry(self.cdeOf(a), self.cdeOf(b));
    }

    template <class Self> static int surfaceIndexImpl(const Self &self, uint32_t address)
    {
        for (int i = 0; i < static_cast<int>(TegraScanoutRing::kMaxEntries); ++i)
            if (self.surfaceAddress(i) == address)
                return i;
        return kNoBuffer;
    }

    template <class Self> static uint32_t expectedStartImpl(const Self &self)
    {
        return self.surfaceAddress(self.ring.pending != kNoBuffer ? self.ring.pending : self.ring.front);
    }

    template <class Self> static void checkFlipImpl(Self &self, bool atFrameEnd)
    {
        const auto [control, start] = self.latchState();
        const int asked = self.ring.pending, replaced = self.ring.superseded;
        switch (self.ring.latch(self.surfaceIndex(start), (control & (kGeneralActReq | kWinAActReq)) != 0u)) {
        case TegraScanoutRing::kWaiting:
            if (atFrameEnd && self.frameEnds - self.flipRequested >= kLatchFrames)
                throw std::runtime_error("window A never latched the flip");
            return;
        case TegraScanoutRing::kInconsistent:
            throw std::runtime_error("window A scans what the ring cannot explain");
        case TegraScanoutRing::kTaken:
            self.recordShownEntry(asked);
            self.retireThrough(self.entrySeq[asked], self.feStamp);
            break;
        case TegraScanoutRing::kTakenReplaced:
            self.recordShownEntry(replaced);
            self.retireThrough(self.entrySeq[replaced], self.feStamp);
            break;
        }
        self.flipLatched();
    }

    template <class Self> static void resetCompletionState(Self &self)
    {
        self.completionFlip = {};
        self.completionFlipOwner = nullptr;
        self.vicFilterWaiters[0] = {};
        self.vicFilterWaiters[1] = {};
        self.deferredWindowAFlipLog = {};
        self.flipDeadlineArmed = self.offerAged = false;
        self.flipDeadlineFrames = self.gpuOfferDeadline = 0;
        self.completionPassFolds = self.kickWaiting = false;
        self.completionUnverified = {kNoBuffer, 0};
        self.initWindowAModel(self.surfaceAddress(0));
    }

    WorkLoopStub *getWorkLoop()
    {
        return &loop;
    }

    uint32_t windowActive(uint32_t word)
    {
        return model.active[word];
    }

    DcWords<DcWindowAModel>::Ref uiWord(uint32_t index)
    {
        return dc[index];
    }

    uint32_t uiActive(uint32_t index)
    {
        return windowActive(index);
    }

    uint32_t uiUpdate() const
    {
        return kWinAUpdate;
    }

    uint32_t uiRequest() const
    {
        return kWinAActReq;
    }

    uint32_t uiUnderflow() const
    {
        return kWinAUnderflowInt;
    }

    char uiName() const
    {
        return 'A';
    }

    void checkPitchWindow()
    {}

    void chainPanicHook()
    {}

    void scanoutMemoryBarrier()
    {}

    void stopConsoleTape()
    {}

    void releaseIdleDirectReads()
    {}

    void notePresent(uint64_t, uint64_t, const Mark &)
    {}

    void landscapeRunUnderflow(uint32_t)
    {}

    void noteLatchedUnderflow(uint32_t)
    {}

    void clearWindowUnderflow(unsigned)
    {}

    void applyUiMemoryPlan()
    {}

    void publishDirectSlotPins()
    {}

    void observeLatchedSeq(uint64_t, uint64_t)
    {}

    bool planeBlocksUiReplace() const
    {
        return false;
    }

    bool landscapeOn() const
    {
        return false;
    }

    bool landscapeHoldsKicks() const
    {
        return false;
    }

    static bool flipInterruptsOff()
    {
        return true;
    }

    static void flipInterruptsOn(bool)
    {}

    static void notePass()
    {}

    static bool planeRecoveryWaits()
    {
        return false;
    }

    static bool mediaFlipIdle()
    {
        return true;
    }

    void writeMediaFlip(int)
    {}

    void takeMediaFlip()
    {}

    void mediaFlipFromGate()
    {}

    static void mediaFlipTotalsRegister()
    {}

    static void mediaFlipTotalsUnregister()
    {}

    static void cancelAllMediaHostFlipWaiters()
    {}

    static void flushMediaFlipVerdictLog()
    {}

    static int mediaFlipVerdict(int status)
    {
        return status;
    }

    static bool columnScanBusy()
    {
        return false;
    }

    static bool windowProbeBusy()
    {
        return false;
    }

    static bool host1xFlipBusy()
    {
        return false;
    }

    static bool dcChannelProbed()
    {
        return false;
    }

    native_planes::CdeState cdeOf(int) const
    {
        return {};
    }

    bool slotCdePromised(int) const
    {
        return false;
    }

    bool directSlotCdeReady(int) const
    {
        return true;
    }

    static void noteWindowACdeFlip(const DcWords<DcWindowAModel> &, const native_planes::CdeState &)
    {}
};

template <class Derived> struct WindowADisplayBase : WindowADisplayStubs {
    Derived &self()
    {
        return *static_cast<Derived *>(this);
    }

    const Derived &self() const
    {
        return *static_cast<const Derived *>(this);
    }

    void writeUiCde(int i)
    {
        switch_display_cde::writeWindowCde(dc + switch_display_cde::kWinbufABase, self().cdeOf(i));
    }

    bool sameLayout(int a, int b) const
    {
        return sameLayoutImpl(self(), a, b);
    }

    int surfaceIndex(uint32_t address) const
    {
        return surfaceIndexImpl(self(), address);
    }

    int activeEntry()
    {
        return surfaceIndex(model.active[kWinbufStartAddr]);
    }

    uint32_t expectedStart() const
    {
        return expectedStartImpl(self());
    }

    void flipLatched()
    {
        if (const int held = ring.flipHeld(); held != kNoBuffer)
            self().writeFlip(held);
    }

    void checkFlip(bool atFrameEnd)
    {
        checkFlipImpl(self(), atFrameEnd);
    }

    void donePass()
    {
        if (gpuDoneStore.signals == donePasses)
            return;
        donePasses = gpuDoneStore.signals;
        Derived::template gpuDoneFired<Derived *>(&self(), &gpuDoneStore, 0);
    }
};

}  // namespace display_test
