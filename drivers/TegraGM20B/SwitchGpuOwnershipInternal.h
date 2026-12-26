// SPDX-License-Identifier: MIT
// What begin (SwitchGpuOwnership.cpp) and the records it leads to (SwitchGpuOwnershipRecord.cpp) share.
#pragma once
#include <string.h>
#include "SwitchGpuBackingInternal.h"

namespace switch_gpu_ownership
{
constexpr uint32_t kAccessMask = SWITCH_GPU_BACKING_READ | SWITCH_GPU_BACKING_WRITE;
constexpr uint32_t kBesideCpu = SWITCH_GPU_BACKING_NO_CPU_EXCLUSION;
constexpr uint32_t kUseMask = kAccessMask | kBesideCpu;

inline uint32_t access_kind(uint32_t access)
{
	return access & SWITCH_GPU_BACKING_WRITE ? SWITCH_GPU_BACKING_WRITE
						 : SWITCH_GPU_BACKING_READ;
}

inline uint32_t access_slot(const switch_gpu_backing *backing,
			    const switch_gpu_backing_token &token, uint32_t access)
{
	for (uint32_t i = 0; i < backing->access_count; ++i)
		if (backing->accesses[i].access == access_kind(access) &&
		    switch_gpu_backing_same_timeline(backing->accesses[i].token, token))
			return i;
	return backing->access_count;
}

inline int reserve_access(switch_gpu_backing *backing)
{
	if (backing->access_count < backing->access_capacity)
		return 0;
	const uint32_t capacity = backing->access_capacity ? backing->access_capacity * 2 : 4;
	if (capacity < backing->access_capacity)
		return -12;
	auto *accesses = IONew(switch_gpu_backing_access, capacity);
	if (!accesses)
		return -12;
	if (backing->access_count)
		memcpy(accesses, backing->accesses, sizeof(*accesses) * backing->access_count);
	IODelete(backing->accesses, switch_gpu_backing_access, backing->access_capacity);
	backing->accesses = accesses;
	backing->access_capacity = capacity;
	return 0;
}

// A GM20B job's commit takes the job's completion as the backing's host acquire: the first GM20B use after a host write.
inline bool host_acquire_wanted(const switch_gpu_backing &backing,
				const switch_gpu_backing_token &completion)
{
	return completion.engine == SWITCH_GPU_ENGINE_GM20B &&
	       backing.host_visible_epoch != backing.host_epoch && !backing.host_acquire.engine;
}

// Marks in a transaction's uses' reserved words (zero again when it ends): lock/clean state and cached prepare slot.
constexpr uint32_t kUseLocked = 1, kUseHasSlot = 2, kUseFastLocked = 4, kUseCleaned = 8,
		   kUseNoConflict = 16, kUseSlotShift = 5;

void hold_ordered(switch_gpu_backing_transaction *transaction);
void hold_claimed(switch_gpu_backing_transaction *transaction);

inline bool holds(const switch_gpu_backing_transaction *transaction)
{
	return transaction->ordered || transaction->locked == transaction->count;
}

template <typename T, typename Less> inline void heap_sort(T *items, uint32_t count, Less &&less)
{
	uint32_t sorted = 1;
	while (sorted < count && !less(items[sorted], items[sorted - 1]))
		++sorted;
	if (sorted >= count)
		return;
	const auto swap = [&](uint32_t a, uint32_t b) {
		const T value = items[a];
		items[a] = items[b];
		items[b] = value;
	};
	const auto sift = [&](uint32_t root, uint32_t end) {
		while (root < end / 2) {
			uint32_t child = root * 2 + 1;
			if (child + 1 < end && less(items[child], items[child + 1]))
				++child;
			if (!less(items[root], items[child]))
				break;
			swap(root, child);
			root = child;
		}
	};
	for (uint32_t root = count / 2; root; --root)
		sift(root - 1, count);
	for (uint32_t end = count; end > 1; --end) {
		swap(0, end - 1);
		sift(0, end - 1);
	}
}
}  // namespace switch_gpu_ownership
