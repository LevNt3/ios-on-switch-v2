// SPDX-License-Identifier: MIT
// A connection's binds: cuts, maps, the bind epoch, and the fault lines that name a binding.
#pragma once

// A padded compressed binding's PTEs reach to the 64 KiB granule past b.va + b.range; overlap
// and retirement checks use that full mapped end while logical binding bounds stay b.range.
template <typename B> static inline uint64_t switch_gpu_binding_mapped_end(const B &b)
{
	uint64_t from = 0, bytes = 0;
	const uint64_t logicalEnd = b.va + b.range;
	if (b.retirement && b.retirement->mapping &&
	    !switch_gpu_mapping_span(b.retirement->mapping, &from, &bytes) &&
	    from + bytes > logicalEnd)
		return from + bytes;
	return logicalEnd;
}

// lock_ held; spare: two records, taken as a binding cut at an edge needs one for what stays on each side, and room for
// two more bindings. [va, va + range) leaves every binding: what a binding keeps below and above it stays bound with its
// PTEs, and its part in the range retires after the GPU work that may use it (now: no such work is queued, so its PTEs
// go at once). What a cut 128 KiB page keeps outside the range is installed once that page's PTE is gone; while it waits
// the connection's submissions wait for the bind epoch. replace: a Map takes the range. On an error before any binding
// changed, that binding and the ones after it are untouched.
IOReturn AGXDeviceUserClient::cutOverlaps(uint64_t va, uint64_t range, bool now, bool replace,
					  RetiredBinding **spare)
{
	const uint64_t end = va + range;
	for (uint32_t i = switch_gpu_binding_first_overlap(binds_, nbinds_, va,
							   switch_gpu_binding_mapped_end<Binding>);
	     i < nbinds_ && binds_[i].va < end;) {
		const Binding b = binds_[i];
		const uint64_t bEnd = switch_gpu_binding_mapped_end(b);
		if (va >= bEnd) {
			++i;
			continue;
		}
		auto *record = b.retirement;
		tgm_mem *const mem = b.bo ? b.bo->mem : nullptr;
		const int readOnly = int(b.bo && b.bo->readOnly);
		const bool wasPending = switch_gpu_mapping_pending(record->mapping);
		switch_gpu_mapping *below = nullptr, *taken = record->mapping, *above = nullptr;
		if (b.va < va || b.va + b.range > end) {
			const int error = switch_gpu_vm_split(vm_, &record->mapping, mem,
							      record->kind, readOnly, record->vol,
							      va, range, &below, &taken, &above);
			if (error)
				return ioreturn(error);
		}
		--nbinds_;
		memmove(&binds_[i], &binds_[i + 1], sizeof(Binding) * (nbinds_ - i));
		const auto keep = [&](switch_gpu_mapping *part) -> RetiredBinding * {
			uint64_t from = 0, bytes = 0;
			if (switch_gpu_mapping_span(part, &from, &bytes))
				return nullptr;
			auto *kept = *spare;
			*spare++ = nullptr;
			*kept = {nullptr,      from,        bytes, b.bo, part, {},
				 record->kind, record->vol, 0,     0,    0,    false,
				 false,        false,       0,     0};
			if (b.bo)
				++b.bo->bindings;
			const uint32_t at = switch_gpu_binding_upper(binds_, nbinds_, from);
			memmove(&binds_[at + 1], &binds_[at], sizeof(Binding) * (nbinds_ - at));
			binds_[at] = {from, bytes, b.bo, b.bo_offset + (from - b.va), kept};
			++nbinds_;
			i = at + 1;
			return kept;
		};
		RetiredBinding *const kept[] = {keep(below), keep(above)};
		record->va = b.va > va ? b.va : va;
		record->range = (b.va + b.range < end ? b.va + b.range : end) - record->va;
		noteBind(replace ? TGM_BIND_REPLACED : TGM_BIND_UNMAP, record->va, record->range,
			 b.bo, b.bo_offset + (record->va - b.va), record->kind);
		record->mapping = taken;
		// The snapshot of the work that may still use the cut PTEs is taken before a bind epoch for what they hold
		// up is published: a submission that reads the new epoch is then never in it, so never waits on itself.
		retire(record);
		// Pure unmaps defer L2 flush and TLB invalidation to retireBatch off lock_ and submitGate_.
		if (now && replace) {
			if (switch_gpu_mapping_needs_ltc_flush(record->mapping))
				record->needsL2Flush = true;
			switch_gpu_mapping_mark_l2_flushed(record->mapping);
			switch_gpu_vm_unmap(vm_, &record->mapping);
			switch_gpu_mapping *const parts[] = {below, above};
			for (auto *part : parts)
				if (switch_gpu_mapping_pending(part))
					switch_gpu_vm_install(vm_, part, mem, record->kind,
							      readOnly, record->vol);
		} else if (switch_gpu_mapping_pending(below) || switch_gpu_mapping_pending(above)) {
			const uint32_t epoch = issueBind();
			for (auto *part : kept)
				if (part && switch_gpu_mapping_pending(part->mapping))
					part->epoch = wasPending ? record->epoch : epoch;
		}
	}
	scheduleRetirement();
	return kIOReturnSuccess;
}

