// SPDX-License-Identifier: MIT
// Event- and timer-driven pacing gate and replay planner for Service::warm(): defers boot-time prewarming past boot,
// yields on live client activity until quiescent, backs off when host CPU is busy, paces compiles to cap background
// duty cycle, and deduplicates plain vs RequestForm::Full entries in the request log.
#pragma once
#include <mach/mach.h>
#include <time.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <vector>

namespace switch_compiler {

struct WarmConfig {
    uint64_t startupDelayNs = 60ull * NSEC_PER_SEC;
    uint64_t quiescenceNs = 20ull * NSEC_PER_SEC;
    uint64_t busyBackoffInitialNs = 10ull * NSEC_PER_SEC;
    uint64_t busyBackoffMaxNs = 30ull * NSEC_PER_SEC;
    uint64_t minPacingNs = 200ull * NSEC_PER_MSEC;
    uint32_t busyCpuPercent = 25;
};

struct CpuSample {
    uint32_t user = 0, system = 0, nice = 0, idle = 0;
    bool valid = false;
};

inline CpuSample sampleHostCpuTicks()
{
    host_cpu_load_info_data_t info = {};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&info), &count) !=
        KERN_SUCCESS)
        return {};
    return {
        uint32_t(info.cpu_ticks[CPU_STATE_USER]),
        uint32_t(info.cpu_ticks[CPU_STATE_SYSTEM]),
        uint32_t(info.cpu_ticks[CPU_STATE_NICE]),
        uint32_t(info.cpu_ticks[CPU_STATE_IDLE]),
        true,
    };
}

inline bool cpuBusyAbove(const CpuSample &prev, const CpuSample &cur, uint32_t thresholdPercent)
{
    if (!prev.valid || !cur.valid)
        return false;
    const uint64_t dUser = uint32_t(cur.user - prev.user);
    const uint64_t dSys = uint32_t(cur.system - prev.system);
    const uint64_t dNice = uint32_t(cur.nice - prev.nice);
    const uint64_t dIdle = uint32_t(cur.idle - prev.idle);
    const uint64_t busy = dUser + dSys + dNice;
    const uint64_t total = busy + dIdle;
    if (!total)
        return false;
    return busy * 100ull > total * uint64_t(thresholdPercent);
}

class WarmGate {
public:
    static uint64_t defaultNowNs()
    {
        return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }

    explicit WarmGate(WarmConfig config = {}, std::function<uint64_t()> nowNs = defaultNowNs,
                      std::function<CpuSample()> sampleCpu = sampleHostCpuTicks)
        : config_(config), nowNs_(std::move(nowNs)), sampleCpu_(std::move(sampleCpu)), startNs_(nowNs_()),
          backoffNs_(config.busyBackoffInitialNs), prevCpu_(sampleCpu_())
    {}

    WarmGate(const WarmGate &) = delete;
    WarmGate &operator=(const WarmGate &) = delete;

    void noteLiveActivity()
    {
        std::lock_guard<std::mutex> l(lock_);
        hasLive_ = true;
        lastLiveNs_ = nowNs_();
    }

    void noteLiveJobBegin()
    {
        bool becameActive = false;
        {
            std::lock_guard<std::mutex> l(lock_);
            becameActive = liveJobs_ == 0;
            ++liveJobs_;
            hasLive_ = true;
            lastLiveNs_ = nowNs_();
        }
        if (becameActive)
            cv_.notify_one();
    }

