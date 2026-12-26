// SPDX-License-Identifier: MIT
// VM binds, surface layouts, channels, and the hung submission's interlocks (the push scan: TegraGM20BPushScanRun.cpp).
#include "TegraGM20BUserClientInternal.h"
#include "SwitchGpuChannelEpoch.h"
#include "SwitchGpuSurfaceComp.h"
#include "TegraGM20BFencePageABI.h"
#include "TegraGM20BLayoutAsk.h"
#include "TegraGM20BRecord.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"

void AGXDeviceUserClient::ensurePitchRowsLocked(const TegraGM20BAbiVmBind *in, uint32_t count)
{
	for (uint32_t i = 0; i < count; ++i) {
		const TegraGM20BAbiBindOp &op = in->ops[i];
		if ((op.op != TegraGM20BBindMap && op.op != TegraGM20BBindMapVolatile) || op.kind)
			continue;
		Bo *bo = findBo(op.handle);
		if (!bo || !bo->coh ||
		    (!tgm_coh_is_block_linear(bo->coh) && tgm_coh_pitch_mapped(bo->coh)))
			continue;
		tgm_coh *coh = bo->coh;
		OSObject *object = bo->surface;
		bo->layoutAsked = true;
		tgm_coh_hold_asker(coh);
		if (object)
			object->retain();
		IOLockUnlock(lock_);
		const bool exclusive =
			object && switch_gpu_surface_layout_exclusive(object, true) == 0;
		if (tgm_tiled_untile_for_pitch(coh, 2) == 0) {
			tgm_coh_undefer(coh);
			tgm_coh_unpark(coh);
		}
		if (exclusive)
			switch_gpu_surface_layout_exclusive(object, false);
		tgm_coh_put_asker(coh);
		if (object)
			object->release();
		IOLockLock(lock_);
		if (submitGate_.closed())
			return;
	}
}

// lock_ held. VmBind never closes submitGate_: cuts publish the new binding table and bind epoch atomically, then seal
// retired bindings against any SubmitJob in flight that resolved an older generation.
IOReturn AGXDeviceUserClient::vmBind(const TegraGM20BAbiVmBind *in, uint32_t count)
{
	ensurePitchRowsLocked(in, count);
	if (submitGate_.closed())
		return kIOReturnNotOpen;
	BindingTable::Snapshot *snapshot = BindingTable::prepare(nbinds_ + 2 * count);
	IOReturn ret = snapshot ? kIOReturnSuccess : kIOReturnNoMemory;
	if (!snapshot)
		switch_refusal("vm-bind", "memory", "no memory for a binding table of %u",
			       nbinds_ + 2 * count);
	bool changed = false;
	for (uint32_t i = 0; !ret && i < count; i++)
		ret = bindOp(in->ops[i], changed);
	if (changed)
		publishBindings(snapshot);
	else
		BindingTable::discard(snapshot);
	return ret;
}

