// SPDX-License-Identifier: MIT
// Persistent large-stack worker for Apple's Metal front end (compiler_codegen.mm), whose recursion exceeds a pool
// worker's 512 KiB stack. Reuses one 16 MiB-stack pthread across compiles while propagating QoS overrides from both
// Pool::hooks.raise (joining waiters) and higher-QoS callers queued behind an active compile, and flooring live client
// compiles at QOS_CLASS_UTILITY so no compile stalls at DarwinBG priority 4 while holding the front end.
#pragma once
#include <pthread.h>
#include <pthread/qos.h>
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace switch_compiler {

struct LargeStackHooks {
    std::function<void(qos_class_t)> setSelfQos;
    std::function<void *(pthread_t, qos_class_t)> startOverride;
    std::function<void(void *)> endOverride;
};

inline qos_class_t floorLiveQos(qos_class_t qos)
{
    if (qos == QOS_CLASS_UNSPECIFIED)
        return QOS_CLASS_USER_INTERACTIVE;
    return qos < QOS_CLASS_UTILITY ? QOS_CLASS_UTILITY : qos;
}

class LargeStackWorker {
public:
    static constexpr size_t kDefaultStackBytes = 16u << 20;

    explicit LargeStackWorker(LargeStackHooks hooks = {}, size_t stackBytes = kDefaultStackBytes)
        : hooks_(defaultHooks(std::move(hooks))), stackBytes_(stackBytes)
    {}

    ~LargeStackWorker()
    {
        stop();
    }

    LargeStackWorker(const LargeStackWorker &) = delete;
    LargeStackWorker &operator=(const LargeStackWorker &) = delete;

    bool run(const std::function<void()> &work, qos_class_t callerQos = qos_class_self())
    {
        const pthread_t self = pthread_self();
        std::unique_lock<std::mutex> g(lock_);
        if (stopping_)
            return false;
        if (!started_ && !startLocked())
            return false;

        qos_class_t reqQos = std::max(floorLiveQos(callerQos), externalRaiseLocked(self));
        if (busy_) {
            const uint64_t seq = nextSeq_++;
            waiting_.push_back({seq, self, reqQos});
            boostActiveLocked(reqQos);
            slotFree_.wait(g, [&] {
                return stopping_ || (!busy_ && isNextWaiterLocked(seq));
            });
            for (auto it = waiting_.begin(); it != waiting_.end(); ++it) {
                if (it->seq == seq) {
                    reqQos = std::max(reqQos, it->qos);
                    waiting_.erase(it);
                    break;
                }
            }
            if (stopping_)
                return false;
            reqQos = std::max(reqQos, externalRaiseLocked(self));
        }

        const qos_class_t launchQos = std::max(reqQos, maxWaitingQosLocked());
        busy_ = true;
        activeTaskRunning_ = true;
        owner_ = self;
        task_ = &work;
        activeQos_ = launchQos;
        done_ = false;
        wake_.notify_one();
        finished_.wait(g, [&] {
            return done_;
        });
        busy_ = false;
        owner_ = pthread_t{};
        g.unlock();
        slotFree_.notify_all();
        return true;
    }

    uint64_t raise(pthread_t caller, qos_class_t qos)
    {
        const qos_class_t target = floorLiveQos(qos);
        std::lock_guard<std::mutex> g(lock_);
        const uint64_t id = nextRaiseId_++;
        externalRaises_.push_back({id, caller, target});
        if (activeTaskRunning_ && sameThread(owner_, caller))
            boostActiveLocked(target);
        for (Waiting &w : waiting_) {
            if (sameThread(w.caller, caller)) {
                if (target > w.qos)
                    w.qos = target;
                boostActiveLocked(target);
            }
        }
        return id;
    }

    void lower(uint64_t id)
    {
        if (!id)
            return;
        std::lock_guard<std::mutex> g(lock_);
        for (auto it = externalRaises_.begin(); it != externalRaises_.end(); ++it) {
            if (it->id == id) {
                externalRaises_.erase(it);
                return;
            }
        }
    }

    pthread_t workerThread() const
    {
        std::lock_guard<std::mutex> g(lock_);
        return started_ ? thread_ : pthread_t{};
    }

private:
    struct Waiting {
        uint64_t seq = 0;
        pthread_t caller{};
        qos_class_t qos = QOS_CLASS_UTILITY;
    };

    struct ExternalRaise {
        uint64_t id = 0;
        pthread_t caller{};
        qos_class_t qos = QOS_CLASS_UTILITY;
    };

    static LargeStackHooks defaultHooks(LargeStackHooks hooks)
    {
        if (!hooks.setSelfQos)
            hooks.setSelfQos = [](qos_class_t qos) {
                if (qos != QOS_CLASS_UNSPECIFIED)
                    pthread_set_qos_class_self_np(qos, 0);
            };
        if (!hooks.startOverride)
            hooks.startOverride = [](pthread_t thread, qos_class_t qos) -> void * {
                return pthread_override_qos_class_start_np(thread, qos, 0);
            };
        if (!hooks.endOverride)
            hooks.endOverride = [](void *token) {
                if (token)
                    pthread_override_qos_class_end_np(static_cast<pthread_override_t>(token));
            };
        return hooks;
    }

    static bool sameThread(pthread_t a, pthread_t b)
    {
        return a && b && pthread_equal(a, b);
    }

    qos_class_t externalRaiseLocked(pthread_t caller) const
    {
        qos_class_t best = QOS_CLASS_UTILITY;
        for (const ExternalRaise &r : externalRaises_)
            if (sameThread(r.caller, caller) && r.qos > best)
                best = r.qos;
        return best;
    }

    qos_class_t maxWaitingQosLocked() const
    {
        qos_class_t best = QOS_CLASS_UTILITY;
        for (const Waiting &w : waiting_)
            if (w.qos > best)
                best = w.qos;
        return best;
    }

    bool isNextWaiterLocked(uint64_t seq) const
    {
        const Waiting *best = nullptr;
        for (const Waiting &w : waiting_)
            if (!best || w.qos > best->qos || (w.qos == best->qos && w.seq < best->seq))
                best = &w;
        return best && best->seq == seq;
    }

    void boostActiveLocked(qos_class_t target)
    {
        if (!started_ || !activeTaskRunning_ || target <= activeQos_)
            return;
        activeQos_ = target;
        if (void *token = hooks_.startOverride(thread_, target))
            activeOverrides_.push_back(token);
    }

    static void *entry(void *arg)
    {
        static_cast<LargeStackWorker *>(arg)->loop();
        return nullptr;
    }

    bool startLocked()
    {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr))
            return false;
        const bool ok = !pthread_attr_setstacksize(&attr, stackBytes_) &&
                        !pthread_create(&thread_, &attr, &LargeStackWorker::entry, this);
        pthread_attr_destroy(&attr);
        started_ = ok;
        return ok;
    }

    void loop()
    {
        // Park at USER_INTERACTIVE so urgent tasks wake immediately on a busy system, then apply the task's QoS.
        hooks_.setSelfQos(QOS_CLASS_USER_INTERACTIVE);
        std::unique_lock<std::mutex> g(lock_);
        for (;;) {
            wake_.wait(g, [&] {
                return task_ != nullptr || stopping_;
            });
            if (stopping_ && !task_)
                return;
            const std::function<void()> *work = task_;
            const qos_class_t qos = activeQos_;
            task_ = nullptr;
            g.unlock();
            hooks_.setSelfQos(qos);
            (*work)();
            std::vector<void *> toEnd;
            g.lock();
            activeTaskRunning_ = false;
            toEnd.swap(activeOverrides_);
            g.unlock();
            for (void *token : toEnd)
                hooks_.endOverride(token);
            hooks_.setSelfQos(QOS_CLASS_USER_INTERACTIVE);
            g.lock();
            done_ = true;
            finished_.notify_one();
        }
    }

    void stop()
    {
        pthread_t thread{};
        {
            std::lock_guard<std::mutex> g(lock_);
            if (!started_)
                return;
            stopping_ = true;
            thread = thread_;
        }
        wake_.notify_one();
        slotFree_.notify_all();
        pthread_join(thread, nullptr);
        std::lock_guard<std::mutex> g(lock_);
        started_ = false;
    }

    LargeStackHooks hooks_;
    const size_t stackBytes_;
    mutable std::mutex lock_;
    std::condition_variable wake_, finished_, slotFree_;
    pthread_t thread_{};
    bool started_ = false;
    bool stopping_ = false;
    bool busy_ = false;
    bool activeTaskRunning_ = false;
    bool done_ = false;
    pthread_t owner_{};
    const std::function<void()> *task_ = nullptr;
    qos_class_t activeQos_ = QOS_CLASS_UTILITY;
    std::vector<void *> activeOverrides_;
    std::vector<Waiting> waiting_;
    std::vector<ExternalRaise> externalRaises_;
    uint64_t nextSeq_ = 1;
    uint64_t nextRaiseId_ = 1;
};

}  // namespace switch_compiler