// lock_ held; [op.va, op.va + op.range) is free of bindings. The new binding's PTEs go in now, or with queued, in
// retirement after the work queued before this Map completes, its submissions from now on waiting for the bind epoch.
// No bo: a MapSparse, a binding of no BO whose pages read 0. record is consumed either way.
IOReturn AGXDeviceUserClient::mapRange(const TegraGM20BAbiBindOp &op, Bo *bo,
				       RetiredBinding *record, bool queued)
{
	const uint8_t kind = bo ? uint8_t(op.kind) : 0, vol = op.op == TegraGM20BBindMapVolatile;
	const uint64_t offset = bo ? op.bo_offset : 0;
	const uint64_t mappedRange =
		bo && bo->mem
			? switch_gpu_vm_mapped_range(bo->mem, op.va, op.bo_offset, op.range, kind)
			: op.range;
	const uint64_t retireRange = mappedRange > op.range ? mappedRange : op.range;
	switch_gpu_mapping *mapping = nullptr;
	if (!queued)
		takeRetiredOverlaps(op.va, retireRange);
	const int err =
		!bo ? switch_gpu_vm_sparse(vm_, op.va, op.range, int(!queued), &mapping)
		: !switch_gpu_vm_volatile_kind_ok(kind, vol) ? -22
		: queued ? switch_gpu_vm_prepare(vm_, op.va, op.range, bo->mem, op.bo_offset, kind,
						 &mapping)
			 : switch_gpu_vm_map_volatile(vm_, op.va, op.range, bo->mem, op.bo_offset,
						      kind, int(bo->readOnly), vol, &mapping);
	noteBind(err ? TGM_BIND_REFUSED : TGM_BIND_MAP, op.va, op.range, bo, offset, kind);
	if (err) {
		IODelete(record, RetiredBinding, 1);
		return ioreturn(err);
	}
	*record = {nullptr, op.va, op.range, bo,    mapping, {},    kind, vol,
		   0,       0,     0,        false, false,   false, 0,    0};
	if (bo)
		++bo->bindings;
	const uint32_t at = switch_gpu_binding_upper(binds_, nbinds_, op.va);
	memmove(&binds_[at + 1], &binds_[at], sizeof(Binding) * (nbinds_ - at));
	binds_[at] = {op.va, op.range, bo, offset, record};
	++nbinds_;
	if (queued) {
		record->epoch = issueBind();
		scheduleRetirement();
	}
	return kIOReturnSuccess;
}

// Whether `binding` is already what `op` asks for, `bo` being the op's BO: none for a MapSparse, whose handle, offset
// and kind mean nothing.
bool AGXDeviceUserClient::bindingIs(const Binding &binding, const TegraGM20BAbiBindOp &op,
				    const Bo *bo)
{
	const bool sparse = op.op == TegraGM20BBindMapSparse;
	if (op.op == TegraGM20BBindUnmap || binding.va != op.va || binding.range != op.range ||
	    binding.bo != bo || (bo == nullptr) != sparse)
		return false;
	return sparse ||
	       (binding.bo_offset == op.bo_offset && binding.retirement->kind == op.kind &&
		binding.retirement->vol == (op.op == TegraGM20BBindMapVolatile));
}