IOReturn AGXDeviceUserClient::bindOp(const TegraGM20BAbiBindOp &op, bool &changed)
{
	if (((op.va | op.range | op.bo_offset) & 0xfff) || !op.range || op.va < TGM_USER_VA_START ||
	    op.range > TGM_KERNEL_VA || op.va > TGM_KERNEL_VA - op.range || op.kind > 0xff ||
	    (packClient_.gpuBytes && op.va < TGM_PACK_WINDOW_VA + packClient_.gpuBytes &&
	     op.va + op.range > TGM_PACK_WINDOW_VA)) {
		switch_refusal("vm-bind", "arguments",
			       "op %u of VA %#llx+%#llx, BO %llu at %#llx, kind %#x: not whole "
			       "pages, outside the "
			       "client's VA, or no PTE kind",
			       op.op, op.va, op.range, op.handle, op.bo_offset, op.kind);
		return kIOReturnBadArgument;
	}
	const uint64_t start = statsNowNs();
	const bool unmap = op.op == TegraGM20BBindUnmap, sparse = op.op == TegraGM20BBindMapSparse;
	if (!unmap && !sparse && op.op != TegraGM20BBindMap && op.op != TegraGM20BBindMapVolatile) {
		switch_refusal("vm-bind", "op", "op %u of VA %#llx+%#llx: no such bind op", op.op,
			       op.va, op.range);
		return kIOReturnBadArgument;
	}
	Bo *bo = unmap || sparse ? nullptr : findBo(op.handle);
	if (!unmap && !sparse &&
	    (!bo || op.bo_offset > bo->bytes || op.range > bo->bytes - op.bo_offset)) {
		noteBind(TGM_BIND_REFUSED, op.va, op.range, bo, op.bo_offset, uint8_t(op.kind));
		switch_refusal("vm-bind", "bo", "a map of VA %#llx+%#llx from BO %llu at %#llx: %s",
			       op.va, op.range, op.handle, op.bo_offset,
			       !bo ? "no such BO" : "past the BO's end");
		return kIOReturnBadArgument;
	}
	if (!unmap && !sparse && !op.kind && bo->coh &&
	    (tgm_coh_is_block_linear(bo->coh) || !tgm_coh_pitch_mapped(bo->coh))) {
		noteBind(TGM_BIND_REFUSED, op.va, op.range, bo, op.bo_offset, uint8_t(op.kind));
		switch_refusal(
			"vm-bind", "tiled-as-pitch",
			"a pitch map of VA %#llx+%#llx from block-linear BO %llu (IOSurface %u)",
			op.va, op.range, op.handle, tgm_coh_surface_id(bo->coh));
		return kIOReturnNotReady;
	}
	const Binding *same = switch_gpu_binding_find(binds_, nbinds_, op.va, op.range);
	if (same && bindingIs(*same, op, bo))
		return kIOReturnSuccess;
	const uint64_t pteRange = (!unmap && !sparse && bo && bo->mem)
					  ? switch_gpu_vm_mapped_range(bo->mem, op.va, op.bo_offset,
								       op.range, uint8_t(op.kind))
					  : op.range;
	if (pteRange > op.range) {
		if (packClient_.gpuBytes && op.va < TGM_PACK_WINDOW_VA + packClient_.gpuBytes &&
		    op.va + pteRange > TGM_PACK_WINDOW_VA) {
			noteBind(TGM_BIND_REFUSED, op.va, op.range, bo, op.bo_offset,
				 uint8_t(op.kind));
			switch_refusal("vm-bind", "arguments",
				       "op %u of VA %#llx+%#llx (padded %#llx): overlaps pack "
				       "window",
				       op.op, op.va, op.range, pteRange);
			return kIOReturnBadArgument;
		}
		const uint64_t tailStart = op.va + op.range;
		const uint64_t tailEnd = op.va + pteRange;
		const auto mappedEnd = [](const Binding &b) {
			uint64_t from = 0, span = 0;
			const uint64_t logicalEnd = b.va + b.range;
			if (b.retirement && b.retirement->mapping &&
			    !switch_gpu_mapping_span(b.retirement->mapping, &from, &span) &&
			    from + span > logicalEnd)
				return from + span;
			return logicalEnd;
		};
		for (uint32_t i = switch_gpu_binding_first_overlap(binds_, nbinds_, tailStart,
								   mappedEnd);
		     i < nbinds_ && binds_[i].va < tailEnd; ++i) {
			const Binding &b = binds_[i];
			const uint64_t bEnd = mappedEnd(b);
			const bool removedWhole = op.va <= b.va && b.va + b.range <= tailStart;
			if (!removedWhole && bEnd > tailStart) {
				noteBind(TGM_BIND_REFUSED, op.va, op.range, bo, op.bo_offset,
					 uint8_t(op.kind));
				switch_refusal("vm-bind", "tail-overlap",
					       "op %u of VA %#llx+%#llx (padded %#llx): tail "
					       "overlaps binding %#llx+%#llx",
					       op.op, op.va, op.range, pteRange, b.va, b.range);
				return kIOReturnBadArgument;
			}
		}
	}
	// Everything a cut and the new binding need, before any binding changes.
	if (nbinds_ + 2 > cap_binds_) {
		uint32_t cap = cap_binds_ ? cap_binds_ * 2 : 64;
		while (cap < nbinds_ + 2)
			cap *= 2;
		Binding *grown = IONew(Binding, cap);
		if (!grown) {
			switch_refusal("vm-bind", "memory",
				       "no memory for %u bindings (VA %#llx+%#llx)", cap, op.va,
				       op.range);
			return kIOReturnNoMemory;
		}
		if (binds_) {
			memcpy(grown, binds_, sizeof(Binding) * nbinds_);
			IODelete(binds_, Binding, cap_binds_);
		}
		binds_ = grown;
		cap_binds_ = cap;
	}
	RetiredBinding *spare[2] = {IONew(RetiredBinding, 1), IONew(RetiredBinding, 1)};
	auto *record = unmap ? nullptr : IONew(RetiredBinding, 1);
	const auto freeSpare = [&] {
		for (auto *each : spare)
			if (each)
				IODelete(each, RetiredBinding, 1);
	};
	IOReturn cut = !spare[0] || !spare[1] || (!unmap && !record) ? kIOReturnNoMemory
								     : kIOReturnSuccess;
	// Work queued now may still use what the range held: its PTEs stay until that work completes, and a Map's
	// new PTEs wait for retirement behind the bind epoch. With none queued, both happen here.
	const uint64_t checkRange = pteRange > op.range ? pteRange : op.range;
	const bool queued = workQueued(op.va, checkRange);
	const uint32_t after = switch_gpu_binding_upper(binds_, nbinds_, op.va + op.range - 1);
	changed = changed ||
		  (!cut && after && binds_[after - 1].va + binds_[after - 1].range > op.va);
	if (!cut)
		cut = cutOverlaps(op.va, op.range, !queued, !unmap, spare);
	freeSpare();
	if (unmap || cut) {
		if (record)
			IODelete(record, RetiredBinding, 1);
		if (unmap && !cut)
			tgm_stats_bind(0, op.range >> 12, statsNowNs() - start);
		if (cut)
			switch_refusal(
				"vm-bind", "cut",
				"op %u of VA %#llx+%#llx: what it overlaps was not cut (%#x)",
				op.op, op.va, op.range, cut);
		return cut;
	}
	if (const IOReturn mapped = mapRange(op, bo, record, queued)) {
		switch_refusal("vm-bind", "map",
			       "op %u of VA %#llx+%#llx, BO %llu, kind %#x: no PTEs made (%#x)",
			       op.op, op.va, op.range, op.handle, op.kind, mapped);
		return mapped;
	}
	changed = true;
	switch_gpu_path_taken(SWITCH_GPU_PATH_VOLATILE_BIND,
			      op.op == TegraGM20BBindMapVolatile ? 1 : 0);
	tgm_stats_bind(1, op.range >> 12, statsNowNs() - start);
	return kIOReturnSuccess;
}

