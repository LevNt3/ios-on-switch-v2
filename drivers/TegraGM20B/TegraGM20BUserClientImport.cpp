// SPDX-License-Identifier: MIT
// BoImport: a task's pages wired for the GPU.
#include <kern/thread.h>
#include <switch/stall.h>
#include <switch/tiled_fault.h>
#include "TegraGM20BUserClientInternal.h"
#include "SwitchGpuSmmu.h"
#include "TegraGM20BComp.h"
#include "TegraGM20BRecord.h"
#include "TegraGM20BSurfacePrefault.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"

extern "C" IOMemoryDescriptor *tegra_gm20b_prefault_take(OSObject *surface);

namespace
{
#if TGM_STATS
// What `task` maps at `address`, innermost submap's region, for a refused import's line: why IOKit could not wire it
// (protections, sharing, the allocator's tag, the object) is in these.
void describeRegion(task_t task, uint64_t address, char *out, size_t size)
{
	uint64_t at = address;
	uint64_t bytes = 0;
	natural_t depth = 64;
	vm_region_submap_info_data_64_t info = {};
	mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
	const kern_return_t kr =
		vm_map_region_recurse_64(get_task_map(task), &at, &bytes, &depth, &info, &count);
	if (kr != KERN_SUCCESS || at > address) {
		snprintf(out, size, "; nothing mapped there (%d)", kr);
		return;
	}
	snprintf(out, size,
		 "; region %#llx+%#llx depth %u prot %d/%d share %d tag %u object %#x "
		 "ref %u shadow %u resident %u wired %u%s%s",
		 at, bytes, depth, info.protection, info.max_protection, info.share_mode,
		 info.user_tag, info.object_id, info.ref_count, info.shadow_depth,
		 info.pages_resident, info.user_wired_count,
		 info.external_pager ? " file-backed" : "", info.is_submap ? " submap" : "");
}

#endif

// The import's pages found a registered backing at their first page that would not take them: one line per collision,
// naming the backing met (its IOSurface, pages, GPU memory flags, engine mappings, CPU and GPU holders, owner)
void refuseBacking(const uint64_t *pas, uint32_t npages, const void *owner,
		   const TegraGM20BAbiBoImport *in)
{
	static const char *const kWhy[] = {"backing",
					   "backing.other-pages",
					   "backing.grows-fixed",
					   "backing.grows-mapped",
					   "backing.grows-unowned",
					   "backing.grows-held",
					   "backing.other-surface"};
	switch_gpu_backing_found found = {};
	const switch_gpu_backing_collision why =
		switch_gpu_backing_collision_at(pas, npages, in->surface_id, owner, &found);
	switch_refusal("bo-import", kWhy[why],
		       "IOSurface %u, %u pages at %#llx: met backing %llu (IOSurface %u, %u pages, "
		       "memory %#x, engines %#x, cpu %u/%u, admissions %u/%u, owned %d)",
		       in->surface_id, npages, in->address, found.id, found.surface_id, found.pages,
		       found.gpu_memory_flags, found.mapping_engines, found.cpu_readers,
		       found.cpu_writers, found.gpu_admission_readers, found.gpu_admission_writers,
		       found.owned);
}
}  // namespace

// The page list of a prepared descriptor: one getPhysicalSegment per physically contiguous run (each call is a walk of the
// descriptor's DMA state; per 4 KiB page that would be 900 walks for a 1280x720 surface).
namespace tgm_uc
{
IOReturn collectPages(IOMemoryDescriptor *md, uint64_t bytes, uint64_t *pas)
{
	for (uint64_t off = 0; off < bytes;) {
		IOByteCount len = 0;
		const addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
		len &= ~0xfffULL;
		if (!len)
			len = 4096;  // a run shorter than a page: that page alone
		if (len > bytes - off)
			len = bytes - off;
		// GM20B on Tegra210 addresses 34-bit physical memory (nvgpu platform_gk20a_tegra.c dma_mask DMA_BIT_MASK(34),
		// nouveau tegra iommu_bit 34): all of the Switch's RAM, including the bank above 4 GiB
		if (!pa || (pa & 0xfff) || pa + len > (1ULL << 34))
			return kIOReturnUnsupported;
		for (uint64_t at = 0; at < len; at += 4096)
			pas[(off + at) >> 12] = pa + at;
		off += len;
	}
	return kIOReturnSuccess;
}
}  // namespace tgm_uc