// lock_ held. Whether [va, va + range) has PTEs, live or retiring, that work queued now could still use (a killed or
// replaced channel's work counts as done, as bindingIdle counts it). A range nothing held maps at once. The records
// retireBatch is unmapping lose their mappings under unmapLock_ alone, so they are read under it.
bool AGXDeviceUserClient::workQueued(uint64_t va, uint64_t range) const
{
	const uint32_t first = switch_gpu_binding_first_overlap(
		binds_, nbinds_, va, switch_gpu_binding_mapped_end<Binding>);
	bool held = range != 0 && first < nbinds_ && binds_[first].va < va + range;
	const auto holds = [&](const RetiredBinding *list) {
		for (const auto *record = list; record; record = record->next) {
			uint64_t from = 0, bytes = 0;
			if (switch_gpu_mapping_installed(record->mapping) &&
			    !switch_gpu_mapping_span(record->mapping, &from, &bytes) &&
			    from < va + range && va < from + bytes)
				return true;
		}
		return false;
	};
	held = held || holds(retired_);
	if (!held && unmapping_) {
		bool mayOverlap = false;
		for (const auto *record = unmapping_; record; record = record->next)
			if (record->mapFrom < va + range && va < record->mapEnd) {
				mayOverlap = true;
				break;
			}
		if (mayOverlap) {
			IOLockLock(unmapLock_);
			held = holds(unmapping_);
			IOLockUnlock(unmapLock_);
		}
	}
	if (!held)
		return false;
	for (uint32_t slot = 0; slot < kMaxChannels; ++slot) {
		if (__atomic_load_n(&submitActive_[slot], __ATOMIC_ACQUIRE) & 1u)
			return true;
		if (retiringChans_[slot].active)
			return true;
		if (chans_[slot] && !tgm_chan_error(chans_[slot]) &&
		    int32_t(tgm_chan_completed(chans_[slot]) - tgm_chan_submitted(chans_[slot])) <
			    0)
			return true;
	}
	return false;
}

// lock_ held. A bind whose PTEs wait for retirement: this connection's submissions from now on acquire, on the GPU, the
// bind epoch it returns, which installPendingBinds releases once every pending PTE of that epoch and the ones before it
// is in place.
uint32_t AGXDeviceUserClient::issueBind()
{
	++bindIssued_;
	tgm_vm_bind_wait(vm_, fence_gpu_ + kBindEpochWord * 4, fence_va_ + kBindEpochWord,
			 bindIssued_);
	__atomic_store_n(&retirementPending_, 1u, __ATOMIC_RELEASE);
	return bindIssued_;
}

