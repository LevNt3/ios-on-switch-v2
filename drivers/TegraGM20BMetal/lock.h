// SPDX-License-Identifier: MIT
#pragma once
#include <os/lock.h>
#include <pthread.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <mutex>

#if (!defined(SWITCH_DEBUG) || SWITCH_DEBUG) && defined(SWITCH_PROF_GPU) && SWITCH_PROF_GPU
#define SWITCH_METAL_LOCK_PROFILE 1
#include <mach/mach_time.h>
#else
#define SWITCH_METAL_LOCK_PROFILE 0
#endif

namespace gm20b {

#if SWITCH_METAL_LOCK_PROFILE
// The locks the runtime took through Mutex, RecursiveMutex and CondVar's wakes, on every thread since the process began
// (gpu.path.encode_cost's ceiling). Each thread counts its own with a plain store, no read-modify-write or barrier; a
// read sums the threads that took one, and those that ended.
class LockCount {
public:
    static void taken()
    {
        Thread &t = mine();
        t.taken.store(t.taken.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    static uint64_t total()
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> l(r.lock);
        uint64_t sum = r.ended;
        for (const Thread *t = r.threads; t; t = t->next)
            sum += t->taken.load(std::memory_order_relaxed);
        return sum;
    }

    // A lock this thread found held, and the mach_absolute_time ticks it waited for it
    static void waited(uint64_t ticks)
    {
        Thread &t = mine();
        t.waits++;
        t.waitTicks += ticks;
    }

    // This thread's: the locks it took, and those it waited for and how long
    static void here(uint64_t &taken, uint64_t &waits, uint64_t &waitTicks)
    {
        const Thread &t = mine();
        taken = t.taken.load(std::memory_order_relaxed);
        waits = t.waits;
        waitTicks = t.waitTicks;
    }

private:
    struct Thread;

    struct Registry {
        std::mutex lock;
        Thread *threads = nullptr;
        uint64_t ended = 0;
    };

    struct Thread {
        std::atomic<uint64_t> taken{0};
        uint64_t waits = 0, waitTicks = 0;
        Thread *next = nullptr, *prev = nullptr;

        Thread()
        {
            Registry &r = registry();
            std::lock_guard<std::mutex> l(r.lock);
            next = r.threads;
            if (next)
                next->prev = this;
            r.threads = this;
        }

        ~Thread()
        {
            Registry &r = registry();
            std::lock_guard<std::mutex> l(r.lock);
            r.ended += taken.load(std::memory_order_relaxed);
            (prev ? prev->next : r.threads) = next;
            if (next)
                next->prev = prev;
        }
    };

    // never destroyed: a thread may end after the process's statics did
    static Registry &registry()
    {
        static Registry *r = new Registry;
        return *r;
    }

    static Thread &mine()
    {
        static thread_local Thread t;
        return t;
    }
};

inline void countLock()
{
    LockCount::taken();
}

template <typename Native> void lockTimed(Native &m) __attribute__((no_thread_safety_analysis))
{
    if (m.try_lock())
        return;
    const uint64_t began = mach_absolute_time();
    m.lock();
    LockCount::waited(mach_absolute_time() - began);
}
#else
inline void countLock()
{}

template <typename Native> void lockTimed(Native &m) __attribute__((no_thread_safety_analysis))
{
    m.lock();
}
#endif

// A capability to -Wthread-safety as the std mutex it wraps is; its own body is not analysed (it holds the std one)
template <typename Native> class __attribute__((capability("mutex"))) CountedMutex {
public:
    void lock() __attribute__((acquire_capability(), no_thread_safety_analysis))
    {
        lockTimed(m_);
        countLock();
    }

    bool try_lock() __attribute__((try_acquire_capability(true), no_thread_safety_analysis))
    {
        if (!m_.try_lock())
            return false;
        countLock();
        return true;
    }

    void unlock() __attribute__((release_capability(), no_thread_safety_analysis))
    {
        m_.unlock();
    }

    Native &native()
    {
        return m_;
    }

    // The files the stack key hashes (//gpu:stack_key: completed.cpp's Device::addRecord) lock it as the std
    // mutex they name, uncounted: a lock taken per runtime record made, never per command buffer
    operator Native &()
    {
        return m_;
    }

private:
    Native m_;
};

class UnfairLock {
public:
    void lock()
    {
        os_unfair_lock_lock(&lock_);
    }

    bool try_lock()
    {
        return os_unfair_lock_trylock(&lock_);
    }

    void unlock()
    {
        os_unfair_lock_unlock(&lock_);
    }

private:
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
};

class PiLock {
public:
    PiLock()
    {
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
        pthread_mutex_init(&m_, &attr);
        pthread_mutexattr_destroy(&attr);
    }

    ~PiLock()
    {
        pthread_mutex_destroy(&m_);
    }

    PiLock(const PiLock &) = delete;
    PiLock &operator=(const PiLock &) = delete;

    void lock()
    {
        pthread_mutex_lock(&m_);
    }

    bool try_lock()
    {
        return pthread_mutex_trylock(&m_) == 0;
    }

    void unlock()
    {
        pthread_mutex_unlock(&m_);
    }

