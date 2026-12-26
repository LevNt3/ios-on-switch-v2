// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <new>

#define GM20B_STUB_MUTEX_LOCKS_DEADLINE 1
#define GM20B_STUB_ALLOC 1
#define GM20B_STUB_OSOBJECT 1
#define GM20B_STUB_THREAD_CALL_MANUAL 1
#include "gm20b_test_stubs.h"

inline void *current_thread()
{
	static thread_local char self;
	return &self;
}

inline auto &switch_event_call = gm20b_last_thread_call;