// lock_ held. Pending PTEs go in once no retired binding over their range keeps PTEs (the work before the bind is done:
// retireBatch removed them). The bind epoch moves to the one before the oldest that still waits. It never waits for a
// later epoch: a binding issued after a submission read its epoch can be held up by that very submission (its BO freed
// and the VA mapped again while it is queued), and the submission's acquire would then never pass.
void AGXDeviceUserClient::installPendingBinds()
{
	if (bindDone_ == bindIssued_)
		return;
	uint32_t done = bindIssued_;
	for (uint32_t i = 0; i < nbinds_; ++i) {
		const Binding &b = binds_[i];
		auto *mapping = b.retirement->mapping;
		if (!switch_gpu_mapping_pending(mapping))
			continue;
		// by its PTEs' span: a cut 128 KiB page's or padded compressed bind's PTE reaches past range
		const uint64_t bEnd = switch_gpu_binding_mapped_end(b);
		const auto holds = [&](const RetiredBinding *record) {
			uint64_t from = 0, bytes = 0;
			return switch_gpu_mapping_installed(record->mapping) &&
			       !switch_gpu_mapping_span(record->mapping, &from, &bytes) &&
			       from < bEnd && b.va < from + bytes;
		};
		bool held = false;
		const RetiredBinding *const lists[] = {retired_, unmapping_};
		for (const auto *list : lists)
			for (const auto *record = list; record && !held; record = record->next)
				held = holds(record);
		if (held) {
			if (int32_t(b.retirement->epoch - 1 - done) < 0)
				done = b.retirement->epoch - 1;
			continue;
		}
		// A failed install (no page tables, or no comptag lines for a compressed kind) keeps its epoch back: work
		// waiting for it would otherwise run on a VA with no PTEs and fault in a process told the bind succeeded.
		// Retirements free page tables and comptag lines, so each one tries the install again; a bind that never maps
		// leaves its waiter on the GPU acquire, which the hang rule kills with a report.
		if (!switch_gpu_vm_install(vm_, mapping, b.bo ? b.bo->mem : nullptr,
					   b.retirement->kind, int(b.bo && b.bo->readOnly),
					   b.retirement->vol))
			continue;
		if (!b.retirement->unmapped)
			IOLog("tegra-gm20b: %s: bind %#llx+%#llx could not be mapped yet; the work "
			      "after it waits\n",
			      owner_, b.va, b.range);
		b.retirement->unmapped = true;
		if (int32_t(b.retirement->epoch - 1 - done) < 0)
			done = b.retirement->epoch - 1;
	}
	if (int32_t(done - bindDone_) <= 0)
		return;
	bindDone_ = done;
	__atomic_store_n(fence_va_ + kBindEpochWord, bindDone_, __ATOMIC_RELEASE);
	__asm__ volatile("dsb oshst" ::: "memory");
}

// lock_ held. A channel killed for an MMU fault gets one line naming the binding over its fault address, after the kill's
// own line (that runs with interrupts off and cannot take lock_ to read the binds); debug kernels add what was around it.
void AGXDeviceUserClient::logFaultBindings()
{
	for (uint32_t slot = 0; slot < kMaxChannels; ++slot) {
		if (!chans_[slot] || faultLogged_[slot] || !tgm_chan_error(chans_[slot]))
			continue;
		faultLogged_[slot] = true;
		const uint64_t fault = tgm_chan_fault_va(chans_[slot]);
		if (!fault)
			continue;
		const Binding *binding = switch_gpu_binding_find(binds_, nbinds_, fault, 1);
		char pages[160] = "", handle[32] = "sparse";
		if (binding)
			switch_gpu_mapping_describe(binding->retirement->mapping, pages,
						    sizeof(pages));
		if (binding && binding->bo)
			snprintf(handle, sizeof(handle), "handle %llu",
				 static_cast<unsigned long long>(binding->bo->handle));
		if (binding)
			IOLog("tegra-gm20b: channel %u fault at %#llx: binding %#llx+%#llx (%s, "
			      "pages %s)\n",
			      slot + 1, fault, binding->va, binding->range, handle, pages);
		else
			IOLog("tegra-gm20b: channel %u fault at %#llx: binding none\n", slot + 1,
			      fault);
		describeFault(slot, fault);
	}
}

#if defined(SWITCH_GPU_FAULT_HISTORY) && SWITCH_GPU_FAULT_HISTORY
static_assert(kMaxChannels == TGM_BIND_CHANNELS, "a note keeps each slot's submitted seqno");

