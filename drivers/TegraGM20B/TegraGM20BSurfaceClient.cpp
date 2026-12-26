// SPDX-License-Identifier: MIT
// A task's CPU mapping of an IOSurface, as IOSurface.kext makes it (TegraGM20BViews.h). IOSurfaceRootUserClient keeps an
// IOSurfaceClient per surface ID in a table under its own lock; the client maps the surface's descriptor into the task
// once (createMappingInTask, kIOMapAnywhere and the surface's cache mode) and hands userspace that address, which
// userspace keeps for the surface's life. A view replaces that range by another descriptor's mapping at the same address
// (kIOMapOverwrite | kIOMapUnique: IOKit enters it fixed over the old one and the task's other threads fault onto it;
// without kIOMapUnique IOKit would hand back the existing map), and later puts the surface's own back the same way.
// The new IOMemoryMap is released at once: an overwrite mapping's release leaves the range mapped. Offsets are the
// IPSW's (kits/SwitchABI: IOSurfaceRootUserClient, IOSurfaceClient).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <kern/locks.h>
#include <mach/vm_param.h>
#include <stdint.h>
#include <switch/memory_attachment.h>
#include <switch/tiled_fault.h>
#include "OriginalIOSurface.h"
#include "OriginalIOSurfaceClient.h"
#include "OriginalIOSurfaceRootUserClient.h"
#include "TegraGM20BRecord.h"
#include "TegraGM20BViews.h"
#include "SwitchGpuSurfacePages.h"
#include "SwitchGpuSurfaceGeometry.h"
#include "SwitchGpuBacking.h"

// IOSurfaceRoot::lookupSurface(id, task), by address (kits/SwitchABI IOSurface, bound through TegraVIC's bindings)
extern "C" OSObject *tegra_gm20b_ios_lookup(IOService *root, uint32_t id, task_t task);
extern "C" IOMemoryDescriptor *tegra_vic_ios_memory(OSObject *surface);
extern "C" uint64_t tegra_vic_ios_alloc_size(OSObject *surface);
extern "C" uint64_t tegra_vic_ios_width(OSObject *surface);
extern "C" uint64_t tegra_vic_ios_height(OSObject *surface);
extern "C" uint64_t tegra_vic_ios_bytes_per_row(OSObject *surface);
extern "C" uint32_t tegra_vic_ios_plane_count(OSObject *surface);
extern "C" uint32_t tegra_gm20b_ios_bpe(OSObject *surface);
extern "C" uint32_t tegra_gm20b_ios_element_width(OSObject *surface);
extern "C" uint32_t tegra_gm20b_ios_element_height(OSObject *surface);
extern "C" uint32_t tegra_gm20b_ios_seed(OSObject *surface);
extern "C" int switch_native_surface_prepare(OSObject *surface, uint32_t id, void *task,
					     uint32_t options, switch_gpu_backing **logical,
					     switch_gpu_cpu_lease **owned) __attribute__((weak));

extern "C" int switch_native_surface_prepare_gpu(OSObject *surface, uint32_t id, void *task,
						 uint32_t options, switch_gpu_backing **logical,
						 switch_gpu_cpu_lease **owned)
	__attribute__((weak));

namespace
{
template <class T> T at(const void *object, unsigned long offset)
{
	T value;
	// NOLINTNEXTLINE(bugprone-sizeof-expression): T may be a pointer; the field is that pointer
	memcpy(&value, static_cast<const uint8_t *>(object) + offset, sizeof(value));
	return value;
}

// The user client's IOSurfaceClient of surface `id`, retained (under the mutex the table's lock pointer names), or null
OSObject *surfaceClient(const void *client, uint32_t id)
{
	using UC = OriginalIOSurfaceRootUserClient;
	auto *lock = at<lck_mtx_t *>(client, UC::clientTableLock);
	OSObject *c = nullptr;
	lck_mtx_lock(lock);
	if (id < at<uint32_t>(client, UC::clientCapacity)) {
		auto *const *table = at<OSObject **>(client, UC::clientTable);
		c = table ? table[id] : nullptr;
		if (c && at<void *>(c, OriginalIOSurfaceClient::sharedClient) !=
				 at<void *>(client, UC::sharedClient))
			c = nullptr;
		if (c)
			c->retain();
	}
	lck_mtx_unlock(lock);
	return c;
}
}  // namespace

