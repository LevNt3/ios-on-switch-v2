// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_THREAD_CALL_H
#define SWITCH_TEST_STUBS_THREAD_CALL_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "kits/SwitchTestStubs/SwitchTestTypes.h"

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
using thread_call_priority_t = int;
using thread_call_options_t = uint32_t;

constexpr thread_call_priority_t THREAD_CALL_PRIORITY_KERNEL = 1;
constexpr thread_call_priority_t THREAD_CALL_PRIORITY_LOW = 3;
constexpr thread_call_options_t THREAD_CALL_OPTIONS_ONCE = 1u;

struct thread_call {
    thread_call_func_t func = nullptr;
    thread_call_param_t param0 = nullptr;
    thread_call_options_t options = 0;
    std::mutex mu;
    std::condition_variable cv;
    bool pending = false;
    bool delayed = false;
    bool running = false;
    std::atomic<bool> shutdown{false};
    std::thread worker;
};

using thread_call_t = thread_call *;

namespace switch_test_thread_call {
inline bool (*gOnAlloc)(thread_call_options_t options) = nullptr;
inline void (*gBeforeRun)(thread_call_t call, std::unique_lock<std::mutex> &lock) = nullptr;
inline void (*gAfterRun)() = nullptr;
inline void (*gOnCancelWait)() = nullptr;
inline void (*gOnDelayedEnter)() = nullptr;
inline void (*gOnFreeNotify)() = nullptr;
}  // namespace switch_test_thread_call

inline thread_call_t thread_call_allocate_with_options(thread_call_func_t func, thread_call_param_t param0,
                                                       thread_call_priority_t, thread_call_options_t options)
{
    if (switch_test_thread_call::gOnAlloc && !switch_test_thread_call::gOnAlloc(options))
        return nullptr;
    auto *call = new thread_call;
    call->func = func;
    call->param0 = param0;
    call->options = options;
    call->worker = std::thread([call] {
        std::unique_lock<std::mutex> lock(call->mu);
        for (;;) {
            call->cv.wait(lock, [call] {
                return call->pending || call->shutdown.load(std::memory_order_acquire);
            });
            if (call->shutdown.load(std::memory_order_acquire) && !call->pending)
                return;
            if (switch_test_thread_call::gBeforeRun)
                switch_test_thread_call::gBeforeRun(call, lock);
            if (!call->pending)
                continue;
            call->pending = false;
            call->delayed = false;
            call->running = true;
            lock.unlock();
            call->func(call->param0, nullptr);
            lock.lock();
            call->running = false;
            call->cv.notify_all();
            if (switch_test_thread_call::gAfterRun) {
                lock.unlock();
                switch_test_thread_call::gAfterRun();
                lock.lock();
            }
        }
    });
    return call;
}

inline boolean_t thread_call_enter(thread_call_t call)
{
    bool wasPending = false;
    {
        const std::lock_guard<std::mutex> guard(call->mu);
        wasPending = call->pending || call->delayed;
        call->delayed = false;
        call->pending = true;
    }
    call->cv.notify_all();
    return wasPending ? 1 : 0;
}

inline boolean_t thread_call_enter_delayed(thread_call_t call, uint64_t)
{
    if (switch_test_thread_call::gOnDelayedEnter)
        switch_test_thread_call::gOnDelayedEnter();
    const std::lock_guard<std::mutex> guard(call->mu);
    const bool wasPending = call->pending || call->delayed;
    call->delayed = true;
    return wasPending ? 1 : 0;
}

inline boolean_t thread_call_cancel(thread_call_t call)
{
    const std::lock_guard<std::mutex> guard(call->mu);
    const bool cancelled = call->pending || call->delayed;
    call->pending = false;
    call->delayed = false;
    return cancelled ? 1 : 0;
}

inline boolean_t thread_call_cancel_wait(thread_call_t call)
{
    if (switch_test_thread_call::gOnCancelWait)
        switch_test_thread_call::gOnCancelWait();
    std::unique_lock<std::mutex> lock(call->mu);
    const bool cancelled = call->pending || call->delayed;
    call->pending = false;
    call->delayed = false;
    call->cv.wait(lock, [call] {
        return !call->running;
    });
    return cancelled ? 1 : 0;
}

inline boolean_t thread_call_free(thread_call_t call)
{
    {
        const std::lock_guard<std::mutex> guard(call->mu);
        call->shutdown.store(true, std::memory_order_release);
    }
    call->cv.notify_all();
    if (switch_test_thread_call::gOnFreeNotify)
        switch_test_thread_call::gOnFreeNotify();
    if (call->worker.joinable())
        call->worker.join();
    delete call;
    return 1;
}

#endif  // SWITCH_TEST_STUBS_THREAD_CALL_H
