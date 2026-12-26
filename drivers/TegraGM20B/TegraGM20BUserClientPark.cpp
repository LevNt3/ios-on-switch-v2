// SPDX-License-Identifier: MIT
#include "TegraGM20BUserClientInternal.h"

namespace
{
struct ParkSnap {
	IOMemoryDescriptor *bufferMem;
	uint64_t va, bytes;
	uint32_t token;
	bool hasKernelMap, fullView, coherent, system, readOnly, guard;
};

IOReturn rejectToReturn(SwitchGpuParkReject reject)
{
	switch (reject) {
	case SwitchGpuParkReject::None:
		return kIOReturnSuccess;
	case SwitchGpuParkReject::Unsupported:
		return kIOReturnUnsupported;
	case SwitchGpuParkReject::NotMapped:
		return kIOReturnNotFound;
	case SwitchGpuParkReject::SizeMismatch:
		return kIOReturnBadArgument;
	default:
		return kIOReturnBusy;
	}
}

IOReturn actionToReturn(SwitchGpuParkAction action)
{
	return action == SwitchGpuParkAction::Busy ? kIOReturnBusy : kIOReturnBadArgument;
}

IOReturn backingParkable(switch_gpu_backing *backing)
{
	const int err = switch_gpu_backing_parkable(backing);
	if (err == 0)
		return kIOReturnSuccess;
	return err == -95 ? kIOReturnUnsupported : kIOReturnBusy;
}

IOMemoryDescriptor *makeBoView(const ParkSnap &snap)
{
	if (snap.fullView) {
		snap.bufferMem->retain();
		return snap.bufferMem;
	}
	return IOSubMemoryDescriptor::withSubRange(snap.bufferMem, 0, snap.bytes,
						   kIODirectionInOut);
}

IOOptionBits parkMapOptions(const ParkSnap &snap)
{
	return boMapOptions(snap.coherent, snap.system, snap.fullView, snap.readOnly, snap.bytes);
}

template <typename Bo> ParkSnap makeParkSnap(const Bo *bo, uint64_t va, bool readOnly, bool guard)
{
	return {bo->buffer.memory,
		va,
		bo->bytes,
		bo->token,
		bo->bufferKernelMap,
		bo->backing_pages == bo->npages,
		(bo->flags & TegraGM20BBoCoherent) != 0u,
		bo->system,
		readOnly,
		guard};
}
}  // namespace

bool AGXDeviceUserClient::boGpuBusyLocked(const Bo *bo) const
{
	if (!bo || !bo->bindings)
		return false;
	uint32_t liveBinds = 0;
	for (uint32_t i = 0; i < nbinds_; ++i) {
		if (binds_[i].bo != bo)
			continue;
		if (switch_gpu_mapping_pending(binds_[i].retirement->mapping))
			return true;
		++liveBinds;
	}
	if (liveBinds != bo->bindings)
		return true;
	for (uint32_t slot = 0; slot < kMaxChannels; ++slot) {
		if (retiringChans_[slot].active)
			return true;
		if (chans_[slot] && !tgm_chan_error(chans_[slot]) &&
		    int32_t(tgm_chan_completed(chans_[slot]) - tgm_chan_submitted(chans_[slot])) <
			    0)
			return true;
	}
	return false;
}

bool AGXDeviceUserClient::parkWaitStableLocked(uint64_t handle)
{
	for (;;) {
		if (submitGate_.closed())
			return false;
		Bo *bo = findBo(handle);
		if (!bo || !switch_gpu_park_is_transient(bo->parkState))
			return true;
		switch_gpu_sleep_inheritor(lock_, &bo->parkOwner, bo->parkOwner);
	}
}

