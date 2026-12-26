// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace gm20b {

// The largest value noted over the last one to two windows of `Window` notes, from any thread, with no lock: what a pool
// sizes what it makes by, so a burst raises it at once and it falls a window after the burst ends. A note racing the
// window's turn on another thread may count only from the next window on.
template <uint32_t Window> class RecentPeak {
public:
    explicit RecentPeak(uint64_t floor) : floor_(floor), peak_(floor)
    {}

    void note(uint64_t value)
    {
        if ((notes_.fetch_add(1, std::memory_order_relaxed) + 1) % Window == 0)
            peak_.store(std::max(floor_, window_.exchange(0, std::memory_order_relaxed)), std::memory_order_relaxed);
        raise(window_, value);
        raise(peak_, value);
    }

    uint64_t current() const
    {
        return peak_.load(std::memory_order_relaxed);
    }

    // Back to the floor, as nothing was noted (a release that gave the pool back)
    void reset()
    {
        window_.store(0, std::memory_order_relaxed);
        peak_.store(floor_, std::memory_order_relaxed);
    }

private:
    static void raise(std::atomic<uint64_t> &to, uint64_t value)
    {
        uint64_t seen = to.load(std::memory_order_relaxed);
        while (value > seen && !to.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
        }
    }

    // What a take reads, on a line of its own: written only when the need rises or a window turns, not at every note
    alignas(64) uint64_t floor_;
    std::atomic<uint64_t> peak_;
    // What every note writes (at each completion), on another
    alignas(64) std::atomic<uint64_t> window_{0};
    std::atomic<uint32_t> notes_{0};
};

}  // namespace gm20b