// lock_ held on entry and exit, but not across the decision: it may tile the surface on the copy engine and sleep on its
// fence, and the connection's other calls go on meanwhile. The surface and its coherency entry are held for it, so a
// BoFree meanwhile frees nothing it uses.
IOReturn AGXDeviceUserClient::surfaceLayout(const TegraGM20BAbiSurfaceLayout *in,
					    TegraGM20BAbiSurfaceLayoutReply *out)
{
	TegraGM20BAbiSurfaceLayoutInfo info = {};
	const IOReturn result = surfaceLayoutInfo(in, &info, false);
	*out = {info.layout, 0};
	return result;
}

IOReturn AGXDeviceUserClient::surfaceLayoutInfo(const TegraGM20BAbiSurfaceLayout *in,
						TegraGM20BAbiSurfaceLayoutInfo *out, bool canonical)
{
	Bo *bo = findBo(in->handle);
	if (!bo || !bo->wired || !bo->coh) {
		switch_refusal("iosurface-layout", "import",
			       "BO %llu: %s: no surface layout asked of it", in->handle,
			       !bo ? "no BO of this connection" : "not an imported IOSurface");
		return kIOReturnBadArgument;
	}
	const uint32_t surfaceId = tgm_coh_surface_id(bo->coh);
	const bool firstAsk = !bo->layoutAsked;
	bo->layoutAsked = true;
	SwitchGpuSurfaceGeometry surface = {};
	const bool heldCurrent =
		bo->surface && bo->representation &&
		__atomic_load_n(bo->representation, __ATOMIC_ACQUIRE) == bo->representationValue;
	const int gotGeometry = heldCurrent
					? switch_gpu_surface_geometry_held(bo->surface, &surface)
					: switch_gpu_surface_geometry(surfaceId, task_, bo->pas,
								      bo->npages, &surface);
	if (gotGeometry) {
		switch_refusal(
			"iosurface-layout", "geometry",
			"IOSurface %u: import %llu of %u pages is not its memory in this task",
			surfaceId, in->handle, bo->npages);
		return kIOReturnBadArgument;
	}
	tgm_coh *coh = bo->coh;
	OSObject *object = bo->surface;
	const uint64_t first = bo->pas[0];
	const bool externalScanout =
		surface.width <= UINT32_MAX && surface.height <= UINT32_MAX &&
		switch_gpu_surface_is_external_scanout(
			uint32_t(surface.width), uint32_t(surface.height), surface.bpp,
			static_cast<int>(critical_), tegra_gm20b_external_scanout()) != 0;
	const bool canCompress = canonical && !externalScanout && bo->backingMemory && bo->mem &&
				 tgm_mem_can_compress(bo->mem);
	tgm_coh_hold_asker(coh);
	if (object)
		object->retain();
	IOLockUnlock(lock_);
	const bool packed = switch_gpu_surface_packed(surface);
	const bool asksLayout = in->width || in->height || in->bpp || in->bytes_per_row ||
				(in->flags & TegraGM20BLayoutWrites);
	const bool same = switch_gpu_surface_shape_matches(surface, in->width, in->height, in->bpp,
							   in->bytes_per_row);
	const bool exclusive = switch_gpu_surface_layout_exclusive(object, true) == 0;
	const int writes = tgm_layout_ask_flags(exclusive, packed, surface.client_memory,
						asksLayout && (canonical || same),
						(in->flags & TegraGM20BLayoutWrites) != 0,
						tgm_surface_unwritten(object), firstAsk) |
			   (canCompress ? TGM_LAYOUT_ASK_COMPRESS : 0);
	const uint32_t width = uint32_t(surface.width), height = uint32_t(surface.height),
		       pitch = uint32_t(surface.pitch);
	const int layout =
		!packed     ? tgm_coherency_layout(coh, 0, 0, 0, 0, 0)
		: canonical ? tgm_coherency_layout_fitted(coh, width, height, surface.bpp, pitch,
							  writes)
			    : tgm_coherency_layout(coh, width, height, surface.bpp, pitch, writes);
	if (exclusive)
		switch_gpu_surface_layout_exclusive(object, false);
	tgm_layout tiled = {};
	const bool described = layout > 0 && tegra_gm20b_surface_layout(first, &tiled);
	const uint32_t surfaceKind = described ? tegra_gm20b_surface_kind(first) : 0u;
	const bool compressed = surfaceKind != 0u && surfaceKind != TGM_LAYOUT_KIND;
	tgm_coh_put_asker(coh);
	if (object)
		object->release();
	IOLockLock(lock_);
	*out = {};
	if (surface.width <= UINT32_MAX && surface.height <= UINT32_MAX &&
	    surface.pitch <= UINT32_MAX) {
		out->width = uint32_t(surface.width);
		out->height = uint32_t(surface.height);
		out->bpp = surface.bpp;
		out->pitch = uint32_t(surface.pitch);
		out->rows = uint32_t(surface.height);
		out->bytes = surface.bytes;
		out->align = 4096;
	}
	if (layout > 0) {
		if (!described) {
			switch_refusal("iosurface-layout", "undescribed",
				       "IOSurface %u: decided block-linear, but no layout of it is "
				       "described",
				       surfaceId);
			return kIOReturnNotReady;
		}
		// method 16's askers lay the shape out themselves, at NIL's block height
		const bool shapeOk = (canonical || (same && tgm_layout_nil_height(&tiled))) &&
				     (canonical || !compressed);
		const Bo *current = findBo(in->handle);
		const bool boCanCompress =
			!compressed || (current && current->backingMemory && current->mem &&
					tgm_mem_can_compress(current->mem));
		const bool readable = shapeOk && boCanCompress;
		if (!shapeOk)
			switch_refusal("iosurface-layout", "other-shape",
				       "IOSurface %u: block-linear at %ux%u x%u, not the %ux%u x%u "
				       "rows %u asked",
				       surfaceId, tiled.width, tiled.height, tiled.bpp, in->width,
				       in->height, in->bpp, in->bytes_per_row);
		else if (!boCanCompress)
			switch_refusal("iosurface-layout", "uncompressible-bo",
				       "IOSurface %u: compressed (kind %#x), but BO %llu cannot "
				       "bind compressed",
				       surfaceId, surfaceKind, in->handle);
		*out = {readable ? uint32_t(TegraGM20BLayoutTiled)
				 : uint32_t(TegraGM20BLayoutOtherShape),
			tiled.width,
			tiled.height,
			tiled.bpp,
			tiled.row_bytes,
			tiled.y_log2,
			tiled.rows,
			readable && canonical && compressed ? surfaceKind : 0u,
			tiled.align,
			tiled.bytes};
	} else if (layout < 0) {
		switch_refusal(
			"iosurface-layout", "decided-other",
			"IOSurface %u: laid out for another shape than %ux%u x%u rows %u (%d)",
			surfaceId, in->width, in->height, in->bpp, in->bytes_per_row, layout);
		out->layout = TegraGM20BLayoutOtherShape;
	}
	return kIOReturnSuccess;
}