IOReturn AGXDeviceUserClient::vmBindParkedRefusal(const TegraGM20BAbiVmBind *in, uint32_t count)
{
	if (!parkedCount_)
		return kIOReturnSuccess;
	for (uint32_t i = 0; i < count; ++i) {
		const TegraGM20BAbiBindOp &op = in->ops[i];
		if (op.op == TegraGM20BBindMap || op.op == TegraGM20BBindMapVolatile) {
			if (const Bo *bo = findBo(op.handle);
			    bo && switch_gpu_park_blocks_use(bo->parkState))
				return switch_gpu_park_is_transient(bo->parkState)
					       ? kIOReturnBusy
					       : kIOReturnNotReady;
		}
		if (op.range && op.va <= UINT64_MAX - op.range) {
			const uint64_t end = op.va + op.range;
			for (uint32_t j = 0; j < nbinds_; ++j) {
				if (binds_[j].va >= end || op.va >= binds_[j].va + binds_[j].range)
					continue;
				if (binds_[j].bo &&
				    switch_gpu_park_blocks_use(binds_[j].bo->parkState))
					return switch_gpu_park_is_transient(binds_[j].bo->parkState)
						       ? kIOReturnBusy
						       : kIOReturnNotReady;
			}
		}
	}
	return kIOReturnSuccess;
}

bool AGXDeviceUserClient::cpuAcquireParkedRefusal(const TegraGM20BAbiCpuAccess *in)
{
	if (!in || in->reserved || !in->bytes || !in->handle)
		return false;
	IOLockLock(lock_);
	const Bo *bo = findBo(in->handle);
	const bool parked = bo && switch_gpu_park_blocks_use(bo->parkState);
	IOLockUnlock(lock_);
	return parked;
}

IOReturn AGXDeviceUserClient::boFreeMethod(const TegraGM20BAbiBoFree *in)
{
	uint64_t dropVa = 0, dropBytes = 0;
	bool dropGuard = false;
	switch_gpu_backing *setBacking = nullptr;
	IOLockLock(lock_);
	if (submitGate_.closed() || !parkWaitStableLocked(in->handle)) {
		IOLockUnlock(lock_);
		return kIOReturnNotOpen;
	}
	Bo *bo = findBo(in->handle);
	if (!bo || bo->freeing) {
		IOLockUnlock(lock_);
		return kIOReturnBadArgument;
	}
	bo->freeing = true;
	if (bo->parkState == SwitchGpuParkState::Parked ||
	    bo->parkState == SwitchGpuParkState::Reclaimed) {
		dropVa = bo->parkedVa;
		dropBytes = bo->bytes;
		dropGuard = bo->parkedGuard;
	}
	if (bo->backing && switch_gpu_backing_set(bo->backing)) {
		setBacking = bo->backing;
		switch_gpu_backing_retain(setBacking);
	}
	const IOReturn ret = boFree(in);
	if (ret != kIOReturnSuccess) {
		if (Bo *still = findBo(in->handle))
			still->freeing = false;
	}
	IOLockUnlock(lock_);
	if (setBacking) {
		if (!ret)
			switch_gpu_backing_member_freed(setBacking);
		switch_gpu_backing_release(setBacking);
	}
	if (!ret && dropVa)
		switch_iokit_drop_parked_range(task_, dropVa, dropBytes, dropGuard);
	return ret;
}

