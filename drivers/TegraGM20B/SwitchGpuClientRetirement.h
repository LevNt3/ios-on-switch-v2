// SPDX-License-Identifier: MIT
#pragma once

void AGXDeviceUserClient::accountRelease(Bo *bo)
{
	if (bo->handle && (bo->pool_va || bo->chunked))
		pool_bytes_ -= bo->bytes;
	if (bo->handle && bo->smmuCompressible)
		smmu_compressible_bytes_ -= bo->bytes;
	if (bo->handle && bo->pool_va && (bo->flags & TegraGM20BBoControl))
		control_bytes_ -= bo->controlCharge;
#ifdef KERNEL
	if (SWITCH_GPU_OWNER_COUNTS && bo->handle && !bo->parkReclaimed)
		ownerMemory_.change(bo->ownerKind, bo->bytes, false);
#else
	if (SWITCH_GPU_OWNER_COUNTS && bo->handle)
		ownerMemory_.change(bo->ownerKind, bo->bytes, false);
#endif
}

void AGXDeviceUserClient::readyBo(Bo *bo)
{
#ifdef KERNEL
	if (bo->parkState == SwitchGpuParkState::Reclaiming && !bo->bindings && !bo->zombieLink) {
		parkFinishReclaimLocked(bo);
		return;
	}
#endif
	if (!bo->zombieLink || bo->bindings)
		return;
	*bo->zombieLink = bo->next;
	if (bo->next)
		bo->next->zombieLink = bo->zombieLink;
	bo->zombieLink = nullptr;
	accountRelease(bo);
	bo->next = readyBos_;
	readyBos_ = bo;
	__atomic_store_n(&retirementPending_, 1u, __ATOMIC_RELEASE);
}

void AGXDeviceUserClient::queueZombie(Bo *bo)
{
	bo->next = zombies_;
	bo->zombieLink = &zombies_;
	if (zombies_)
		zombies_->zombieLink = &bo->next;
	zombies_ = bo;
	readyBo(bo);
}

void AGXDeviceUserClient::scheduleRetirement()
{
	if (!__atomic_load_n(&retirementPending_, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&retirementStopped_, __ATOMIC_ACQUIRE))
		return;
	__atomic_add_fetch(&retirementEpoch_, 1u, __ATOMIC_RELEASE);
	thread_call_enter(retireCall_);
}

// A kept writer promise is released by its job's end or, after a kill of its channel, by retirement.
void AGXDeviceUserClient::retirementFence(void *owner)
{
	auto *client = static_cast<AGXDeviceUserClient *>(owner);
	if (__atomic_load_n(&client->promisesKept_, __ATOMIC_RELAXED))
		__atomic_store_n(&client->retirementPending_, 1u, __ATOMIC_RELEASE);
	client->scheduleRetirement();
}

void AGXDeviceUserClient::retirementWork(thread_call_param_t owner, thread_call_param_t)
{
	static_cast<AGXDeviceUserClient *>(owner)->retireBatch();
}

void AGXDeviceUserClient::chanRetireWork(thread_call_param_t owner, thread_call_param_t)
{
	static_cast<AGXDeviceUserClient *>(owner)->retireChannels();
}

// Detached channels tear down off lock_ and submitGate_. Taking submitLocks_[slot] first
// waits out any room wait that dropped submitGate_ while still referencing the channel.
void AGXDeviceUserClient::retireChannels()
{
	for (;;) {
		tgm_chan *chan = nullptr;
		uint32_t slot = kMaxChannels;
		IOLockLock(lock_);
		for (uint32_t i = 0; i < kMaxChannels; ++i) {
			if (retiringChans_[i].chan) {
				chan = retiringChans_[i].chan;
				retiringChans_[i].chan = nullptr;
				slot = i;
				break;
			}
		}
		IOLockUnlock(lock_);
		if (!chan)
			return;
		IOLockLock(submitLocks_[slot]);
		IOLockUnlock(submitLocks_[slot]);
		tgm_chan_del(&chan);
		IOLockLock(lock_);
		__atomic_store_n(&retiringChans_[slot].active, false, __ATOMIC_RELEASE);
		retiringChans_[slot].queue = 0;
		retiringChans_[slot].resetGeneration = 0;
		if (!__atomic_load_n(&retirementStopped_, __ATOMIC_ACQUIRE)) {
			releasePromises(false);
			scheduleRetirement();
		}
		IOLockWakeup(lock_, &retiringChans_, false);
		IOLockUnlock(lock_);
	}
}

