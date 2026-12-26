// SPDX-License-Identifier: MIT
// Bounded per-heap pool of recycled texture shells (pre-allocated TIC slot, optional mip Chain with level store TICs,
// and SwitchMetalObject stamp slot) retired after GPU completion. Keeps zero shells until a heap observes repeated
// texture creations, and drains on heap purge, heap destruction, or GpuMemoryRelease via ReleaseEpoch.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>
#include "lock.h"
#include "made_ahead.h"

namespace gm20b {

template <class Chain> struct RecycledHeapShellT {
    uint32_t tic = 0;
    uint32_t stampSlot = 0;
    Chain *chain = nullptr;
    uint32_t storeLevels = 0;

    bool empty() const
    {
        return !tic && !stampSlot && !chain;
    }
};

template <class Chain> class HeapShellPoolT {
public:
    using Shell = RecycledHeapShellT<Chain>;
    static constexpr uint32_t kMaxPlainPerHeap = 80;
    static constexpr uint32_t kMaxChainPerHeap = 16;
    static constexpr uint32_t kMaxGlobalShells = 128;

    static std::atomic<uint32_t> &globalCount()
    {
        static std::atomic<uint32_t> count{0};
        return count;
    }

    // Recording thread: note a shape made on this heap; only repeated shapes unlock shell retention.
    void observe(uint64_t shapeHash, bool hasChain)
    {
        if (hasChain ? chainFull_.load(std::memory_order_relaxed) : plainFull_.load(std::memory_order_relaxed))
            return;
        if (!shapeHash)
            shapeHash = 1;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        bool seen = false;
        for (uint64_t h : seen_) {
            if (h == shapeHash) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            seen_[seenNext_++ & 7u] = shapeHash;
            return;
        }
        if (hasChain) {
            if (chainCap_ < kMaxChainPerHeap)
                chainCap_ = std::min(kMaxChainPerHeap, chainCap_ + 4u);
            hasChainCap_.store(chainCap_ != 0, std::memory_order_relaxed);
            if (chainCap_ >= kMaxChainPerHeap)
                chainFull_.store(true, std::memory_order_relaxed);
        } else {
            if (plainCap_ < kMaxPlainPerHeap)
                plainCap_ = std::min(kMaxPlainPerHeap, plainCap_ + 4u);
            hasPlainCap_.store(plainCap_ != 0, std::memory_order_relaxed);
            if (plainCap_ >= kMaxPlainPerHeap)
                plainFull_.store(true, std::memory_order_relaxed);
        }
    }

    bool canPark(bool hasChain) const
    {
        return hasChain ? hasChainCap_.load(std::memory_order_relaxed) : hasPlainCap_.load(std::memory_order_relaxed);
    }

    bool tryTakePlain(Shell &out)
    {
        if (plainCount_.load(std::memory_order_relaxed) == 0)
            return false;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        if (plain_.empty())
            return false;
        out = plain_.back();
        plain_.pop_back();
        plainCount_.store(uint32_t(plain_.size()), std::memory_order_relaxed);
        globalCount().fetch_sub(1, std::memory_order_relaxed);
        return true;
    }

    bool tryTakeChain(uint32_t storeLevels, Shell &out)
    {
        if (chainCount_.load(std::memory_order_relaxed) == 0)
            return false;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        for (size_t i = chains_.size(); i > 0; --i) {
            if (chains_[i - 1].storeLevels == storeLevels) {
                out = chains_[i - 1];
                chains_[i - 1] = chains_.back();
                chains_.pop_back();
                chainCount_.store(uint32_t(chains_.size()), std::memory_order_relaxed);
                globalCount().fetch_sub(1, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }

    bool tryPark(Shell &&shell, uint32_t globalMax = kMaxGlobalShells)
    {
        if (shell.empty())
            return true;
        const bool isChain = shell.chain != nullptr;
        if (!canPark(isChain))
            return false;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        auto &vec = isChain ? chains_ : plain_;
        const uint32_t cap = isChain ? chainCap_ : plainCap_;
        if (vec.size() >= cap)
            return false;
        uint32_t prev = globalCount().load(std::memory_order_relaxed);
        while (prev < globalMax) {
            if (globalCount().compare_exchange_weak(prev, prev + 1, std::memory_order_relaxed)) {
                vec.push_back(shell);
                (isChain ? chainCount_ : plainCount_).store(uint32_t(vec.size()), std::memory_order_relaxed);
                shell = {};
                return true;
            }
        }
        return false;
    }

    // `keepDivisor == 0`: drain everything; `keepDivisor > 0`: keep at most size / keepDivisor of each bucket.
    void drain(std::vector<Shell> &out, bool resetCaps, uint32_t keepDivisor = 0)
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        auto takeFrom = [&](std::vector<Shell> &vec, std::atomic<uint32_t> &count) {
            const size_t keep = keepDivisor ? vec.size() / keepDivisor : 0;
            if (vec.size() <= keep)
                return;
            const size_t removed = vec.size() - keep;
            out.insert(out.end(), vec.begin() + ptrdiff_t(keep), vec.end());
            vec.resize(keep);
            count.store(uint32_t(vec.size()), std::memory_order_relaxed);
            globalCount().fetch_sub(uint32_t(removed), std::memory_order_relaxed);
        };
        takeFrom(plain_, plainCount_);
        takeFrom(chains_, chainCount_);
        if (resetCaps) {
            plainCap_ = 0;
            chainCap_ = 0;
            hasPlainCap_.store(false, std::memory_order_relaxed);
            hasChainCap_.store(false, std::memory_order_relaxed);
            plainFull_.store(false, std::memory_order_relaxed);
            chainFull_.store(false, std::memory_order_relaxed);
            for (uint64_t &h : seen_)
                h = 0;
            seenNext_ = 0;
        }
    }

    size_t parkedPlain() const
    {
        return plainCount_.load(std::memory_order_relaxed);
    }

    size_t parkedChains() const
    {
        return chainCount_.load(std::memory_order_relaxed);
    }

private:
    mutable gm20b::UnfairMutex lock_;
    uint64_t seen_[8] = {};
    uint32_t seenNext_ = 0;
    uint32_t plainCap_ = 0;
    uint32_t chainCap_ = 0;
    std::atomic<bool> hasPlainCap_{false};
    std::atomic<bool> hasChainCap_{false};
    std::atomic<bool> plainFull_{false};
    std::atomic<bool> chainFull_{false};
    std::atomic<uint32_t> plainCount_{0};
    std::atomic<uint32_t> chainCount_{0};
    std::vector<Shell> plain_;
    std::vector<Shell> chains_;
};

}  // namespace gm20b
