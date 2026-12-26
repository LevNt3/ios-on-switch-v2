// SPDX-License-Identifier: MIT
// One sync of the store and the request log (compiler_store.h, compiler_log.h persist) a while after the first publish
// that follows the last sync, at the background class with throttled disk I/O: a burst of compiles costs one sync, and
// nothing that answers a client waits for it. Warm publishes use later() (30 s) while live compiles use soon() (2 s),
// which pulls an armed warm timer forward. A crash loses at most the entries made since, which their next ask makes
// again.
#pragma once
#include <dispatch/dispatch.h>
#include <sys/resource.h>
#include <time.h>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>

namespace switch_compiler {

class Persister {
public:
    static constexpr int64_t kDelayNs = 2 * int64_t(NSEC_PER_SEC);
    static constexpr int64_t kWarmDelayNs = 30 * int64_t(NSEC_PER_SEC);

    explicit Persister(std::function<void()> persist, int64_t soonDelayNs = kDelayNs,
                       int64_t laterDelayNs = kWarmDelayNs)
        : persist_(std::move(persist)), soonDelayNs_(soonDelayNs), laterDelayNs_(laterDelayNs)
    {
        queue_ = dispatch_queue_create(
            "com.brunostjohn.switch.shaders.persist",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_BACKGROUND, 0));
        timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue_);
        dispatch_set_context(timer_, this);
        dispatch_source_set_event_handler_f(timer_, fire);
        dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        dispatch_activate(timer_);
    }

    ~Persister()
    {
        {
            std::lock_guard<std::mutex> l(lock_);
            stopped_ = true;
            armed_ = false;
        }
        dispatch_source_cancel(timer_);
        dispatch_sync_f(queue_, nullptr, noop);
#if !__has_feature(objc_arc)
        dispatch_release(timer_);
        dispatch_release(queue_);
#endif
    }

    Persister(const Persister &) = delete;
    Persister &operator=(const Persister &) = delete;

    void soon()
    {
        arm(soonDelayNs_);
    }

    void later()
    {
        arm(laterDelayNs_);
    }

    void flush()
    {
        {
            std::lock_guard<std::mutex> l(lock_);
            if (stopped_)
                return;
            stopped_ = true;
            armed_ = false;
            deadlineNs_ = 0;
        }
        dispatch_source_cancel(timer_);
        dispatch_sync_f(queue_, this, flushSync);
    }

private:
    static void noop(void *)
    {}

    static void flushSync(void *self)
    {
        static_cast<Persister *>(self)->persist_();
    }

    void arm(int64_t delayNs)
    {
        if (delayNs < 0)
            delayNs = 0;
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t target = now + uint64_t(delayNs);
        std::lock_guard<std::mutex> l(lock_);
        if (stopped_)
            return;
        if (armed_ && deadlineNs_ <= target)
            return;
        armed_ = true;
        deadlineNs_ = target;
        dispatch_source_set_timer(timer_, dispatch_time(DISPATCH_TIME_NOW, delayNs), DISPATCH_TIME_FOREVER,
                                  uint64_t(delayNs) / 10);
    }

    // Disarmed before it syncs, so a publish during the sync arms the next one.
    static void fire(void *self)
    {
        auto *persister = static_cast<Persister *>(self);
        {
            std::lock_guard<std::mutex> l(persister->lock_);
            if (persister->stopped_ || !persister->armed_)
                return;
            persister->armed_ = false;
            persister->deadlineNs_ = 0;
            dispatch_source_set_timer(persister->timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        }
        const int prevIo = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD);
        setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
        persister->persist_();
        if (prevIo >= 0)
            setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, prevIo);
    }

    std::function<void()> persist_;
    const int64_t soonDelayNs_, laterDelayNs_;
    dispatch_queue_t queue_ = nullptr;
    dispatch_source_t timer_ = nullptr;
    std::mutex lock_;
    bool armed_ = false;
    bool stopped_ = false;
    uint64_t deadlineNs_ = 0;
};

}  // namespace switch_compiler