// lock_ held. Updates the connection's level and compositor marker; channels apply it off lock_
// via syncChannelLevel so runlist waits never hold the connection lock.
void AGXDeviceUserClient::applyLevel()
{
	level_ = tgm_priority_level(priority_, backgroundPriority_,
				    static_cast<int>(backgroundRole_),
				    static_cast<int>(restartNoKill_));
	const bool wasCritical = critical_;
	critical_ = tgm_compositor(static_cast<enum tgm_level>(level_),
				   static_cast<int>(restartNoKill_));
	if (critical_ != wasCritical) {
		const bool reserved = events_.compositor(ownerPid_, critical_);
		if (critical_ && !compositorLogged_) {
			compositorLogged_ = true;
			IOLog("tegra-gm20b: %s[%d] is the compositor%s\n", owner_, ownerPid_,
			      reserved ? "" : ", its event records counted as an app's");
		}
	}
}

// Caller holds submitLocks_[slot] and submitGate_ (keeping chan alive and serialized).
void AGXDeviceUserClient::syncChannelLevel(uint32_t slot, tgm_chan *chan, bool force)
{
	bool update = false;
	uint32_t wantLevel = TGM_LEVEL_FOREGROUND;
	bool wantCritical = false;
	IOLockLock(lock_);
	if (force || channelLevels_[slot] != level_) {
		update = true;
		wantLevel = level_;
		wantCritical = critical_;
	}
	IOLockUnlock(lock_);
	if (!update)
		return;
	tgm_chan_set_level(chan, wantLevel, static_cast<int>(wantCritical));
	IOLockLock(lock_);
	if (level_ == wantLevel && critical_ == wantCritical)
		channelLevels_[slot] = wantLevel;
	IOLockUnlock(lock_);
}

