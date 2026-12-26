// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

#define GM20B_STUB_MUTEX_LOCKS 1
#define GM20B_STUB_THREAD_CALL_MANUAL 1
#include "gm20b_test_stubs.h"

inline uint64_t switch_bridge_now;

inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
	*deadline = switch_bridge_now + uint64_t(interval) * scale;
}

// In allocation order: the retirement, then the hang check.
inline auto &switch_bridge_calls = gm20b_thread_calls;
inline auto &switch_bridge_arms = gm20b_thread_call_arms;
inline auto &switch_bridge_cancels = gm20b_thread_call_cancels;

inline bool thread_call_cancel_wait(thread_call_t call)
{
	const bool was = call->pending.exchange(false) || call->deadline != 0;
	call->deadline = 0;
	++switch_bridge_cancels;
	return was;
}

[[noreturn]] void panic(const char *, ...);
inline unsigned switch_bridge_logs;

inline void IOLog(const char *, ...)
{
	++switch_bridge_logs;
}
