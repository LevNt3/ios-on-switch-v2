// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "display_filter_context.h"

namespace display_test {

inline int gPreemptionOff = 0;
inline unsigned gHarnessSimpleLocks = 0;

inline void mayBlock(const char *what)
{
    filterMayNot(what);
    if (gPreemptionOff)
        throw std::runtime_error(std::string(what) + " with preemption disabled");
}

inline std::string formatArgs(const char *format, va_list ap)
{
    char text[512];
    vsnprintf(text, sizeof(text), format, ap);
    return text;
}

inline void logAppend(std::vector<std::string> &log, const char *format, va_list ap)
{
    log.emplace_back(formatArgs(format, ap));
}

[[noreturn]] __attribute__((format(printf, 1, 2))) inline void panic(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    const std::string text = formatArgs(format, ap);
    va_end(ap);
    throw std::runtime_error(text);
}

inline void switch_interrupt_describe(uint32_t, char *text, size_t size)
{
    snprintf(text, size, "GIC");
}

struct RefCounted {
    unsigned refs = 1;

    void retain()
    {
        ++refs;
    }

    void release()
    {
        --refs;
    }
};

struct LockStub {
    unsigned takes = 0;
};

struct RecursiveLockStub {};

struct SimpleLockStub {
    bool held = false;
    unsigned takes = 0;
};

using IOInterruptState = int;
using IOReturn = int;
using event_t = void *;

inline LockStub *IOLockAlloc()
{
    return new LockStub{};
}

inline void IOLockLock(LockStub *lock)
{
    mayBlock("IOLockLock");
    if (lock)
        ++lock->takes;
}

inline void IOLockUnlock(LockStub *)
{}

inline void IORecursiveLockLock(RecursiveLockStub *)
{
    mayBlock("IORecursiveLockLock");
}

inline void *IOMalloc(size_t size)
{
    mayBlock("IOMalloc");
    return ::operator new(size);
}

inline SimpleLockStub *IOSimpleLockAlloc()
{
    return new SimpleLockStub;
}

inline IOInterruptState IOSimpleLockLockDisableInterrupt(SimpleLockStub *lock)
{
    filterMayNot("IOSimpleLock");
    ++gHarnessSimpleLocks;
    if (lock->held)
        throw std::runtime_error("a simple lock taken while held");
    lock->held = true;
    ++lock->takes;
    ++gPreemptionOff;
    return 0;
}

inline void IOSimpleLockUnlockEnableInterrupt(SimpleLockStub *lock, IOInterruptState)
{
    lock->held = false;
    --gPreemptionOff;
}

inline void IOSleep(unsigned)
{
    mayBlock("IOSleep");
}

struct CommandGateStub {
    template <class... Args> int runAction(Args...)
    {
        mayBlock("IOCommandGate::runAction");
        return 0;
    }
};

struct MemoryMapStub {
    uint64_t physical = 0;

    uint64_t getPhysicalAddress() const
    {
        mayBlock("IOMemoryMap::getPhysicalAddress (IORecursiveLockLock)");
        return physical;
    }

    uint64_t getPhysicalSegment(uint64_t offset, uint64_t *, uint32_t = 0) const
    {
        mayBlock("IOMemoryMap::getPhysicalSegment (IORecursiveLockLock)");
        return physical + offset;
    }
};

struct InterruptEventStub {
    unsigned signals = 0;

    void interruptOccurred(void *, void *, int)
    {
        mayBlock("IOInterruptEventSource::interruptOccurred outside its spinlock");
        ++signals;
    }
};

struct FilterInterruptStub {
    unsigned signals = 0;

    void signalInterrupt()
    {
        ++signals;
    }
};

struct TimerEventStub {
    unsigned arms = 0, cancels = 0;
    uint32_t lastOptions = 0;
    uint64_t lastInterval = 0, lastLeeway = 0;

    void setTimeoutMS(unsigned)
    {
        ++arms;
    }

    void setTimeout(uint32_t options, uint64_t interval, uint64_t leeway)
    {
        lastOptions = options;
        lastInterval = interval;
        lastLeeway = leeway;
        ++arms;
    }

    void cancelTimeout()
    {
        ++cancels;
    }
};

struct WorkLoopStub {
    template <class Action, class Owner> int runAction(Action action, Owner *owner, void *a0)
    {
        mayBlock("IOWorkLoop::runAction");
        return action(owner, a0, nullptr, nullptr, nullptr);
    }

    template <class Action, class Owner> int runAction(Action action, Owner *owner)
    {
        mayBlock("IOWorkLoop::runAction");
        return action(owner, nullptr, nullptr, nullptr, nullptr);
    }
};

struct ThreadCallStub {
    using Func = void (*)(void *, void *);
    Func func = nullptr;
    void *param = nullptr;
    bool pending = false;

    static ThreadCallStub *allocate(Func fn, void *p, int, int)
    {
        return new ThreadCallStub{fn, p, false};
    }

    static bool enter(ThreadCallStub *call)
    {
        const bool was = call->pending;
        call->pending = true;
        return was;
    }

