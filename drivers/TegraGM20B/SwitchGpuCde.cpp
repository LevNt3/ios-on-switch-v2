// SPDX-License-Identifier: MIT
#include "SwitchGpuCde.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <string.h>
#include <sys/errno.h>

#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "../TegraDisplayFlip/TegraScanoutCopy.h"
#include "SwitchGpuAdmission.h"
#include "SwitchGpuBackingInternal.h"
#include "SwitchGpuCdeLayout.h"
#include "SwitchGpuPresentTokens.h"
#include "SwitchGpuSurfaceComp.h"
#include "SwitchGpuTimeline.h"
#include "TegraGM20BCdeABI.h"
#include "TegraGM20BComp.h"
#include "TegraGM20BGpu.h"
#include "TegraGM20BTiled.h"

extern "C" int nvxnu_firmware_find(const char *name, const void **data, unsigned long *size);

namespace
{
constexpr uint64_t kPage = 4096ULL;
constexpr uint64_t kRingVa = 0x01000000ULL;
constexpr uint64_t kSlotStride = 0x8000ULL;
constexpr uint64_t kRingBytes = SWITCH_GPU_CDE_RING_SLOTS * kSlotStride;
constexpr uint32_t kRingPages = uint32_t(kRingBytes >> 12);
constexpr uint64_t kSlotBuf0Offset = 0x0000ULL;
constexpr uint64_t kSlotPreambleOffset = 0x0100ULL;
constexpr uint64_t kSlotBuf1Offset = 0x0200ULL;
constexpr uint64_t kSlotBuf2Offset = 0x1000ULL;

constexpr uint64_t kCbcVa = 0x10000000ULL;
constexpr uint64_t kDstBaseVa = 0x20000000ULL;
constexpr uint64_t kDstSlotSpan = 0x10000ULL;
constexpr uint32_t kDstMaxPages = uint32_t(kDstSlotSpan >> 12);
constexpr uint32_t kMaxDstSlots = 32u;
constexpr uint64_t kDeadlineNs = 1000000000ULL;

static_assert(kSlotBuf2Offset + 0x5f00ULL <= kSlotStride, "CDE slot stride fits BUF[2]");

struct DstSlot {
	uint64_t pa;
	uint64_t used;
	uint32_t pages;
	uint64_t pas[kDstMaxPages];
	tgm_mem *mem;
	switch_gpu_mapping *mapping;
};

struct CdeState {
	IOLock *lock;
	thread_call_t completionCall;
	thread_call_t deadlineCall;
	tgm_vm *vm;
	tgm_chan *channel;
	tgm_mem *ringMem, *cbcMem, *fenceMem;
	switch_gpu_mapping *ringMap, *cbcMap;
	uint8_t *ringCpu;
	volatile uint32_t *fenceCpu;
	uint64_t ringPa, fenceGpu, fencePage;
	uint64_t ringPages[kRingPages];
	uint64_t *cbcPages;
	uint32_t cbcPageCount;
	switch_gpu_cde_ring ring;
	DstSlot dstSlots[kMaxDstSlots];
	uint64_t dstUse;

