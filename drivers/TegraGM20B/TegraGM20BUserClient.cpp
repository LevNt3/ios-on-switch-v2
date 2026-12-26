// SPDX-License-Identifier: MIT
// AGXDeviceUserClient: one connection = one GPU address space, implementing scratchpad/gpu/CONTRACT.md v1 over the wire
// records of TegraGM20BABI.h. Transport modelled on drivers/NativeAdreno/NativeAdrenoPublish.cpp: Apple user-client
// class name (sandbox profiles admit it), one open type, struct-in/struct-out methods with exact sizes, the same
// methods tunnelled through any admitted selector, and clientMemoryForType views cached per token so
// IOConnectUnmapMemory64 finds the same descriptor. GPU work goes through gpu_*.c (TegraGM20BGpu.h). Fence waits sleep
// until the GPU's nonstall interrupt wakes them; a fence found complete without that wake panics (no polled mode), and
// so does one that never completes.
#include <IOKit/IOKitKeys.h>
#include "TegraGM20BUserClientInternal.h"
#include "SwitchGpuChannelEpoch.h"
#include "SwitchGpuConnectionQuota.h"
#include "SwitchGpuShaderCompiler.h"
#include "TegraGM20BCdeABI.h"
#include "TegraGM20BCompilerABI.h"
#include "TegraGM20BSchedABI.h"
#include "TegraGM20BVolatileABI.h"
#include "TegraGM20BZcullABI.h"

namespace
{
// Connections system-wide: 16, or 64 with every process on the GPU (gpu_internal.h TGM_FENCE_USER_PAGES: one fence page each).
constexpr uint32_t kMaxConnections = 16, kMaxConnectionsAll = 64;
static_assert(kMaxConnectionsAll <= SwitchGpuConnectionQuota::kTasks, "an entry per connection");
IOLock *gConnectionLock;
SwitchGpuConnectionQuota gConnections;  // under gConnectionLock

IOLock *connectionLock()
{
	if (IOLock *lock = __atomic_load_n(&gConnectionLock, __ATOMIC_ACQUIRE))
		return lock;
	IOLock *made = IOLockAlloc();
	IOLock *none = nullptr;
	if (made && !__atomic_compare_exchange_n(&gConnectionLock, &none, made, false,
						 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLockFree(made);
		return none;
	}
	return made;
}

bool takeConnection(task_t task, int pid)
{
	const bool critical = switch_gpu_task_entitled(task, kSwitchGpuUiCriticalEntitlement);
	IOLock *lock = connectionLock();
	if (!lock)
		return false;
	IOLockLock(lock);
	const bool taken = gConnections.take(
		pid, critical, tgm_all_clients() ? kMaxConnectionsAll : kMaxConnections);
	IOLockUnlock(lock);
	return taken;
}

void giveConnection(int pid)
{
	IOLock *lock = __atomic_load_n(&gConnectionLock, __ATOMIC_ACQUIRE);
	IOLockLock(lock);
	gConnections.give(pid);
	IOLockUnlock(lock);
}

// A cached BO's view up to this size is mapped into its task with every page entered at once (kIOMapPrefault: one
// vm_map_enter_mem_object_prefault over the wired page list), not one page fault per 4 KiB page as the task first touches
// it. NVK fills such BOs (64 KiB command, upload and stream memory; small descriptor and query pools); larger ones (the
// runtime's pooled blocks, mapped whole and touched only where it places CPU-visible resources) keep lazy faults.
constexpr uint64_t kPrefaultMaxBytes = 256ULL << 10;
}  // namespace

extern "C" bool tegra_gm20b_set_app_gpu_role(int pid, uint32_t role)
{
	IOLock *lock = __atomic_load_n(&gConnectionLock, __ATOMIC_ACQUIRE);
	if (!lock)
		return false;
	IOLockLock(lock);
	const bool ok = gConnections.setRole(pid, role);
	IOLockUnlock(lock);
	if (ok)
		__atomic_fetch_add(&tgm_uc::appRoleGen, 1u, __ATOMIC_RELEASE);
	return ok;
}

extern "C" bool tegra_gm20b_get_app_gpu_role(int pid, uint32_t *role)
{
	IOLock *lock = __atomic_load_n(&gConnectionLock, __ATOMIC_ACQUIRE);
	if (!lock)
		return false;
	IOLockLock(lock);
	const bool ok = gConnections.getRole(pid, role);
	IOLockUnlock(lock);
	return ok;
}

namespace tgm_uc
{
uint32_t appRoleGen = 1;

IOOptionBits boMapOptions(bool coherent, bool system, bool fullView, bool readOnly, uint64_t bytes)
{
	IOOptionBits opts = coherent ? kIOMapWriteCombineCache : kIOMapDefaultCache;
	if (readOnly)
		opts |= kIOMapReadOnly;
	if (fullView && !system && bytes <= kPrefaultMaxBytes)
		opts |= kIOMapPrefault;
	return opts;
}
}  // namespace tgm_uc

OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

#include "SwitchGpuClientRetirement.h"

