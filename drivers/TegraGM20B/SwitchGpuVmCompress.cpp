// SPDX-License-Identifier: MIT
#include "SwitchGpuVmCompress.h"

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <string.h>
#include <sys/errno.h>
#else
#include <cerrno>
#include <cstring>
#include "switch_gpu_cached_zero_stubs.h"
#endif

#include "SwitchGpuKqueueSync.h"
#include "TegraGM20BGpu.h"

#ifdef KERNEL
extern "C" uint64_t kvtophys(uintptr_t va);

static inline uint64_t compressKvToPhys(const void *va)
{
	return kvtophys(reinterpret_cast<uintptr_t>(va));
}
#else
extern "C" uint64_t switch_gpu_vm_compress_test_kvtophys(const void *va);

static inline uint64_t compressKvToPhys(const void *va)
{
	return switch_gpu_vm_compress_test_kvtophys(va);
}
#endif

namespace
{
constexpr uint64_t kPage = 4096ULL;
constexpr uint64_t kPushVa = 0x00100000ULL;
constexpr uint64_t kControlVa = 0x00200000ULL;
constexpr uint64_t kShaderHeapVa = 0x10000000ULL;
constexpr uint64_t kSrcVa = 0x100000000ULL;
constexpr uint64_t kDstVa = 0x101000000ULL;
constexpr uint32_t kShaderPages = (SWITCH_GPU_VM_COMP_CODE_BYTES + 4095u) / 4096u;
constexpr uint32_t kMaxHwPages = SWITCH_GPU_VM_COMPRESS_MAX_BATCH * 4u;

struct Waiter {
	bool active, done;
	int error;
	uint32_t sequence;
	uint64_t deadline;
};

struct State {
	SwitchGpuKqueueSync *sync;
	tgm_vm *vm;
	tgm_chan *channel;
	tgm_mem *pushMem, *ctrlMem, *shaderMem, *fenceMem;
	switch_gpu_mapping *pushMap, *ctrlMap, *shaderMap;
	uint32_t *pushWords;
	switch_gpu_vm_compress_control *control;
	uint8_t *shaderCpu;
	volatile uint32_t *fenceCpu;
	uint64_t pushPa, ctrlPa, shaderPa, fenceGpu, fencePage;
	uint64_t shaderPages[kShaderPages];
	uint64_t srcHwPas[kMaxHwPages];
	uint64_t dstHwPas[kMaxHwPages];
	bool ctxInitialized;
	uint32_t busy;
	Waiter waiter;
} state;

void armWatchdog()
{
	if (state.waiter.active && state.waiter.deadline)
		thread_call_enter_delayed(state.sync->watchdog, state.waiter.deadline);
	else
		thread_call_cancel(state.sync->watchdog);
}

void retire(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(state.sync->lock);
	if (state.waiter.active && state.channel) {
		int failed = 0;
		const uint32_t done = tgm_chan_settled(state.channel, &failed);
		if (failed || int32_t(done - state.waiter.sequence) >= 0) {
			state.waiter.active = false;
			state.waiter.done = true;
			state.waiter.error = failed ? -EIO : 0;
			state.waiter.deadline = 0;
			armWatchdog();
			IOLockWakeup(state.sync->lock, &state.waiter, false);
		}
	}
	IOLockUnlock(state.sync->lock);
}

void timeout(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(state.sync->lock);
	if (state.waiter.active && state.channel) {
		const uint32_t done = tgm_chan_completed(state.channel);
		if (int32_t(done - state.waiter.sequence) < 0) {
			const uint64_t next = tgm_chan_check_progress(state.channel, "vm-compress",
								      state.waiter.sequence);
			uint64_t deadline = 0;
			if (next)
				clock_interval_to_deadline(uint32_t(next / 1000u), 1000u,
							   &deadline);
			state.waiter.deadline = deadline;
			armWatchdog();
		}
	}
	IOLockUnlock(state.sync->lock);
	thread_call_enter(state.sync->retirement);
}

void fenced(void *)
{
	thread_call_enter(state.sync->retirement);
}

bool initialize()
{
	return switchGpuKqueueSyncInit(&state.sync, retire, timeout);
}

void discardSpace()
{
	switch_gpu_vm_unmap(state.vm, &state.shaderMap);
	switch_gpu_vm_unmap(state.vm, &state.ctrlMap);
	switch_gpu_vm_unmap(state.vm, &state.pushMap);
	tgm_vm_del(&state.vm);
	tgm_mem_del(&state.shaderMem);
	tgm_mem_del(&state.ctrlMem);
	tgm_mem_del(&state.pushMem);
	tgm_mem_del(&state.fenceMem);
	if (state.shaderCpu) {
		tgm_pool_free(state.shaderCpu, uint64_t(kShaderPages) * kPage, state.shaderPa);
		state.shaderCpu = nullptr;
	}
	if (state.control) {
		tgm_pool_free(state.control, kPage, state.ctrlPa);
		state.control = nullptr;
	}
	if (state.pushWords) {
		tgm_pool_free(state.pushWords, kPage, state.pushPa);
		state.pushWords = nullptr;
	}
	state.fenceCpu = nullptr;
	state.fenceGpu = state.fencePage = state.pushPa = state.ctrlPa = state.shaderPa = 0;
}

int ensureChannel()
{
	tgm_chan *oldChannel = nullptr;
	IOLockLock(state.sync->lock);
	if (state.channel && tgm_chan_error(state.channel)) {
		oldChannel = state.channel;
		state.channel = nullptr;
		state.ctxInitialized = false;
	}
	IOLockUnlock(state.sync->lock);
	if (oldChannel)
		tgm_chan_del(&oldChannel);
	if (!state.vm) {
		uint32_t fenceOffset = 0;
		state.pushWords = static_cast<uint32_t *>(tgm_pool_alloc(kPage, 0, &state.pushPa));
		state.control = static_cast<switch_gpu_vm_compress_control *>(
			tgm_pool_alloc(kPage, 0, &state.ctrlPa));
		state.shaderCpu = static_cast<uint8_t *>(
			tgm_pool_alloc(uint64_t(kShaderPages) * kPage, 0, &state.shaderPa));
		if (!state.pushWords || !state.control || !state.shaderCpu ||
		    tgm_fence_kernel(TGM_FENCE_KERNEL_VM_COMPRESS, &state.fenceCpu,
				     &state.fencePage, &fenceOffset) ||
		    tgm_vm_new(&state.vm)) {
			discardSpace();
			return -ENOMEM;
		}
		tgm_vm_claim(state.vm, &state);
		memset(state.shaderCpu, 0, uint64_t(kShaderPages) * kPage);
		memcpy(state.shaderCpu, kSwitchGpuVmCompressCode, SWITCH_GPU_VM_COMP_CODE_BYTES);
		for (uint32_t i = 0; i < kShaderPages; ++i)
			state.shaderPages[i] = state.shaderPa + uint64_t(i) * kPage;
		if (tgm_mem_new(state.vm, &state.pushPa, 1, &state.pushMem) ||
		    switch_gpu_vm_map_volatile(state.vm, kPushVa, kPage, state.pushMem, 0, 0, 1, 1,
					       &state.pushMap) ||
		    tgm_mem_new(state.vm, &state.ctrlPa, 1, &state.ctrlMem) ||
		    switch_gpu_vm_map_volatile(state.vm, kControlVa, kPage, state.ctrlMem, 0, 0, 0,
					       1, &state.ctrlMap) ||
		    tgm_mem_new(state.vm, state.shaderPages, kShaderPages, &state.shaderMem) ||
		    switch_gpu_vm_map_volatile(state.vm, kShaderHeapVa,
					       uint64_t(kShaderPages) * kPage, state.shaderMem, 0,
					       0, 1, 1, &state.shaderMap) ||
		    tgm_mem_new(state.vm, &state.fencePage, 1, &state.fenceMem) ||
		    tgm_vm_kmap(state.vm, state.fenceMem, kPage, &state.fenceGpu)) {
			discardSpace();
			return -ENOMEM;
		}
		state.fenceGpu += fenceOffset;
	}
	if (!state.channel) {
		tgm_chan *newChannel = nullptr;
		const int err = tgm_chan_new(state.vm, &state, state.fenceCpu, state.fenceGpu,
					     "vm-compress", 0, &newChannel);
		if (err)
			return err;
		tgm_chan_on_fence(newChannel, fenced, nullptr);
		IOLockLock(state.sync->lock);
		state.channel = newChannel;
		state.ctxInitialized = false;
		IOLockUnlock(state.sync->lock);
	}
	return 0;
}

int dispatchChunk(const uint64_t *src_pas, uint8_t *dst_bufs, uint32_t *out_sizes, uint32_t count,
		  uint32_t page_bytes, uint32_t limit)
{
	const uint32_t hwPerPage = page_bytes >> 12;
	const uint32_t nHw = count * hwPerPage;
	const uint64_t totalBytes = uint64_t(count) * page_bytes;

	for (uint32_t i = 0; i < count; ++i) {
		const uint64_t basePa = src_pas[i];
		for (uint32_t k = 0; k < hwPerPage; ++k)
			state.srcHwPas[i * hwPerPage + k] = basePa + (uint64_t(k) << 12);
	}
	for (uint32_t p = 0; p < nHw; ++p) {
		const uint64_t pa = compressKvToPhys(dst_bufs + (uint64_t(p) << 12));
		if (!pa || (pa & 0xfffULL) != 0)
			return -EINVAL;
		state.dstHwPas[p] = pa;
	}

	tgm_mem *srcMem = nullptr, *dstMem = nullptr;
	switch_gpu_mapping *srcMap = nullptr, *dstMap = nullptr;
	int err = tgm_mem_new(state.vm, state.srcHwPas, nHw, &srcMem);
	if (!err)
		err = switch_gpu_vm_map_volatile(state.vm, kSrcVa, totalBytes, srcMem, 0, 0, 1, 1,
						 &srcMap);
	if (!err)
		err = tgm_mem_new(state.vm, state.dstHwPas, nHw, &dstMem);
	if (!err)
		err = switch_gpu_vm_map_volatile(state.vm, kDstVa, totalBytes, dstMem, 0, 0, 0, 1,
						 &dstMap);
	if (!err) {
		err = switch_gpu_vm_compress_prepare_control(state.control, kControlVa, kSrcVa,
							     kDstVa, count, page_bytes, limit);
	}
	if (!err) {
		// Flush CPU source writes to DRAM and drop stale dst cache lines before GPU dispatch.
		tgm_cpu_clean_pages(state.srcHwPas, nHw);
		tgm_cpu_inval_pages(state.dstHwPas, nHw);

		const uint32_t dwords = switch_gpu_vm_compress_emit_push(
			state.pushWords, SWITCH_GPU_VM_COMPRESS_PUSH_MAX_DWORDS, kShaderHeapVa,
			kControlVa, !state.ctxInitialized);
		if (!dwords) {
			err = -EINVAL;
		} else {
			const tgm_push push = {kPushVa, dwords, 0, 0, 0, 0};
			uint32_t sequence = 0;
			err = tgm_chan_exec(state.channel, &push, 1, &sequence, nullptr);
			if (!err) {
				state.ctxInitialized = true;
				IOLockLock(state.sync->lock);
				int failed = 0;
				const uint32_t settled = tgm_chan_settled(state.channel, &failed);
				if (failed || int32_t(settled - sequence) >= 0) {
					state.waiter = {false, true, failed ? -EIO : 0, sequence,
							0};
					armWatchdog();
					err = state.waiter.error;
				} else {
					uint64_t deadline = 0;
					clock_interval_to_deadline(1, 1000000000u, &deadline);
					state.waiter = {true, false, 0, sequence, deadline};
					armWatchdog();
					while (!state.waiter.done)
						IOLockSleep(state.sync->lock, &state.waiter,
							    THREAD_UNINT);
					err = state.waiter.error;
				}
				IOLockUnlock(state.sync->lock);
			}
		}
	}

	switch_gpu_vm_unmap(state.vm, &dstMap);
	switch_gpu_vm_unmap(state.vm, &srcMap);
	tgm_mem_del(&dstMem);
	tgm_mem_del(&srcMem);

	if (!err) {
		tgm_cpu_inval_pages(state.dstHwPas, nHw);
		for (uint32_t i = 0; i < count; ++i)
			out_sizes[i] = state.control->out_sizes[i];
	}
	return err;
}
}  // namespace