    static bool cancelWait(ThreadCallStub *call)
    {
        const bool was = call->pending;
        call->pending = false;
        return was;
    }

    static bool destroy(ThreadCallStub *call)
    {
        delete call;
        return true;
    }
};

struct DcRegConstants {
    static constexpr uint32_t kDcIntStatus = 0x037, kDcIntMask = 0x038, kDcIntEnable = 0x039;
    static constexpr uint32_t kDcStateAccess = 0x040, kDcStateControl = 0x041, kDcWindowHeader = 0x042,
                              kDcRegActControl = 0x043;
    static constexpr uint32_t kWinOptions = 0x700, kWinLineStride = 0x70a;
    static constexpr uint32_t kWinbufStartAddr = 0x800, kWinbufHOffset = 0x806, kWinbufUnderflow = 0x80a,
                              kWinbufSurfaceKind = 0x80b, kWinbufMemfetchControl = 0x82b, kWinbufMemfetchReset = 1u,
                              kWinbufCdeControl = 0x82f, kWinbufCdeCgSwOvr = 0x837;
    static constexpr uint32_t kWinABase = 0xb80, kWinBBase = 0xd80, kWinCBase = 0xf80;
    static constexpr uint32_t kWinbufBBase = 0xdc0, kWinbufCBase = 0xfc0;
    static constexpr uint32_t kWincBBase = 0xc00, kWincCBase = 0xe00;
    static constexpr uint32_t kReadMuxActive = 1u, kWriteMuxActive = 4u, kWindowASelect = 1u << 4;
    static constexpr uint32_t kWinAActHcntrSel = 1u << 2, kWinBActHcntrSel = 1u << 4, kWinCActHcntrSel = 1u << 6;
    static constexpr uint32_t kGeneralActReq = 1u, kWinAActReq = 2u, kWinBActReq = 4u, kWinCActReq = 8u;
    static constexpr uint32_t kGeneralUpdate = 1u << 8, kWinAUpdate = 1u << 9, kWinBUpdate = 1u << 10,
                              kWinCUpdate = 1u << 11;
    static constexpr uint32_t kFrameEndInt = 1u << 1, kVblankInt = 1u << 2;
    static constexpr uint32_t kWinAUnderflowInt = 1u << 8, kWinBUnderflowInt = 1u << 9, kWinCUnderflowInt = 1u << 10;
    static constexpr uint32_t kWinEnable = 1u << 30;
    static constexpr uint32_t kBlockScan = 0u, kBlockSurfaceKind = 0x42u, kBlockLineStride = 0x1800u,
                              kBlockHOffset = 0u;
    static constexpr unsigned kLatchFrames = 4, kDirectUnderflowFrames = 3, kUnderflowFrames = 30;
    static constexpr uint64_t kProbeSlot = 0x10000000, kSlotSpan = 0x1000000, kBootFramebuffer = 0xc0000000;
    static constexpr uint32_t kDisplayAInterrupt = 105;
};

template <class Model> struct DcWords {
    Model *dc = nullptr;
    uint32_t base = 0;

    struct Ref {
        Model *dc;
        uint32_t word;

        operator uint32_t() const
        {
            return dc->read(word);
        }

        Ref &operator=(uint32_t value)
        {
            dc->write(word, value);
            return *this;
        }

        Ref &operator=(const Ref &other)
        {
            return *this = static_cast<uint32_t>(other);
        }
    };

    Ref operator[](uint32_t word) const
    {
        return {dc, base + word};
    }

    DcWords operator+(uint32_t offset) const
    {
        return {dc, base + offset};
    }
};

struct DcWindowAModel {
    enum Aperture {
        kLands,
        kDropsWinbuf,
        kParksWinbuf
    };

    static constexpr uint32_t kIntStatus = 0x037, kStateAccess = 0x040, kStateControl = 0x041, kHeader = 0x042,
                              kWindowASelect = 1u << 4, kStart = 0x800, kActReqs = 3u, kWinAUpdate = 1u << 9,
                              kWinAActReq = 1u << 1;
    std::map<uint32_t, uint32_t> general, assembly, armed, active, parked;
    uint32_t requested = 0;
    bool clocked = true;
    Aperture winbuf = kLands;
    unsigned selectorWrites = 0, boundaries = 0;
    std::vector<uint32_t> written;
    std::function<void()> beforeWrite;
    std::function<void(uint32_t)> beforeRead;

    static int aperture(uint32_t word)
    {
        if (word >= 0xb80 && word <= 0xb99)
            return static_cast<int>(0x700 + (word - 0xb80));
        if (word >= 0xbc0 && word <= 0xbf9)
            return static_cast<int>(0x800 + (word - 0xbc0));
        return -1;
    }

    static bool windowWord(uint32_t word)
    {
        return word >= 0x700 && word <= 0x839;
    }