void AGXDeviceUserClient::noteBind(uint8_t op, uint64_t va, uint64_t range, const Bo *bo,
				   uint64_t boOffset, uint8_t kind)
{
	tgm_bind_history *&history = bindHistory_[va >= TGM_KERNEL_VA / 2];
	if (!history) {
		history = static_cast<tgm_bind_history *>(IOMallocZero(sizeof(tgm_bind_history)));
		if (!history)
			return;
	}
	tgm_bind_note n = {};
	n.va = va;
	n.range = range;
	n.bo_offset = boOffset;
	n.ns = nowNs();
	n.op = op;
	n.kind = kind;
	n.origin = TGM_BIND_NO_BO;
	if (bo) {
		n.handle = bo->handle;
		n.bo_bytes = bo->bytes;
		if (bo->wired)
			n.origin = TGM_BIND_IMPORT;
		else if (bo->chunked || bo->smmuCompressible)
			n.origin = TGM_BIND_COMPRESSIBLE;
		else if (bo->pool_va)
			n.origin = TGM_BIND_POOL;
		else
			n.origin = TGM_BIND_ALLOC;
		n.surface = bo->coh ? tgm_coh_surface_id(bo->coh) : 0;
	}
	for (uint32_t i = 0; i < kMaxChannels; i++)
		n.submitted[i] = chans_[i] ? tgm_chan_submitted(chans_[i]) : 0;
	tgm_bind_note_add(history, &n);
}

// The bindings beside the fault VA, and the maps, unmaps and PTE removals near it among the last TGM_BIND_NOTES of its
// half of the address space: newest few before the kill, each with whether the failed job (the kill record's
// killed_first) was already submitted then, and the first two after it.
void AGXDeviceUserClient::describeFault(uint32_t slot, uint64_t va)
{
	const volatile auto *fence = reinterpret_cast<const volatile TegraGM20BAbiFence *>(
		fence_va_ + static_cast<size_t>(slot) * 16);
	const uint32_t failed = fence->killed_first, last = fence->killed_last;
	const uint32_t after = switch_gpu_binding_upper(binds_, nbinds_, va);
	char sides[2][160] = {"none", "none"};
	for (uint32_t side = 0; side < 2; side++) {
		const Binding *b = side == 0 ? (after ? &binds_[after - 1] : nullptr)
					     : (after < nbinds_ ? &binds_[after] : nullptr);
		if (!b || (side == 0 && va < b->va + b->range))
			continue;
		if (b->bo)
			snprintf(sides[side], sizeof(sides[side]),
				 "%#llx+%#llx of BO %llu (%llu bytes at %#llx), kind %#x", b->va,
				 b->range, b->bo->handle, b->bo->bytes, b->bo_offset,
				 b->retirement->kind);
		else
			snprintf(sides[side], sizeof(sides[side]), "%#llx+%#llx sparse", b->va,
				 b->range);
	}
	IOLog("tegra-gm20b: %s channel %u fault VA %#llx (jobs %u-%u failed): below: %s; above: "
	      "%s\n",
	      owner_, slot + 1, va, failed, last, sides[0], sides[1]);
	const tgm_bind_history *history = bindHistory_[va >= TGM_KERNEL_VA / 2];
	uint32_t near[16];
	const uint32_t n =
		history ? tgm_bind_history_near(history, va, TGM_BIND_SLACK, near, 16) : 0;
	const uint64_t now = nowNs(), killed = tgm_chan_killed_ns(chans_[slot]);
	uint32_t shownBefore = 0, shownAfter = 0;
	for (uint32_t i = 0; i < n; i++) {
		const tgm_bind_note &note = history->notes[near[i]];
		const bool late = killed && note.ns > killed;
		uint32_t &shown = late ? shownAfter : shownBefore;
		if (shown == (late ? 2u : 6u))
			continue;
		shown++;
		char line[256];
		tgm_bind_note_format(line, sizeof(line), &note, now, killed, slot, failed);
		IOLog("tegra-gm20b: fault VA %#llx: %s\n", va, line);
	}
	const uint32_t kept = !history                            ? 0u
			      : history->written < TGM_BIND_NOTES ? history->written
								  : TGM_BIND_NOTES;
	IOLog("tegra-gm20b: fault VA %#llx: %u maps and unmaps near it among the last %u of its "
	      "half of the address "
	      "space, which go back %llu ms\n",
	      va, n, kept, history ? tgm_bind_history_span_ns(history, now) / 1000000 : 0);
}
#else
void AGXDeviceUserClient::noteBind(uint8_t, uint64_t, uint64_t, const Bo *, uint64_t, uint8_t)
{
}

void AGXDeviceUserClient::describeFault(uint32_t, uint64_t)
{
}
#endif