void AGXDeviceUserClient::snapshotBindingSlotLocked(RetiredBinding *record, uint32_t slot) const
{
	record->snapshots[slot] = {};
	if (chans_[slot]) {
		switch_gpu_chan_next_token(chans_[slot], &record->snapshots[slot]);
		record->snapshots[slot].value = uint32_t(record->snapshots[slot].value - 1);
		// its retirement (and the bind epoch behind it) waits for that seqno's interrupt
		tgm_chan_need(chans_[slot], uint32_t(record->snapshots[slot].value));
	} else if (retiringChans_[slot].active) {
		record->snapshots[slot] = {0, retiringChans_[slot].resetGeneration,
					   SWITCH_GPU_ENGINE_GM20B, retiringChans_[slot].queue};
	}
}

void AGXDeviceUserClient::sealRetiredLocked(uint64_t publishedGen)
{
	uint32_t newlyWaiting = 0;
	for (auto *record = retired_; record; record = record->next) {
		if (!record->unsealed)
			continue;
		record->unsealed = false;
		record->submitWaitGen = publishedGen;
		record->submitWaitMask = 0;
		for (uint32_t slot = 0; slot < kMaxChannels; ++slot) {
			const uint64_t active =
				__atomic_load_n(&submitActive_[slot], __ATOMIC_ACQUIRE);
			if ((active & 1u) && (active >> 1) < publishedGen) {
				record->submitWaitMask |= (1u << slot);
				newlyWaiting |= (1u << slot);
				continue;
			}
			if (chans_[slot]) {
				switch_gpu_backing_token current = {};
				switch_gpu_chan_next_token(chans_[slot], &current);
				const uint32_t last = uint32_t(current.value - 1);
				if (record->snapshots[slot].engine != SWITCH_GPU_ENGINE_GM20B ||
				    record->snapshots[slot].queue != current.queue ||
				    record->snapshots[slot].reset_generation !=
					    current.reset_generation ||
				    uint32_t(record->snapshots[slot].value) != last)
					snapshotBindingSlotLocked(record, slot);
			} else if (retiringChans_[slot].active) {
				snapshotBindingSlotLocked(record, slot);
			}
		}
	}
	if (newlyWaiting) {
		// Dekker pair with SubmitJob exit: publish wait bits before re-checking submitActive_.
		__atomic_fetch_or(&submitRetireWaitMask_, newlyWaiting, __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		uint32_t waitMask = 0;
		for (auto *record = retired_; record; record = record->next) {
			uint32_t pending = record->submitWaitMask & newlyWaiting;
			while (pending) {
				const uint32_t slot = uint32_t(__builtin_ctz(pending));
				pending &= pending - 1;
				const uint64_t active =
					__atomic_load_n(&submitActive_[slot], __ATOMIC_ACQUIRE);
				if (!((active & 1u) && (active >> 1) < record->submitWaitGen)) {
					snapshotBindingSlotLocked(record, slot);
					record->submitWaitMask &= ~(1u << slot);
				}
			}
			waitMask |= record->submitWaitMask;
		}
		__atomic_store_n(&submitRetireWaitMask_, waitMask, __ATOMIC_RELEASE);
	}
}

bool AGXDeviceUserClient::bindingIdle(RetiredBinding *binding)
{
	while (binding->submitWaitMask) {
		uint32_t pending = binding->submitWaitMask;
		while (pending) {
			const uint32_t slot = uint32_t(__builtin_ctz(pending));
			pending &= pending - 1;
			const uint64_t active =
				__atomic_load_n(&submitActive_[slot], __ATOMIC_ACQUIRE);
			if ((active & 1u) && (active >> 1) < binding->submitWaitGen)
				return false;
			snapshotBindingSlotLocked(binding, slot);
			binding->submitWaitMask &= ~(1u << slot);
		}
	}
	for (uint32_t slot = 0; slot < kMaxChannels; ++slot) {
		const auto &snapshot = binding->snapshots[slot];
		if (!snapshot.engine)
			continue;
		if (chans_[slot]) {
			switch_gpu_backing_token current = {};
			switch_gpu_chan_next_token(chans_[slot], &current);
			if (snapshot.queue == current.queue &&
			    snapshot.reset_generation == current.reset_generation &&
			    !tgm_chan_error(chans_[slot]) &&
			    int32_t(tgm_chan_completed(chans_[slot]) - uint32_t(snapshot.value)) <
				    0)
				return false;
		} else if (retiringChans_[slot].active &&
			   snapshot.queue == retiringChans_[slot].queue &&
			   snapshot.reset_generation == retiringChans_[slot].resetGeneration) {
			return false;
		}
	}
	return true;
}

void AGXDeviceUserClient::finishRetiredLocked(RetiredBinding *ready)
{
	while (ready) {
		auto *next = ready->next;
		noteBind(TGM_BIND_GONE, ready->va, ready->range, ready->bo, 0, ready->kind);
		if (ready->bo) {
			--ready->bo->bindings;
			readyBo(ready->bo);
		}
		IODelete(ready, RetiredBinding, 1);
		ready = next;
	}
}

#ifdef KERNEL
void AGXDeviceUserClient::l2FlushDone(void *arg, int status)
{
	auto *batch = static_cast<L2FlushBatch *>(arg);
	auto *client = batch->client;
	auto *ready = batch->ready;
	IODelete(batch, L2FlushBatch, 1);
	if (status < 0)
		tgm_ltc_flush();
	IOLockLock(client->lock_);
	client->finishRetiredLocked(ready);
	--client->pendingL2Flushes_;
	IOLockWakeup(client->lock_, &client->pendingL2Flushes_, false);
	client->scheduleRetirement();
	IOLockUnlock(client->lock_);
}
#endif

void AGXDeviceUserClient::retireBatch()
{
	constexpr uint32_t batch = 64;
	IOLockLock(lock_);
	if (__atomic_load_n(&retirementStopped_, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(lock_);
		return;
	}
	if (!retireRemaining_) {
		retireRemaining_ = retiredCount_;
		retireScanEpoch_ = __atomic_load_n(&retirementEpoch_, __ATOMIC_ACQUIRE);
	}
	bool clean[batch] = {};
	uint32_t readyCount = 0;
	const auto bindingExternal = [&](const RetiredBinding *binding) {
		for (uint32_t slot = 0; slot < kMaxChannels; ++slot) {
			const auto &snapshot = binding->snapshots[slot];
			if (!snapshot.engine || !chans_[slot])
				continue;
			switch_gpu_backing_token current = {};
			switch_gpu_chan_next_token(chans_[slot], &current);
			if (snapshot.queue == current.queue &&
			    snapshot.reset_generation == current.reset_generation &&
			    !tgm_chan_visible_at(chans_[slot], uint32_t(snapshot.value)))
				return false;
		}
		return true;
	};
	for (uint32_t checked = 0; retired_ && retireRemaining_ && checked < batch; ++checked) {
		auto *record = retired_;
		retired_ = record->next;
		if (!retired_)
			retiredTail_ = &retired_;
		--retireRemaining_;
		if (bindingIdle(record)) {
			--retiredCount_;
			clean[readyCount++] = bindingExternal(record);
			uint64_t from = 0, span = 0;
			if (record->mapping &&
			    !switch_gpu_mapping_span(record->mapping, &from, &span)) {
				record->mapFrom = from;
				record->mapEnd = from + span;
			} else {
				record->mapFrom = record->va;
				record->mapEnd = record->va + record->range;
			}
			record->next = unmapping_;
			unmapping_ = record;
		} else {
			record->next = nullptr;
			*retiredTail_ = record;
			retiredTail_ = &record->next;
		}
	}
	auto *ready = unmapping_;
	logFaultBindings();
	releasePromises(false);
	IOLockUnlock(lock_);
	uint32_t idx = readyCount;
	bool needsL2Flush = false;
	for (auto *record = ready; record; record = record->next) {
		const bool external = idx ? clean[--idx] : false;
		IOLockLock(unmapLock_);
		if (record->mapping) {
			if (external)
				switch_gpu_mapping_mark_l2_clean(record->mapping);
			if (record->needsL2Flush ||
			    switch_gpu_mapping_needs_ltc_flush(record->mapping))
				needsL2Flush = true;
			switch_gpu_mapping_mark_l2_flushed(record->mapping);
			switch_gpu_vm_unmap(vm_, &record->mapping);
		} else if (record->needsL2Flush) {
			needsL2Flush = true;
		}
		IOLockUnlock(unmapLock_);
	}
	bool deferredFlush = false;
#ifdef KERNEL
	if (needsL2Flush && ready) {
		auto *flushBatch = IONew(L2FlushBatch, 1);
		if (flushBatch) {
			*flushBatch = {this, ready};
			IOLockLock(lock_);
			++pendingL2Flushes_;
			IOLockUnlock(lock_);
			if (switch_gpu_copy_l2_flush_queued(l2FlushDone, flushBatch, 0) == 0) {
				deferredFlush = true;
			} else {
				IOLockLock(lock_);
				--pendingL2Flushes_;
				IOLockWakeup(lock_, &pendingL2Flushes_, false);
				IOLockUnlock(lock_);
				IODelete(flushBatch, L2FlushBatch, 1);
			}
		}
		if (!deferredFlush)
			tgm_ltc_flush();
	}
#else
	if (needsL2Flush)
		tgm_ltc_flush();
#endif
	IOLockLock(lock_);
	unmapping_ = nullptr;
	if (!deferredFlush)
		finishRetiredLocked(ready);
	installPendingBinds();
	Bo *release = nullptr;
	for (uint32_t count = 0; readyBos_ && count < batch; ++count) {
		auto *bo = readyBos_;
		readyBos_ = bo->next;
		bo->next = release;
		release = bo;
	}
	Left left = {release, boIndex_.takeRetired(), bindTable_.takeRetired()
#ifdef KERNEL
							      ,
		     nullptr
#endif
	};
#ifdef KERNEL
	BoIndex::Table *retiredTokens = tokenIndex_.takeRetired();
#endif
	const bool mutation = submitGate_.mutating();
	uint32_t waitMask = 0;
	for (auto *record = retired_; record; record = record->next)
		waitMask |= record->submitWaitMask;
	__atomic_store_n(&submitRetireWaitMask_, waitMask, __ATOMIC_RELEASE);
	__atomic_store_n(&retirementPending_, unsigned(retired_ || readyBos_), __ATOMIC_RELEASE);
	const bool again = readyBos_ || retireRemaining_ ||
			   retireScanEpoch_ != __atomic_load_n(&retirementEpoch_, __ATOMIC_ACQUIRE);
	if (again && !__atomic_load_n(&retirementStopped_, __ATOMIC_ACQUIRE))
		thread_call_enter(retireCall_);
	IOLockWakeup(lock_, &retired_, false);
	IOLockUnlock(lock_);
#ifdef KERNEL
	BoIndex::releaseRetired(retiredTokens);
#endif
	if (!left.bos && !left.indexes && !left.bindings)
		return;
	if (!mutation && passSubmitters(false)) {
		dropLeft(left);
		return;
	}
	IOLockLock(lock_);
	keepLeft(left);
	IOLockUnlock(lock_);
	thread_call_enter(releaseCall_);
}

// Every SubmitJob finds the connection's BOs and bindings inside its channel's submit lock, without lock_: once each
// submit lock was taken after something left the tables, no job can still hold it. Not under lock_ (SubmitJob takes
// lock_ inside its submit lock). Without `wait`, false at the first lock held: a submit lock is held across a full
// ring's wait, which waits for the GPU, which may wait for the bind epoch only retireBatch releases.
bool AGXDeviceUserClient::passSubmitters(bool wait)
{
	for (IOLock *lock : submitLocks_) {
		if (wait)
			IOLockLock(lock);
		else if (!IOLockTryLock(lock))
			return false;
		IOLockUnlock(lock);
	}
	return true;
}

void AGXDeviceUserClient::dropLeft(const Left &left)
{
	for (Bo *bo = left.bos; bo;) {
		Bo *next = bo->next;
		releaseBo(bo);
		bo = next;
	}
	boIndex_.releaseRetired(left.indexes);
	BindingTable::releaseRetired(left.bindings);
#ifdef KERNEL
	for (switch_gpu_resource_set *set = left.sets; set;) {
		switch_gpu_resource_set *next = *switch_gpu_set_retired_link(set);
		*switch_gpu_set_retired_link(set) = nullptr;
		switch_gpu_set_put(set);
		set = next;
	}
#endif
}

// lock_ held: `left` waits for releaseLeft
void AGXDeviceUserClient::keepLeft(const Left &left)
{
	const auto append = [](auto *&chain, auto *more, auto link) {
		auto **at = &chain;
		while (*at)
			at = &((*at)->*link);
		*at = more;
	};
	append(left_.bos, left.bos, &Bo::next);
	append(left_.indexes, left.indexes, &BoIndex::Table::retired);
	append(left_.bindings, left.bindings, &BindingTable::Snapshot::retired);
#ifdef KERNEL
	auto **at = &left_.sets;
	while (*at)
		at = switch_gpu_set_retired_link(*at);
	*at = left.sets;
#endif
}

// releaseCall_'s: what retireBatch could not give back without waiting, for a submit lock or for a gated method, which
// may hold a BO across a drop of lock_ (exec's resolved uses, nativeSurfaceView's source)
void AGXDeviceUserClient::releaseLeft()
{
	IOLockLock(lock_);
	const Left left = left_;
	left_ = {};
#ifdef KERNEL
	if (left.bos || left.indexes || left.bindings || left.sets || reclaimDeferredCount_)
		submitGate_.waitMutationEnd(lock_);
	const uint64_t reclaimSeq = reclaimDeferredCount_ ? reclaimSeq_ : 0u;
	IOLockUnlock(lock_);
	if (!left.bos && !left.indexes && !left.bindings && !left.sets && !reclaimSeq)
		return;
	passSubmitters(true);
	dropLeft(left);
	if (reclaimSeq)
		drainDeferredReclaims(reclaimSeq);
#else
	if (left.bos || left.indexes || left.bindings)
		submitGate_.waitMutationEnd(lock_);
	IOLockUnlock(lock_);
	if (!left.bos && !left.indexes && !left.bindings)
		return;
	passSubmitters(true);
	dropLeft(left);
#endif
}

void AGXDeviceUserClient::releaseWork(thread_call_param_t owner, thread_call_param_t)
{
	static_cast<AGXDeviceUserClient *>(owner)->releaseLeft();
}

// lock_ held: the bindings as they are now become what SubmitJob reads; the copy they replace waits for retireBatch.
void AGXDeviceUserClient::publishBindings(BindingTable::Snapshot *made)
{
	const uint64_t nextGen = bindGen_ + 1;
	bindTable_.publish(made, binds_, nbinds_, nextGen, bindIssued_);
	bumpBindGen();
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	sealRetiredLocked(nextGen);
	__atomic_store_n(&retirementPending_, 1u, __ATOMIC_RELEASE);
	scheduleRetirement();
}

// lock_ held. The PTEs of retired bindings in [va, va + bytes) go now, so a new mapping can take the range; their pages
// stay until the GPU work that may use them completes. A record retireBatch is unmapping is waited for (unmapLock_), never
// the GPU.
void AGXDeviceUserClient::takeRetiredOverlaps(uint64_t va, uint64_t bytes)
{
	const uint64_t end = va + bytes;
	const auto overlaps = [=](const RetiredBinding *record) {
		uint64_t from = 0, span = 0;
		return !switch_gpu_mapping_span(record->mapping, &from, &span) && from < end &&
		       va < from + span;
	};
	const auto unmapRecord = [&](RetiredBinding *record) {
		if (switch_gpu_mapping_needs_ltc_flush(record->mapping))
			record->needsL2Flush = true;
		switch_gpu_mapping_mark_l2_flushed(record->mapping);
		switch_gpu_vm_unmap(vm_, &record->mapping);
		noteBind(TGM_BIND_GONE, record->va, record->range, record->bo, 0, record->kind);
	};
	for (auto *record = retired_; record; record = record->next)
		if (record->mapping && overlaps(record))
			unmapRecord(record);
	bool unmappingOverlap = false;
	for (const auto *record = unmapping_; record; record = record->next)
		if (record->mapFrom < end && va < record->mapEnd) {
			unmappingOverlap = true;
			break;
		}
	if (!unmappingOverlap)
		return;
	IOLockLock(unmapLock_);
	for (auto *record = unmapping_; record; record = record->next)
		if (record->mapping && overlaps(record))
			unmapRecord(record);
	IOLockUnlock(unmapLock_);
}

void AGXDeviceUserClient::retire(RetiredBinding *record)
{
	for (uint32_t slot = 0; slot < kMaxChannels; ++slot)
		snapshotBindingSlotLocked(record, slot);
	record->submitWaitMask = 0;
	record->submitWaitGen = 0;
	record->unsealed = true;
	record->needsL2Flush = false;
	record->next = nullptr;
	*retiredTail_ = record;
	retiredTail_ = &record->next;
	++retiredCount_;
	__atomic_store_n(&retirementPending_, 1u, __ATOMIC_RELEASE);
}

void AGXDeviceUserClient::reap(bool force)
{
	if (!force)
		return;
	bool needsL2Flush = false;
	RetiredBinding *reaped = retired_;
	retired_ = nullptr;
	retiredTail_ = &retired_;
	retiredCount_ = retireRemaining_ = 0;
	for (auto *record = reaped; record; record = record->next) {
		if (record->needsL2Flush || switch_gpu_mapping_needs_ltc_flush(record->mapping))
			needsL2Flush = true;
		switch_gpu_mapping_mark_l2_flushed(record->mapping);
		switch_gpu_vm_unmap(vm_, &record->mapping);
	}
	if (needsL2Flush)
		tgm_ltc_flush();
	while (reaped) {
		auto *record = reaped;
		reaped = record->next;
		if (record->bo) {
			--record->bo->bindings;
			readyBo(record->bo);
		}
		IODelete(record, RetiredBinding, 1);
	}
	while (readyBos_) {
		auto *bo = readyBos_;
		readyBos_ = bo->next;
		releaseBo(bo);
	}
	__atomic_store_n(&submitRetireWaitMask_, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&retirementPending_, 0u, __ATOMIC_RELEASE);
}

void AGXDeviceUserClient::drainResources()
{
	IOLockLock(lock_);
	submitGate_.close(lock_);
	__atomic_store_n(&retirementStopped_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
	parkUnlinkAllLocked();
#endif
	IOLockUnlock(lock_);
	events_.stop();
	resources_.stop();
	releaseMappings();
#ifdef KERNEL
	drainParkedRanges();
#endif
#if TGM_DEBUG_PROBES
	tgm_readback_closed(this);
#endif
	IOLockLock(lock_);
	releaseCpuLeases();
	releasePromises(true);
	hangHolder_ = current_thread();
	for (auto &chan : chans_)
		tgm_chan_del(&chan);
	destroySets();
	for (auto &channel : eventChannels_)
		channel.reset();
	for (auto &admission : admissions_)
		admission.end();
	bzero(admissionCookies_, sizeof(admissionCookies_));
	hangHolder_ = nullptr;
	IOLockUnlock(lock_);
	// Channel destruction drains the callbacks before their preallocated work is cancelled.
	if (chanRetireCall_)
		thread_call_cancel_wait(chanRetireCall_);
	for (auto &retiring : retiringChans_) {
		if (retiring.chan)
			tgm_chan_del(&retiring.chan);
		retiring = {};
	}
	if (retireCall_)
		thread_call_cancel_wait(retireCall_);
#ifdef KERNEL
	IOLockLock(lock_);
	while (pendingL2Flushes_)
		IOLockSleep(lock_, &pendingL2Flushes_, THREAD_UNINT);
	IOLockUnlock(lock_);
#endif
	if (wakeCall_)
		thread_call_cancel_wait(wakeCall_);
	if (releaseCall_)
		thread_call_cancel_wait(releaseCall_);
	IOLockLock(lock_);
	while (nbinds_)
		unbindOverlaps(binds_[0].va, binds_[0].range, nullptr);
	boIndex_.clear();
#ifdef KERNEL
	tokenIndex_.clear();
	parkedCount_ = 0;
#endif
	bumpBoGen();
	bumpBindGen();
	while (bos_) {
		auto *bo = bos_;
		bos_ = bo->next;
		queueZombie(bo);
	}
	reap(true);
	const Left left = left_;
	left_ = {};
	IOLockUnlock(lock_);
	dropLeft(left);
	scheduleOrphanRelease();
}

// lock_ held. The BO leaves the index and published bindings without closing submitGate_: any SubmitJob in flight that
// resolved an older bind generation is tracked via submitActive_ until it finishes and its GPU fence retires.
IOReturn AGXDeviceUserClient::boFree(const TegraGM20BAbiBoFree *in)
{
#if TGM_STATS
	const uint64_t start = nowNs();
#endif
	Bo **p = findLink(in->handle);
	if (!*p)
		return kIOReturnBadArgument;
	const IOReturn freed = freeBo(p);
#if TGM_STATS
	if (!freed)
		tgm_stats_bo_free(nowNs() - start);
#endif
	return freed;
}

AGXDeviceUserClient::Bo **AGXDeviceUserClient::findLink(uint64_t handle)
{
	Bo **p = &bos_;
	while (*p && (*p)->handle != handle)
		p = &(*p)->next;
	return p;
}

IOReturn AGXDeviceUserClient::freeBo(Bo **p)
{
	Bo *bo = *p;
	bool bound = false;
	if (bo->bindings) {
		for (uint32_t i = 0; i < nbinds_ && !bound; i++)
			bound = binds_[i].bo == bo;
	}
	BindingTable::Snapshot *snapshot = bound ? BindingTable::prepare(nbinds_) : nullptr;
	if (bound && !snapshot)
		return kIOReturnNoMemory;
	*p = bo->next;
#ifdef KERNEL
	parkUnlinkLocked(bo, false);
	if (bo->parkState != SwitchGpuParkState::Live) {
		if (parkedCount_)
			--parkedCount_;
		dropParkedMappingLocked(bo->token);
	}
	bo->parkedVa = 0;
	if (bo->token)
		tokenIndex_.erase(bo->token);
#else
	switch_gpu_backing_member_freed(bo->backing);
#endif
	boIndex_.erase(bo->handle);
	bumpBoGen();
	if (bound) {
		for (uint32_t i = 0; i < nbinds_;) {
			if (binds_[i].bo == bo) {
				unbindOverlaps(binds_[i].va, binds_[i].range, bo);
			} else {
				i++;
			}
		}
	}
	if (snapshot)
		publishBindings(snapshot);
	queueZombie(bo);
	scheduleRetirement();
	return kIOReturnSuccess;
}

// Whole binds of `only` (BoFree) or every bind (close) in the range retire.
void AGXDeviceUserClient::unbindOverlaps(uint64_t va, uint64_t range, Bo *only)
{
	if (!range) {
		scheduleRetirement();
		return;
	}
	const uint64_t end = va + range;
	for (uint32_t i = switch_gpu_binding_first_overlap(binds_, nbinds_, va);
	     i < nbinds_ && binds_[i].va < end;) {
		Binding &b = binds_[i];
		if (va < b.va + b.range && (!only || b.bo == only)) {
			if (only)
				noteBind(TGM_BIND_FREED, b.va, b.range, b.bo, b.bo_offset,
					 b.retirement->kind);
			retire(b.retirement);
			--nbinds_;
			memmove(&binds_[i], &binds_[i + 1], sizeof(Binding) * (nbinds_ - i));
		} else {
			i++;
		}
	}
	scheduleRetirement();
}

#include "SwitchGpuClientBinds.h"