    void write(uint32_t word, uint32_t value)
    {
        if (const auto before = std::exchange(beforeWrite, nullptr))
            before();
        if (!clocked)
            throw std::runtime_error("a write to DC A while it is unclocked");
        written.push_back(word);
        if (word == kIntStatus) {
            general[word] &= ~value;
            return;
        }
        if (const int a = aperture(word); a >= 0) {
            if (a < static_cast<int>(kStart) || winbuf == kLands)
                assembly[static_cast<uint32_t>(a)] = value;
            else if (winbuf == kParksWinbuf)
                parked[static_cast<uint32_t>(a)] = value;
        } else if (windowWord(word)) {
            if (general[kHeader] != kWindowASelect)
                throw std::runtime_error("a window A word written with another window selected");
            assembly[word] = value;
        } else if (word == kStateControl) {
            if (value & kWinAUpdate)
                armed = assembly;
            requested |= value & kActReqs;
        } else {
            if (word == kStateAccess || word == kHeader)
                ++selectorWrites;
            general[word] = value;
        }
    }

    uint32_t read(uint32_t word)
    {
        if (beforeRead)
            beforeRead(word);
        if (word == kStateControl)
            return requested;
        if (const int a = aperture(word); a >= 0)
            return assembly[static_cast<uint32_t>(a)];
        if (windowWord(word))
            return (general[kStateAccess] & 1u) ? active[word] : assembly[word];
        return general[word];
    }

    void boundary()
    {
        ++boundaries;
        if (requested & kWinAActReq)
            active = armed;
        requested = 0;
    }
};

struct DcAllWindowsModel {
    enum Promote {
        kPerWindow,
        kEveryWindow
    };

    static constexpr uint32_t kStateAccess = 0x040, kStateControl = 0x041;
    std::array<uint32_t, 4096> assembly{}, armed{}, active{};
    uint32_t requested = 0;
    Promote promote = kPerWindow;
    bool completionDropsAddresses = false, completing = false;
    std::vector<uint32_t> written;

    static int window(uint32_t word)
    {
        if (word >= 0xb80 && word < 0xc00)
            return 0;
        if (word >= 0xd80 && word < 0xe00)
            return 1;
        if (word >= 0xf80 && word < 0x1000)
            return 2;
        return -1;
    }

    static void copy(std::array<uint32_t, 4096> &to, const std::array<uint32_t, 4096> &from, unsigned w)
    {
        const uint32_t first = w == 0 ? 0xb80 : w == 1 ? 0xd80 : 0xf80;
        for (uint32_t word = first; word < first + 0x80; ++word)
            to[word] = from[word];
    }

    void write(uint32_t word, uint32_t value)
    {
        written.push_back(word);
        if (word == kStateControl) {
            for (unsigned w = 0; w != 3; ++w)
                if ((value & (1u << (9 + w))) || (promote == kEveryWindow && (value & 0xf00u)))
                    copy(armed, assembly, w);
            requested |= value & 0xfu;
            return;
        }
        if (window(word) >= 0) {
            if (!(completing && completionDropsAddresses))
                assembly[word] = value;
        } else {
            assembly[word] = active[word] = value;
        }
    }

    uint32_t read(uint32_t word) const
    {
        if (word == kStateControl)
            return requested;
        if (window(word) >= 0)
            return (active[kStateAccess] & 1u) ? active[word] : assembly[word];
        return active[word];
    }

    void boundary()
    {
        for (unsigned w = 0; w != 3; ++w)
            if ((requested & (2u << w)) || (promote == kEveryWindow && requested))
                copy(active, armed, w);
        requested = 0;
    }
};

struct SimpleEventStub {
    unsigned fires = 0;

    void interruptOccurred(void *, void *, int)
    {
        ++fires;
    }
};

template <class Object> struct SimpleLoopStub {
    std::function<void()> beforeAction;

    int runAction(int (*action)(Object *, void *, void *, void *, void *), Object *object)
    {
        if (beforeAction)
            beforeAction();
        return action(object, nullptr, nullptr, nullptr, nullptr);
    }
};

template <class Object, class SwapRequest> struct CopyThreadDisplayBase : Object {
    static constexpr int kNoBuffer = -1;
    static constexpr size_t swapId = offsetof(SwapRequest, swap);
    bool transferred = false, copyStopping = false, copyQueued = false, latchRetire = true, planeNextSet = true;
    unsigned kicks = 0, unshown = 0, taken = 0;
    SimpleEventStub event;
    SimpleEventStub *copySource = &event;
    SimpleLoopStub<Object> loop;
    const SwapRequest *request = nullptr;
    std::function<void()> onKick;

    SimpleLoopStub<Object> *getWorkLoop()
    {
        return &loop;
    }

    const SwapRequest *firstUntaken()
    {
        return request;
    }

    const SwapRequest *pendingSwapRequest() const
    {
        return request;
    }

    static const SwapRequest *queuedAfter(const SwapRequest *)
    {
        return nullptr;
    }

    void kickSwapQueue()
    {
        ++kicks;
        if (onKick)
            onKick();
    }

    void noteTaken(const SwapRequest *, uint64_t)
    {
        ++taken;
    }

    void retireSwapUnshown(const SwapRequest *, int)
    {
        ++unshown;
    }
};

}  // namespace display_test