IOReturn AGXDeviceUserClient::boPark(const TegraGM20BAbiBoPark *in)
{
	if (!in->handle)
		return kIOReturnBadArgument;
	if (current_task() != task_)
		return kIOReturnNotPermitted;
	if (!parkedPoolEnsure())
		return kIOReturnNoMemory;

	IOMemoryMap *oldMap = nullptr;
	bool oldOverwrite = false;
	IOMemoryDescriptor *oldView = nullptr;
	ParkSnap snap = {};
	snap.guard = (in->flags & TegraGM20BParkGuard) != 0u;

	IOLockLock(lock_);
	if (submitGate_.closed()) {
		IOLockUnlock(lock_);
		return kIOReturnNotOpen;
	}
	Bo *bo = findBo(in->handle);
	const bool needGate =
		bo && (bo->bindings != 0u || switch_gpu_backing_set(bo->backing) != nullptr);
	if (needGate) {
		if (!submitGate_.beginMutation(lock_)) {
			IOLockUnlock(lock_);
			return kIOReturnNotOpen;
		}
		bo = findBo(in->handle);
	}
	IOReturn ret = kIOReturnSuccess;
	if (!bo) {
		ret = kIOReturnBadArgument;
	} else if (const SwitchGpuParkAction action = switch_gpu_park_begin_park(bo->parkState);
		   action != SwitchGpuParkAction::Ok) {
		ret = actionToReturn(action);
	} else {
		Mapping *found = nullptr;
		uint32_t mapCount = 0;
		for (Mapping *m = maps_; m; m = m->next) {
			if (!m->parked && m->token == bo->token) {
				if (!found)
					found = m;
				++mapCount;
			}
		}
		bool leaseActive = false;
		for (const CpuLease *l = cpuLeases_; l && !leaseActive; l = l->next)
			leaseActive = l->backing == bo->backing;
		const SwitchGpuParkEligibility elig = {
			bo->buffer.memory != nullptr,
			bo->wired != nullptr,
			bo->pool_va != nullptr,
			bo->chunked || bo->smmuCompressible,
			(bo->flags & TegraGM20BBoContiguous) != 0u,
			(bo->flags & TegraGM20BBoControl) != 0u,
			bo->nativeView != nullptr,
			bo->surface != nullptr,
			bo->backing != nullptr,
			false,
			bo->freeing,
			mapCount,
			found != nullptr && found->bytes == bo->bytes,
			bo->mappingRefs != 0u,
			leaseActive,
			boGpuBusyLocked(bo),
		};
		ret = rejectToReturn(switch_gpu_park_check_eligible(elig));
		if (!ret && !bo->view)
			ret = kIOReturnNotReady;
		if (!ret)
			ret = backingParkable(bo->backing);
		if (!ret) {
			bo->parkState = SwitchGpuParkState::Parking;
			++parkedCount_;
			bo->parkOwner = switch_gpu_current_thread();
			bo->parkedBacking = bo->backing;
			__atomic_store_n(&bo->backing, nullptr, __ATOMIC_RELEASE);
			bumpBoGen();
			oldMap = found->map;
			oldOverwrite = found->overwrite;
			found->map = nullptr;
			found->parked = true;
			found->overwrite = true;
			oldView = bo->view;
			bo->view = nullptr;
			snap = makeParkSnap(bo, found->address, found->readOnly, snap.guard);
		}
	}
	if (needGate)
		submitGate_.endMutation(lock_);
	IOLockUnlock(lock_);
	if (ret != kIOReturnSuccess)
		return ret;

	bool staleDropped = false;
	const kern_return_t kr =
		switch_iokit_park_replace(task_, oldMap, snap.bufferMem, oldView, snap.hasKernelMap,
					  snap.va, snap.bytes, snap.guard, &staleDropped);
	if (kr != KERN_SUCCESS) {
		IOLockLock(lock_);
		const bool open = !submitGate_.closed();
		Bo *still = open ? findBo(in->handle) : nullptr;
		const bool undoGate = still && still->bindings != 0u;
		bool gated = false;
		if (undoGate) {
			gated = submitGate_.beginMutation(lock_);
			still = gated ? findBo(in->handle) : nullptr;
		}
		if (still) {
			__atomic_store_n(&still->backing, still->parkedBacking, __ATOMIC_RELEASE);
			still->parkedBacking = nullptr;
			still->view = oldView;
			still->parkState = SwitchGpuParkState::Live;
			if (parkedCount_)
				--parkedCount_;
			parkSettledLocked(still);
			oldView = nullptr;
			bumpBoGen();
		}
		if (open && (!undoGate || gated) && !staleDropped) {
			for (Mapping *m = maps_; m; m = m->next) {
				if (m->parked && m->token == snap.token && m->address == snap.va) {
					m->map = oldMap;
					m->parked = false;
					m->overwrite = oldOverwrite;
					oldMap = nullptr;
					break;
				}
			}
		} else {
			dropParkedMappingLocked(snap.token);
		}
		if (gated)
			submitGate_.endMutation(lock_);
		IOLockUnlock(lock_);
		if (oldView)
			oldView->release();
		if (oldMap && !staleDropped) {
			if (oldOverwrite) {
				switch_iokit_unmap_overwrite(task_, oldMap, snap.va, snap.bytes);
			} else {
				oldMap->unmap();
				oldMap->release();
			}
		}
		if (!open || (undoGate && !gated))
			return kIOReturnNotOpen;
		return kr == KERN_INVALID_ADDRESS      ? kIOReturnNotFound
		       : kr == KERN_PROTECTION_FAILURE ? kIOReturnNotPermitted
						       : kIOReturnBusy;
	}

	oldView->release();

	bool wakeReaper = false;
	IOLockLock(lock_);
	if (submitGate_.closed()) {
		if (Bo *still = findBo(in->handle)) {
			__atomic_store_n(&still->backing, still->parkedBacking, __ATOMIC_RELEASE);
			still->parkedBacking = nullptr;
			still->parkState = SwitchGpuParkState::Live;
			if (parkedCount_)
				--parkedCount_;
			parkSettledLocked(still);
			bumpBoGen();
		}
		dropParkedMappingLocked(snap.token);
		IOLockUnlock(lock_);
		switch_iokit_drop_parked_range(task_, snap.va, snap.bytes, snap.guard);
		return kIOReturnNotOpen;
	}
	if (Bo *still = findBo(in->handle)) {
		still->parkState = SwitchGpuParkState::Parked;
		still->parkedVa = snap.va;
		still->parkedGuard = snap.guard;
		still->parkedReadOnly = snap.readOnly;
		still->parkedNode = {nullptr,      nullptr,     this, still->handle,
				     still->bytes, snap.system, false};
		wakeReaper = parkedPoolPush(&still->parkedNode, true);
		parkSettledLocked(still);
	}
	IOLockUnlock(lock_);
	if (wakeReaper)
		kickSpareWork();
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::boUnpark(const TegraGM20BAbiBoUnpark *in,
				       TegraGM20BAbiBoUnparkReply *out)
{
	if (!in->handle)
		return kIOReturnBadArgument;
	if (current_task() != task_)
		return kIOReturnNotPermitted;
	*out = {};

	ParkSnap snap = {};
	bool hasParkedMapping = false;
	IOLockLock(lock_);
	if (submitGate_.closed()) {
		IOLockUnlock(lock_);
		return kIOReturnNotOpen;
	}
	Bo *bo = findBo(in->handle);
	if (!bo || bo->freeing) {
		IOLockUnlock(lock_);
		return kIOReturnBadArgument;
	}
	if (bo->parkState == SwitchGpuParkState::Reclaiming) {
		if (!parkWaitStableLocked(in->handle) || submitGate_.closed()) {
			IOLockUnlock(lock_);
			return kIOReturnNotOpen;
		}
		bo = findBo(in->handle);
		if (!bo || bo->freeing) {
			IOLockUnlock(lock_);
			return kIOReturnBadArgument;
		}
	}
	const SwitchGpuParkAction action = switch_gpu_park_begin_unpark(bo->parkState);
	if (action == SwitchGpuParkAction::Reclaimed) {
		*out = {bo->parkedVa, bo->bytes, TegraGM20BUnparkReclaimed, 0};
		IOLockUnlock(lock_);
#if TGM_STATS
		parkedStatUnpark(true);
#endif
		return kIOReturnSuccess;
	}
	if (action != SwitchGpuParkAction::Ok) {
		IOLockUnlock(lock_);
		return actionToReturn(action);
	}
	bo->parkState = SwitchGpuParkState::Unparking;
	bo->parkOwner = switch_gpu_current_thread();
	parkUnlinkLocked(bo, false);
	for (const Mapping *m = maps_; m; m = m->next) {
		if (m->parked && m->token == bo->token && m->address == bo->parkedVa &&
		    m->bytes == bo->bytes) {
			hasParkedMapping = true;
			break;
		}
	}
	snap = makeParkSnap(bo, bo->parkedVa, bo->parkedReadOnly, bo->parkedGuard);
	snap.bufferMem->retain();
	IOLockUnlock(lock_);

	Mapping *fallbackMapping = hasParkedMapping ? nullptr : IONew(Mapping, 1);
	IOMemoryDescriptor *view = makeBoView(snap);
	IOMemoryMap *newMap = nullptr;
	IOReturn mapRet = kIOReturnNoMemory;
	if (view && (hasParkedMapping || fallbackMapping)) {
		if (hasParkedMapping) {
			const IOOptionBits mapOpts =
				(parkMapOptions(snap) &
				 (kIOMapCacheMask | kIOMapReadOnly | kIOMapPrefault)) |
				kIOMapOverwrite | kIOMapUnique;
			newMap = view->createMappingInTask(task_, snap.va, mapOpts, 0, snap.bytes);
			if (!newMap) {
				mapRet = kIOReturnNoMemory;
			} else if (newMap->getAddress() != snap.va ||
				   newMap->getSize() != snap.bytes) {
				switch_iokit_unmap_overwrite(task_, newMap, newMap->getAddress(),
							     newMap->getSize());
				newMap = nullptr;
				mapRet = kIOReturnVMError;
			} else {
				mapRet = kIOReturnSuccess;
			}
		} else {
			mapRet = switch_iokit_unpark_range(view, task_, snap.va, snap.bytes,
							   parkMapOptions(snap), snap.guard,
							   &newMap);
		}
	}
	snap.bufferMem->release();

	const auto cleanupUnparkTemp = [&]() {
		if (newMap)
			switch_iokit_unmap_overwrite(task_, newMap, snap.va, snap.bytes);
		if (view)
			view->release();
		if (fallbackMapping)
			IODelete(fallbackMapping, Mapping, 1);
	};

	IOLockLock(lock_);
	if (mapRet == kIOReturnSuccess && !submitGate_.closed()) {
		Bo *still = findBo(in->handle);
		const bool needGate = still && still->bindings != 0u;
		bool gated = false;
		if (needGate) {
			gated = submitGate_.beginMutation(lock_);
			still = gated ? findBo(in->handle) : nullptr;
		}
		if (still && (!needGate || gated)) {
			still->view = view;
			__atomic_store_n(&still->backing, still->parkedBacking, __ATOMIC_RELEASE);
			still->parkedBacking = nullptr;
			still->parkState = SwitchGpuParkState::Live;
			if (parkedCount_)
				--parkedCount_;
			bumpBoGen();
			still->parkedVa = 0;
			still->parkedGuard = false;
			still->parkedReadOnly = false;
			bool updated = false;
			for (Mapping *m = maps_; m; m = m->next) {
				if (m->parked && m->token == snap.token && m->address == snap.va) {
					m->map = newMap;
					m->parked = false;
					m->overwrite = true;
					m->readOnly = snap.readOnly;
					updated = true;
					break;
				}
			}
			if (!updated && fallbackMapping) {
				*fallbackMapping = {maps_,      newMap, snap.token,    snap.va,
						    snap.bytes, true,   snap.readOnly, false};
				maps_ = fallbackMapping;
				fallbackMapping = nullptr;
				updated = true;
			}
			view = nullptr;
			if (updated)
				newMap = nullptr;
			parkSettledLocked(still);
		}
		if (gated)
			submitGate_.endMutation(lock_);
		const bool closed = submitGate_.closed();
		IOLockUnlock(lock_);
		cleanupUnparkTemp();
		if (closed || (needGate && !gated))
			return kIOReturnNotOpen;
#if TGM_STATS
		parkedStatUnpark(false);
#endif
		*out = {snap.va, snap.bytes, TegraGM20BUnparkResident, 0};
		return kIOReturnSuccess;
	}
	const bool closed = submitGate_.closed();
	bool wakeReaper = false;
	if (Bo *still = findBo(in->handle)) {
		still->parkState = SwitchGpuParkState::Parked;
		if (!closed)
			wakeReaper = parkedPoolPush(&still->parkedNode, false);
		parkSettledLocked(still);
	}
	IOLockUnlock(lock_);
	if (wakeReaper)
		kickSpareWork();
	cleanupUnparkTemp();
	return closed ? kIOReturnNotOpen : mapRet;
}