    void noteLiveJobEnd()
    {
        bool becameZero = false;
        {
            std::lock_guard<std::mutex> l(lock_);
            if (liveJobs_ > 0)
                --liveJobs_;
            hasLive_ = true;
            lastLiveNs_ = nowNs_();
            becameZero = liveJobs_ == 0;
        }
        if (becameZero)
            cv_.notify_one();
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> l(lock_);
            stopping_ = true;
        }
        cv_.notify_all();
    }

    bool waitStartup()
    {
        std::unique_lock<std::mutex> l(lock_);
        const uint64_t target = startNs_ + config_.startupDelayNs;
        for (;;) {
            if (stopping_)
                return false;
            const uint64_t now = nowNs_();
            if (now >= target)
                return true;
            cv_.wait_for(l, std::chrono::nanoseconds(target - now), [&] {
                return stopping_;
            });
        }
    }

    bool waitReady()
    {
        for (;;) {
            {
                std::unique_lock<std::mutex> l(lock_);
                if (stopping_)
                    return false;
                if (liveJobs_ > 0) {
                    cv_.wait(l, [&] {
                        return stopping_ || liveJobs_ == 0;
                    });
                    if (stopping_)
                        return false;
                    l.unlock();
                    prevCpu_ = sampleCpu_();
                    continue;
                }
                const uint64_t now = nowNs_();
                if (hasLive_ && now < lastLiveNs_ + config_.quiescenceNs) {
                    const uint64_t waitNs = (lastLiveNs_ + config_.quiescenceNs) - now;
                    l.unlock();
                    prevCpu_ = sampleCpu_();
                    l.lock();
                    if (!stopping_ && liveJobs_ == 0) {
                        cv_.wait_for(l, std::chrono::nanoseconds(waitNs), [&] {
                            return stopping_ || liveJobs_ > 0;
                        });
                    }
                    continue;
                }
            }

            const CpuSample cur = sampleCpu_();
            const bool busy = cpuBusyAbove(prevCpu_, cur, config_.busyCpuPercent);
            prevCpu_ = cur;
            if (busy) {
                std::unique_lock<std::mutex> l(lock_);
                if (stopping_)
                    return false;
                const uint64_t delay = backoffNs_;
                backoffNs_ = backoffNs_ >= config_.busyBackoffMaxNs / 2 ? config_.busyBackoffMaxNs : backoffNs_ * 2;
                if (delay > 0) {
                    cv_.wait_for(l, std::chrono::nanoseconds(delay), [&] {
                        return stopping_;
                    });
                }
                continue;
            }

            std::lock_guard<std::mutex> l(lock_);
            if (stopping_)
                return false;
            backoffNs_ = config_.busyBackoffInitialNs;
            if (liveJobs_ == 0 && (!hasLive_ || nowNs_() >= lastLiveNs_ + config_.quiescenceNs))
                return true;
        }
    }

    bool paceAfterCompile(uint64_t compileNs)
    {
        // Refresh CPU baseline after the warm compile so our own work does not trigger busy-CPU backoff.
        prevCpu_ = sampleCpu_();
        const uint64_t paceNs = std::max(config_.minPacingNs, compileNs);
        std::unique_lock<std::mutex> l(lock_);
        if (stopping_)
            return false;
        if (paceNs > 0) {
            cv_.wait_for(l, std::chrono::nanoseconds(paceNs), [&] {
                return stopping_;
            });
        }
        return !stopping_;
    }

private:
    const WarmConfig config_;
    const std::function<uint64_t()> nowNs_;
    const std::function<CpuSample()> sampleCpu_;
    const uint64_t startNs_;
    std::mutex lock_;
    std::condition_variable cv_;
    uint64_t lastLiveNs_ = 0;
    uint64_t backoffNs_ = 0;
    uint32_t liveJobs_ = 0;
    bool hasLive_ = false;
    bool stopping_ = false;
    CpuSample prevCpu_{};  // warm thread only
};

struct ReplayEntry {
    std::array<uint8_t, 32> name{};
    std::array<uint8_t, 32> primaryName{};
    bool valid = false;
    bool full = false;
};

inline std::vector<size_t> planReplayOrder(const std::vector<ReplayEntry> &entries)
{
    std::set<std::array<uint8_t, 32>> supersededByFull;
    for (const ReplayEntry &e : entries)
        if (e.valid && e.full)
            supersededByFull.insert(e.primaryName);

    std::set<std::array<uint8_t, 32>> seen;
    std::vector<size_t> primary, full;
    primary.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const ReplayEntry &e = entries[i];
        if (!e.valid)
            continue;
        if (!e.full && supersededByFull.count(e.name))
            continue;
        if (!seen.insert(e.name).second)
            continue;
        (e.full ? full : primary).push_back(i);
    }
    primary.insert(primary.end(), full.begin(), full.end());
    return primary;
}

}  // namespace switch_compiler
