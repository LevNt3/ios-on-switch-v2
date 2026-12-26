// SPDX-License-Identifier: MIT
// A SubmitJob record (TegraGM20BJobABI.h method 33) as the kernel copied it: its parts, or null when malformed.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "TegraGM20BCdeABI.h"
#include "TegraGM20BJobABI.h"
#include "TegraGM20BSchedABI.h"
#include "TegraGM20BVolatileABI.h"

struct SwitchGpuJobRecord {
	TegraGM20BAbiJob *job;
	TegraGM20BAbiPush *pushes;
	const TegraGM20BAbiSurfaceUse *uses;
	const TegraGM20BAbiSubmitEvents *events;
	const TegraGM20BAbiSignalRelease *releases;
	uint64_t admission;                        // the admission cookie, 0: none
	const TegraGM20BAbiJobPromises *promises;  // the writer promises it keeps, or null
	const TegraGM20BAbiJobZbcHeader *zbc;      // optional per-surface ZBC trailer, or null

	static constexpr uint32_t kFlags =
		TegraGM20BJobExternal | TegraGM20BJobHostWritten | TegraGM20BJobHasEvents |
		TegraGM20BJobQuiet | TegraGM20BJobAdmission | TegraGM20BJobFulfills |
		TegraGM20BJobVolatileWrites | TegraGM20BJobSameUses | TegraGM20BJobEventReleases |
		TegraGM20BJobHasZbc;
	static constexpr size_t kMaxBytes =
		sizeof(TegraGM20BAbiJob) + TegraGM20BMaxJobPushes * sizeof(TegraGM20BAbiPush) +
		TegraGM20BMaxJobUses * sizeof(TegraGM20BAbiSurfaceUse) +
		sizeof(TegraGM20BAbiSubmitAdmission) + sizeof(TegraGM20BAbiJobPromises) +
		sizeof(TegraGM20BAbiSubmitEvents) +
		TegraGM20BMaxJobEvents *
			(sizeof(TegraGM20BAbiEventUse) + sizeof(TegraGM20BAbiSignalRelease)) +
		sizeof(TegraGM20BAbiJobZbcHeader) +
		TegraGM20BMaxJobZbc * sizeof(TegraGM20BAbiJobZbcEntry);

