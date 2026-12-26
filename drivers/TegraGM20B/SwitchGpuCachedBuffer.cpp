// SPDX-License-Identifier: MIT
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <switch/fresh_memory.h>
#include "SwitchGpuCachedBuffer.h"
#include "SwitchGpuSpares.h"

namespace
{
bool freshBuffer(uint64_t bytes, uint64_t run, switch_iokit_fresh_cache cache,
		 SwitchGpuCachedBuffer *out)
{
	void *cpu = nullptr;
	IOMemoryDescriptor *memory = switch_iokit_fresh_memory(bytes, run, cache, &cpu);
	if (!memory)
		return false;
	if (memory->prepare() != kIOReturnSuccess) {
		memory->release();
		return false;
	}
	// Cached fresh memory is non-persistent, so its _memRef is built lazily on the first task map; trigger it once
	// here on the refill thread so BoAlloc+Map does not pay mach_make_memory_entry on the allocating thread.
	if (cache == SWITCH_IOKIT_FRESH_CACHED) {
		const IOByteCount warmLen =
			memory->getLength() < PAGE_SIZE ? memory->getLength() : PAGE_SIZE;
		if (IOMemoryMap *warm = memory->createMappingInTask(
			    kernel_task, 0, kIOMapAnywhere | kIOMapUnique | kIOMapDefaultCache, 0,
			    warmLen))
			warm->release();
	}
	*out = {memory, nullptr, cpu};
	return true;
}
}  // namespace

bool switch_gpu_cached_buffer_units(uint64_t bytes, SwitchGpuCachedBuffer *out)
{
	const switch_gpu_spare_units layout = switch_gpu_spare_layout(bytes);
	if (!layout.units)
		return false;
	return freshBuffer(bytes, SWITCH_GPU_SPARE_UNIT_BYTES, SWITCH_IOKIT_FRESH_CACHED, out);
}

bool switch_gpu_cached_buffer_pages(uint64_t bytes, SwitchGpuCachedBuffer *out)
{
	return freshBuffer(bytes, 0, SWITCH_IOKIT_FRESH_CACHED, out);
}

bool switch_gpu_cached_buffer_write_combined(uint64_t bytes, SwitchGpuCachedBuffer *out)
{
	return freshBuffer(bytes, 0, SWITCH_IOKIT_FRESH_WRITE_COMBINED, out);
}

SwitchGpuCachedBuffer switch_gpu_cached_buffer_of(IOMemoryDescriptor *memory)
{
	auto *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	return {memory, nullptr, buffer ? buffer->getBytesNoCopy() : nullptr};
}

SwitchGpuPageList switch_gpu_cached_buffer_page_list(const SwitchGpuCachedBuffer &buffer,
						     uint64_t bytes, uint64_t *pas)
{
	for (uint64_t off = 0; off < bytes;) {
		IOByteCount run = 0;
		const addr64_t pa =
			buffer.memory->getPhysicalSegment(off, &run, kIOMemoryMapperNone);
		if (!pa || run < 4096)
			return SwitchGpuPageList::NoSegment;
		if (pa & 0xfff)
			return SwitchGpuPageList::Misaligned;
		for (uint64_t at = 0; at + 4096 <= run && off < bytes; at += 4096, off += 4096) {
			if (pa + at + 4096 > (1ULL << 34))
				return SwitchGpuPageList::PastGpu;
			pas[off >> 12] = pa + at;
		}
	}
	return SwitchGpuPageList::Listed;
}

bool switch_gpu_cached_buffer_alone(const SwitchGpuCachedBuffer &buffer)
{
	// an IOMemoryMap holds its descriptor
	return buffer.memory->getRetainCount() == (buffer.map ? 2 : 1);
}

void switch_gpu_cached_buffer_free(SwitchGpuCachedBuffer *buffer)
{
	OSSafeReleaseNULL(buffer->map);
	if (buffer->memory) {
		buffer->memory->complete();
		buffer->memory->release();
	}
	*buffer = {};
}
