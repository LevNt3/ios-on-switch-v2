/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_TEST_A3_RADIO_STUBS_H
#define SWITCH_TEST_A3_RADIO_STUBS_H

#include <cassert>
#include <functional>
#include "drivers/SwitchWLAN/test/switch_wlan_common_stubs.h"

inline uint64_t switch_test_now_ns = 10000000000ULL;
inline unsigned switch_test_adapter_locks;
inline bool switch_test_core_lock;
inline std::vector<std::string> switch_test_log;
inline std::function<void()> switch_test_sleep_action;

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    swlan_test_append_log(switch_test_log, format, args);
    va_end(args);
}

using thread_call_param_t = void *;

struct switch_test_thread_call {
    void (*function)(void *, void *);
    void *context;
    bool pending = false;
    uint64_t deadline = 0;
};

using thread_call_t = switch_test_thread_call *;
inline std::vector<thread_call_t> switch_test_calls;

inline thread_call_t thread_call_allocate(void (*function)(void *, void *), void *context)
{
    auto *call = new switch_test_thread_call{function, context};
    switch_test_calls.push_back(call);
    return call;
}

inline void thread_call_free(thread_call_t call)
{
    delete call;
}

inline void thread_call_enter(thread_call_t call)
{
    call->deadline = 0;
    call->pending = true;
}

inline void thread_call_enter_delayed(thread_call_t call, uint64_t deadline)
{
    call->deadline = deadline;
    call->pending = true;
}

inline void thread_call_cancel(thread_call_t call)
{
    call->pending = false;
}

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = switch_test_now_ns + static_cast<uint64_t>(interval) * scale;
}

inline uint64_t mach_absolute_time()
{
    return switch_test_now_ns;
}

inline bool switch_test_run_one()
{
    assert(!switch_test_core_lock && !switch_test_adapter_locks);
    for (auto *call : switch_test_calls) {
        if (call->pending && call->deadline <= switch_test_now_ns) {
            call->pending = false;
            call->function(call->context, nullptr);
            return true;
        }
    }
    return false;
}

#endif
