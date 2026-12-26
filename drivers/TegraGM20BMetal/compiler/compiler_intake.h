// SPDX-License-Identifier: MIT
// Decouples the kernel take loop from synchronous request preparation: Service::take copies the raw request bytes and
// enqueues them here, returning immediately to wait for the next kernel request while dedicated prepare workers map
// libraries, verify keys, and submit to the compile pool in waiter-band priority order.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "../store_key.h"
#include "compiler_pool.h"

namespace switch_compiler {

struct TakenRequest {
    std::string bytes;
    Waiter waiter;
    int32_t pid = 0;
    gm20b::StoreScope scope;
    uint64_t takenNs = 0;
};

class Intake {
public:
    struct Hooks {
        std::function<void(TakenRequest &&)> run;
        std::function<void(Band)> setBand;
    };

    static constexpr unsigned kWorkers = 2;
    static constexpr size_t kDefaultMaxPendingBytes = 64u << 20;

    explicit Intake(Hooks hooks, unsigned workers = kWorkers, size_t maxPendingBytes = kDefaultMaxPendingBytes)
        : hooks_(std::move(hooks)), maxPendingBytes_(maxPendingBytes)
    {
        const unsigned count = std::max(1u, workers);
        workers_.reserve(count);
        for (unsigned i = 0; i < count; ++i)
            workers_.emplace_back([this] {
                workerLoop();
            });
    }

    ~Intake()
    {
        {
            std::lock_guard<std::mutex> l(lock_);
            stopping_ = true;
        }
        workCv_.notify_all();
        spaceCv_.notify_all();
        for (std::thread &t : workers_)
            t.join();
    }

    Intake(const Intake &) = delete;
    Intake &operator=(const Intake &) = delete;

    bool enqueue(TakenRequest request)
    {
        const size_t size = request.bytes.size();
        {
            std::unique_lock<std::mutex> l(lock_);
            spaceCv_.wait(l, [&] {
                return stopping_ || pending_.empty() || pendingBytes_ + size <= maxPendingBytes_;
            });
            if (stopping_)
                return false;
            pending_.push_back({std::move(request), size, ++arrivals_});
            pendingBytes_ += size;
        }
        workCv_.notify_one();
        return true;
    }

    void drain()
    {
        std::unique_lock<std::mutex> l(lock_);
        idleCv_.wait(l, [&] {
            return pending_.empty() && running_ == 0;
        });
    }

private:
    struct Entry {
        TakenRequest request;
        size_t bytes = 0;
        uint64_t order = 0;
    };

    void workerLoop()
    {
        if (hooks_.setBand)
            hooks_.setBand(Band::Interactive);
        std::unique_lock<std::mutex> l(lock_);
        for (;;) {
            workCv_.wait(l, [&] {
                return stopping_ || !pending_.empty();
            });
            if (pending_.empty())
                return;
            auto best = pending_.begin();
            for (auto it = std::next(best); it != pending_.end(); ++it) {
                if (it->request.waiter.band > best->request.waiter.band ||
                    (it->request.waiter.band == best->request.waiter.band && it->order < best->order))
                    best = it;
            }
            Entry entry = std::move(*best);
            pending_.erase(best);
            pendingBytes_ -= entry.bytes;
            ++running_;
            l.unlock();
            spaceCv_.notify_all();

            // Live client prepares stay above DarwinBG so they never hold shared library cache locks at background QoS.
            const Band runBand = std::max(entry.request.waiter.band, Band::Utility);
            if (hooks_.setBand)
                hooks_.setBand(runBand);
            hooks_.run(std::move(entry.request));
            if (hooks_.setBand)
                hooks_.setBand(Band::Interactive);

            l.lock();
            --running_;
            if (pending_.empty() && running_ == 0)
                idleCv_.notify_all();
        }
    }

    Hooks hooks_;
    const size_t maxPendingBytes_;
    std::mutex lock_;
    std::condition_variable workCv_, spaceCv_, idleCv_;
    std::vector<Entry> pending_;
    std::vector<std::thread> workers_;
    size_t pendingBytes_ = 0;
    uint64_t arrivals_ = 0;
    unsigned running_ = 0;
    bool stopping_ = false;
};

}  // namespace switch_compiler
