// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace switch_display {

enum class AsyncPresentStage : uint8_t {
    Idle = 0,
    Queued,
    Preparing,
    Prepared,
    Offered,
    Completed,
    Latched,
    Failed,
    Cancelled,
};

template <typename T, unsigned Capacity> class SpscQueue {
    static_assert((Capacity & (Capacity - 1)) == 0 && Capacity >= 2, "SpscQueue capacity must be a power of two >= 2");

public:
    static constexpr unsigned kCapacity = Capacity;

    bool push(const T &item)
    {
        const uint32_t h = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        const uint32_t t = __atomic_load_n(&tail_, __ATOMIC_ACQUIRE);
        if (h - t >= Capacity)
            return false;
        items_[h & (Capacity - 1)] = item;
        __atomic_store_n(&head_, h + 1, __ATOMIC_RELEASE);
        return true;
    }

    bool pop(T &item)
    {
        const uint32_t t = __atomic_load_n(&tail_, __ATOMIC_RELAXED);
        const uint32_t h = __atomic_load_n(&head_, __ATOMIC_ACQUIRE);
        if (h == t)
            return false;
        item = items_[t & (Capacity - 1)];
        __atomic_store_n(&tail_, t + 1, __ATOMIC_RELEASE);
        return true;
    }

    bool empty() const
    {
        return __atomic_load_n(&head_, __ATOMIC_ACQUIRE) == __atomic_load_n(&tail_, __ATOMIC_ACQUIRE);
    }

    uint32_t size() const
    {
        const uint32_t h = __atomic_load_n(&head_, __ATOMIC_ACQUIRE);
        const uint32_t t = __atomic_load_n(&tail_, __ATOMIC_ACQUIRE);
        return h - t;
    }

    void reset()
    {
        __atomic_store_n(&head_, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&tail_, 0u, __ATOMIC_RELAXED);
    }

private:
    alignas(64) uint32_t head_ = 0;
    alignas(64) uint32_t tail_ = 0;
    T items_[Capacity] = {};
};