	static SwitchGpuJobRecord parse(void *bytes, size_t size)
	{
		SwitchGpuJobRecord record = {};
		if (!bytes || size < sizeof(TegraGM20BAbiJob) || size > kMaxBytes)
			return record;
		auto *job = static_cast<TegraGM20BAbiJob *>(bytes);
		if (!job->channel || (job->flags & ~kFlags) ||
		    job->set > TegraGM20BMaxResourceSets || (job->set && !job->set_generation) ||
		    (!job->set && job->set_generation) ||
		    job->push_count > TegraGM20BMaxJobPushes ||
		    job->shared_count > TegraGM20BMaxJobUses ||
		    ((job->flags & TegraGM20BJobSameUses) && job->shared_count))
			return record;
		const uint32_t admitted = job->flags & TegraGM20BJobAdmission;
		const bool begins = admitted & TegraGM20BJobAdmissionBegin,
			   continues = admitted & TegraGM20BJobAdmissionContinue;
		if ((begins && continues) ||
		    ((admitted & TegraGM20BJobAdmissionEnd) && !begins && !continues) ||
		    ((admitted & TegraGM20BJobAdmissionCancel) &&
		     (admitted != TegraGM20BJobAdmissionCancel || job->push_count ||
		      job->shared_count || (job->flags & TegraGM20BJobSameUses))))
			return record;
		size_t expected = sizeof(*job) + job->push_count * sizeof(TegraGM20BAbiPush) +
				  job->shared_count * sizeof(TegraGM20BAbiSurfaceUse);
		auto *pushes = reinterpret_cast<TegraGM20BAbiPush *>(job + 1);
		const auto *uses =
			reinterpret_cast<const TegraGM20BAbiSurfaceUse *>(pushes + job->push_count);
		const auto *after = reinterpret_cast<const uint8_t *>(uses + job->shared_count);
		uint64_t cookie = 0;
		if (admitted) {
			if (size < expected + sizeof(TegraGM20BAbiSubmitAdmission))
				return record;
			const auto *lease =
				reinterpret_cast<const TegraGM20BAbiSubmitAdmission *>(after);
			if (!lease->cookie || lease->reserved)
				return record;
			cookie = lease->cookie;
			expected += sizeof(*lease);
			after += sizeof(*lease);
		}
		const TegraGM20BAbiJobPromises *promises = nullptr;
		if (job->flags & TegraGM20BJobFulfills) {
			if (size < expected + sizeof(TegraGM20BAbiJobPromises))
				return record;
			promises = reinterpret_cast<const TegraGM20BAbiJobPromises *>(after);
			if (!promises->count || promises->count > TegraGM20BMaxJobPromises ||
			    promises->reserved)
				return record;
			expected += sizeof(*promises);
			after += sizeof(*promises);
		}
		const TegraGM20BAbiSubmitEvents *events = nullptr;
		const TegraGM20BAbiSignalRelease *releases = nullptr;
		if ((job->flags & TegraGM20BJobEventReleases) &&
		    !(job->flags & TegraGM20BJobHasEvents))
			return record;
		if (job->flags & TegraGM20BJobHasEvents) {
			if (size < expected + sizeof(TegraGM20BAbiSubmitEvents))
				return record;
			events = reinterpret_cast<const TegraGM20BAbiSubmitEvents *>(after);
			if (events->reserved || events->wait_count > TegraGM20BMaxJobEvents ||
			    events->signal_count > TegraGM20BMaxJobEvents - events->wait_count)
				return record;
			expected += sizeof(*events) + (events->wait_count + events->signal_count) *
							      sizeof(TegraGM20BAbiEventUse);
			const auto *records =
				reinterpret_cast<const TegraGM20BAbiEventUse *>(events + 1);
			if (job->flags & TegraGM20BJobEventReleases) {
				releases = reinterpret_cast<const TegraGM20BAbiSignalRelease *>(
					records + events->wait_count + events->signal_count);
				expected +=
					events->signal_count * sizeof(TegraGM20BAbiSignalRelease);
			}
			if (size < expected)
				return record;
			for (uint32_t i = 0; i < events->wait_count + events->signal_count; ++i)
				if (!records[i].handle)
					return record;
			after = static_cast<const uint8_t *>(bytes) + expected;
		}
		const TegraGM20BAbiJobZbcHeader *zbc = nullptr;
		if (job->flags & TegraGM20BJobHasZbc) {
			if (size < expected + sizeof(TegraGM20BAbiJobZbcHeader))
				return record;
			zbc = reinterpret_cast<const TegraGM20BAbiJobZbcHeader *>(after);
			if (zbc->reserved || zbc->count > TegraGM20BMaxJobZbc)
				return record;
			expected += sizeof(*zbc) + zbc->count * sizeof(TegraGM20BAbiJobZbcEntry);
			if (size < expected)
				return record;
			const auto *entries =
				reinterpret_cast<const TegraGM20BAbiJobZbcEntry *>(zbc + 1);
			for (uint32_t i = 0; i < zbc->count; ++i) {
				if (!entries[i].handle ||
				    entries[i].state > TegraGM20BZbcStateMulti ||
				    (entries[i].flags & ~uint8_t(TegraGM20BZbcEntryReset)) ||
				    entries[i].reserved[0] || entries[i].reserved[1])
					return record;
			}
		}
		if (size != expected)
			return record;
		return {job, pushes, uses, events, releases, cookie, promises, zbc};
	}

	bool valid() const
	{
		return job != nullptr;
	}
};

struct alignas(uint64_t) SwitchGpuJobBuffer {
	uint8_t bytes[SwitchGpuJobRecord::kMaxBytes];

	template <typename CopyTail>
	SwitchGpuJobRecord stage(const TegraGM20BAbiJob &header, size_t size, CopyTail &&copyTail)
	{
		if (size < sizeof(header) || size > sizeof(bytes))
			return {};
		memcpy(bytes, &header, sizeof(header));
		const size_t tail = size - sizeof(header);
		if (tail && !copyTail(bytes + sizeof(header), tail))
			return {};
		return SwitchGpuJobRecord::parse(bytes, size);
	}

	template <typename CopyAll> SwitchGpuJobRecord stageFull(size_t size, CopyAll &&copyAll)
	{
		if (size < sizeof(TegraGM20BAbiJob) || size > sizeof(bytes))
			return {};
		if (!copyAll(bytes, size))
			return {};
		return SwitchGpuJobRecord::parse(bytes, size);
	}
};
