// SPDX-License-Identifier: MIT
// CPU access and job scratch.
#include "TegraGM20BUserClientInternal.h"

constexpr uint32_t kMaxFreeCpuLeases = 16;

void AGXDeviceUserClient::drainCpuLeaseSlab()
{
	while (freeCpuLeases_) {
		auto *lease = freeCpuLeases_;
		freeCpuLeases_ = lease->next;
		IODelete(lease, CpuLease, 1);
	}
	freeCpuLeaseCount_ = 0;
}

void AGXDeviceUserClient::releaseCpuLeases()
{
	while (cpuLeases_) {
		auto *lease = cpuLeases_;
		cpuLeases_ = lease->next;
		lease->reservation.release(lease->backing);
		switch_gpu_backing_release(lease->backing);
		IODelete(lease, CpuLease, 1);
	}
	drainCpuLeaseSlab();
}

IOReturn AGXDeviceUserClient::cpuAccess(const TegraGM20BAbiCpuAccess *in, bool release)
{
	if (in->reserved || !in->bytes ||
	    !(in->access & (TegraGM20BCpuRead | TegraGM20BCpuWrite)) ||
	    (in->access &
	     ~uint32_t(TegraGM20BCpuRead | TegraGM20BCpuWrite | TegraGM20BCpuAvoidSync |
		       TegraGM20BCpuDiscard | TegraGM20BCpuPreserveDirty)))
		return kIOReturnBadArgument;
	if (((in->access & TegraGM20BCpuPreserveDirty) &&
	     in->access !=
		     (TegraGM20BCpuRead | TegraGM20BCpuAvoidSync | TegraGM20BCpuPreserveDirty)) ||
	    ((in->access & TegraGM20BCpuDiscard) &&
	     (!(in->access & TegraGM20BCpuWrite) || (in->access & TegraGM20BCpuRead) ||
	      ((in->offset | in->bytes) & 63))))
		return kIOReturnBadArgument;
	IOLockLock(lock_);
	if (release) {
		auto **at = &cpuLeases_;
		while (*at &&
		       ((*at)->access.handle != in->handle || (*at)->access.offset != in->offset ||
			(*at)->access.bytes != in->bytes || (*at)->access.access != in->access))
			at = &(*at)->next;
		auto *lease = *at;
		switch_gpu_backing *backing = nullptr;
		SwitchGpuCpuSurface reservation = {};
		if (lease) {
			*at = lease->next;
			backing = lease->backing;
			reservation = lease->reservation;
			if (freeCpuLeaseCount_ < kMaxFreeCpuLeases) {
				*lease = {};
				lease->next = freeCpuLeases_;
				freeCpuLeases_ = lease;
				++freeCpuLeaseCount_;
				lease = nullptr;
			}
		}
		IOLockUnlock(lock_);
		if (!backing)
			return kIOReturnBadArgument;
		const int result = reservation.release(backing);
		if (!result) {
			const int written = (in->access & TegraGM20BCpuWrite) != 0;
			IOLockLock(lock_);
			if (!submitGate_.closed()) {
				for (auto *set : sets_) {
					if (set &&
					    switch_gpu_set_readmit(set, backing, written) != -2)
						break;
				}
			}
			IOLockUnlock(lock_);
		}
		switch_gpu_backing_release(backing);
		if (lease)
			IODelete(lease, CpuLease, 1);
		return ioreturn(result);
	}
	const Bo *bo = findBo(in->handle);
	if (submitGate_.closed() || !bo || !bo->backing || bo->chunked || bo->smmuCompressible ||
	    bo->nativeView || in->offset > bo->bytes || in->bytes > bo->bytes - in->offset ||
	    ((in->access & TegraGM20BCpuWrite) && bo->readOnly)) {
		IOLockUnlock(lock_);
		return kIOReturnBadArgument;
	}
	CpuLease *lease = freeCpuLeases_;
	if (lease) {
		freeCpuLeases_ = lease->next;
		--freeCpuLeaseCount_;
	} else {
		lease = IONew(CpuLease, 1);
	}
	if (!lease) {
		IOLockUnlock(lock_);
		return kIOReturnNoMemory;
	}
	*lease = {nullptr, bo->backing, *in, {}};
	OSObject *surface = bo->surface;
	const uint32_t surfaceId = surface ? tgm_coh_surface_id(bo->coh) : 0;
	if (surface)
		surface->retain();
	switch_gpu_backing_retain(lease->backing);
	IOLockUnlock(lock_);
	switch_gpu_backing_member_cpu(lease->backing);
	int result = lease->reservation.acquire(lease->backing, surface, surfaceId, task_,
						in->offset, in->bytes, in->access);
	if (surface)
		surface->release();
	if (!result) {
		IOLockLock(lock_);
		if (submitGate_.closed()) {
			result = -19;
		} else {
			lease->next = cpuLeases_;
			cpuLeases_ = lease;
		}
		IOLockUnlock(lock_);
		if (result)
			lease->reservation.release(lease->backing);
	}
	if (result) {
		IOLockLock(lock_);
		if (!submitGate_.closed()) {
			for (auto *set : sets_) {
				if (set && switch_gpu_set_readmit(set, lease->backing, 0) != -2)
					break;
			}
		}
		IOLockUnlock(lock_);
		switch_gpu_backing_release(lease->backing);
		IODelete(lease, CpuLease, 1);
	}
	return ioreturn(result);
}

