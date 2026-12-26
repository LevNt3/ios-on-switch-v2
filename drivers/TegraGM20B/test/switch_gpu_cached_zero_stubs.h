// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#define GM20B_STUB_ALLOC 1
#define GM20B_STUB_IOLOCK 1
#define GM20B_STUB_THREAD_CALL_MANUAL 1
#include "gm20b_test_stubs.h"

extern std::atomic<unsigned> switch_zero_sleepers;

inline void IOLockSleep(IOLock *lock, void *, int) __attribute__((no_thread_safety_analysis))
{
	std::unique_lock held(lock->mutex, std::adopt_lock);
	++switch_zero_sleepers;
	switch_zero_sleepers.notify_all();
	lock->changed.wait(held);
	--switch_zero_sleepers;
	held.release();
}

inline void IOLockWakeup(IOLock *lock, void *, bool)
{
	lock->changed.notify_all();
}

constexpr int THREAD_UNINT = 0;

inline auto &switch_zero_calls = gm20b_thread_calls;

inline bool thread_call_cancel_wait(thread_call_t call)
{
	const bool was = call->pending.exchange(false) || call->deadline != 0;
	call->deadline = 0;
	return was;
}

extern uint64_t switch_zero_now;

inline uint64_t mach_absolute_time()
{
	return switch_zero_now;
}

inline void clock_interval_to_deadline(unsigned interval, unsigned scale, uint64_t *out)
{
	*out = switch_zero_now + uint64_t(interval) * scale;
}

void switch_zero_cache(const char *, uintptr_t);
#define SWITCH_DCACHE_OP(op, address) switch_zero_cache(op, address)
#define SWITCH_DCACHE_BARRIER() ((void)0)
[[noreturn]] void panic(const char *, ...);
