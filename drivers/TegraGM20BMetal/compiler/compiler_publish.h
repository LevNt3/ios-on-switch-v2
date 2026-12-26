// SPDX-License-Identifier: MIT
// Lock-free-across-I/O store publishing state machine: concurrent publishes write directly under Store's own lock,
// verifying mapping visibility via monotonic generation before completing waiters, while only publishers that hit Full
// coalesce into a single-flight shadow compaction + kernel registration.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include "compiler_store.h"

namespace switch_compiler {

class Publisher {
public:
    struct Hooks {
        std::function<bool(std::string &why)> makeRoom;
        std::function<bool(std::string &why)> ensureRegistered;
        std::function<uint64_t()> registeredGen;
        std::function<void()> onAdded;
    };

    explicit Publisher(Hooks hooks) : hooks_(std::move(hooks))
    {}

    Publisher(const Publisher &) = delete;
    Publisher &operator=(const Publisher &) = delete;

    template <typename PutFn> bool publish(PutFn &&putAll, std::string &why)
    {
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            const uint64_t epochBefore = compactEpoch_.load(std::memory_order_acquire);
            uint64_t writtenGen = 0;
            const Store::Put put = putAll(writtenGen);
            if (put == Store::Put::Added || put == Store::Put::Kept) {
                if (writtenGen > hooks_.registeredGen() && !hooks_.ensureRegistered(why))
                    return false;
                if (put == Store::Put::Added && hooks_.onAdded)
                    hooks_.onAdded();
                return true;
            }
            if (put != Store::Put::Full || attempt == 2) {
                if (why.empty())
                    why = "the store took no entry";
                return false;
            }
            if (!compactForFull(epochBefore, why))
                return false;
        }
        if (why.empty())
            why = "the store took no entry";
        return false;
    }

    template <typename CompactFn> bool compactBackground(CompactFn &&compactFn, std::string &why)
    {
        {
            std::lock_guard<std::mutex> l(compactLock_);
            if (compacting_)
                return true;
            compacting_ = true;
            lastCompactError_.clear();
        }
        bool compacted = false;
        std::string err;
        bool ok = compactFn(compacted, err);
        if (ok && compacted)
            ok = hooks_.ensureRegistered(err);
        {
            std::lock_guard<std::mutex> l(compactLock_);
            compacting_ = false;
            if (ok && compacted) {
                lastCompactError_.clear();
                compactEpoch_.fetch_add(1, std::memory_order_release);
            } else if (!ok) {
                lastCompactError_ = err;
            }
        }
        compactCv_.notify_all();
        if (!ok)
            why = std::move(err);
        return ok;
    }

private:
    bool compactForFull(uint64_t epochBefore, std::string &why)
    {
        {
            std::unique_lock<std::mutex> l(compactLock_);
            for (;;) {
                if (compactEpoch_.load(std::memory_order_acquire) != epochBefore)
                    return true;
                if (!compacting_) {
                    compacting_ = true;
                    lastCompactError_.clear();
                    break;
                }
                compactCv_.wait(l, [&] {
                    return !compacting_;
                });
                if (compactEpoch_.load(std::memory_order_acquire) != epochBefore)
                    return true;
                if (!lastCompactError_.empty()) {
                    why = lastCompactError_;
                    return false;
                }
            }
        }
        std::string err;
        const bool ok = hooks_.makeRoom(err) && hooks_.ensureRegistered(err);
        {
            std::lock_guard<std::mutex> l(compactLock_);
            compacting_ = false;
            if (ok) {
                lastCompactError_.clear();
                compactEpoch_.fetch_add(1, std::memory_order_release);
            } else {
                lastCompactError_ = err;
            }
        }
        compactCv_.notify_all();
        if (!ok)
            why = std::move(err);
        return ok;
    }

    Hooks hooks_;
    std::mutex compactLock_;
    std::condition_variable compactCv_;
    std::atomic<uint64_t> compactEpoch_{0};
    bool compacting_ = false;
    std::string lastCompactError_;
};

}  // namespace switch_compiler
