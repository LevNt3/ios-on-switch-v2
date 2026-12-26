// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded lock-free MPSC ring for SD request submission (NativeSwitchBlock.cpp).
//
// Per-slot sequence numbers (Vyukov bounded MPSC) give O(1) push and O(k) single-pass drain with zero stub-node ABA,
// zero dynamic allocation, and zero unbounded consumer spin when a producer is preempted mid-commit:
//   - tryPush() returns false only when full (capacity 2048 > kRequestPool = 1024); its optional `shouldWake` flag
//     compares the claimed slot against `dequeuePos` after a SEQ_CST commit of `slot.seq`, paired with `dequeuePos`
//     SEQ_CST stores and `hasReady()`/`tryPop()` SEQ_CST loads in the single consumer so a worker sleeping after
//     observing empty or kBusy cannot miss the producer's wakeup.
//   - tryPop() and drainInto() never spin on an uncommitted slot; they return SwitchSdRingPop::kBusy immediately.
#pragma once

#include <stddef.h>
#include <stdint.h>

constexpr uint32_t kSwitchSdRingDefaultCapacity = 2048;

enum class SwitchSdRingPop : uint8_t {
    kItem,
    kEmpty,
    kBusy,
};

template <typename Node> struct SwitchSdRing {
    struct Slot {
        uint64_t seq;
        Node *item;
    };

    Slot *slots = nullptr;
    uint32_t capacity = 0;
    uint32_t mask = 0;
    // Explicit 64-byte spacing separates enqueuePos and dequeuePos across cache lines without over-aligning OSObject
    // subclasses that embed SwitchSdRing.
    uint8_t pad0[64] = {};
    uint64_t enqueuePos = 0;
    uint8_t pad1[56] = {};
    uint64_t dequeuePos = 0;
    uint8_t pad2[56] = {};

    static constexpr bool isValidCapacity(uint32_t count)
    {
        return count >= 2u && (count & (count - 1u)) == 0u;
    }

    void init(Slot *storage, uint32_t count)
    {
        slots = nullptr;
        capacity = 0;
        mask = 0;
        __atomic_store_n(&enqueuePos, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&dequeuePos, 0ULL, __ATOMIC_RELAXED);
        if (!storage || !isValidCapacity(count))
            return;
        slots = storage;
        capacity = count;
        mask = count - 1u;
        resetAt(0);
    }

    void reset()
    {
        resetAt(0);
    }

    // Quiescent reset starting at an arbitrary sequence offset (used to exercise 64-bit wrap-around in host tests).
    void resetAt(uint64_t startPos)
    {
        if (!slots)
            return;
        for (uint32_t i = 0; i < capacity; ++i) {
            Slot &slot = slots[(startPos + i) & mask];
            slot.item = nullptr;
            __atomic_store_n(&slot.seq, startPos + i, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&enqueuePos, startPos, __ATOMIC_RELAXED);
        __atomic_store_n(&dequeuePos, startPos, __ATOMIC_RELEASE);
    }

    Slot *detachIfEmpty()
    {
        if (!slots || !empty())
            return nullptr;
        Slot *const old = slots;
        slots = nullptr;
        capacity = 0;
        mask = 0;
        __atomic_store_n(&enqueuePos, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&dequeuePos, 0ULL, __ATOMIC_RELAXED);
        return old;
    }

    uint32_t size() const
    {
        return capacity;
    }

    bool empty() const
    {
        return __atomic_load_n(&enqueuePos, __ATOMIC_ACQUIRE) == __atomic_load_n(&dequeuePos, __ATOMIC_ACQUIRE);
    }

    uint64_t approxCount() const
    {
        const uint64_t head = __atomic_load_n(&enqueuePos, __ATOMIC_ACQUIRE);
        const uint64_t tail = __atomic_load_n(&dequeuePos, __ATOMIC_ACQUIRE);
        const int64_t diff = static_cast<int64_t>(head - tail);
        return diff > 0 ? static_cast<uint64_t>(diff) : 0ULL;
    }

    // Consumer-only O(1) readiness check with SEQ_CST ordering against producer slot.seq commit.
    bool hasReady() const
    {
        if (!slots)
            return false;
        const uint64_t pos = __atomic_load_n(&dequeuePos, __ATOMIC_ACQUIRE);
        const uint64_t seq = __atomic_load_n(&slots[pos & mask].seq, __ATOMIC_SEQ_CST);
        return static_cast<int64_t>(seq - (pos + 1ULL)) == 0;
    }

    // Multi-producer push. When `shouldWake` is non-null, sets it true iff this item committed at the consumer's
    // current `dequeuePos` (empty-to-nonempty or busy-to-ready handoff).
    bool tryPush(Node *item, bool *shouldWake = nullptr)
    {
        if (shouldWake)
            *shouldWake = false;
        if (!item || !slots)
            return false;
        uint64_t pos = __atomic_load_n(&enqueuePos, __ATOMIC_RELAXED);
        for (;;) {
            Slot &slot = slots[pos & mask];
            const uint64_t seq = __atomic_load_n(&slot.seq, __ATOMIC_ACQUIRE);
            const int64_t diff = static_cast<int64_t>(seq - pos);
            if (diff == 0) {
                if (__atomic_compare_exchange_n(&enqueuePos, &pos, pos + 1ULL, true, __ATOMIC_RELEASE,
                                                __ATOMIC_RELAXED)) {
                    slot.item = item;
                    __atomic_store_n(&slot.seq, pos + 1ULL, __ATOMIC_SEQ_CST);
                    if (shouldWake)
                        *shouldWake = (__atomic_load_n(&dequeuePos, __ATOMIC_SEQ_CST) == pos);
                    return true;
                }
            } else if (diff < 0) {
                return false;
            } else {
                pos = __atomic_load_n(&enqueuePos, __ATOMIC_RELAXED);
            }
        }
    }

    // Single-consumer pop. Returns kBusy (without spinning) if a producer claimed `dequeuePos` but has not yet stored
    // `slot.seq = dequeuePos + 1`.
    SwitchSdRingPop tryPop(Node **out)
    {
        if (!out)
            return SwitchSdRingPop::kEmpty;
        *out = nullptr;
        if (!slots)
            return SwitchSdRingPop::kEmpty;
        const uint64_t pos = __atomic_load_n(&dequeuePos, __ATOMIC_RELAXED);
        Slot &slot = slots[pos & mask];
        const uint64_t seq = __atomic_load_n(&slot.seq, __ATOMIC_SEQ_CST);
        if (static_cast<int64_t>(seq - (pos + 1ULL)) == 0) {
            Node *const item = slot.item;
            slot.item = nullptr;
            __atomic_store_n(&dequeuePos, pos + 1ULL, __ATOMIC_SEQ_CST);
            __atomic_store_n(&slot.seq, pos + capacity, __ATOMIC_RELEASE);
            *out = item;
            return SwitchSdRingPop::kItem;
        }
        const uint64_t head = __atomic_load_n(&enqueuePos, __ATOMIC_ACQUIRE);
        return head != pos ? SwitchSdRingPop::kBusy : SwitchSdRingPop::kEmpty;
    }

    Node *pop()
    {
        Node *item = nullptr;
        (void)tryPop(&item);
        return item;
    }

    template <typename Fn> uint32_t drain(Fn &&fn, uint32_t maxItems = ~0u, SwitchSdRingPop *endStatus = nullptr)
    {
        uint32_t popped = 0;
        SwitchSdRingPop status = SwitchSdRingPop::kEmpty;
        while (popped < maxItems) {
            Node *item = nullptr;
            status = tryPop(&item);
            if (status != SwitchSdRingPop::kItem)
                break;
            fn(item);
            ++popped;
        }
        if (endStatus)
            *endStatus = status;
        return popped;
    }

    // Drains all currently committed items in O(k), appending to an intrusive `next`-linked list in FIFO order.
    uint32_t drainInto(Node *&listHead, Node *&listTail, uint32_t maxItems = ~0u, SwitchSdRingPop *endStatus = nullptr)
    {
        return drain(
            [&](Node *node) {
                node->next = nullptr;
                if (listTail) {
                    listTail->next = node;
                } else {
                    listHead = node;
                }
                listTail = node;
            },
            maxItems, endStatus);
    }
};

template <typename Node, uint32_t Capacity = kSwitchSdRingDefaultCapacity> struct SwitchSdFixedRing {
    static_assert(SwitchSdRing<Node>::isValidCapacity(Capacity), "Capacity must be a power of two >= 2");

    using Slot = typename SwitchSdRing<Node>::Slot;

    Slot storage[Capacity] = {};
    SwitchSdRing<Node> ring = {};

    SwitchSdFixedRing()
    {
        ring.init(storage, Capacity);
    }

    void reset()
    {
        ring.reset();
    }

    void resetAt(uint64_t startPos)
    {
        ring.resetAt(startPos);
    }

    uint32_t size() const
    {
        return ring.size();
    }

    bool empty() const
    {
        return ring.empty();
    }

    bool hasReady() const
    {
        return ring.hasReady();
    }

    uint64_t approxCount() const
    {
        return ring.approxCount();
    }

    bool tryPush(Node *item, bool *shouldWake = nullptr)
    {
        return ring.tryPush(item, shouldWake);
    }

    SwitchSdRingPop tryPop(Node **out)
    {
        return ring.tryPop(out);
    }

    Node *pop()
    {
        return ring.pop();
    }

    template <typename Fn> uint32_t drain(Fn &&fn, uint32_t maxItems = ~0u, SwitchSdRingPop *endStatus = nullptr)
    {
        return ring.drain(fn, maxItems, endStatus);
    }

    uint32_t drainInto(Node *&listHead, Node *&listTail, uint32_t maxItems = ~0u, SwitchSdRingPop *endStatus = nullptr)
    {
        return ring.drainInto(listHead, listTail, maxItems, endStatus);
    }
};
