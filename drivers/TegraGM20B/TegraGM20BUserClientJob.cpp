// SPDX-License-Identifier: MIT
// The job interface (TegraGM20BJobABI.h): persistent resource sets.
#include "TegraGM20BUserClientInternal.h"

void AGXDeviceUserClient::logRefusal(const char *call, uint32_t channel, IOReturn ret,
				     const SwitchGpuRefusalNote &note)
{
	const SwitchGpuRefusal site =
		note.site == SwitchGpuRefusal::None ? SwitchGpuRefusal::Unnamed : note.site;
	if (switch_gpu_refusal::site(site).silent)
		return;
	const uint32_t nth = __atomic_fetch_add(&refusals_[size_t(site)], 1, __ATOMIC_RELAXED);
	char line[320];
	if (switch_gpu_refusal_line(line, sizeof(line), owner_, ownerPid_, call, channel, ret,
				    {site, {note.values[0], note.values[1], note.values[2]}},
				    nth)) {
		IOLog("%s\n", line);
		__atomic_fetch_add(&refusalLines_, 1, __ATOMIC_RELAXED);
	}
}

IOReturn AGXDeviceUserClient::refuseCall(const char *call, SwitchGpuRefusal site, IOReturn ret,
					 uint64_t a, uint64_t b, uint64_t c)
{
	SwitchGpuRefusalNote why;
	switch_gpu_refuse(why, site, ret, a, b, c);
	logRefusal(call, 0, ret, why);
	return ret;
}

IOReturn AGXDeviceUserClient::resourceSetCreate(const TegraGM20BAbiResourceSetCreate *in,
						TegraGM20BAbiResourceSetCreateReply *out)
{
	if (!in->count || in->count > TegraGM20BMaxSetMembers || !in->uses_address ||
	    in->set > TegraGM20BMaxResourceSets)
		return refuseCall("ResourceSetCreate", SwitchGpuRefusal::SetRecord,
				  kIOReturnBadArgument, in->count, in->set, in->uses_address);
	SwitchGpuRefusalNote why;
	auto *uses = IONew(TegraGM20BAbiSurfaceUse, in->count);
	auto *members = IONew(switch_gpu_set_member, in->count);
	auto **useBackings = IONew(switch_gpu_backing *, in->count);
	IOReturn result = !uses || !members || !useBackings
				  ? switch_gpu_refuse(why, SwitchGpuRefusal::SetMemory,
						      kIOReturnNoMemory, in->count)
				  : kIOReturnSuccess;
	if (!result && copyin(in->uses_address, uses, in->count * sizeof(*uses)))
		result = switch_gpu_refuse(why, SwitchGpuRefusal::SetCopyIn, kIOReturnBadArgument,
					   in->uses_address, in->count);
	uint32_t refusedAt = in->count;
	uint32_t count = 0;
	uint32_t retainedCount = 0;
	uint32_t index = in->set ? in->set - 1 : 0;
	switch_gpu_resource_set *made = nullptr;
	switch_gpu_resource_set *target = nullptr;
	bool reservedSlot = false;
	if (!result) {
		constexpr uint32_t kAccess = TegraGM20BSurfaceRead | TegraGM20BSurfaceWrite;
		static_assert(uint32_t(TegraGM20BSurfaceRead) == SWITCH_GPU_BACKING_READ &&
				      uint32_t(TegraGM20BSurfaceWrite) == SWITCH_GPU_BACKING_WRITE,
			      "use access");
		bzero(useBackings, in->count * sizeof(*useBackings));
		IOLockLock(lock_);
		if (submitGate_.closed()) {
			result = switch_gpu_refuse(why, SwitchGpuRefusal::SetClosing,
						   kIOReturnNotOpen);
		}
		for (uint32_t i = 0; !result && i < in->count; ++i) {
			const uint32_t access = uses[i].access;
			uint32_t reason = switch_gpu_set_record_refusal(&uses[i]);
			const Bo *bo = nullptr;
			if (!reason && !(bo = access & TegraGM20BSurfaceGpuAddress
						      ? findAddress(uses[i].handle)
						      : findBo(uses[i].handle)))
				reason = TegraGM20BSetRefusedGone;
			if (reason) {
				uses[i].reserved = reason;
				refusedAt = i;
				result = switch_gpu_refuse(why, SwitchGpuRefusal::SetMember,
							   kIOReturnBadArgument, i, uses[i].handle,
							   reason);
				break;
			}
			if (!bo->backing || bo->surface || bo->nativeView || bo->representation ||
			    bo->readOnly) {
				uses[i].access = 0;
			} else {
				switch_gpu_backing_retain(bo->backing);
				useBackings[i] = bo->backing;
				members[count++] = {bo->backing, access & kAccess, 0};
				++retainedCount;
			}
		}
		if (!result) {
			if (in->set) {
				target = sets_[index];
				if (!target)
					result = switch_gpu_refuse(why, SwitchGpuRefusal::SetSlot,
								   kIOReturnBadArgument, in->set);
				else
					switch_gpu_set_retain(target);
			} else {
				while (index < TegraGM20BMaxResourceSets &&
				       (sets_[index] || setSlotReserved_[index]))
					++index;
				if (index == TegraGM20BMaxResourceSets) {
					result = switch_gpu_refuse(why, SwitchGpuRefusal::SetFull,
								   kIOReturnNoResources,
								   TegraGM20BMaxResourceSets);
				} else {
					const int created = switch_gpu_set_create(
						fence_va_ + TegraGM20BSetGenerationWord + index,
						&made);
					if (created) {
						result = switch_gpu_refuse(
							why, SwitchGpuRefusal::SetMake,
							ioreturn(created),
							switch_gpu_refusal_errno(created));
					} else {
						setSlotReserved_[index] = true;
						reservedSlot = true;
						target = made;
					}
				}
			}
		}
		IOLockUnlock(lock_);
	}
	uint32_t generation = 0;
	if (!result) {
		for (;;) {
			switch_gpu_backing *refused = nullptr;
			const int attached = switch_gpu_set_attach(target, members, count,
								   &generation, &refused);
			if (!attached)
				break;
			if (!refused) {
				result = switch_gpu_refuse(
					why, SwitchGpuRefusal::SetAttach, ioreturn(attached),
					switch_gpu_refusal_errno(attached), count);
				break;
			}
			uint32_t kept = 0;
			for (uint32_t m = 0; m < count; ++m)
				if (members[m].backing != refused)
					members[kept++] = members[m];
			if (kept == count) {
				result = switch_gpu_refuse(
					why, SwitchGpuRefusal::SetAttach, ioreturn(attached),
					switch_gpu_refusal_errno(attached), count);
				break;
			}
			count = kept;
			for (uint32_t i = 0; i < in->count; ++i)
				if (uses[i].access && useBackings[i] == refused)
					uses[i].access = 0;
		}
	}
	if (reservedSlot || (!result && target)) {
		IOLockLock(lock_);
		if (reservedSlot) {
			setSlotReserved_[index] = false;
			if (!result && !submitGate_.closed()) {
				__atomic_store_n(&sets_[index], made, __ATOMIC_RELEASE);
				made = nullptr;
			} else if (!result) {
				result = switch_gpu_refuse(why, SwitchGpuRefusal::SetClosing,
							   kIOReturnNotOpen);
			}
		} else if (!result && submitGate_.closed()) {
			result = switch_gpu_refuse(why, SwitchGpuRefusal::SetClosing,
						   kIOReturnNotOpen);
		}
		if (!result)
			bumpBoGen();
		IOLockUnlock(lock_);
	}
	if (made)
		switch_gpu_set_destroy(made);
	else if (target && in->set)
		switch_gpu_set_put(target);
	if (retainedCount) {
		for (uint32_t i = 0; i < in->count; ++i)
			if (useBackings[i])
				switch_gpu_backing_release(useBackings[i]);
	}
	if (!result)
		*out = {index + 1, generation, kFenceToken,
			(TegraGM20BSetGenerationWord + index) * 4};
	if ((!result || refusedAt < in->count) &&
	    copyout(uses, in->uses_address, in->count * sizeof(*uses)))
		result = switch_gpu_refuse(why, SwitchGpuRefusal::SetCopyOut, kIOReturnBadArgument,
					   in->uses_address);
	IODelete(useBackings, switch_gpu_backing *, in->count);
	IODelete(uses, TegraGM20BAbiSurfaceUse, in->count);
	IODelete(members, switch_gpu_set_member, in->count);
	if (result != kIOReturnSuccess)
		logRefusal("ResourceSetCreate", 0, result, why);
	return result;
}

