// SPDX-License-Identifier: MIT
#pragma once

struct SwitchGpuKqueueSync {
	IOLock *lock;
	thread_call_t retirement, watchdog;
};

inline bool switchGpuKqueueSyncInit(SwitchGpuKqueueSync **slot,
				    void (*retire)(thread_call_param_t, thread_call_param_t),
				    void (*timeout)(thread_call_param_t, thread_call_param_t))
{
	if (__atomic_load_n(slot, __ATOMIC_ACQUIRE))
		return true;
	auto *made = IONew(SwitchGpuKqueueSync, 1);
	if (!made)
		return false;
	*made = {};
	made->lock = IOLockAlloc();
	made->retirement = thread_call_allocate_with_options(
		retire, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	made->watchdog = thread_call_allocate_with_options(
		timeout, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	if (!made->lock || !made->retirement || !made->watchdog) {
		if (made->lock)
			IOLockFree(made->lock);
		if (made->retirement)
			thread_call_free(made->retirement);
		if (made->watchdog)
			thread_call_free(made->watchdog);
		IODelete(made, SwitchGpuKqueueSync, 1);
		return false;
	}
	SwitchGpuKqueueSync *expected = nullptr;
	if (!__atomic_compare_exchange_n(slot, &expected, made, false, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE)) {
		thread_call_free(made->watchdog);
		thread_call_free(made->retirement);
		IOLockFree(made->lock);
		IODelete(made, SwitchGpuKqueueSync, 1);
	}
	return true;
}