namespace
{
template <typename Scratch> void freeJobArrays(Scratch &job)
{
	IODelete(job.uses, switch_gpu_backing_use, job.capacity);
	IODelete(job.writes, switch_gpu_backing_write_range, job.capacity);
	IODelete(job.guards, switch_gpu_backing_guard, job.capacity);
	IODelete(job.surfaces, SwitchGpuSurfaceRefresh, job.capacity);
	IODelete(job.leases, switch_gpu_cpu_lease *, job.capacity);
	IODelete(job.written, tgm_coh *, job.capacity);
	IODelete(job.nativeWritten, void *, job.capacity);
}
}  // namespace

bool AGXDeviceUserClient::reserveJob(JobScratch &job, uint32_t uses)
{
	if (!job.record)
		job.record = static_cast<SwitchGpuJobBuffer *>(IOMallocData(sizeof(*job.record)));
	if (!job.dependencies)
		job.dependencies = IONew(switch_gpu_backing_token, TegraGM20BMaxJobDependencies);
	if (!job.events) {
		job.events = IONew(SwitchGpuEventJob, 1);
		if (job.events)
			*job.events = {};
	}
	if (!job.record || !job.dependencies || !job.events)
		return false;
	if (uses > job.capacity) {
		uint32_t capacity = job.capacity ? job.capacity : 64;
		while (capacity < uses && capacity <= UINT32_MAX / 2)
			capacity *= 2;
		if (capacity < uses)
			return false;
		JobScratch grown = {};
		grown.uses = IONew(switch_gpu_backing_use, capacity);
		grown.writes = IONew(switch_gpu_backing_write_range, capacity);
		grown.guards = IONew(switch_gpu_backing_guard, capacity);
		grown.surfaces = IONew(SwitchGpuSurfaceRefresh, capacity);
		grown.leases = IONew(switch_gpu_cpu_lease *, capacity);
		grown.written = IONew(tgm_coh *, capacity);
		grown.nativeWritten = IONew(void *, capacity);
		grown.capacity = capacity;
		if (!grown.uses || !grown.writes || !grown.guards || !grown.surfaces ||
		    !grown.leases || !grown.written || !grown.nativeWritten) {
			freeJobArrays(grown);
			return false;
		}
		freeJobArrays(job);
		job.surfaces = grown.surfaces;
		job.leases = grown.leases;
		job.written = grown.written;
		job.nativeWritten = grown.nativeWritten;
		job.uses = grown.uses;
		job.writes = grown.writes;
		job.guards = grown.guards;
		job.capacity = capacity;
	}
	return true;
}

void AGXDeviceUserClient::freeJob(JobScratch &job)
{
	if (job.record)
		IOFreeData(job.record, sizeof(*job.record));
	IODelete(job.dependencies, switch_gpu_backing_token, TegraGM20BMaxJobDependencies);
	if (job.events) {
		job.events->clear();
		IODelete(job.events, SwitchGpuEventJob, 1);
	}
	freeJobArrays(job);
	job.useCache.release();
	job = {};
}