IOReturn AGXDeviceUserClient::resourceSetRelease(const TegraGM20BAbiResourceSetRelease *in)
{
	if (in->reserved || !in->set || in->set > TegraGM20BMaxResourceSets)
		return kIOReturnBadArgument;
	IOLockLock(lock_);
	if (submitGate_.closed()) {
		IOLockUnlock(lock_);
		return kIOReturnNotOpen;
	}
	switch_gpu_resource_set *old = sets_[in->set - 1];
	if (!old) {
		IOLockUnlock(lock_);
		return kIOReturnBadArgument;
	}
	__atomic_store_n(&sets_[in->set - 1], nullptr, __ATOMIC_RELEASE);
	switch_gpu_set_detach_mirror(old);
	bumpBoGen();
	IOLockUnlock(lock_);
	switch_gpu_set_retire(old);
	if (passSubmitters(false)) {
		switch_gpu_set_put(old);
		return kIOReturnSuccess;
	}
	IOLockLock(lock_);
	*switch_gpu_set_retired_link(old) = nullptr;
	keepLeft({nullptr, nullptr, nullptr, old});
	IOLockUnlock(lock_);
	thread_call_enter(releaseCall_);
	return kIOReturnSuccess;
}

void AGXDeviceUserClient::destroySets()
{
	for (auto &set : sets_) {
		switch_gpu_set_destroy(set);
		__atomic_store_n(&set, nullptr, __ATOMIC_RELEASE);
	}
	bumpBoGen();
}
