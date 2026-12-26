// SPDX-License-Identifier: MIT
// What a job names of an MTLHeap an encoder used (useHeap): its arena, one BO named whole, and the resources the heap made
// outside it (TegraGM20BMetalHeap.mm), each its storage range. The set changes as the heap makes and frees resources,
// never at useHeap: a command buffer names a heap once however often its encoders use it, and its jobs name what the heap
// holds when they are submitted.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>
#include "lock.h"

namespace gm20b {

struct HeapMember {
    uint64_t va = 0, bytes = 0;
    bool hostVisible = false;  // the CPU writes it: a job names it host-written
    bool gpuVolatile = false;  // VOL=1 in the GPU MMU: skips L2 so never marked host-written
};

class HeapMembers {
public:
    static constexpr uint32_t kNoArena = ~0u;

    explicit HeapMembers(uint32_t arena = kNoArena, bool hostVisible = false) : arena_(arena), hostVisible_(hostVisible)
    {}

    uint32_t arena() const
    {
        return arena_;
    }

    bool hostVisible() const
    {
        return hostVisible_;
    }

    void markCpuDirty() const
    {
        cpuDirtyGen_.fetch_add(1, std::memory_order_release);
    }

    uint64_t cpuDirtyGen() const
    {
        return cpuDirtyGen_.load(std::memory_order_acquire);
    }

    bool cpuDirty(uint64_t &gen) const
    {
        gen = cpuDirtyGen_.load(std::memory_order_acquire);
        return gen != cpuSeenGen_.load(std::memory_order_acquire);
    }

    void markCpuSeen(uint64_t gen) const
    {
        uint64_t seen = cpuSeenGen_.load(std::memory_order_relaxed);
        while (seen < gen &&
               !cpuSeenGen_.compare_exchange_weak(seen, gen, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    void add(const HeapMember &m)
    {
        if (!m.va || !m.bytes)
            return;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        members_.push_back(m);
        generation_++;
        if (m.hostVisible)
            cpuDirtyGen_.fetch_add(1, std::memory_order_release);
    }

    void remove(uint64_t va)
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        const auto at = std::find_if(members_.begin(), members_.end(), [&](const HeapMember &m) {
            return m.va == va;
        });
        if (at == members_.end())
            return;
        *at = members_.back();
        members_.pop_back();
        generation_++;
    }

    // `each` over the members made outside the arena, as they are now
    template <typename F> void each(F &&each) const
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        for (const HeapMember &m : members_)
            each(m);
    }

    uint64_t generation() const
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        return generation_;
    }

    size_t outside() const
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        return members_.size();
    }

private:
    const uint32_t arena_;
    const bool hostVisible_;
    mutable gm20b::UnfairMutex lock_;
    std::vector<HeapMember> members_;
    uint64_t generation_ = 0;
    mutable std::atomic<uint64_t> cpuDirtyGen_{1};
    mutable std::atomic<uint64_t> cpuSeenGen_{0};
};

}  // namespace gm20b