extern "C" int tgm_cpu_view_of(void *client, uint32_t id, struct tgm_cpu_view *out)
{
	const OSObject *c = surfaceClient(client, id);
	if (!c)
		return 0;
	IOMemoryMap *map = at<IOMemoryMap *>(c, OriginalIOSurfaceClient::map);
	const IOMemoryDescriptor *md = map ? map->getMemoryDescriptor() : nullptr;
	int mapped = map ? 1 : 0;
	// IOSurface maps the whole descriptor (createMappingInTask with no offset or length): the view puts back the same
	if (map && (!md || map->getLength() != md->getLength())) {
		mapped = -1;
	} else if (map) {
		*out = {client,
			map->getAddressTask(),
			map->getAddress(),
			map->getLength(),
			0,
			map->getMapOptions(),
			nullptr};
	}
	c->release();
	return mapped;
}

extern "C" void tgm_tiled_mark_pages(const uint64_t *pas, uint32_t npages)
{
	switch_vm_tiled_mark_pages(pas, npages, 1);
}

extern "C" void tgm_tiled_unmark_pages(const uint64_t *pas, uint32_t npages)
{
	switch_vm_tiled_mark_pages(pas, npages, 0);
}

extern "C" void tgm_cpu_disconnect_pages(const uint64_t *pas, uint32_t npages)
{
	switch_vm_disconnect_pages(pas, npages);
}

extern "C" void tgm_cpu_view_protect_ro(const struct tgm_cpu_view *view)
{
	if (view && view->task && view->length)
		switch_vm_protect_ro(view->task, view->address, view->length);
}

// A prefaulted mapping enters every page's entries in the call (the scratch is prepared): a task's first touch of each of
// its 16 KiB pages would otherwise take a soft fault, an estimated 1 ms for a 720x1280 surface
extern "C" int tgm_cpu_view_remap(const struct tgm_cpu_view *view, void *memory, uint64_t offset,
				  int prefault)
{
	auto *md = static_cast<IOMemoryDescriptor *>(memory);
	if (!md || md->getLength() < offset + view->length)
		return -22;
	const IOOptionBits options = (view->options & ~uint32_t(kIOMapAnywhere | kIOMapPrefault)) |
				     kIOMapOverwrite | kIOMapUnique |
				     (prefault ? kIOMapPrefault : 0);
	const IOMemoryMap *map = md->createMappingInTask(
		static_cast<task_t>(view->task), view->address, options, offset, view->length);
	if (!map)
		return -12;
	map->release();
	return 0;
}

// NOLINTNEXTLINE(misc-const-correctness): TegraGM20BGpu.h's declaration, which C calls
extern "C" void *tgm_surface_memory(void *client, uint32_t id)
{
	const OSObject *c = surfaceClient(client, id);
	if (!c)
		return nullptr;
	IOMemoryMap *map = at<IOMemoryMap *>(c, OriginalIOSurfaceClient::map);
	IOMemoryDescriptor *md = map ? map->getMemoryDescriptor() : nullptr;
	if (md)
		md->retain();
	c->release();
	return md;
}