IOReturn AGXDeviceUserClient::channelCreate(const TegraGM20BAbiChannelCreate *in,
					    TegraGM20BAbiChannelCreateReply *out)
{
	const int copyOnly = switch_gpu_channel_copy_only(in->engines);
	if (in->reserved || copyOnly < 0)
		return kIOReturnBadArgument;
	uint32_t slot = kMaxChannels;
	bool critical = false;
	uint32_t level = TGM_LEVEL_FOREGROUND;
	IOLockLock(lock_);
	for (;;) {
		if (submitGate_.closed()) {
			IOLockUnlock(lock_);
			return kIOReturnNotOpen;
		}
		slot = kMaxChannels;
		bool hasRetiring = false;
		for (uint32_t i = 0; i < kMaxChannels; ++i) {
			if (!chans_[i] && !slotCreating_[i] && !retiringChans_[i].active) {
				slot = i;
				break;
			}
			if (retiringChans_[i].active)
				hasRetiring = true;
		}
		if (slot < kMaxChannels) {
			slotCreating_[slot] = true;
			critical = critical_;
			level = level_;
			break;
		}
		if (!hasRetiring) {
			IOLockUnlock(lock_);
			return kIOReturnNoResources;
		}
		IOLockSleep(lock_, &retiringChans_, THREAD_UNINT);
	}
	IOLockUnlock(lock_);

	// not reset: a slot's seqno only moves forward (tgm_chan_new continues it)
	volatile uint32_t *fence = fence_va_ + static_cast<size_t>(slot) * 16;
	tgm_fence_kill_clear(fence);
	const auto create = copyOnly ? tgm_chan_new_copy : tgm_chan_new;
	tgm_chan *made = nullptr;
	const IOReturn ret =
		ioreturn(create(vm_, this, fence, fence_gpu_ + static_cast<uint64_t>(slot) * 64,
				owner_, static_cast<int>(critical), &made));
	if (ret) {
		IOLockLock(lock_);
		slotCreating_[slot] = false;
		IOLockWakeup(lock_, &retiringChans_, false);
		IOLockUnlock(lock_);
		return ret;
	}
	switch_gpu_chan_visibility(made, fence_va_ + TegraGM20BFencePageVisibleFirst / 4 + slot,
				   fence_gpu_ + TegraGM20BFencePageVisibleFirst +
					   uint64_t(slot) * 4);
	switch_gpu_chan_progress(made, fence + TegraGM20BFencePageChannelProgressOffset /
						       sizeof(uint32_t));
	auto *semantic = reinterpret_cast<volatile TegraGM20BAbiFenceSemantic *>(fence + 4);
	switch_gpu_chan_semantic_visibility(made, semantic);
	auto *identity = reinterpret_cast<volatile TegraGM20BAbiFenceIdentity *>(fence + 8);
	__atomic_store_n(&identity->channel_uid, switch_gpu_chan_identity(made), __ATOMIC_RELEASE);
	if (level != TGM_LEVEL_FOREGROUND && !critical)
		tgm_chan_set_level(made, level, 0);

	IOLockLock(lock_);
	if (submitGate_.closed() || !submitGate_.beginMutation(lock_)) {
		slotCreating_[slot] = false;
		IOLockWakeup(lock_, &retiringChans_, false);
		IOLockUnlock(lock_);
		tgm_chan_del(&made);
		return kIOReturnNotOpen;
	}
	chans_[slot] = made;
	channelLevels_[slot] = critical == critical_ ? level : UINT32_MAX;
	leanChannels_[slot] = copyOnly != 0;
	faultLogged_[slot] = false;
	slotCreating_[slot] = false;
	tgm_chan_on_fence(chans_[slot], retirementFence, this);
	tgm_chan_on_wake(chans_[slot], wakeAsked, this, slot);
	submitGate_.endMutation(lock_);
	IOLockUnlock(lock_);
	out->channel = slot + 1;
	out->fence_token = kFenceToken;
	out->fence_offset = slot * 64;
	out->reserved = 0;
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::channelDestroy(const TegraGM20BAbiChannel *in)
{
	if (!in->channel || in->channel > kMaxChannels)
		return kIOReturnBadArgument;
	const uint32_t slot = in->channel - 1;
	IOLockLock(lock_);
	if (submitGate_.closed() || !submitGate_.beginMutation(lock_)) {
		IOLockUnlock(lock_);
		return kIOReturnNotOpen;
	}
	tgm_chan *chan = chans_[slot];
	if (!chan) {
		submitGate_.endMutation(lock_);
		IOLockUnlock(lock_);
		return kIOReturnBadArgument;
	}
	logFaultBindings();
	releasePromises(false);
	if (tgm_chan_error(chan))
		for (auto *set : sets_)
			if (set)
				switch_gpu_set_killed(set, slot);
	switch_gpu_backing_token token = {};
	switch_gpu_chan_next_token(chan, &token);
	chans_[slot] = nullptr;
	retiringChans_[slot] = {chan, token.queue, token.reset_generation, true};
	eventChannels_[slot].reset();
	admissions_[slot].end();
	admissionCookies_[slot] = 0;
	submitGate_.endMutation(lock_);
	IOLockUnlock(lock_);
	switch_gpu_channel_epoch_move();
	thread_call_enter(chanRetireCall_);
	return kIOReturnSuccess;
}

// The kernel's view of the push at [va, va + bytes) through the binding that holds it (`hit`: the last one found, tried
// first): pool BOs write-combined, cached and system BOs their kernel mapping. Null for a host import (no kernel
// mapping) and a sparse binding (no BO).
// lock_ held, or a channel's submit lock: it reads the published bindings.
const uint32_t *AGXDeviceUserClient::pushView(uint64_t va, uint64_t bytes,
					      const BindingTable::Entry *&hit) const
{
	if (!hit || !switch_gpu_binding_contains(*hit, va, bytes))
		hit = bindTable_.find(va, bytes);
	const void *base = nullptr;
	if (hit && hit->bo) {
		if (hit->bo->pool_va) {
			base = hit->bo->pool_va;
		} else {
			base = hit->bo->buffer.cpu;
		}
	}
	return base ? reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(base) +
							 hit->bo_offset + (va - hit->va))
		    : nullptr;
}