extern "C" int switch_gpu_vm_compress_batch_pages(const uint64_t *src_pas, uint8_t *dst_bufs,
						  uint32_t *out_sizes, uint32_t count,
						  uint32_t page_bytes, uint32_t limit)
{
	if (!src_pas || !dst_bufs || !out_sizes)
		return -EINVAL;
	if (page_bytes != SWITCH_GPU_VM_COMPRESS_PAGE_4K &&
	    page_bytes != SWITCH_GPU_VM_COMPRESS_PAGE_16K)
		return -EINVAL;
	if (limit < 4u || limit > page_bytes - 4u)
		return -EINVAL;
	if ((reinterpret_cast<uintptr_t>(dst_bufs) & 0xfffu) != 0)
		return -EINVAL;
	if (count < SWITCH_GPU_VM_COMPRESS_MIN_PAGES)
		return -EBUSY;
	for (uint32_t i = 0; i < count; ++i) {
		if (!src_pas[i] || (src_pas[i] & 0xfffULL) != 0)
			return -EINVAL;
	}
	if (!tgm_gpu_awake_idle_for_bg())
		return -EBUSY;
	if (!initialize())
		return -ENOMEM;
	if (__atomic_exchange_n(&state.busy, 1u, __ATOMIC_ACQ_REL))
		return -EBUSY;

	int err = ensureChannel();
	uint32_t done = 0;
	while (!err && done < count) {
		if (done > 0 && !tgm_gpu_awake_idle_for_bg()) {
			err = -EBUSY;
			break;
		}
		const uint32_t chunk = switch_gpu_vm_compress_next_chunk(
			count - done, SWITCH_GPU_VM_COMPRESS_MAX_BATCH);
		if (!chunk) {
			err = -EBUSY;
			break;
		}
		err = dispatchChunk(src_pas + done, dst_bufs + uint64_t(done) * page_bytes,
				    out_sizes + done, chunk, page_bytes, limit);
		if (!err)
			done += chunk;
	}
	__atomic_store_n(&state.busy, 0u, __ATOMIC_RELEASE);
	return err;
}

extern "C" int switch_gpu_vm_compress_batch(const uint64_t *src_pas, uint8_t *dst_bufs,
					    uint32_t *out_sizes, uint32_t count, uint32_t limit)
{
	return switch_gpu_vm_compress_batch_pages(src_pas, dst_bufs, out_sizes, count,
						  SWITCH_GPU_VM_COMPRESS_PAGE_4K, limit);
}

extern "C" void switch_gpu_vm_compress_suspend(void)
{
	SwitchGpuKqueueSync *sync = __atomic_load_n(&state.sync, __ATOMIC_ACQUIRE);
	if (!sync)
		return;
	if (thread_call_cancel_wait(sync->retirement))
		retire(nullptr, nullptr);
	thread_call_cancel_wait(sync->watchdog);
	IOLockLock(sync->lock);
	state.waiter.deadline = 0;
	armWatchdog();
	IOLockUnlock(sync->lock);
	thread_call_cancel_wait(sync->watchdog);
}