extern "C" OSObject *tgm_surface_lookup(uint32_t id, void *task)
{
	static IOService *root;  // kept
	if (!__atomic_load_n(&root, __ATOMIC_ACQUIRE)) {
		OSDictionary *match = IOService::nameMatching("IOCoreSurfaceRoot");
		// NOLINTNEXTLINE(misc-const-correctness): the compare-and-swap below stores it
		IOService *found = match ? IOService::copyMatchingService(match) : nullptr;
		OSSafeReleaseNULL(match);
		// NOLINTNEXTLINE(misc-const-correctness): the compare-and-swap writes the current value back into it
		IOService *expected = nullptr;
		if (found && !__atomic_compare_exchange_n(&root, &expected, found, false,
							  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			found->release();
	}
	// NOLINTNEXTLINE(clang-analyzer-osx.cocoa.RetainCount): root keeps the matched service for good
	IOService *r = __atomic_load_n(&root, __ATOMIC_ACQUIRE);
	return r ? tegra_gm20b_ios_lookup(r, id, static_cast<task_t>(task)) : nullptr;
}

// A surface IOSurface made over its creator's own memory: that task reads and writes the pages without IOSurfaceLock, so
// they hold rows for good (TegraGM20BLayout.h). One this task cannot look up is taken as one too: rows are always right.
extern "C" int tgm_surface_client_memory(uint32_t id, void *task)
{
	const OSObject *surface = tgm_surface_lookup(id, task);
	if (!surface)
		return 1;
	const int client = switch_gpu_surface_client_memory(surface);
	surface->release();
	return client;
}

extern "C" int switch_gpu_surface_client_memory(const OSObject *surface)
{
	return static_cast<int>(at<uint64_t>(surface, OriginalIOSurface::clientMemory) != 0);
}

extern "C" int tgm_surface_unwritten(void *object)
{
	auto *surface = static_cast<OSObject *>(object);
	return static_cast<int>(surface && tegra_gm20b_ios_seed(surface) == 0 &&
				!at<uint64_t>(surface, OriginalIOSurface::clientMemory) &&
				!at<uint64_t>(surface, OriginalIOSurface::parent) &&
				!at<uint64_t>(surface, OriginalIOSurface::memoryRegions));
}

namespace
{
SwitchGpuSurfaceMatch surfacePages(OSObject *surface, const uint64_t *pages, uint32_t count,
				   bool prepared = false)
{
	IOMemoryDescriptor *memory = tegra_vic_ios_memory(surface);
	const uint64_t base = at<uint64_t>(surface, OriginalIOSurface::baseOffset);
	const uint64_t bytes = tegra_vic_ios_alloc_size(surface);
	if (!memory || (!prepared && memory->prepare() != kIOReturnSuccess))
		return SwitchGpuSurfaceMatch::Physical;
	const auto result = switch_gpu_surface_page_vector(
		memory->getLength(), base, bytes, PAGE_SIZE, pages, count,
		[&](uint64_t offset, uint64_t &length) {
			IOByteCount span = 0;
			const addr64_t pa =
				memory->getPhysicalSegment(offset, &span, kIOMemoryMapperNone);
			length = span;
			return uint64_t(pa);
		});
	if (!prepared)
		memory->complete();
	return result;
}
}

extern "C" OSObject *switch_gpu_surface_hold_existing(OSObject *surface, uint32_t id,
						      const uint64_t *pages, uint32_t count,
						      int prepared)
{
	if (!surface)
		return nullptr;
	const auto match = surfacePages(surface, pages, count, prepared != 0);
	if (match != SwitchGpuSurfaceMatch::Match) {
		auto *memory = tegra_vic_ios_memory(surface);
		IOLog("SwitchGPU: IOSurface %u import rejected (%u): %u pages, allocation %llu at "
		      "%llu, descriptor %llu bytes\n",
		      id, unsigned(match), count, tegra_vic_ios_alloc_size(surface),
		      at<uint64_t>(surface, OriginalIOSurface::baseOffset),
		      memory ? memory->getLength() : 0);
		return nullptr;
	}
	surface->retain();
	return surface;
}

extern "C" OSObject *switch_gpu_surface_hold(uint32_t id, void *task, const uint64_t *pages,
					     uint32_t count)
{
	OSObject *surface = tgm_surface_lookup(id, task);
	if (!surface)
		return nullptr;
	OSObject *held = switch_gpu_surface_hold_existing(surface, id, pages, count, 0);
	surface->release();
	return held;
}

extern "C" int switch_gpu_surface_pages_match(uint32_t id, void *task, const uint64_t *pages,
					      uint32_t count)
{
	auto *surface = switch_gpu_surface_hold(id, task, pages, count);
	if (!surface)
		return 0;
	surface->release();
	return 1;
}

extern "C" int switch_gpu_surface_geometry_held(OSObject *surface,
						SwitchGpuSurfaceGeometry *geometry)
{
	if (!surface || !geometry)
		return -22;
	*geometry = {tegra_vic_ios_width(surface),
		     tegra_vic_ios_height(surface),
		     tegra_vic_ios_bytes_per_row(surface),
		     tegra_vic_ios_alloc_size(surface),
		     tegra_gm20b_ios_bpe(surface),
		     tegra_gm20b_ios_element_width(surface),
		     tegra_gm20b_ios_element_height(surface),
		     tegra_vic_ios_plane_count(surface),
		     at<uint64_t>(surface, OriginalIOSurface::clientMemory) != 0};
	return 0;
}

extern "C" int switch_gpu_surface_geometry(uint32_t id, void *task, const uint64_t *pages,
					   uint32_t count, SwitchGpuSurfaceGeometry *geometry)
{
	OSObject *surface = tgm_surface_lookup(id, task);
	if (!surface)
		return -22;
	const auto match = surfacePages(surface, pages, count);
	if (match == SwitchGpuSurfaceMatch::Match)
		switch_gpu_surface_geometry_held(surface, geometry);
	surface->release();
	return match == SwitchGpuSurfaceMatch::Match ? 0 : -22;
}

namespace
{
int surfaceBacking(OSObject *surface, switch_gpu_backing **out)
{
	auto *memory = tegra_vic_ios_memory(surface);
	const uint64_t base = at<uint64_t>(surface, OriginalIOSurface::baseOffset);
	if (!memory || base >= memory->getLength() || memory->prepare() != kIOReturnSuccess)
		return -22;
	IOByteCount length = 0;
	const uint64_t pa = memory->getPhysicalSegment(base, &length, kIOMemoryMapperNone);
	auto *backing = pa && length ? switch_gpu_backing_find_pa(pa) : nullptr;
	int result = 0;
	if (backing) {
		switch_gpu_backing_info info = {};
		switch_gpu_backing_describe(backing, &info);
		if (surfacePages(surface, info.pages, info.page_count, true) ==
		    SwitchGpuSurfaceMatch::Match)
			*out = backing;
		else {
			switch_gpu_backing_release(backing);
			result = -22;
		}
	}
	memory->complete();
	return result;
}

bool surfaceTracked(uint32_t id)
{
	auto *hint = switch_gpu_backing_find_surface(id);
	if (!hint)
		return false;
	switch_gpu_backing_release(hint);
	return true;
}
}

extern "C" int switch_gpu_surface_backing(uint32_t id, void *task, switch_gpu_backing **out)
{
	*out = nullptr;
	// A numeric ID can already belong to a new IOSurface while an older allocation retires.
	if (!surfaceTracked(id))
		return 0;
	OSObject *surface = tgm_surface_lookup(id, task);
	if (!surface)
		return 0;
	const int result = surfaceBacking(surface, out);
	surface->release();
	return result;
}

extern "C" const volatile uint64_t *switch_gpu_surface_generation(OSObject *surface)
{
	return surface ? SwitchMemoryAttachment::generation(tegra_vic_ios_memory(surface))
		       : nullptr;
}

extern "C" int switch_gpu_surface_prepare(uint32_t id, void *task, uint32_t options,
					  switch_gpu_backing **out, switch_gpu_cpu_lease **owned,
					  void **descriptor)
{
	*out = nullptr;
	*owned = nullptr;
	*descriptor = nullptr;
	OSObject *surface = tgm_surface_lookup(id, task);
	if (!surface)
		return 0;
	auto *memory = tegra_vic_ios_memory(surface);
	int result = memory ? SwitchMemoryAttachment::enterCpu(memory, options & 2) : 0;
	if (!result && memory) {
		*descriptor = memory;
		if (switch_native_surface_prepare)
			result = switch_native_surface_prepare(surface, id, task, options, out,
							       owned);
		if (!result && bool(*out) != bool(*owned))
			result = -22;
		if (!result && !*out && surfaceTracked(id))
			result = surfaceBacking(surface, out);
	}
	if (result) {
		if (*owned)
			switch_gpu_backing_cpu_release_owned(owned, 0);
		if (*out)
			switch_gpu_backing_release(*out);
		if (*descriptor)
			SwitchMemoryAttachment::leaveCpu(memory);
		*out = nullptr;
		*descriptor = nullptr;
	}
	surface->release();
	return result;
}

extern "C" void switch_gpu_surface_finish(void *descriptor)
{
	if (auto *memory = static_cast<IOMemoryDescriptor *>(descriptor)) {
		memory->retain();
		SwitchMemoryAttachment::leaveCpu(memory);
		switch_gpu_surface_idle(descriptor);
		memory->release();
	}
}

extern "C" uint32_t switch_gpu_surface_users(void *descriptor)
{
	return SwitchMemoryAttachment::cpuUsers(static_cast<IOMemoryDescriptor *>(descriptor));
}

extern "C" void switch_gpu_surface_descriptor_hold(void *descriptor, int hold)
{
	if (descriptor) {
		if (hold)
			static_cast<OSObject *>(descriptor)->retain();
		else
			static_cast<OSObject *>(descriptor)->release();
	}
}

extern "C" int switch_gpu_surface_imported(void *surface, switch_gpu_backing *backing)
{
	return surface ? switch_gpu_surface_adopt(
				 tegra_vic_ios_memory(static_cast<OSObject *>(surface)), backing)
		       : 0;
}

extern "C" int switch_gpu_surface_layout_exclusive(void *surface, int enter)
{
	auto *memory = surface ? tegra_vic_ios_memory(static_cast<OSObject *>(surface)) : nullptr;
	if (!memory)
		return -22;
	if (enter)
		return SwitchMemoryAttachment::enterExclusive(memory, true);
	SwitchMemoryAttachment::leaveExclusive(memory);
	return 0;
}

extern "C" void tgm_memory_release(void *memory)
{
	if (memory)
		static_cast<OSObject *>(memory)->release();
}

extern "C" int tgm_cpu_view_at(void *task, struct tgm_coh *c, uint64_t fault_va,
			       uint64_t page_offset, struct tgm_cpu_view *out)
{
	if (!task || !c || !out)
		return 0;
	const tgm_relayout_pages pages = tgm_coh_pages(c);
	const uint64_t surfaceBytes = static_cast<uint64_t>(pages.npages) << 12;
	if (!surfaceBytes)
		return 0;
	uint64_t start = 0, end = 0;
	uint32_t cacheIdx = 0;
	int writable = 0;
	if (!switch_vm_mapping_bounds(task, fault_va, &start, &end, &cacheIdx, &writable))
		return 0;
	const uint64_t faultPage = fault_va & ~static_cast<uint64_t>(PAGE_MASK);
	const uint64_t offPage = page_offset & ~static_cast<uint64_t>(PAGE_MASK);
	if (faultPage < offPage)
		return 0;
	const uint64_t base = faultPage - offPage;
	if (base < start || surfaceBytes > end - base)
		return 0;
	OSObject *surface = static_cast<OSObject *>(tgm_coh_surface(c));
	OSObject *lookedUp = nullptr;
	if (!surface) {
		const uint32_t id = tgm_coh_surface_id(c);
		lookedUp = id ? tgm_surface_lookup(id, task) : nullptr;
		if (!lookedUp || surfacePages(lookedUp, pages.pas, pages.npages) !=
					 SwitchGpuSurfaceMatch::Match) {
			if (lookedUp)
				lookedUp->release();
			return 0;
		}
		surface = lookedUp;
	}
	IOMemoryDescriptor *md = tegra_vic_ios_memory(surface);
	const uint64_t baseOffset = at<uint64_t>(surface, OriginalIOSurface::baseOffset);
	if (!md || md->getLength() < baseOffset + surfaceBytes) {
		if (lookedUp)
			lookedUp->release();
		return 0;
	}
	md->retain();
	if (lookedUp)
		lookedUp->release();
	const uint32_t options = (cacheIdx << kIOMapCacheShift) |
				 (writable ? 0u : static_cast<uint32_t>(kIOMapReadOnly));
	*out = {nullptr, task, base, surfaceBytes, baseOffset, options, md};
	return 1;
}

extern "C" int tgm_cpu_view_live(const struct tgm_cpu_view *view)
{
	if (view->client)
		return static_cast<int>(!static_cast<IOService *>(view->client)->isInactive());
	return view->task ? switch_vm_task_active(view->task) : 0;
}

// NOLINTNEXTLINE(misc-const-correctness): the host tests' stubs and the C callers share this signature
extern "C" void tgm_cpu_view_hold(struct tgm_cpu_view *view, int hold)
{
	if (view->client) {
		if (hold)
			static_cast<OSObject *>(view->client)->retain();
		else
			static_cast<OSObject *>(view->client)->release();
	} else if (view->task) {
		switch_vm_task_hold(view->task, hold);
	}
	if (!hold && view->memory) {
		static_cast<OSObject *>(view->memory)->release();
		view->memory = nullptr;
	}
}

namespace
{
using NativeSurfacePrepareFn = int (*)(OSObject *, uint32_t, void *, uint32_t,
				       switch_gpu_backing **, switch_gpu_cpu_lease **);

int prepareSurface(void *object, uint32_t id, void *task, uint32_t options,
		   NativeSurfacePrepareFn prepareFn, switch_gpu_backing **out,
		   switch_gpu_cpu_lease **owned, void **descriptor)
{
	*out = nullptr;
	*owned = nullptr;
	*descriptor = nullptr;
	auto *surface = static_cast<OSObject *>(object);
	auto *memory = surface ? tegra_vic_ios_memory(surface) : nullptr;
	if (!memory)
		return -22;
	int result = SwitchMemoryAttachment::enterCpu(memory, (options & 2u) != 0);
	if (result)
		return result;
	*descriptor = memory;
	if (prepareFn)
		result = prepareFn(surface, id, task, options, out, owned);
	if (!result && bool(*out) != bool(*owned))
		result = -22;
	if (result) {
		if (*owned)
			switch_gpu_backing_cpu_release_owned(owned, 0);
		if (*out)
			switch_gpu_backing_release(*out);
		switch_gpu_surface_finish(*descriptor);
		*out = nullptr;
		*descriptor = nullptr;
	}
	return result;
}
}  // namespace

extern "C" int switch_gpu_surface_prepare_gpu(void *object, uint32_t id, void *task,
					      uint32_t access, switch_gpu_backing **out,
					      switch_gpu_cpu_lease **owned, void **descriptor)
{
	const uint32_t options = (access & SWITCH_GPU_BACKING_WRITE ? 0u : 1u) | 2u;
	return prepareSurface(object, id, task, options, switch_native_surface_prepare_gpu, out,
			      owned, descriptor);
}

extern "C" int switch_gpu_surface_prepare_cpu(void *object, uint32_t id, void *task,
					      uint32_t access, switch_gpu_backing **out,
					      switch_gpu_cpu_lease **owned, void **descriptor)
{
	const uint32_t options = (access & SWITCH_GPU_BACKING_WRITE ? 0u : 1u) |
				 (access & SWITCH_GPU_BACKING_CPU_AVOID_SYNC ? 2u : 0u);
	return prepareSurface(object, id, task, options, switch_native_surface_prepare, out, owned,
			      descriptor);
}

extern "C" int switch_native_surface_gpu_admission(OSObject *, uint32_t, switch_gpu_backing *)
	__attribute__((weak_import));

extern "C" int switch_gpu_surface_gpu_admission(void *object, switch_gpu_backing *expected,
						uint32_t access)
{
	auto *surface = static_cast<OSObject *>(object);
	auto *memory = surface ? tegra_vic_ios_memory(surface) : nullptr;
	if (!memory)
		return -22;
	int result = SwitchMemoryAttachment::enterCpu(memory, true);
	if (result)
		return result == -16 ? 0 : result;
	result = switch_native_surface_gpu_admission
			 ? switch_native_surface_gpu_admission(surface, access, expected)
			 : 1;
	switch_gpu_surface_finish(memory);
	return result;
}