// Two-slot pipelined present state machine: one slot prepares swap N+1 off IOMFB's work loop
// (Queued -> Preparing -> Prepared) while the other tracks swap N in flight (Offered -> Completed -> Latched).
template <typename RequestPtr> class AsyncPresentPipeline {
public:
    static constexpr unsigned kSlots = 2;
    static constexpr int kNone = -1;

    struct Slot {
        AsyncPresentStage stage = AsyncPresentStage::Idle;
        RequestPtr request = RequestPtr{};
        uint64_t generation = 0;
        uint64_t kickAt = 0;
        int directEntry = -1;
        bool isDirect = false;
        bool hasPlaneChange = false;
    };

    bool canQueuePrepare() const
    {
        return preparing_ == kNone && freeSlot() != kNone;
    }

    bool canOffer() const
    {
        return inFlight_ == kNone;
    }

    bool hasPreparing() const
    {
        return preparing_ != kNone;
    }

    bool hasPrepared() const
    {
        return preparing_ != kNone && slots_[preparing_].stage == AsyncPresentStage::Prepared;
    }

    bool hasInFlight() const
    {
        return inFlight_ != kNone;
    }

    bool busy() const
    {
        return preparing_ != kNone || inFlight_ != kNone;
    }

    int preparingIndex() const
    {
        return preparing_;
    }

    int inFlightIndex() const
    {
        return inFlight_;
    }

    uint64_t generation() const
    {
        return generation_;
    }

    const Slot *preparingSlot() const
    {
        return preparing_ != kNone ? &slots_[preparing_] : nullptr;
    }

    const Slot *inFlightSlot() const
    {
        return inFlight_ != kNone ? &slots_[inFlight_] : nullptr;
    }

    bool ownsRequest(RequestPtr request) const
    {
        if (!request)
            return false;
        return (preparing_ != kNone && slots_[preparing_].request == request) ||
               (inFlight_ != kNone && slots_[inFlight_].request == request);
    }

    int queuePrepare(RequestPtr request, uint64_t kickAt, bool hasPlaneChange)
    {
        if (!request || !canQueuePrepare())
            return kNone;
        const int idx = freeSlot();
        slots_[idx] = {};
        slots_[idx].stage = AsyncPresentStage::Queued;
        slots_[idx].request = request;
        slots_[idx].generation = generation_;
        slots_[idx].kickAt = kickAt;
        slots_[idx].hasPlaneChange = hasPlaneChange;
        preparing_ = idx;
        return idx;
    }

    bool markPreparing(int idx, uint64_t gen)
    {
        if (idx != preparing_ || idx < 0 || idx >= static_cast<int>(kSlots))
            return false;
        Slot &s = slots_[idx];
        if (s.generation != gen || s.stage != AsyncPresentStage::Queued)
            return false;
        s.stage = AsyncPresentStage::Preparing;
        return true;
    }

    bool markPrepared(int idx, uint64_t gen, int directEntry, bool isDirect)
    {
        if (idx != preparing_ || idx < 0 || idx >= static_cast<int>(kSlots))
            return false;
        Slot &s = slots_[idx];
        if (s.generation != gen || (s.stage != AsyncPresentStage::Queued && s.stage != AsyncPresentStage::Preparing))
            return false;
        s.stage = AsyncPresentStage::Prepared;
        s.directEntry = directEntry;
        s.isDirect = isDirect;
        return true;
    }

    int promotePreparedToInFlight()
    {
        if (!canOffer() || !hasPrepared())
            return kNone;
        const int idx = preparing_;
        preparing_ = kNone;
        inFlight_ = idx;
        slots_[idx].stage = AsyncPresentStage::Offered;
        return idx;
    }

    bool completePreparedDirectVisible()
    {
        if (!canOffer() || !hasPrepared())
            return false;
        const int idx = preparing_;
        slots_[idx].stage = AsyncPresentStage::Completed;
        slots_[idx].stage = AsyncPresentStage::Latched;
        slots_[idx] = {};
        preparing_ = kNone;
        return true;
    }

    void releasePreparing()
    {
        if (preparing_ == kNone)
            return;
        slots_[preparing_].stage = AsyncPresentStage::Cancelled;
        slots_[preparing_] = {};
        preparing_ = kNone;
    }

    int beginInFlight(RequestPtr request, int directEntry = -1, bool isDirect = false)
    {
        if (!canOffer())
            return kNone;
        const int idx = freeSlot();
        if (idx == kNone)
            return kNone;
        slots_[idx] = {};
        slots_[idx].stage = AsyncPresentStage::Offered;
        slots_[idx].request = request;
        slots_[idx].generation = generation_;
        slots_[idx].directEntry = directEntry;
        slots_[idx].isDirect = isDirect;
        inFlight_ = idx;
        return idx;
    }

    bool markInFlightCompleted()
    {
        if (inFlight_ == kNone || slots_[inFlight_].stage != AsyncPresentStage::Offered)
            return false;
        slots_[inFlight_].stage = AsyncPresentStage::Completed;
        return true;
    }

    bool markInFlightLatched()
    {
        if (inFlight_ == kNone)
            return false;
        if (slots_[inFlight_].stage != AsyncPresentStage::Completed &&
            slots_[inFlight_].stage != AsyncPresentStage::Offered)
            return false;
        slots_[inFlight_].stage = AsyncPresentStage::Latched;
        slots_[inFlight_] = {};
        inFlight_ = kNone;
        return true;
    }

    bool markInFlightFailed()
    {
        if (inFlight_ == kNone)
            return false;
        slots_[inFlight_].stage = AsyncPresentStage::Failed;
        slots_[inFlight_] = {};
        inFlight_ = kNone;
        return true;
    }

    uint64_t cancelPreparing()
    {
        ++generation_;
        if (preparing_ != kNone) {
            slots_[preparing_].stage = AsyncPresentStage::Cancelled;
            slots_[preparing_] = {};
            preparing_ = kNone;
        }
        return generation_;
    }

    void reset()
    {
        ++generation_;
        for (Slot &s : slots_)
            s = {};
        preparing_ = kNone;
        inFlight_ = kNone;
    }

private:
    int freeSlot() const
    {
        for (unsigned i = 0; i < kSlots; ++i) {
            if (static_cast<int>(i) != preparing_ && static_cast<int>(i) != inFlight_)
                return static_cast<int>(i);
        }
        return kNone;
    }

    Slot slots_[kSlots] = {};
    int preparing_ = kNone;
    int inFlight_ = kNone;
    uint64_t generation_ = 1;
};

}  // namespace switch_display