// A hang's line (gpu_hang.c): the hung submission's pushes read as the stats read them, for its interlocked
// states. From a GPU panic path on any thread: the binds are read under lock_, taken only if it is free (a thread that
// holds it while a GPU wait hangs would never let it go), unless this thread is the one holding it (hangHolder_).
int AGXDeviceUserClient::hungInterlocks(const uint64_t *va, const uint32_t *dwords, uint32_t n,
					uint64_t *interlocks, uint32_t *lastEngine)
{
	const bool held = hangHolder_ == current_thread();
	if (!held && !IOLockTryLock(lock_))
		return -1;
	PushCounts c = {};
	PushParse p = {};
	const BindingTable::Entry *hit = nullptr;
	int read = 0;
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t *words = pushView(va[i], static_cast<uint64_t>(dwords[i]) * 4, hit);
		if (!words) {
			p = {};  // a method left open by the push not read ends with it
			continue;
		}
		tgm_scan::pushParse(c, p, words, dwords[i]);
		read++;
	}
	if (!held)
		IOLockUnlock(lock_);
	*interlocks = c.interlocks;
	*lastEngine = p.lastEngine;
	return read;
}

extern "C" int tgm_client_interlocks(const void *client, const uint64_t *va, const uint32_t *dwords,
				     uint32_t n, uint64_t *interlocks, uint32_t *last_engine)
{
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the C caller holds the client as const void *
	return static_cast<AGXDeviceUserClient *>(const_cast<void *>(client))
		->hungInterlocks(va, dwords, n, interlocks, last_engine);
}