namespace
{
// The prefault's held wiring of an imported surface's memory (tegra_gm20b_prefault_take), kept until the import is done
class CreationWiring
{
public:
	CreationWiring(uint32_t surfaceId, task_t task)
	{
		surface_ = surfaceId ? tgm_surface_lookup(surfaceId, task) : nullptr;
		memory_ = surface_ ? tegra_gm20b_prefault_take(surface_) : nullptr;
	}

	~CreationWiring()
	{
		if (memory_) {
			memory_->complete(kIODirectionInOut);
			memory_->release();
		}
		if (surface_)
			surface_->release();
	}

	CreationWiring(const CreationWiring &) = delete;
	CreationWiring &operator=(const CreationWiring &) = delete;

	bool held() const
	{
		return memory_ != nullptr;
	}

	OSObject *surface() const
	{
		return surface_;
	}

private:
	OSObject *surface_ = nullptr;
	IOMemoryDescriptor *memory_ = nullptr;
};
}  // namespace

// No lock_ until publishBo: the wiring (the VM's zero-fill of pages never touched), page list, memory object, coherency
// entry and clean are this BO's alone until then, so neither the connection's other calls nor its submissions wait.
IOReturn AGXDeviceUserClient::boImport(const TegraGM20BAbiBoImport *in,
				       TegraGM20BAbiBoAllocReply *out)
{
	if (!switch_gpu_bo_import_args_ok(in->address, in->bytes)) {
		switch_refusal(
			"bo-import", "arguments",
			"IOSurface %u: %llu bytes at %#llx are not whole pages, wrap, or past %llu",
			in->surface_id, in->bytes, in->address, uint64_t(SWITCH_GPU_MAX_BO_BYTES));
		return kIOReturnBadArgument;
	}
	// before this import's own wiring, which sets the pages' modified bits
	const CreationWiring creation(in->surface_id, task_);
	const uint64_t start = statsNowNs();
	uint64_t phase[TGM_PHASES] = {};
	uint64_t mark = start;  // the stats: wiring, pages, nvkm, clean
	const auto lap = [&](int i) {
		const uint64_t now = statsNowNs();
		phase[i] += now - mark;
		mark = now;
	};
	Bo *bo = IONew(Bo, 1);
	if (!bo) {
		switch_refusal("bo-import", "memory",
			       "IOSurface %u: no memory for the BO of %llu bytes at %#llx",
			       in->surface_id, in->bytes, in->address);
		return kIOReturnNoMemory;
	}
	bzero(bo, sizeof(*bo));
	bo->bytes = in->bytes;
	bo->npages = static_cast<uint32_t>(in->bytes >> 12);
	bo->backing_pages = bo->npages;
	if (SharedWiring *w = sharedWiringFind(task_, in->address, in->bytes, in->surface_id)) {
		adoptWiring(bo, w);
	} else {
		bo->pas = IONew(uint64_t, bo->npages);
	}
	IOReturn ret = bo->pas ? kIOReturnSuccess : kIOReturnNoMemory;
	IOReturn wire[2] = {kIOReturnNoMemory, kIOReturnNoMemory};
	tgm_import_cost cost = {};
	const uint64_t cpuBefore = tgm_stats_cpu_ns();
	const uint64_t zeroFillsBefore = tgm_stats_zero_fills();
	if (!ret && !bo->wiring) {
		// Wired for the GPU to write where the task's mapping allows that, else for it to read only (Core Animation
		// hands over image bytes it maps read-only); a read-only BO is mapped read-only in the GPU, so a GPU write to
		// it is an MMU fault (a panic naming it), never a store into memory the task cannot write.
		const IOOptionBits directions[2] = {kIODirectionInOut, kIODirectionOut};
		uint64_t mapStart = 0, mapEnd = 0;
		uint32_t mapCache = 0;
		int mapWritable = 1;
		const bool knownReadOnly =
			switch_vm_mapping_bounds(task_, in->address, &mapStart, &mapEnd, &mapCache,
						 &mapWritable) &&
			!mapWritable && in->bytes <= mapEnd - in->address;
#if TGM_STATS
		// a wire still blocked after 50 ms names the VM wait it is in (25 Nov: 658 ms at 0% CPU)
		switch_stall_watch *watch = switch_stall_watch_begin(
			current_thread(), 50000000ULL, "tegra-gm20b: BoImport's wire");
#endif
		for (int i = knownReadOnly ? 1 : 0; i < 2 && !bo->wired; i++) {
			bo->wired = IOMemoryDescriptor::withAddressRange(in->address, in->bytes,
									 directions[i], task_);
			wire[i] = bo->wired ? bo->wired->prepare() : kIOReturnNoMemory;
			if (wire[i] != kIOReturnSuccess)
				OSSafeReleaseNULL(bo->wired);
			bo->readOnly = i == 1;
		}
#if TGM_STATS
		switch_stall_watch_end(watch);
#endif
		lap(0);
		cost.wire_cpu_ns = tgm_stats_cpu_ns() - cpuBefore;
		cost.zero_fills = tgm_stats_zero_fills() - zeroFillsBefore;
		ret = bo->wired ? collectPages(bo->wired, in->bytes, bo->pas)
				: kIOReturnBadArgument;
		lap(1);
	}
	if (!ret && in->surface_id) {
		bo->surface = switch_gpu_surface_hold_existing(creation.surface(), in->surface_id,
							       bo->pas, bo->npages,
							       static_cast<int>(creation.held()));
		if (!bo->surface) {
			ret = kIOReturnBadArgument;
		} else {
			bo->unlockedReads = switch_gpu_surface_client_memory(bo->surface) != 0;
			bo->representation = switch_gpu_surface_generation(bo->surface);
			if (!bo->representation)
				ret = kIOReturnNoMemory;
			// The original imported pages need a checked refresh after representation replacement.
			bo->representationValue = 1;
		}
	}
	if (ret) {
		char region[192] = "";
#if TGM_STATS
		describeRegion(task_, in->address, region, sizeof(region));
#endif
		IOLog("tegra-gm20b: BoImport %llu bytes at %#llx refused: %#x (wiring for GPU "
		      "writes %#x, reads %#x)%s\n",
		      in->bytes, in->address, ret, wire[0], wire[1], region);
		releaseBo(bo);
		return ret;
	}
	// Registered for the coherency every process's IOSurfaceLock/Unlock of the surface drives (TegraGM20BCoherency.cpp):
	// writable (the GPU may write it) unless the task maps the pages read-only.
	// Only untile deferred pages up front for non-IOSurface imports; IOSurface re-imports adopt parked tiled state.
	int covered = 0;
	if (!in->surface_id)
		tgm_coherency_rows_at(bo->pas[0]);
	const int gpuWrites =
		static_cast<int>(!bo->readOnly && (in->flags & TegraGM20BImportGpuReads) == 0u);
	bo->coh = tgm_coherency_add(bo->pas[0], in->surface_id, bo->pas, bo->npages,
				    static_cast<int>(!bo->readOnly), gpuWrites, &covered);
	// Paired with askLayout's SEQ_CST fence before disconnecting PTEs so a wire racing with tiling never leaves raw
	// user PTEs exposed for block-linear pages.
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!bo->wiring && bo->coh && tgm_coh_is_block_linear(bo->coh))
		tgm_cpu_disconnect_pages(bo->pas, bo->npages);
	bo->backing = switch_gpu_pin_memory(bo->pas, bo->npages, in->surface_id, bo->wired, true);
	if (bo->surface)
		bo->surface->retain();
	const int pinned = bo->backing
				   ? tgm_coherency_pin(bo->coh, bo->backing, bo->surface,
						       bo->surface ? tgm_memory_release : nullptr)
				   : -12;
	if (pinned && bo->surface)
		bo->surface->release();
	const int adopted = bo->backing && bo->surface
				    ? switch_gpu_surface_imported(bo->surface, bo->backing)
				    : 0;
	const int tracked = !pinned && !adopted ? switch_gpu_backing_cpu_track(bo->backing) : 0;
	if (!bo->backing) {
		refuseBacking(bo->pas, bo->npages, bo, in);
		releaseBo(bo);
		return kIOReturnNoMemory;
	}
	if (pinned || adopted || tracked) {
		// pin: the coherency entry holds another backing; adopt: the surface's CPU leases hold another; track: no
		// room to track its CPU writes
		const char *step = pinned ? "pin" : adopted ? "adopt" : "track";
		const int refused = pinned ? pinned : adopted ? adopted : tracked;
		switch_refusal("bo-import", step, "IOSurface %u: %llu bytes at %#llx refused (%d)",
			       in->surface_id, in->bytes, in->address, refused);
		releaseBo(bo);
		return ioreturn(refused);
	}
	const bool wantCompMem = in->surface_id != 0 && bo->npages >= TGM_COMP_PAGES &&
				 switch_gpu_smmu_ready() && switch_gpu_compression_on();
	const bool wantBigMem = !wantCompMem && in->surface_id != 0 &&
				bo->npages >= SWITCH_GPU_SMMU_GRANULE_PAGES &&
				switch_gpu_smmu_ready();
	tgm_mem *canonical = nullptr;
	bool gotCanonical = false;
	if ((wantCompMem || wantBigMem) && !bo->mem) {
		const auto acquire =
			wantCompMem ? switch_gpu_backing_tgm_mem : switch_gpu_backing_tgm_mem_big;
		gotCanonical = acquire(bo->backing, bo->npages, &canonical) == 0;
		if (!gotCanonical)
			gotCanonical = switch_gpu_backing_tgm_mem_existing_or_direct(
					       bo->backing, bo->npages, &canonical) == 0;
	} else {
		gotCanonical = switch_gpu_backing_tgm_mem_existing_or_direct(
				       bo->backing, bo->npages, &canonical) == 0;
	}
	if (gotCanonical) {
		bo->mem = canonical;
		bo->backingMemory = true;
		bo->ownsMem = false;
	} else if (!bo->mem) {
		ret = ioreturn(
			tgm_mem_new_waited(vm_, bo->pas, bo->npages, &bo->mem, &cost.lock_ns));
		if (ret) {
			releaseBo(bo);
			return ret;
		}
		bo->ownsMem = true;
	}
	if (!bo->wiring && in->surface_id) {
		publishWiring(bo, in);
		// A racing publish that won with canonical memory leaves w->mem == nullptr and
		// destroys our fallback sharedMem; recover canonical or fresh fallback memory.
		if (!bo->mem) {
			if (switch_gpu_backing_tgm_mem_existing_or_direct(bo->backing, bo->npages,
									  &canonical) == 0) {
				bo->mem = canonical;
				bo->backingMemory = true;
				bo->ownsMem = false;
			} else {
				ret = ioreturn(tgm_mem_new_waited(vm_, bo->pas, bo->npages,
								  &bo->mem, &cost.lock_ns));
				if (ret) {
					releaseBo(bo);
					return ret;
				}
				bo->ownsMem = true;
			}
		}
	}
	lap(2);
	if (bo->backingMemory && bo->mem && tgm_mem_can_compress(bo->mem))
		tgm_coherency_set_compressible(bo->coh, 1);
	int fresh = 0;
	if (bo->surface) {
		tgm_record *record = tgm_record_of(bo->surface);
		fresh = record && tgm_record_first_import(record) &&
			tgm_surface_unwritten(bo->surface);
		tgm_coherency_import(bo->coh, record, fresh);
	}
	const uint64_t added = TGM_STATS ? statsNowNs() : 0;
	// The GPU does not snoop the CPU caches: what the task wrote must be in DRAM before the GPU reads it, and no dirty
	// line (fresh pages are zeroed through the cache) may be written back later over what the GPU wrote. The prefault's
	// clean of a fresh surface's pages, wired and unwritten since, already did that (TegraGM20BSurfacePrefault.cpp).
	const bool cleans =
		tegra_gm20b_import_cleans(covered, creation.held(), fresh != 0, gpuWrites != 0);
	if (cleans) {
		if (bo->readOnly)
			tgm_cpu_clean_pages(bo->pas, bo->npages);
		else
			tgm_cpu_clean_inval_pages(bo->pas, bo->npages);
	}
	if (!covered)
		tgm_coherency_cleaned(bo->coh);
	lap(3);
	const int readOnly = static_cast<int>(bo->readOnly);
	const uint64_t first = bo->pas[0];
	bo->ownerKind = SWITCH_GPU_OWNER_IMPORTED;
	IOLockLock(lock_);
	const IOReturn published = publishBo(bo, false);
	const uint64_t handle = bo->handle;
	const bool critical = critical_;
	if (!published) {
		tgm_stats_import(static_cast<int64_t>(in->bytes), first);
	}
	IOLockUnlock(lock_);
	if (published) {
		// NotOpen: the connection's submissions are shut; NoMemory: no room in its BO table
		switch_refusal("bo-import", "publish",
			       "IOSurface %u: %llu bytes at %#llx imported, not published (%#x)",
			       in->surface_id, in->bytes, in->address, published);
		releaseBo(bo);
		return published;
	}
	tgm_stats_bo_import(in->bytes, readOnly, !cleans, mark - start, phase);
	if (TGM_STATS) {
		cost.bytes = in->bytes;
		cost.total_ns = mark - start;
		cost.wire_ns = phase[0];
		cost.pages_ns = phase[1];
		cost.mem_ns = phase[2];
		cost.coh_ns = added - (mark - phase[3]);
		cost.clean_ns = mark - added;
		cost.surface_id = in->surface_id;
		cost.read_only = readOnly;
		cost.owner = owner_;
		tgm_stats_import_cost(&cost);
		if (critical)
			switch_gpu_compositor_import(cost.total_ns);
	}
	out->handle = handle;
	out->map_token = 0;
	out->reserved = 0;
	return kIOReturnSuccess;
}

void AGXDeviceUserClient::adoptWiring(Bo *bo, SharedWiring *w)
{
	bo->wiring = w;
	bo->wired = w->wired;
	bo->pas = w->pas;
	bo->mem = w->mem;
	bo->readOnly = w->readOnly;
	bo->ownsMem = false;
}

// The import's own wiring becomes the task's for this range; when another import published one meanwhile, the import
// takes that one and its own goes.
void AGXDeviceUserClient::publishWiring(Bo *bo, const TegraGM20BAbiBoImport *in)
{
	SharedWiring *made = IONew(SharedWiring, 1);
	if (!made)
		return;
	tgm_mem *const backingMem = bo->backingMemory ? bo->mem : nullptr;
	tgm_mem *const sharedMem = bo->ownsMem ? bo->mem : nullptr;
	if (sharedMem)
		bo->ownsMem = false;
	*made = {nullptr,   task_,   in->address, in->bytes, in->surface_id, 0,
		 bo->wired, bo->pas, bo->npages,  sharedMem, bo->readOnly};
	adoptWiring(bo, sharedWiringPublish(made));
	if (backingMem) {
		bo->mem = backingMem;
		bo->backingMemory = true;
		bo->ownsMem = false;
	}
}