	bool active;
	bool hasPromise;
	int slot;
	uint32_t seqno;
	uint32_t mode;
	uint64_t targetContent;
	void *display;
	const void *owner;
	switch_gpu_backing *backing;
	void (*done)(void *, int);
	void *arg;
	switch_gpu_present_tokens tokens;
	uint32_t completing;
} state;

// 0 = uninitialized, 1 = ready, -1 = unavailable
int gCdeInitState;
bool gDisabledLogged;
switch_gpu_cde_image gImage;
const uint8_t *gFwBytes;
struct tgm_cbc_info gCbc;

uint32_t copyFlagsToMode(uint32_t flags)
{
	uint32_t mode = SWITCH_GPU_CDE_MODE_NONE;
	if (flags & TEGRA_SCANOUT_COPY_CDE_H)
		mode |= SWITCH_GPU_CDE_MODE_H;
	if (flags & TEGRA_SCANOUT_COPY_CDE_V)
		mode |= SWITCH_GPU_CDE_MODE_V;
	return mode;
}

uint8_t modeToCopyFlags(uint8_t mode)
{
	uint8_t flags = 0;
	if (mode & SWITCH_GPU_CDE_MODE_H)
		flags |= TEGRA_SCANOUT_COPY_CDE_H;
	if (mode & SWITCH_GPU_CDE_MODE_V)
		flags |= TEGRA_SCANOUT_COPY_CDE_V;
	return flags;
}

void slotBuffers(int slot, uint8_t *bufs[3], uint64_t vas[3])
{
	const uint64_t off = uint64_t(slot) * kSlotStride;
	bufs[0] = state.ringCpu + off + kSlotBuf0Offset;
	bufs[1] = state.ringCpu + off + kSlotBuf1Offset;
	bufs[2] = state.ringCpu + off + kSlotBuf2Offset;
	vas[0] = kRingVa + off + kSlotBuf0Offset;
	vas[1] = kRingVa + off + kSlotBuf1Offset;
	vas[2] = kRingVa + off + kSlotBuf2Offset;
}

void cdeCompleteWork(thread_call_param_t, thread_call_param_t);
void cdeDeadlineWork(thread_call_param_t, thread_call_param_t);

bool ensureSyncObjects()
{
	if (__atomic_load_n(&state.lock, __ATOMIC_ACQUIRE))
		return true;
	IOLock *lck = IOLockAlloc();
	if (!lck)
		return false;
	IOLock *expected = nullptr;
	if (!__atomic_compare_exchange_n(&state.lock, &expected, lck, false, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		IOLockFree(lck);
	IOLockLock(state.lock);
	if (!state.completionCall)
		state.completionCall = thread_call_allocate_with_options(
			cdeCompleteWork, nullptr, THREAD_CALL_PRIORITY_KERNEL,
			THREAD_CALL_OPTIONS_ONCE);
	if (!state.deadlineCall)
		state.deadlineCall = thread_call_allocate_with_options(
			cdeDeadlineWork, nullptr, THREAD_CALL_PRIORITY_KERNEL,
			THREAD_CALL_OPTIONS_ONCE);
	const bool ok = state.completionCall && state.deadlineCall;
	IOLockUnlock(state.lock);
	return ok;
}

void cdeFenced(void *)
{
	if (state.completionCall)
		thread_call_enter(state.completionCall);
}

void cdeDeliver(void (*done)(void *, int), void *arg, int status)
{
	switch_gpu_present_deliver(&state.completing, done, arg, status);
	switch_gpu_admission_changed();
}

void cdeCompleteWork(thread_call_param_t, thread_call_param_t)
{
	if (!state.lock)
		return;
	IOLockLock(state.lock);
	if (!state.active || !state.channel) {
		IOLockUnlock(state.lock);
		return;
	}
	int failed = 0;
	const uint32_t settled = tgm_chan_settled(state.channel, &failed);
	if (!failed && int32_t(settled - state.seqno) < 0) {
		IOLockUnlock(state.lock);
		return;
	}
	void (*const done)(void *, int) = state.done;
	void *const arg = state.arg;
	void *const display = state.display;
	switch_gpu_backing *const backing = state.backing;
	const uint64_t targetContent = state.targetContent;
	const uint32_t mode = state.mode;
	const bool hasPromise = state.hasPromise;
	switch_gpu_present_tokens held = state.tokens;
	state.tokens.count = 0;
	state.active = false;
	state.done = nullptr;
	state.arg = nullptr;
	state.display = nullptr;
	state.backing = nullptr;
	__atomic_fetch_add(&state.completing, 1u, __ATOMIC_SEQ_CST);
	thread_call_cancel(state.deadlineCall);
	IOLockUnlock(state.lock);

	if (!hasPromise)
		tgm_present_filter_detach_for(display);

	int status = switch_gpu_present_tokens_finish_visible(
		&held, failed ? SWITCH_GPU_BACKING_WRITER_FAILED : 0, switch_gpu_timeline_promote);

	if (backing) {
		if (status == 0) {
			const uint64_t zbc =
				__atomic_load_n(&backing->cde_zbc_packed, __ATOMIC_ACQUIRE);
			const bool claimed = switch_gpu_backing_enter(backing);
			if ((zbc >> 32) == TegraGM20BZbcStateMulti) {
				status = TEGRA_SCANOUT_CDE_RETRY;
			} else if (backing->content == targetContent ||
				   (hasPromise && backing->content == targetContent + 1u &&
				    !switch_gpu_backing_promise_pending_locked(backing))) {
				if (backing->cde_valid_content == backing->content)
					backing->cde_valid_mode |= uint8_t(mode);
				else {
					backing->cde_valid_content = backing->content;
					backing->cde_valid_mode = uint8_t(mode);
				}
			}
			switch_gpu_backing_leave(backing, claimed);
		}
		switch_gpu_backing_release(backing);
	}
	cdeDeliver(done, arg, status);
}

void cdeDeadlineWork(thread_call_param_t, thread_call_param_t)
{
	if (!state.lock)
		return;
	IOLockLock(state.lock);
	if (state.active && state.channel) {
		const uint32_t done = tgm_chan_completed(state.channel);
		if (int32_t(done - state.seqno) < 0) {
			const uint64_t next =
				tgm_chan_check_progress(state.channel, "cde", state.seqno);
			if (next) {
				uint64_t deadline = 0;
				clock_interval_to_deadline(uint32_t(next / 1000u), 1000u,
							   &deadline);
				thread_call_enter_delayed(state.deadlineCall, deadline);
			}
		}
	}
	IOLockUnlock(state.lock);
	if (state.completionCall)
		thread_call_enter(state.completionCall);
}

void discardSpace()
{
	for (uint32_t i = 0; i < kMaxDstSlots; ++i) {
		switch_gpu_vm_unmap(state.vm, &state.dstSlots[i].mapping);
		tgm_mem_del(&state.dstSlots[i].mem);
		state.dstSlots[i] = {};
	}
	switch_gpu_vm_unmap(state.vm, &state.cbcMap);
	switch_gpu_vm_unmap(state.vm, &state.ringMap);
	tgm_vm_del(&state.vm);
	tgm_mem_del(&state.cbcMem);
	tgm_mem_del(&state.ringMem);
	tgm_mem_del(&state.fenceMem);
	if (state.cbcPages) {
		IODelete(state.cbcPages, uint64_t, state.cbcPageCount);
		state.cbcPages = nullptr;
		state.cbcPageCount = 0;
	}
	if (state.ringCpu) {
		tgm_pool_free(state.ringCpu, kRingBytes, state.ringPa);
		state.ringCpu = nullptr;
	}
	state.fenceCpu = nullptr;
	state.ringPa = state.fenceGpu = state.fencePage = 0;
}

int ensureChannel()
{
	if (tgm_shutting_down() || tgm_railed())
		return -EBUSY;
	tgm_chan *oldChannel = nullptr;
	IOLockLock(state.lock);
	if (state.channel && tgm_chan_error(state.channel)) {
		oldChannel = state.channel;
		state.channel = nullptr;
		switch_gpu_cde_ring_suspend(&state.ring);
	}
	const bool haveVm = state.vm != nullptr;
	const bool haveChan = state.channel != nullptr;
	IOLockUnlock(state.lock);

	if (oldChannel)
		tgm_chan_del(&oldChannel);
	if (haveVm && haveChan)
		return 0;

	if (!haveVm) {
		uint32_t fenceOffset = 0;
		const uint32_t cbcPagesCount = uint32_t(gCbc.bytes >> 12);
		if (!cbcPagesCount || gCbc.bytes > (kDstBaseVa - kCbcVa))
			return -EINVAL;
		state.ringCpu = static_cast<uint8_t *>(tgm_pool_alloc(kRingBytes, kPage, &state.ringPa));
		state.cbcPages = IONew(uint64_t, cbcPagesCount);
		if (!state.ringCpu || !state.cbcPages ||
		    tgm_fence_kernel(TGM_FENCE_KERNEL_CDE, &state.fenceCpu, &state.fencePage,
				     &fenceOffset) ||
		    tgm_vm_new(&state.vm)) {
			discardSpace();
			return -ENOMEM;
		}
		state.cbcPageCount = cbcPagesCount;
		tgm_vm_claim(state.vm, &state);
		for (uint32_t i = 0; i < kRingPages; ++i)
			state.ringPages[i] = state.ringPa + uint64_t(i) * kPage;
		for (uint32_t i = 0; i < cbcPagesCount; ++i)
			state.cbcPages[i] = gCbc.pa + uint64_t(i) * kPage;

		if (tgm_mem_new(state.vm, state.ringPages, kRingPages, &state.ringMem) ||
		    switch_gpu_vm_map_volatile(state.vm, kRingVa, kRingBytes, state.ringMem, 0, 0,
					       1, 1, &state.ringMap) ||
		    tgm_mem_new(state.vm, state.cbcPages, cbcPagesCount, &state.cbcMem) ||
		    switch_gpu_vm_map_volatile(state.vm, kCbcVa, gCbc.bytes, state.cbcMem, 0, 0, 1,
					       0, &state.cbcMap) ||
		    tgm_mem_new(state.vm, &state.fencePage, 1, &state.fenceMem) ||
		    tgm_vm_kmap(state.vm, state.fenceMem, kPage, &state.fenceGpu)) {
			discardSpace();
			return -ENOMEM;
		}
		state.fenceGpu += fenceOffset;

		for (int s = 0; s < int(SWITCH_GPU_CDE_RING_SLOTS); ++s) {
			uint8_t *bufs[3];
			uint64_t vas[3];
			slotBuffers(s, bufs, vas);
			if (switch_gpu_cde_init_slot(&gImage, gFwBytes, bufs, vas, 3)) {
				discardSpace();
				return -EINVAL;
			}
			uint32_t preamble[SWITCH_GPU_CDE_PREAMBLE_DWORDS];
			if (switch_gpu_cde_emit_preamble(preamble, SWITCH_GPU_CDE_PREAMBLE_DWORDS,
							 vas[2]) !=
			    SWITCH_GPU_CDE_PREAMBLE_DWORDS) {
				discardSpace();
				return -EINVAL;
			}
			memcpy(state.ringCpu + uint64_t(s) * kSlotStride + kSlotPreambleOffset,
			       preamble, sizeof(preamble));
		}
	}

	if (!haveChan) {
		tgm_chan *fresh = nullptr;
		const int err = tgm_chan_new(state.vm, &state, state.fenceCpu, state.fenceGpu,
					     "cde", 1, &fresh);
		if (err)
			return err;
		tgm_chan_on_fence(fresh, cdeFenced, nullptr);
		IOLockLock(state.lock);
		state.channel = fresh;
		switch_gpu_cde_ring_suspend(&state.ring);
		IOLockUnlock(state.lock);
	}
	return 0;
}

int mapDstLocked(uint64_t pa, uint32_t pages, uint64_t *outVa)
{
	if (!pa || !pages || pages > kDstMaxPages)
		return -EINVAL;
	uint32_t victim = 0;
	for (uint32_t i = 0; i < kMaxDstSlots; ++i) {
		if (state.dstSlots[i].mapping && state.dstSlots[i].pa == pa &&
		    state.dstSlots[i].pages == pages) {
			state.dstSlots[i].used = ++state.dstUse;
			*outVa = kDstBaseVa + uint64_t(i) * kDstSlotSpan;
			return 0;
		}
		if (state.dstSlots[i].used < state.dstSlots[victim].used)
			victim = i;
	}
	DstSlot &slot = state.dstSlots[victim];
	if (slot.mapping)
		switch_gpu_vm_unmap(state.vm, &slot.mapping);
	if (slot.mem)
		tgm_mem_del(&slot.mem);
	slot = {};
	for (uint32_t p = 0; p < pages; ++p)
		slot.pas[p] = pa + uint64_t(p) * kPage;
	const uint64_t va = kDstBaseVa + uint64_t(victim) * kDstSlotSpan;
	int err = tgm_mem_new(state.vm, slot.pas, pages, &slot.mem);
	if (!err)
		err = switch_gpu_vm_map_volatile(state.vm, va, uint64_t(pages) << 12, slot.mem, 0,
						 0, 0, 0, &slot.mapping);
	if (err) {
		switch_gpu_vm_unmap(state.vm, &slot.mapping);
		tgm_mem_del(&slot.mem);
		slot = {};
		return err;
	}
	slot.pa = pa;
	slot.pages = pages;
	slot.used = ++state.dstUse;
	*outVa = va;
	return 0;
}

void unmapDstByPa(uint64_t pa)
{
	if (!pa || !__atomic_load_n(&state.lock, __ATOMIC_ACQUIRE))
		return;
	IOLockLock(state.lock);
	if (state.vm) {
		for (uint32_t i = 0; i < kMaxDstSlots; ++i) {
			if (state.dstSlots[i].pa == pa) {
				switch_gpu_vm_unmap(state.vm, &state.dstSlots[i].mapping);
				tgm_mem_del(&state.dstSlots[i].mem);
				state.dstSlots[i] = {};
			}
		}
	}
	IOLockUnlock(state.lock);
}

int ensureBackingCompbits(switch_gpu_backing *backing, uint32_t needBytes, uint64_t *outPa,
			  uint32_t *outPages)
{
	if (!backing || !needBytes || needBytes > kDstSlotSpan || (needBytes & (kPage - 1)))
		return -EINVAL;
	bool claimed = switch_gpu_backing_enter(backing);
	if (backing->cde_compbits_va && backing->cde_compbits_bytes >= needBytes) {
		*outPa = backing->cde_compbits_pa;
		*outPages = backing->cde_compbits_pages;
		switch_gpu_backing_leave(backing, claimed);
		return 0;
	}
	switch_gpu_backing_leave(backing, claimed);

	uint64_t freshPa = 0;
	void *freshVa = tgm_pool_alloc(needBytes, kPage, &freshPa);
	if (!freshVa)
		return -ENOMEM;

	void *oldVa = nullptr;
	uint64_t oldPa = 0, oldBytes = 0;
	claimed = switch_gpu_backing_enter(backing);
	if (backing->cde_compbits_va && backing->cde_compbits_bytes >= needBytes) {
		*outPa = backing->cde_compbits_pa;
		*outPages = backing->cde_compbits_pages;
		switch_gpu_backing_leave(backing, claimed);
		tgm_pool_free(freshVa, needBytes, freshPa);
		return 0;
	}
	oldVa = backing->cde_compbits_va;
	oldPa = backing->cde_compbits_pa;
	oldBytes = backing->cde_compbits_bytes;
	backing->cde_compbits_va = freshVa;
	backing->cde_compbits_pa = freshPa;
	backing->cde_compbits_bytes = needBytes;
	backing->cde_compbits_pages = needBytes >> 12;
	backing->cde_valid_content = 0;
	backing->cde_valid_mode = 0;
	*outPa = freshPa;
	*outPages = needBytes >> 12;
	switch_gpu_backing_leave(backing, claimed);

	if (oldVa) {
		unmapDstByPa(oldPa);
		tgm_pool_free(oldVa, oldBytes, oldPa);
	}
	return 0;
}
__attribute__((noinline)) int initCdeSlow()
{
	if (switch_boot_flag("switch-no-cde")) {
		if (!__atomic_exchange_n(&gDisabledLogged, true, __ATOMIC_RELAXED))
			IOLog("tegra-gm20b: CDE off (switch-no-cde)\n");
		__atomic_store_n(&gCdeInitState, -1, __ATOMIC_RELEASE);
		return 0;
	}
	if (!switch_gpu_compression_on() || tgm_stage() < 3)
		return 0;
	if (!ensureSyncObjects())
		return 0;
	IOLockLock(state.lock);
	int result = __atomic_load_n(&gCdeInitState, __ATOMIC_RELAXED);
	if (result == 0) {
		struct tgm_cbc_info cbc = {};
		const void *fwData = nullptr;
		unsigned long fwSize = 0;
		memset(&gImage, 0, sizeof(gImage));
		if (tgm_cbc_info(&cbc) == 0 && cbc.pa && cbc.bytes && cbc.num_tags > 1 &&
		    cbc.ltc_nr && cbc.lts_nr && cbc.bytes <= (kDstBaseVa - kCbcVa) &&
		    nvxnu_firmware_find("nvidia/gm20b/gpu2cde.bin", &fwData, &fwSize) == 0 &&
		    switch_gpu_cde_parse(fwData, fwSize, &gImage) == 0) {
			gCbc = cbc;
			gFwBytes = static_cast<const uint8_t *>(fwData);
			result = 1;
		} else {
			memset(&gImage, 0, sizeof(gImage));
			result = -1;
		}
		__atomic_store_n(&gCdeInitState, result, __ATOMIC_RELEASE);
	}
	IOLockUnlock(state.lock);
	return result > 0 ? 1 : 0;
}
}  // namespace

extern "C" int switch_gpu_cde_on(void)
{
	const int cur = __atomic_load_n(&gCdeInitState, __ATOMIC_ACQUIRE);
	if (cur != 0)
		return cur > 0 ? 1 : 0;
	return initCdeSlow();
}

extern "C" void switch_gpu_cde_suspend(void)
{
	if (!__atomic_load_n(&state.lock, __ATOMIC_ACQUIRE))
		return;
	if (state.deadlineCall)
		thread_call_cancel_wait(state.deadlineCall);
	if (state.completionCall && thread_call_cancel_wait(state.completionCall))
		cdeCompleteWork(nullptr, nullptr);

	void (*done)(void *, int) = nullptr;
	void *arg = nullptr;
	void *display = nullptr;
	switch_gpu_backing *backing = nullptr;
	bool hasPromise = false;
	switch_gpu_present_tokens held = {};

	IOLockLock(state.lock);
	switch_gpu_cde_ring_suspend(&state.ring);
	if (tgm_shutting_down() && state.active) {
		done = state.done;
		arg = state.arg;
		display = state.display;
		backing = state.backing;
		hasPromise = state.hasPromise;
		held = state.tokens;
		state.tokens.count = 0;
		state.active = false;
		state.done = nullptr;
		state.arg = nullptr;
		state.display = nullptr;
		state.backing = nullptr;
		__atomic_fetch_add(&state.completing, 1u, __ATOMIC_SEQ_CST);
	}
	IOLockUnlock(state.lock);

	if (done) {
		if (!hasPromise)
			tgm_present_filter_detach_for(display);
		switch_gpu_present_tokens_drop(&held);
		switch_gpu_backing_release(backing);
		cdeDeliver(done, arg, -EBUSY);
	}
	if (state.deadlineCall)
		thread_call_cancel_wait(state.deadlineCall);
}

extern "C" void switch_gpu_cde_forget_backing(switch_gpu_backing *backing)
{
	if (!backing || !backing->cde_compbits_va)
		return;
	void *const va = backing->cde_compbits_va;
	const uint64_t pa = backing->cde_compbits_pa;
	const uint64_t bytes = backing->cde_compbits_bytes;
	backing->cde_compbits_va = nullptr;
	backing->cde_compbits_pa = 0;
	backing->cde_compbits_bytes = 0;
	backing->cde_compbits_pages = 0;
	backing->cde_valid_content = 0;
	backing->cde_valid_mode = 0;
	unmapDstByPa(pa);
	tgm_pool_free(va, bytes, pa);
}

extern "C" int switch_gpu_cde_outstanding(const void *display)
{
	if (!__atomic_load_n(&state.lock, __ATOMIC_ACQUIRE))
		return 0;
	const void *owner = __atomic_load_n(&state.owner, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&state.completing, __ATOMIC_SEQ_CST) != 0)
		return !display || owner == display;
	IOLockLock(state.lock);
	const int out = state.active && (!display || state.display == display || owner == display);
	IOLockUnlock(state.lock);
	return out;
}

extern "C" bool switch_gpu_cde_needs_convert(switch_gpu_backing *backing, uint32_t copy_cde_flags)
{
	const uint32_t mode = copyFlagsToMode(copy_cde_flags);
	if (!backing || !mode)
		return false;
	const bool claimed = switch_gpu_backing_enter(backing);
	const bool promised = switch_gpu_backing_promise_pending_locked(backing);
	const bool valid = !promised && backing->cde_valid_content == backing->content &&
			   (backing->cde_valid_mode & mode) == mode &&
			   backing->cde_compbits_va != nullptr;
	switch_gpu_backing_leave(backing, claimed);
	return !valid;
}

extern "C" int switch_gpu_cde_present(void *display, switch_gpu_backing *backing, uint32_t width,
				      uint32_t height, uint32_t block_height_log2,
				      uint32_t copy_cde_flags, void (*done)(void *, int),
				      void *arg,
				      const struct switch_gpu_backing_token *dependencies,
				      uint32_t dependency_count)
{
	const uint32_t mode = copyFlagsToMode(copy_cde_flags);
	if (!display || !backing || !done || !mode || block_height_log2 > 5u ||
	    !switch_gpu_cde_on())
		return -ENODEV;

	const uint32_t compbitsBytes = switch_gpu_cde_compbits_bytes(width, height, mode);
	if (!compbitsBytes || compbitsBytes > kDstSlotSpan)
		return -EINVAL;

	switch_gpu_backing_info binfo = {};
	switch_gpu_backing_describe(backing, &binfo);
	tgm_mem *srcMem = nullptr;
	if (switch_gpu_backing_tgm_mem_existing(backing, binfo.page_count, &srcMem) != 0 || !srcMem)
		return -ENODEV;

	uint32_t ctOffset = 0, ctLines = 0;
	uint64_t preSmmuBase = 0;
	bool contiguous = false;
	if (tgm_mem_comptags(srcMem, &ctOffset, &ctLines, &preSmmuBase, &contiguous) != 0 ||
	    !contiguous || !ctLines || !preSmmuBase)
		return -ENODEV;

	uint64_t compbitsPa = 0;
	uint32_t compbitsPages = 0;
	int err = ensureBackingCompbits(backing, compbitsBytes, &compbitsPa, &compbitsPages);
	if (err)
		return err;

	bool claimed = switch_gpu_backing_enter(backing);
	const uint64_t targetContent = backing->content;
	const uint8_t zbcState =
		uint8_t(__atomic_load_n(&backing->cde_zbc_packed, __ATOMIC_ACQUIRE) >> 32);
	const bool backingPromised = switch_gpu_backing_promise_pending_locked(backing);
	switch_gpu_backing_leave(backing, claimed);

	bool hasPromise = backingPromised;
	for (uint32_t i = 0; !hasPromise && i < dependency_count; ++i)
		if (dependencies[i].engine == SWITCH_GPU_ENGINE_PROMISE &&
		    switch_gpu_backing_token_status(&dependencies[i]) == 0)
			hasPromise = true;
	if (!hasPromise && zbcState == TegraGM20BZbcStateMulti)
		return -ENODEV;

	err = ensureChannel();
	if (err)
		return err;

	IOLockLock(state.lock);
	if (state.active || !state.channel || tgm_chan_error(state.channel) ||
	    __atomic_load_n(&state.completing, __ATOMIC_SEQ_CST) != 0) {
		IOLockUnlock(state.lock);
		return -EBUSY;
	}

	uint64_t dstVa = 0;
	err = mapDstLocked(compbitsPa, compbitsPages, &dstVa);
	if (err) {
		IOLockUnlock(state.lock);
		return err;
	}

	const int slot = switch_gpu_cde_ring_acquire(&state.ring, tgm_chan_completed(state.channel));
	if (slot < 0) {
		IOLockUnlock(state.lock);
		return -EBUSY;
	}

	err = switch_gpu_present_tokens_prepare(&state.tokens, dependencies, dependency_count);
	if (err) {
		switch_gpu_cde_ring_abort(&state.ring, slot);
		IOLockUnlock(state.lock);
		return err;
	}

	uint8_t *bufs[3];
	uint64_t vas[3];
	slotBuffers(slot, bufs, vas);

	const uint32_t hBytes = (mode & SWITCH_GPU_CDE_MODE_H)
					? switch_gpu_cde_pass_bytes((height + 7u) >> 3)
					: 0u;
	switch_gpu_cde_job_params job = {};
	job.comptags_per_cacheline = tgm_cbc_comptags_per_cacheline(gCbc.param);
	job.gpu_configuration = uint64_t(gCbc.ltc_nr) * uint64_t(gCbc.lts_nr) *
				uint64_t(tgm_cbc_cacheline_bytes(gCbc.param));
	job.gobs_per_comptagline_per_slice =
		uint32_t(TGM_COMP_LINE_BYTES / (512ULL * gCbc.ltc_nr * gCbc.lts_nr));
	job.comptag_offset = ctOffset;
	job.comptag_lines = ctLines;
	job.backingstore_va = kCbcVa;
	job.backingstore_size = gCbc.bytes;
	job.backingstore_base_hw = gCbc.tag_base;
	job.source_pre_smmu_addr = preSmmuBase;
	job.destination_va = dstVa;
	job.destination_size = compbitsBytes;
	job.compbits_hoffset = 0;
	job.compbits_voffset = (mode == (SWITCH_GPU_CDE_MODE_H | SWITCH_GPU_CDE_MODE_V)) ? hBytes : 0;
	job.width = width;
	job.height = height;
	job.block_height_log2 = block_height_log2;
	job.mode = mode;

	err = switch_gpu_cde_patch_job(&gImage, bufs, 3, &job);
	if (err) {
		switch_gpu_present_tokens_drop(&state.tokens);
		switch_gpu_cde_ring_abort(&state.ring, slot);
		IOLockUnlock(state.lock);
		return err;
	}

	tgm_push pushes[3] = {};
	uint32_t nPushes = 0;
	if (!state.ring.init_executed) {
		pushes[nPushes++] = {vas[gImage.init_cmds[0].target_buf] +
					     gImage.init_cmds[0].target_byte_offset,
				     uint32_t(gImage.init_cmds[0].num_bytes >> 2), 0, 0, 0, 0};
	}
	pushes[nPushes++] = {kRingVa + uint64_t(slot) * kSlotStride + kSlotPreambleOffset,
			     SWITCH_GPU_CDE_PREAMBLE_DWORDS, 0, 0, 0, 0};
	pushes[nPushes++] = {vas[gImage.convert_cmds[0].target_buf] +
				     gImage.convert_cmds[0].target_byte_offset,
			     uint32_t(gImage.convert_cmds[0].num_bytes >> 2), 0, 0, 0, 0};

	err = switch_gpu_chan_submit_try_enter(state.channel);
	if (err) {
		switch_gpu_present_tokens_drop(&state.tokens);
		switch_gpu_cde_ring_abort(&state.ring, slot);
		IOLockUnlock(state.lock);
		return err;
	}

	switch_gpu_backing_token own = {};
	switch_gpu_chan_next_token(state.channel, &own);
	switch_gpu_backing_retain(backing);
	state.active = true;
	state.hasPromise = hasPromise;
	state.slot = slot;
	state.seqno = uint32_t(own.value);
	state.mode = mode;
	state.targetContent = targetContent;
	state.display = display;
	__atomic_store_n(&state.owner, display, __ATOMIC_RELEASE);
	state.backing = backing;
	state.done = done;
	state.arg = arg;

	uint64_t deadline = 0;
	clock_interval_to_deadline(uint32_t(kDeadlineNs / 1000u), 1000u, &deadline);
	thread_call_enter_delayed(state.deadlineCall, deadline);

	if (!hasPromise)
		tgm_present_filter_attach_for(display, &own);

	uint32_t seqno = 0;
	err = switch_gpu_chan_exec_visibility(
		state.channel, pushes, nPushes, state.tokens.tokens, state.tokens.count, &seqno,
		nullptr,
		SWITCH_GPU_SUBMIT_VISIBILITY_EXPLICIT | SWITCH_GPU_SUBMIT_EXTERNAL_VISIBILITY);
	switch_gpu_chan_submit_leave();

	if (err) {
		if (!hasPromise)
			tgm_present_filter_detach_for(display);
		thread_call_cancel(state.deadlineCall);
		state.active = false;
		state.done = nullptr;
		state.arg = nullptr;
		state.display = nullptr;
		state.backing = nullptr;
		switch_gpu_present_tokens_drop(&state.tokens);
		switch_gpu_cde_ring_abort(&state.ring, slot);
		IOLockUnlock(state.lock);
		switch_gpu_backing_release(backing);
		return err;
	}

	switch_gpu_cde_ring_commit(&state.ring, slot, seqno);
	IOLockUnlock(state.lock);
	return 0;
}

extern "C" int tegra_gm20b_surface_cde_info(uint64_t pa, uint32_t width, uint32_t height,
					    uint32_t mode, struct switch_gpu_cde_info *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (!pa || !switch_gpu_cde_on())
		return -ENODEV;

	const uint32_t cdeMode = copyFlagsToMode(mode);
	if (!cdeMode)
		return -EINVAL;

	const uint32_t kind = tegra_gm20b_surface_kind(pa & ~0xfffULL);
	out->kind = kind;
	if (kind != SWITCH_GPU_KIND_C32_2CRA)
		return 0;
	out->compressed = 1;

	switch_gpu_backing *backing = switch_gpu_backing_find_pa(pa & ~0xfffULL);
	if (!backing)
		return -ENOENT;

	switch_gpu_backing_info binfo = {};
	switch_gpu_backing_describe(backing, &binfo);
	tgm_mem *mem = nullptr;
	if (switch_gpu_backing_tgm_mem_existing(backing, binfo.page_count, &mem) == 0 && mem) {
		uint32_t ctOffset = 0, ctLines = 0;
		uint64_t preSmmuBase = 0;
		bool contiguous = false;
		if (tgm_mem_comptags(mem, &ctOffset, &ctLines, &preSmmuBase, &contiguous) == 0 &&
		    contiguous && ctLines && preSmmuBase)
			out->contiguous = 1;
	}

	const uint64_t zbc = __atomic_load_n(&backing->cde_zbc_packed, __ATOMIC_ACQUIRE);
	const uint8_t zbcState = uint8_t(zbc >> 32);
	const bool claimed = switch_gpu_backing_enter(backing);
	out->multi_zbc = zbcState == TegraGM20BZbcStateMulti ? 1u : 0u;
	out->zbc_color = zbcState == TegraGM20BZbcStateSingle ? uint32_t(zbc) : 0u;
	out->valid_mode = modeToCopyFlags(backing->cde_valid_mode);
	out->valid_content = backing->cde_valid_content;
	out->content = backing->content;
	out->promised = switch_gpu_backing_promise_pending_locked(backing) ? 1u : 0u;
	switch_gpu_backing_leave(backing, claimed);

	if (out->contiguous && !out->multi_zbc) {
		const uint32_t needBytes = switch_gpu_cde_compbits_bytes(width, height, cdeMode);
		if (needBytes && needBytes <= kDstSlotSpan) {
			uint64_t cpa = 0;
			uint32_t cpages = 0;
			if (ensureBackingCompbits(backing, needBytes, &cpa, &cpages) == 0) {
				out->compbits_pa = cpa;
				out->compbits_pages = cpages;
			}
		}
	}

	switch_gpu_backing_release(backing);
	return 0;
}

extern "C" uint64_t switch_gpu_cde_apply_zbc(struct switch_gpu_backing *backing, uint8_t zbcState,
					     uint8_t flags, uint32_t color)
{
	if (flags & TegraGM20BZbcEntryReset) {
		const uint64_t next = (uint64_t(zbcState) << 32) |
				      (zbcState == TegraGM20BZbcStateSingle ? uint64_t(color) : 0ULL);
		return __atomic_exchange_n(&backing->cde_zbc_packed, next, __ATOMIC_ACQ_REL);
	}
	uint64_t cur = __atomic_load_n(&backing->cde_zbc_packed, __ATOMIC_ACQUIRE);
	for (;;) {
		uint64_t next = cur;
		const uint8_t curState = uint8_t(cur >> 32);
		const uint32_t curColor = uint32_t(cur);
		if (zbcState == TegraGM20BZbcStateMulti) {
			next = uint64_t(TegraGM20BZbcStateMulti) << 32;
		} else if (zbcState == TegraGM20BZbcStateSingle) {
			if (curState == TegraGM20BZbcStateNone)
				next = (uint64_t(TegraGM20BZbcStateSingle) << 32) | color;
			else if (curState == TegraGM20BZbcStateSingle && curColor != color)
				next = uint64_t(TegraGM20BZbcStateMulti) << 32;
		}
		if (next == cur)
			return cur;
		if (__atomic_compare_exchange_n(&backing->cde_zbc_packed, &cur, next, true,
						__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return cur;
	}
}

extern "C" void switch_gpu_cde_store_zbc(struct switch_gpu_backing *backing, uint64_t value)
{
	__atomic_store_n(&backing->cde_zbc_packed, value, __ATOMIC_RELEASE);
}

extern "C" bool switch_gpu_cde_mark_untracked_write(struct switch_gpu_backing *backing,
						    uint64_t *prev)
{
	if (!backing || !backing->pages || !backing->pages->count ||
	    tegra_gm20b_surface_kind(backing->pages->addresses[0]) != SWITCH_GPU_KIND_C32_2CRA)
		return false;
	*prev = __atomic_exchange_n(&backing->cde_zbc_packed,
				    uint64_t(TegraGM20BZbcStateMulti) << 32, __ATOMIC_ACQ_REL);
	return true;
}
