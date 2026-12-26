// SPDX-License-Identifier: GPL-2.0-only
/*
 * See switch/fresh_memory.h. The kmem flags are IOBufferMemoryDescriptor's for a wired buffer under a physical mask
 * (IOKernelAllocateWithPhysicalRestrict) less KMA_ZERO: data memory, which IOKit maps into tasks, from the shared data
 * range on xnu-12377.
 */
#include <IOKit/IOMemoryDescriptor.h>
#include <mach/vm_param.h>
#include <switch/fresh_memory.h>
#if XNU_12377_121_6
#include <vm/vm_kern_xnu.h>
#else
#include <vm/vm_kern.h>
#endif

class SwitchFreshMemory : public IOGeneralMemoryDescriptor {
    OSDeclareDefaultStructors(SwitchFreshMemory);

public:
    vm_offset_t pages;
    vm_size_t bytes;

protected:
    void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SwitchFreshMemory, IOGeneralMemoryDescriptor);

void SwitchFreshMemory::free()
{
    const vm_offset_t va = pages;
    const vm_size_t size = bytes;
    // the descriptor unwires and unmaps in its own free; the pages go after it, as IOBufferMemoryDescriptor's do
    IOGeneralMemoryDescriptor::free();
    if (va) {
        kmem_free(kernel_map, va, size);
    }
}

IOMemoryDescriptor *switch_iokit_fresh_memory(uint64_t bytes, uint64_t run, switch_iokit_fresh_cache cache, void **cpu)
{
#if XNU_12377_121_6
    const kma_flags_t flags = KMA_DATA_SHARED;
#else
    const kma_flags_t flags = KMA_DATA;
#endif
    const vm_size_t size = round_page(bytes);
    vm_offset_t va = 0;
    kern_return_t kr;
    if (run) {
        kr = switch_kmem_alloc_runs(kernel_map, &va, size, (vm_size_t)run, flags, VM_KERN_MEMORY_IOKIT);
    } else {
#if XNU_12377_121_6
        constexpr vm_size_t kHint64Bytes = 64ULL << 10;
        const vm_offset_t mask = size >= kHint64Bytes ? (kHint64Bytes - 1) : 0;
#else
        const vm_offset_t mask = 0;
#endif
        kr = kernel_memory_allocate(kernel_map, &va, size, mask, flags, VM_KERN_MEMORY_IOKIT);
    }
    if (kr != KERN_SUCCESS) {
        return nullptr;
    }
    SwitchFreshMemory *memory = OSTypeAlloc(SwitchFreshMemory);
    if (!memory) {
        kmem_free(kernel_map, va, size);
        return nullptr;
    }
    memory->pages = va;
    memory->bytes = size;
    IOAddressRange range = {va, size};
    IOOptionBits options = kIOMemoryTypeVirtual64 | kIODirectionInOut | kIOMemoryMapperNone;
    /*
     * IOBufferMemoryDescriptor's way: a persistent descriptor makes its memory reference in initWithOptions, which
     * sets the allocation's own VM object (kmem gives one per allocation without KMA_KOBJECT) write-combined. The pmap
     * then rewrites each page's mappings and the physical aperture, and cleans and invalidates its lines
     * (pmap_sync_wimg), all here on the caller's thread, before the first task mapping.
     */
    if (cache == SWITCH_IOKIT_FRESH_WRITE_COMBINED) {
        options |= kIOMemoryPersistent | (kIOWriteCombineCache << kIOMemoryBufferCacheShift);
    }
    if (!memory->initWithOptions(&range, 1, 0, kernel_task, options, nullptr)) {
        memory->release();
        return nullptr;
    }
    *cpu = reinterpret_cast<void *>(va);
    return memory;
}

bool switch_iokit_is_fresh_memory(const IOMemoryDescriptor *desc)
{
    return desc != nullptr && desc->getMetaClass() == SwitchFreshMemory::metaClass;
}