	bool AGXDeviceUserClient::setUp(task_t task)
{
	static int32_t gNextZbcOwner;
	task_ = task;
	proc_selfname(owner_, sizeof(owner_));
	ownerPid_ = proc_selfpid();
	int32_t zbcId = __atomic_add_fetch(&gNextZbcOwner, 1, __ATOMIC_RELAXED);
	if (zbcId <= 0)
		zbcId = __atomic_add_fetch(&gNextZbcOwner, 1, __ATOMIC_RELAXED);
	zbcOwnerId_ = zbcId > 0 ? zbcId : 1;
	roleGen_ = __atomic_load_n(&tgm_uc::appRoleGen, __ATOMIC_ACQUIRE);
	backgroundRole_ =
		clientHasPrivilege(task, kIOClientPrivilegeForeground) != kIOReturnSuccess;
	applyLevel();

	lock_ = IOLockAlloc();
	unmapLock_ = IOLockAlloc();
	if (!lock_ || !unmapLock_ || !methods_.initialize() || !events_.initialize() ||
	    !resources_.initialize())
		return false;
	// IOKit's default locking takes this connection's read lock around every method (callExternalMethod) and its write
	// lock around the map calls; methods_ stands in. is_io_service_open_extended reads the key once this returns.
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
	for (auto &submitLock : submitLocks_)
		if (!(submitLock = IOLockAlloc()))
			return false;
	for (auto &channel : eventChannels_)
		if (!channel.initialize())
			return false;
	retireCall_ = thread_call_allocate_with_options(
		retirementWork, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	wakeCall_ = thread_call_allocate_with_options(wakeWork, this, THREAD_CALL_PRIORITY_KERNEL,
						      THREAD_CALL_OPTIONS_ONCE);
	releaseCall_ = thread_call_allocate_with_options(
		releaseWork, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	chanRetireCall_ = thread_call_allocate_with_options(
		chanRetireWork, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	if (!retireCall_ || !wakeCall_ || !releaseCall_ || !chanRetireCall_)
		return false;
	if (tgm_vm_new(&vm_))
		return false;
	tgm_vm_claim_connection(vm_, this);
	// fence page: pool memory (write-combined), GPU-mapped in the kernel range, read-only to the client
	if (tgm_fence_page_get(&fence_va_, &fence_pa_) ||
	    tgm_mem_new(vm_, &fence_pa_, 1, &fence_mem_) ||
	    tgm_vm_kmap(vm_, fence_mem_, 4096, &fence_gpu_))
		return false;
	events_.attachWords(fence_va_, fence_gpu_, tgm_fence_offset(fence_va_),
			    switch_gpu_fence_hold, switch_gpu_fence_put);
	// the whole fence slot (gpu_internal.h TGM_FENCE_SLOT): one VM page
	IOAddressRange range = {fence_pa_, static_cast<IOByteCount>(PAGE_SIZE)};
	fence_view_ = IOMemoryDescriptor::withAddressRanges(
		&range, 1,
		static_cast<IOOptionBits>(kIODirectionIn) |
			static_cast<IOOptionBits>(kIOMemoryTypePhysical64) | kPoolCacheMode,
		TASK_NULL);
	return fence_view_ != nullptr;
}

IOReturn AGXDeviceUserClient::clientClose()
{
	IOLockLock(lock_);
	methods_.close(lock_);
	IOLockUnlock(lock_);
	switch_gpu_compiler_close(this);
	drainResources();
	if (zbcOwnerId_) {
		tgm_zbc_release_owner(zbcOwnerId_);
		zbcOwnerId_ = 0;
	}
	switch_gpu_channel_epoch_move();
	terminate();
	return kIOReturnSuccess;
}

void AGXDeviceUserClient::free()
{
	if (lock_) {
		drainResources();
		drainCpuLeaseSlab();
		if (retireCall_)
			thread_call_free(retireCall_);
		if (wakeCall_)
			thread_call_free(wakeCall_);
		if (releaseCall_)
			thread_call_free(releaseCall_);
		if (chanRetireCall_)
			thread_call_free(chanRetireCall_);
		if (binds_)
			IODelete(binds_, Binding, cap_binds_);
		for (auto &job : channelJobs_)
			freeJob(job);
		boIndex_.destroy();
		tokenIndex_.destroy();
		bindTable_.destroy();
		for (auto &submitLock : submitLocks_)
			if (submitLock)
				IOLockFree(submitLock);
		if (fence_view_)
			fence_view_->release();
		switch_gpu_pack_client_unmap_gpu(vm_, &packClient_);
		tgm_mem_del(&fence_mem_);
		tgm_vm_del(&vm_);
		tgm_fence_page_put(fence_va_);
		for (auto &channel : eventChannels_)
			channel.destroy();
		events_.destroy();
		resources_.destroy();
		IOLockFree(lock_);
		lock_ = nullptr;
	}
	if (unmapLock_) {
		IOLockFree(unmapLock_);
		unmapLock_ = nullptr;
	}
#if defined(SWITCH_GPU_FAULT_HISTORY) && SWITCH_GPU_FAULT_HISTORY
	for (tgm_bind_history *&history : bindHistory_)
		if (history)
			IOFree(history, sizeof(*history));
#endif
	methods_.destroy();
	if (counted_)
		giveConnection(ownerPid_);
	IOUserClient::free();
}

AGXDeviceUserClient::Bo *AGXDeviceUserClient::findAddress(uint64_t address, uint64_t bytes)
{
	const auto *binding = switch_gpu_binding_find(binds_, nbinds_, address, bytes);
	return binding ? binding->bo : nullptr;
}

AGXDeviceUserClient::Bo *AGXDeviceUserClient::findToken(uint32_t token)
{
	return token ? tokenIndex_.find(token) : nullptr;
}

void AGXDeviceUserClient::releaseBo(Bo *bo)
{
	if (!bo->ownsMem)
		bo->mem = nullptr;
	tgm_mem_del(&bo->mem);
#if TGM_STATS
	if (bo->pool_va && bo->handle) {
		if (bo->compositorPool) {
			tgm_stats_compositor_pool(-static_cast<int64_t>(bo->bytes));
		} else {
			__atomic_sub_fetch(&gClientPoolBytes, bo->bytes, __ATOMIC_RELAXED);
		}
	}
#endif
	if (bo->chunked) {
#if TGM_STATS
		if (bo->handle) {
			__atomic_sub_fetch(&gCompressibleBytes, bo->bytes, __ATOMIC_RELAXED);
			__atomic_sub_fetch(&gCompressibles, 1, __ATOMIC_RELAXED);
		}
#endif
		if (!bo->backing)
			tgm_pool_free_chunks(bo->pas, bo->npages);
	}
	if (bo->smmuCompressible && bo->handle) {
		__atomic_sub_fetch(&gSmmuCompressibleBytes, bo->bytes, __ATOMIC_RELAXED);
#if TGM_STATS
		__atomic_sub_fetch(&gSmmuCompressibles, 1, __ATOMIC_RELAXED);
#endif
	}
	// A pool BO's view and pages go to the thread call (releaseOrphans: releasing the view can wait for an import on
	// another connection), which keeps the pages while a task still maps the view. Cached and system BOs need no such
	// care: their mappings hold the buffer itself, and releasing one waits for nothing.
	PoolOrphan *orphan = nullptr;
#if TGM_STATS
	if (bo->system && bo->handle && !bo->parkReclaimed) {
		__atomic_sub_fetch(&gSystemCoherent, 1, __ATOMIC_RELAXED);
		__atomic_sub_fetch(&gSystemCoherentBytes, bo->bytes, __ATOMIC_RELAXED);
	}
#endif
	if (bo->pool_va && bo->view)
		orphan = IONew(PoolOrphan, 1);
	if (orphan) {
		*orphan = {nullptr, bo->view, bo->pool_va, bo->pool_pa, bo->bytes, bo->handle != 0};
#if TGM_STATS
		__atomic_add_fetch(&gOrphanBytes, bo->bytes, __ATOMIC_RELAXED);
		__atomic_add_fetch(&gOrphans, 1, __ATOMIC_RELAXED);
#endif
		pushOrphan(orphan);
		scheduleOrphanRelease();
	} else {
		if (bo->view)
			bo->view->release();
		// a pool BO's pages are zeroed off this thread and go back clean; a cached or system BO no task maps any more
		// goes to the spares of its kind as it is (CE-zeroed before reuse, or given back to the VM)
		if (bo->pool_va &&
		    !(bo->handle && poolZeroLater(bo->pool_va, bo->pool_pa, bo->bytes)))
			tgm_pool_free(bo->pool_va, bo->bytes, bo->pool_pa);
	}
	if (bo->buffer.memory && bo->handle && !(bo->flags & TegraGM20BBoContiguous) &&
	    spareKeep(bo->buffer, bo->pas, static_cast<uint64_t>(bo->backing_pages) << 12,
		      bo->system ? SWITCH_GPU_SPARE_WC : SWITCH_GPU_SPARE_CACHED,
		      bo->cachedMapping)) {
		bo->buffer = {};
		bo->pas = nullptr;
		bo->cachedMapping = nullptr;
	}
	switch_gpu_cached_mapping_drop(&bo->cachedMapping);
	switch_gpu_cached_buffer_free(&bo->buffer);
	if (bo->wired) {
		if (bo->handle) {
			tgm_stats_import(-static_cast<int64_t>(bo->bytes), bo->pas[0]);
		}
		tgm_coherency_put(bo->coh);
		if (bo->wiring) {
			sharedWiringPut(bo->wiring);
			bo->pas = nullptr;
		} else {
			bo->wired->complete();
			bo->wired->release();
		}
	}
	if (bo->nativeView) {
		switch_native_surface_gpu_release(bo->nativeView);
		IODelete(bo->nativeView, switch_gpu_native_surface_view, 1);
		bo->pas = nullptr;
	}
	if (bo->pas)
		IODelete(bo->pas, uint64_t, bo->backing_pages);
	switch_gpu_backing_release(bo->backing);
	switch_gpu_backing_release(bo->parkedBacking);
	if (bo->reclaimPayload)
		IODelete(bo->reclaimPayload, ReclaimedBacking, 1);
	OSSafeReleaseNULL(bo->surface);
	IODelete(bo, Bo, 1);
}

// Sleeps without the connection lock (a waiter must not block submitters), so the channel can be destroyed meanwhile:
// it is looked up again, under the lock, before every look at it but one: a wake is first checked against the fence
// page alone (SwitchGpuFenceRecord.h), as the channel the wait began on.
IOReturn AGXDeviceUserClient::waitFence(const TegraGM20BAbiWaitFence *in)
{
	if (!in->channel || in->channel > kMaxChannels)
		return kIOReturnBadArgument;
	const uint64_t limit_ns = in->timeout_ns == UINT64_MAX ? 10000000000ULL : in->timeout_ns;
	uint64_t start = nowNs();
	uint64_t deadline = limit_ns > UINT64_MAX - start ? UINT64_MAX : start + limit_ns;
	const volatile uint32_t *record = fence_va_ + static_cast<size_t>(in->channel - 1) * 16;
	uint64_t waitedOn = 0;
	uint32_t waiter = 0;
	uint32_t seq = 0;
	bool woken = false;
	for (bool slept = false;; slept = true) {
		const uint32_t sleptOn = waiter;
		IOReturn ret = kIOReturnNotReady;
		uint64_t eventGeneration = 0;
		if (tgm_shutting_down())
			return kIOReturnAborted;
		if (woken && waitedOn && switch_gpu_fence_passed(record, in->seqno, waitedOn)) {
			eventGeneration = eventChannels_[in->channel - 1].generation();
			if (switch_gpu_fence_identity(record) == waitedOn)
				ret = kIOReturnSuccess;
		}
		if (ret != kIOReturnSuccess) {
			IOLockLock(lock_);
			tgm_chan *chan = chans_[in->channel - 1];
			if (chan) {
				waiter = tgm_chan_waiter(chan);
				seq = tgm_waiter_seq(waiter);
				tgm_chan_want(chan, in->seqno);
				waitedOn = switch_gpu_chan_identity(chan);
			}
			const uint64_t now = nowNs();
			if (!chan) {
				ret = slept ? kIOReturnNotResponding : kIOReturnBadArgument;
			} else if (tgm_shutting_down()) {
				ret = kIOReturnAborted;
			} else if (tgm_chan_error(chan)) {
				ret = kIOReturnNotResponding;
			} else if (static_cast<int32_t>(tgm_chan_completed(chan) - in->seqno) >=
				   0) {
				ret = kIOReturnSuccess;
				eventGeneration = eventChannels_[in->channel - 1].generation();
			} else if (in->timeout_ns == UINT64_MAX && now - start >= limit_ns) {
				// CONTRACT: UINT64_MAX means 10 s; then what the GPU is stuck on is killed (this channel's error
				// ends the wait) and the wait goes on
				if (!tgm_railed() && !tgm_shutting_down()) {
					hangHolder_ = current_thread();
					tgm_chan_stalled(chan, "fence wait", in->seqno,
							 now - start);
					hangHolder_ = nullptr;
				}
				start = now;
				deadline = now + limit_ns;
			} else if (!limit_ns || now - start >= limit_ns) {
				if (limit_ns && !tgm_railed() && !tgm_shutting_down()) {
					hangHolder_ = current_thread();
					tgm_chan_check_progress(chan, "fence wait", in->seqno);
					hangHolder_ = nullptr;
				}
				ret = kIOReturnTimeout;
			}
			IOLockUnlock(lock_);
		}
		if (slept) {
			tgm_stats_wait(sleptOn, static_cast<int>(woken),
				       static_cast<int>(ret == kIOReturnSuccess));
		}
		if (ret == kIOReturnSuccess) {
			const int semantic = eventChannels_[in->channel - 1].wait(
				in->seqno, deadline, eventGeneration);
			return semantic > 0       ? kIOReturnSuccess
			       : semantic == -110 ? kIOReturnTimeout
			       : semantic == -19  ? kIOReturnNotResponding
						  : kIOReturnAborted;
		}
		if (ret != kIOReturnNotReady)
			return ret;
		woken = (tgm_waiter_idle(waiter, seq, deadline) != 0);
		if (!woken) {
			IOLockLock(lock_);
			tgm_chan *chan = chans_[in->channel - 1];
			const bool unwoken = (chan != nullptr) && tgm_chan_waiter(chan) == waiter &&
					     tgm_chan_announced(chan, in->seqno);
			IOLockUnlock(lock_);
			if (unwoken && !tgm_railed() && !tgm_shutting_down())
				tgm_waiter_unwoken(waiter, seq, in->seqno);
		}
	}
}

IOReturn AGXDeviceUserClient::getStatus(const TegraGM20BAbiChannel *in, TegraGM20BAbiStatus *out)
{
	if (!in->channel || in->channel > kMaxChannels || !chans_[in->channel - 1])
		return kIOReturnBadArgument;
	tgm_chan *chan = chans_[in->channel - 1];
	bzero(out, sizeof(*out));
	out->completed = tgm_chan_completed(chan);
	out->submitted = tgm_chan_submitted(chan);
	out->error = tgm_chan_error(chan);
	out->fault_va = tgm_chan_fault_va(chan);
	return kIOReturnSuccess;
}

// CPU mappings (methods 12, 13): what io_connect_map_memory_into_task and io_connect_unmap_memory_from_task do for a
// task mapping its own connection's memory (IOUserClient::mapClientMemory64 over clientMemoryForType, the same options,
// the map kept until unmapped or the connection closes), reached through io_connect_method, which WebKit's GPU process
// profile admits where it refuses those two MIG routines (21H461 syscall-mig list). The same kernel work as
// IOConnectMapMemory64: nothing is slower.
IOReturn AGXDeviceUserClient::resolveMapTokenLocked(uint32_t token, bool holdMapRef,
						    IOOptionBits *options,
						    IOMemoryDescriptor **memory, uint64_t *boHandle)
{
	if (submitGate_.closed())
		return kIOReturnNotOpen;
	if (token == kFenceToken && fence_view_) {
		fence_view_->retain();
		*memory = fence_view_;
		*options = kIOMapAnywhere | kIOMapReadOnly | kIOMapWriteCombineCache;
		return kIOReturnSuccess;
	}
	Bo *bo = findToken(token);
	if (bo && bo->view && bo->parkState == SwitchGpuParkState::Live) {
		if (holdMapRef) {
			++bo->mappingRefs;
			if (boHandle)
				*boHandle = bo->handle;
		}
		bo->view->retain();
		*memory = bo->view;
		const bool isBuffer = bo->buffer.memory != nullptr;
		const bool prefault = isBuffer && bo->view == bo->buffer.memory;
		*options = kIOMapAnywhere | (isBuffer ? kIOMapUnique : 0u) |
			   boMapOptions((bo->flags & TegraGM20BBoCoherent) != 0u, bo->system,
					prefault, false, bo->bytes);
		if (*options & kIOMapPrefault)
			tgm_stats_prefault(bo->bytes);
		return kIOReturnSuccess;
	}
	return (bo && bo->parkState != SwitchGpuParkState::Live) ? kIOReturnNotReady
								 : kIOReturnBadArgument;
}

IOReturn AGXDeviceUserClient::mapToken(const TegraGM20BAbiMap *in, TegraGM20BAbiMapReply *out)
{
	const uint32_t known = TegraGM20BMapReadOnly | TegraGM20BMapFixed;
	const bool fixed = (in->flags & TegraGM20BMapFixed) != 0u;
	if (!in->token || (in->flags & ~known) || fixed != (in->address != 0))
		return kIOReturnBadArgument;
	if (current_task() != task_)
		return kIOReturnNotPermitted;  // only the opener maps its connection's memory, into itself
	Mapping *mapping = IONew(Mapping, 1);
	if (!mapping)
		return kIOReturnNoMemory;
	uint64_t boHandle = 0;
	IOOptionBits descOptions = 0;
	IOMemoryDescriptor *desc = nullptr;
	IOReturn memRet = kIOReturnBadArgument;
#if TGM_DEBUG_PROBES
	if (IOMemoryDescriptor *readback = tgm_readback_memory(this, in->token)) {
		desc = readback;
		descOptions = kIOMapAnywhere | kIOMapDefaultCache;
		memRet = kIOReturnSuccess;
	}
#endif
	if (!desc && in->token == TegraGM20BCompilerStoreToken) {
		memRet = switch_gpu_compiler_store(&descOptions, &desc);
	} else if (!desc) {
		IOLockLock(lock_);
		memRet = resolveMapTokenLocked(in->token, true, &descOptions, &desc, &boHandle);
		IOLockUnlock(lock_);
	}
	if (memRet != kIOReturnSuccess || !desc) {
		IODelete(mapping, Mapping, 1);
		return memRet != kIOReturnSuccess ? memRet : kIOReturnBadArgument;
	}
	const auto dropMapRef = [&]() {
		if (!boHandle)
			return;
		IOLockLock(lock_);
		if (Bo *still = findBo(boHandle))
			--still->mappingRefs;
		IOLockUnlock(lock_);
	};
	bool readOnly = (in->flags & TegraGM20BMapReadOnly) != 0u ||
			(descOptions & kIOMapReadOnly) != 0u || in->token == kFenceToken;
	IOOptionBits opts = descOptions;
	if (readOnly)
		opts |= kIOMapReadOnly;
	IOMemoryMap *map = nullptr;
	IOReturn mapRet = kIOReturnSuccess;
	if (fixed) {
		mapRet = switch_iokit_map_fixed(desc, task_, in->address, opts, &map);
	} else {
		map = desc->createMappingInTask(task_, 0, opts, 0, 0);
		if (!map)
			mapRet = kIOReturnBadArgument;
	}
	desc->release();
	if (mapRet != kIOReturnSuccess || !map) {
		dropMapRef();
		IODelete(mapping, Mapping, 1);
		return mapRet != kIOReturnSuccess ? mapRet : kIOReturnBadArgument;
	}
	out->address = map->getAddress();
	out->bytes = map->getSize();
	IOLockLock(lock_);
	if (boHandle) {
		if (Bo *still = findBo(boHandle))
			--still->mappingRefs;
	}
	if (submitGate_.closed()) {
		IOLockUnlock(lock_);
		if (fixed) {
			switch_iokit_unmap_overwrite(task_, map, out->address, out->bytes);
		} else {
			map->unmap();
			map->release();
		}
		IODelete(mapping, Mapping, 1);
		return kIOReturnNotOpen;
	}
	*mapping = {maps_, map, in->token, out->address, out->bytes, fixed, readOnly, false};
	maps_ = mapping;
	IOLockUnlock(lock_);
	return kIOReturnSuccess;
}

// IOKit hands a second Map of the same token (no kIOMapUnique) the first one's IOMemoryMap, retained: every channel's Map of
// the connection's one fence page, which NVK and the driver share, is the same map. Unmap drops this caller's reference and
// tears the map down only when no other Map holds it, or one channel's teardown unmaps every other channel's fence word.
IOReturn AGXDeviceUserClient::unmapToken(const TegraGM20BAbiUnmap *in)
{
	Mapping *found = nullptr;
	bool shared = false;
	IOLockLock(lock_);
	for (Mapping **p = &maps_; *p; p = &(*p)->next) {
		if (!(*p)->parked && (*p)->token == in->token && (*p)->address == in->address) {
			found = *p;
			*p = found->next;
			break;
		}
	}
	for (const Mapping *m = maps_; found && m && !shared; m = m->next)
		shared = !m->parked && m->map == found->map;
	IOLockUnlock(lock_);
	if (!found)
		return kIOReturnBadArgument;
	if (found->overwrite) {
		switch_iokit_unmap_overwrite(task_, found->map, found->address, found->bytes);
	} else {
		if (!shared)
			found->map->unmap();
		found->map->release();
	}
	IODelete(found, Mapping, 1);
	// A freed pool BO's pages wait for its last mapping (a client unmaps after its BoFree): release them now.
	if (__atomic_load_n(&gPoolOrphans, __ATOMIC_ACQUIRE))
		scheduleOrphanRelease();
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::packImageMap(const TegraGM20BAbiPackImageMap *in,
					   TegraGM20BAbiPackImageMapReply *out)
{
	*out = {};
	const bool wireCpuOnly = (in->flags == TegraGM20BPackMapWireCpuOnly);
	uint64_t expectedWireBytes = 0;
	if ((in->flags != 0 && !wireCpuOnly) || (wireCpuOnly && !in->cpu_range_count) ||
	    !switch_gpu_pack_validate_cpu_ranges(in->cpu_ranges, in->cpu_range_count, PAGE_SIZE,
						 &expectedWireBytes))
		return kIOReturnBadArgument;
	if (current_task() != task_)
		return kIOReturnNotPermitted;

	IOLockLock(lock_);
	if (submitGate_.closed()) {
		IOLockUnlock(lock_);
		return kIOReturnNotOpen;
	}
	if (wireCpuOnly) {
		if (!packClient_.gpuMapping) {
			IOLockUnlock(lock_);
			return kIOReturnNotReady;
		}
		if (packClient_.cpuWiredCount) {
			IOLockUnlock(lock_);
			return kIOReturnExclusiveAccess;
		}
	} else if (packClient_.gpuMapping) {
		IOLockUnlock(lock_);
		return kIOReturnExclusiveAccess;
	}
	const bool knownCompositor = critical_;
	const bool checkEntitlement = !knownCompositor && !entitlementsRead_ && in->cpu_range_count;
	IOLockUnlock(lock_);

	if (in->cpu_range_count && !knownCompositor &&
	    (!checkEntitlement ||
	     !switch_gpu_task_entitled(task_, kSwitchGpuUiCriticalEntitlement)))
		return kIOReturnNotPermitted;

	const auto stagePackCpu = [&](SwitchGpuPackClient &staged, uint64_t &wiredBytes) {
		const IOReturn wireRet = switch_gpu_pack_client_wire_cpu(
			task_, in->cpu_ranges, in->cpu_range_count, staged.cpuWired, &wiredBytes);
		if (wireRet != kIOReturnSuccess) {
			switch_gpu_pack_client_release_cpu(&staged);
			return wireRet;
		}
		staged.cpuWiredCount = in->cpu_range_count;
		staged.cpuWiredBytes = wiredBytes;
		return kIOReturnSuccess;
	};
	const auto commitPackCpu = [&](SwitchGpuPackClient &staged) {
		packClient_.cpuWiredCount = staged.cpuWiredCount;
		packClient_.cpuWiredBytes = staged.cpuWiredBytes;
		for (uint32_t i = 0; i < staged.cpuWiredCount; ++i)
			packClient_.cpuWired[i] = staged.cpuWired[i];
		staged = {};
	};

	if (wireCpuOnly) {
		SwitchGpuPackClient staged = {};
		uint64_t wiredBytes = 0;
		const IOReturn wireRet = stagePackCpu(staged, wiredBytes);
		if (wireRet != kIOReturnSuccess)
			return wireRet;

		uint64_t gpuBytes = 0;
		IOLockLock(lock_);
		IOReturn ret = kIOReturnSuccess;
		if (submitGate_.closed()) {
			ret = kIOReturnNotOpen;
		} else if (!packClient_.gpuMapping) {
			ret = kIOReturnNotReady;
		} else if (packClient_.cpuWiredCount) {
			ret = kIOReturnExclusiveAccess;
		} else {
			gpuBytes = packClient_.gpuBytes;
			commitPackCpu(staged);
		}
		IOLockUnlock(lock_);

		if (ret != kIOReturnSuccess) {
			switch_gpu_pack_client_release_cpu(&staged);
			return ret;
		}
		out->status = TegraGM20BPackStatusReady;
		out->gpu_va = TGM_PACK_WINDOW_VA;
		out->cpu_address = 0;
		out->tier0_heap_bytes = gpuBytes;
		out->cpu_wired_bytes = wiredBytes;
		return kIOReturnSuccess;
	}

	SwitchGpuPackImageView view = {};
	uint64_t waitedNs = 0;
	const IOReturn acquireRet = switch_gpu_pack_image_acquire(owner_, &view, &waitedNs);
	if (acquireRet != kIOReturnSuccess)
		return acquireRet;
	if (!view.ready) {
		out->status = TegraGM20BPackStatusRefused;
		out->waited_ns = waitedNs;
		return kIOReturnSuccess;
	}

	SwitchGpuPackClient staged = {};
	uint64_t wiredBytes = 0;
	if (in->cpu_range_count) {
		const IOReturn wireRet = stagePackCpu(staged, wiredBytes);
		if (wireRet != kIOReturnSuccess)
			return wireRet;
	}

	IOLockLock(lock_);
	IOReturn ret = kIOReturnSuccess;
	if (submitGate_.closed()) {
		ret = kIOReturnNotOpen;
	} else if (packClient_.gpuMapping) {
		ret = kIOReturnExclusiveAccess;
	} else {
		const uint64_t packEnd = TGM_PACK_WINDOW_VA + view.tier0HeapBytes;
		for (uint32_t i = 0; i < nbinds_; ++i) {
			if (binds_[i].va < packEnd &&
			    TGM_PACK_WINDOW_VA < binds_[i].va + binds_[i].range) {
				ret = kIOReturnBadArgument;
				break;
			}
		}
		if (ret == kIOReturnSuccess && workQueued(TGM_PACK_WINDOW_VA, view.tier0HeapBytes))
			ret = kIOReturnBusy;
		if (ret == kIOReturnSuccess) {
			takeRetiredOverlaps(TGM_PACK_WINDOW_VA, view.tier0HeapBytes);
			switch_gpu_mapping *gpuMapping = nullptr;
			const uint64_t bytes = view.tier0HeapBytes;
			const int mapErr = switch_gpu_vm_map_volatile(
				vm_, TGM_PACK_WINDOW_VA, bytes, view.mem, 0, 0, 1, 0, &gpuMapping);
			if (mapErr != 0) {
				ret = ioreturn(mapErr);
			} else {
				__atomic_store_n(&packClient_.gpuMapping, gpuMapping,
						 __ATOMIC_RELEASE);
				packClient_.gpuBytes = view.tier0HeapBytes;
				commitPackCpu(staged);
			}
		}
	}
	IOLockUnlock(lock_);

	if (ret != kIOReturnSuccess) {
		switch_gpu_pack_client_release_cpu(&staged);
		return ret;
	}
	out->status = TegraGM20BPackStatusReady;
	out->gpu_va = TGM_PACK_WINDOW_VA;
	// Do not map view.cpuMemory into task_: XNU charges kernel IOBufferMemoryDescriptor
	// mappings in full to the client's iokit_mapped phys_footprint. Clients already read
	// pack.bin via their own read-only file mmap (external pager, zero footprint).
	out->cpu_address = 0;
	out->tier0_heap_bytes = view.tier0HeapBytes;
	out->heap_bytes = view.heapBytes;
	out->stack = view.stack;
	out->cpu_wired_bytes = wiredBytes;
	out->waited_ns = waitedNs;
	return kIOReturnSuccess;
}

// Every mapping method 12 made, unmapped (close and free: the task's mappings go with its connection).
void AGXDeviceUserClient::releaseMappings()
{
	IOLockLock(lock_);
	Mapping *list = maps_;
	maps_ = nullptr;
	SwitchGpuPackClient packCpu = {};
	packCpu.cpuWiredCount = packClient_.cpuWiredCount;
	packCpu.cpuWiredBytes = packClient_.cpuWiredBytes;
	for (uint32_t i = 0; i < packCpu.cpuWiredCount; ++i) {
		packCpu.cpuWired[i] = packClient_.cpuWired[i];
		packClient_.cpuWired[i] = nullptr;
	}
	packClient_.cpuWiredCount = 0;
	packClient_.cpuWiredBytes = 0;
	IOLockUnlock(lock_);
	switch_gpu_pack_client_release_cpu(&packCpu);
	while (list) {
		Mapping *next = list->next;
		if (!list->parked && list->map) {
			if (list->overwrite) {
				switch_iokit_unmap_overwrite(task_, list->map, list->address,
							     list->bytes);
			} else {
				list->map->unmap();
				list->map->release();
			}
		}
		IODelete(list, Mapping, 1);
		list = next;
	}
	if (__atomic_load_n(&gPoolOrphans, __ATOMIC_ACQUIRE))
		scheduleOrphanRelease();
}

extern "C" uint32_t switch_gpu_info_flags(void)
{
	tgm_info info;
	tgm_get_info(&info);
	uint32_t flags = static_cast<uint32_t>(TegraGM20BInfoSparse) | TegraGM20BInfoHostImport |
			 TegraGM20BInfoKernelMap | TegraGM20BInfoSurfaceWrites |
			 TegraGM20BInfoSurfaceLayout | TegraGM20BInfoPriority |
			 TegraGM20BInfoKillRecord | TegraGM20BInfoCpuAccess |
			 TegraGM20BInfoSubmitAddress | TegraGM20BInfoCpuPreserveDirty |
			 TegraGM20BInfoCanonicalSurfaceLayout | TegraGM20BInfoChannelEpoch |
			 TegraGM20BInfoPushFences;
	flags |= static_cast<uint32_t>(TegraGM20BInfoPackImage) | TegraGM20BInfoPackCpuWire |
		 TegraGM20BInfoBoPark | TegraGM20BInfoVolatileWrites | TegraGM20BInfoSameUses |
		 TegraGM20BInfoPriorityReply | TegraGM20BInfoChannelProgress |
		 TegraGM20BInfoJobZbc;
	if (info.comptag_lines && switch_gpu_compression_on())
		flags |= TegraGM20BInfoCompression;
	if (switch_tiled_cache_on())
		flags |= TegraGM20BInfoTiledCache;
	TegraGM20BAbiZcullInfo zcull = {};
	if (!tgm_zcull_info(&zcull))
		flags |= TegraGM20BInfoZcull;
	return flags;
}

IOReturn AGXDeviceUserClient::getInfo(TegraGM20BAbiInfo *out)
{
	tgm_info info;
	tgm_get_info(&info);
	bzero(out, sizeof(*out));
	out->abi_version = TegraGM20BAbiVersion;
	out->flags = switch_gpu_info_flags();
	out->chipset = info.chipset;
	out->device_id = 0;
	out->gpc_count = info.gpc_count;
	out->tpc_count = info.tpc_count;
	out->cls_copy = 0xb0b5;
	out->cls_eng2d = 0x902d;
	out->cls_eng3d = 0xb197;
	out->cls_m2mf = 0xa140;
	out->cls_compute = 0xb1c0;
	out->cls_gpfifo = 0xb06f;
	out->fence_token = kFenceToken;
	out->va_start = TGM_USER_VA_START;
	out->va_end = TGM_KERNEL_VA;
	out->page_size = 4096;
	out->big_page_size = 0x10000;
	out->max_bo_bytes = kMaxBoBytes;
	static_assert(sizeof(out->zcull) == sizeof(TegraGM20BAbiZcullInfo),
		      "zcull[] is method 'ZC's record");
	TegraGM20BAbiZcullInfo zcull = {};
	if (!tgm_zcull_info(&zcull))
		memcpy(out->zcull, &zcull, sizeof(out->zcull));
	strlcpy(out->chip_name, "GM20B", sizeof(out->chip_name));
	strlcpy(out->device_name, "NVIDIA Tegra X1 (GM20B)", sizeof(out->device_name));
	return kIOReturnSuccess;
}

#include "SwitchGpuUserEvents.h"
#include "SwitchGpuUserResources.h"
#include "SwitchGpuUserCpuComplete.h"

IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,
					     IOExternalMethodArguments *arguments,
					     IOExternalMethodDispatch *dispatch, OSObject *target,
					     void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	SwitchGpuAsyncReference asyncReference(arguments);
	IOReturn ret = kIOReturnNotOpen;
	if (methods_.enter(lock_)) {
		ret = externalCall(selector, arguments, asyncReference);
		methods_.leave(lock_);
	} else {
		refuseCall("a GPU call", SwitchGpuRefusal::CallClosed, kIOReturnNotOpen, selector);
	}
	return asyncReference.settle(ret);
}

IOReturn AGXDeviceUserClient::externalCall(uint32_t selector, IOExternalMethodArguments *arguments,
					   SwitchGpuAsyncReference &asyncReference)
{
	if (!arguments || arguments->structureInputDescriptor ||
	    arguments->structureOutputDescriptor || arguments->scalarInputCount ||
	    arguments->scalarOutputCount)
		return refuseCall("a GPU call", SwitchGpuRefusal::CallForm, kIOReturnBadArgument,
				  selector);  // every record is inline (<= 4096 bytes)
	const uint8_t *in = static_cast<const uint8_t *>(arguments->structureInput);
	uint32_t inSize = arguments->structureInputSize;
	const uint32_t outSize = arguments->structureOutputSize;
	uint32_t method = selector;
	// tunnel: {magic, method, record...} on any selector the sandbox admits
	if (in && inSize >= 8 &&
	    reinterpret_cast<const uint32_t *>(in)[0] == TegraGM20BTunnelMagic) {
		method = reinterpret_cast<const uint32_t *>(in)[1];
		if (method == TegraGM20BTunnelProbe)
			return kIOReturnSuccess;
		in += 8;
		inSize -= 8;
	}
	uint64_t small[64];
	void *heapCopy = nullptr;
	const void *payload = nullptr;
	if (inSize > kMaxRecordBytes)
		return refuseCall("a GPU call", SwitchGpuRefusal::CallSize, kIOReturnBadArgument,
				  method, inSize);
	if (inSize) {
		if ((reinterpret_cast<uintptr_t>(in) & 7u) == 0u) {
			payload = in;
		} else {
			void *dst = small;
			if (inSize > sizeof(small)) {
				heapCopy = IOMallocData(inSize);
				if (!heapCopy)
					return refuseCall("a GPU call",
							  SwitchGpuRefusal::CallMemory,
							  kIOReturnNoMemory, method, inSize);
				dst = heapCopy;
			}
			// NOLINTNEXTLINE(clang-analyzer-unix.cstring.NullArg): a non-zero inSize comes with its buffer
			memcpy(dst, in, inSize);
			payload = dst;
		}
	}
	IOReturn ret;
	if (switch_gpu_compiler_method(method)) {
		ret = switch_gpu_compiler_call(this, current_task(), method, payload, inSize,
					       arguments->structureOutput, outSize, arguments,
					       asyncReference);
	} else if (method == TegraGM20BMethodEventObserve &&
		   inSize == sizeof(TegraGM20BAbiEventObserve) && !outSize) {
		ret = eventObserve(static_cast<const TegraGM20BAbiEventObserve *>(payload),
				   arguments, asyncReference);
	} else if (method == TegraGM20BMethodResourceObserve &&
		   inSize == sizeof(TegraGM20BAbiResourceObserve) && !outSize) {
		ret = resourceObserve(static_cast<const TegraGM20BAbiResourceObserve *>(payload),
				      arguments, asyncReference);
	} else {
		ret = arguments->asyncReferenceCount
			      ? kIOReturnBadArgument
			      : run(method, payload, inSize, arguments->structureOutput, &outSize);
	}
	if (heapCopy)
		IOFreeData(heapCopy, inSize);
	arguments->structureOutputSize = ret ? 0 : outSize;
	return ret;
}

IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
						  IOMemoryDescriptor **memory)
{
	if (!methods_.enter(lock_))
		return kIOReturnNotOpen;
	const IOReturn ret = memoryForType(type, options, memory);
	methods_.leave(lock_);
	return ret;
}

IOReturn AGXDeviceUserClient::memoryForType(UInt32 type, IOOptionBits *options,
					    IOMemoryDescriptor **memory)
{
#if TGM_DEBUG_PROBES
	if (IOMemoryDescriptor *readback = tgm_readback_memory(this, type)) {
		*memory = readback;
		*options = kIOMapAnywhere | kIOMapDefaultCache;
		return kIOReturnSuccess;
	}
#endif
	if (type == TegraGM20BCompilerStoreToken)
		return switch_gpu_compiler_store(options, memory);
	IOLockLock(lock_);
	const IOReturn ret = resolveMapTokenLocked(type, false, options, memory, nullptr);
	IOLockUnlock(lock_);
	return ret;
}

extern "C" IOReturn tegra_gm20b_new_device_client(IOService *, task_t, void *, UInt32,
						  OSDictionary *, IOUserClient **);

// Called by AGXAccelerator::newUserClient (TegraGM20BAccelerator.cpp).
extern "C" IOReturn tegra_gm20b_new_user_client(IOService *provider, task_t task, void *securityID,
						UInt32 type, OSDictionary *properties,
						IOUserClient **handler)
{
	if ((type & 0xffff) == 1) {  // IOGPU's device (IOGPUDeviceCreate), the API in the high half
		return tegra_gm20b_new_device_client(provider, task, securityID, type, properties,
						     handler);
	}
	if (type != TegraGM20BOpenType)
		return kIOReturnBadArgument;
	if (tgm_stage() < 2)
		return kIOReturnNotReady;
	const int pid = proc_selfpid();
	if (!takeConnection(task, pid))
		return kIOReturnNoResources;
	AGXDeviceUserClient *client = OSTypeAlloc(AGXDeviceUserClient);
	if (!client) {
		giveConnection(pid);
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(task, securityID, type, properties)) {
		client->release();
		giveConnection(pid);
		return kIOReturnError;
	}
	client->countConnection();  // from here free() gives the connection slot back
	if (!client->setUp(task) || !client->attach(provider)) {
		client->release();
		return kIOReturnNoMemory;
	}
	if (!client->start(provider)) {
		client->detach(provider);
		client->release();
		return kIOReturnError;
	}
	tgm_owner_memory_provider(provider);
	*handler = client;
	static volatile int opened;
	if (!__atomic_exchange_n(&opened, 1,
				 __ATOMIC_SEQ_CST)) {  // the one "Metal reached the kernel" line
		char name[17] = {};
		proc_selfname(name, sizeof(name));
		IOLog("tegra-gm20b: AGXDeviceUserClient opened by %s\n", name);
	}
	return kIOReturnSuccess;
}