    pthread_mutex_t *raw()
    {
        return &m_;
    }

private:
    pthread_mutex_t m_;
};

using Mutex = CountedMutex<std::mutex>;
using PiMutex = CountedMutex<PiLock>;
using UnfairMutex = CountedMutex<UnfairLock>;
using RecursiveMutex = CountedMutex<std::recursive_mutex>;

class PiCondVar {
public:
    PiCondVar()
    {
        pthread_cond_init(&cv_, nullptr);
    }

    ~PiCondVar()
    {
        pthread_cond_destroy(&cv_);
    }

    PiCondVar(const PiCondVar &) = delete;
    PiCondVar &operator=(const PiCondVar &) = delete;

    void notify_one() noexcept
    {
        pthread_cond_signal(&cv_);
    }

    void notify_all() noexcept
    {
        pthread_cond_broadcast(&cv_);
    }

    void wait(std::unique_lock<PiMutex> &l) __attribute__((no_thread_safety_analysis))
    {
        pthread_cond_wait(&cv_, l.mutex()->native().raw());
        countLock();
    }

    template <typename Ready> void wait(std::unique_lock<PiMutex> &l, Ready ready)
    {
        while (!ready())
            wait(l);
    }

    template <typename Rep, typename Period>
    std::cv_status wait_for(std::unique_lock<PiMutex> &l, const std::chrono::duration<Rep, Period> &dur)
        __attribute__((no_thread_safety_analysis))
    {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(dur);
        if (ns.count() <= 0)
            return std::cv_status::timeout;
        struct timespec rel;
        rel.tv_sec = time_t(ns.count() / 1000000000LL);
        rel.tv_nsec = long(ns.count() % 1000000000LL);
        const int rc = pthread_cond_timedwait_relative_np(&cv_, l.mutex()->native().raw(), &rel);
        countLock();
        return rc == ETIMEDOUT ? std::cv_status::timeout : std::cv_status::no_timeout;
    }

    template <typename Rep, typename Period, typename Ready>
    bool wait_for(std::unique_lock<PiMutex> &l, const std::chrono::duration<Rep, Period> &dur, Ready ready)
    {
        const auto deadline = std::chrono::steady_clock::now() + dur;
        while (!ready()) {
            const auto rem = deadline - std::chrono::steady_clock::now();
            if (rem.count() <= 0 || wait_for(l, rem) == std::cv_status::timeout)
                return ready();
        }
        return true;
    }

private:
    pthread_cond_t cv_;
};

// std::condition_variable over a Mutex: a wake takes its lock again, and counts it
class CondVar {
public:
    void notify_one() noexcept
    {
        cv_.notify_one();
    }

    void notify_all() noexcept
    {
        cv_.notify_all();
    }

    void wait(std::unique_lock<Mutex> &l) __attribute__((no_thread_safety_analysis))
    {
        std::unique_lock<std::mutex> native(l.mutex()->native(), std::adopt_lock);
        cv_.wait(native);
        native.release();
        countLock();
    }

    template <typename Ready> void wait(std::unique_lock<Mutex> &l, Ready ready)
    {
        while (!ready())
            wait(l);
    }

    template <typename Clock, typename Duration>
    std::cv_status wait_until(std::unique_lock<Mutex> &l, const std::chrono::time_point<Clock, Duration> &until)
        __attribute__((no_thread_safety_analysis))
    {
        std::unique_lock<std::mutex> native(l.mutex()->native(), std::adopt_lock);
        const std::cv_status status = cv_.wait_until(native, until);
        native.release();
        countLock();
        return status;
    }

    template <typename Clock, typename Duration, typename Ready>
    bool wait_until(std::unique_lock<Mutex> &l, const std::chrono::time_point<Clock, Duration> &until, Ready ready)
    {
        while (!ready())
            if (wait_until(l, until) == std::cv_status::timeout)
                return ready();
        return true;
    }

    template <typename Rep, typename Period, typename Ready>
    bool wait_for(std::unique_lock<Mutex> &l, const std::chrono::duration<Rep, Period> &wait, Ready ready)
    {
        return wait_until(l, std::chrono::steady_clock::now() + wait, std::move(ready));
    }

private:
    std::condition_variable cv_;
};

struct ScopedUnlock {
    Mutex &m;

    explicit ScopedUnlock(Mutex &mutex) __attribute__((no_thread_safety_analysis)) : m(mutex)
    {
        m.unlock();
    }

    ~ScopedUnlock() __attribute__((no_thread_safety_analysis))
    {
        m.lock();
    }

    ScopedUnlock(const ScopedUnlock &) = delete;
    ScopedUnlock &operator=(const ScopedUnlock &) = delete;
};

template <typename Pred>
void waitUnderLock(Mutex &m, CondVar &cv, uint32_t &waiters, Pred &&pred) __attribute__((no_thread_safety_analysis))
{
    if (pred())
        return;
    ++waiters;
    std::unique_lock<Mutex> adopted(m, std::adopt_lock);
    cv.wait(adopted, std::forward<Pred>(pred));
    adopted.release();
    --waiters;
}

}  // namespace gm20b
