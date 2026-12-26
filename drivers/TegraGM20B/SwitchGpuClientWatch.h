// SPDX-License-Identifier: MIT
#pragma once
#include <IOKit/IOLocks.h>
#include <stdint.h>

template <typename Watch>
inline bool switchGpuWatchUnlink(Watch *&head, uint32_t &count, Watch *watch)
{
	Watch **entry = &head;
	while (*entry && *entry != watch)
		entry = &(*entry)->next;
	if (!*entry)
		return false;
	*entry = watch->next;
	--count;
	return true;
}

template <typename Watch, typename Native, typename CancelFn, typename DropFn>
inline void switchGpuWatchFinishRegister(IOLock *lock, Watch *&head, uint32_t &count, Watch *watch,
					 Native *native, int result, CancelFn cancelNative,
					 DropFn drop)
{
	IOLockLock(lock);
	watch->registering = false;
	const bool remove = result || watch->finished || watch->cancelled;
	const bool removed = remove && switchGpuWatchUnlink(head, count, watch);
	if (!remove) {
		watch->watch = native;
		native = nullptr;
	}
	IOLockUnlock(lock);
	cancelNative(&native);
	if (removed)
		drop(watch);
	if (result)
		drop(watch);
	drop(watch);
}

template <typename Watch, typename Native, typename CancelFn, typename DropFn>
inline void switchGpuWatchComplete(IOLock *lock, Watch *&head, uint32_t &count, Watch *watch,
				   uint64_t cookie, int result, CancelFn cancelNative, DropFn drop)
{
	Native *native = nullptr;
	IOLockLock(lock);
	watch->finished = true;
	const bool removed = !watch->registering && switchGpuWatchUnlink(head, count, watch);
	if (!watch->registering) {
		native = watch->watch;
		watch->watch = nullptr;
	}
	IOLockUnlock(lock);
	cancelNative(&native);
	if (removed)
		drop(watch);
	const auto callback = watch->callback;
	void *argument = watch->context;
	drop(watch);
	callback(argument, cookie, result);
}

template <typename Watch, typename Native, typename MatchFn, typename CancelFn, typename DropFn>
inline int switchGpuWatchCancel(IOLock *lock, Watch *&head, uint32_t &count, MatchFn match,
				CancelFn cancelNative, DropFn drop)
{
	IOLockLock(lock);
	Watch *watch = head;
	while (watch && !match(watch))
		watch = watch->next;
	Native *native = nullptr;
	if (watch) {
		switchGpuWatchUnlink(head, count, watch);
		watch->cancelled = true;
		if (!watch->registering) {
			native = watch->watch;
			watch->watch = nullptr;
		}
	}
	IOLockUnlock(lock);
	if (!watch)
		return 0;
	cancelNative(&native);
	drop(watch);
	return 0;
}
