// What kits/SwitchScratch takes from the kernel, on the host: tasks (the current one settable, each with or without
// com.apple.private.memory.ownership_transfer), a pageable purgeable IOBufferMemoryDescriptor whose ownership follows
// XNU's mach_memory_entry_ownership, IOKit's locks and allocation macros, and a clock the test moves.
#ifndef SWITCH_TEST_SWITCH_SCRATCH_STUBS_H
#define SWITCH_TEST_SWITCH_SCRATCH_STUBS_H

#include <cstdint>

#define SWITCH_TEST_CUSTOM_TASK_T  1
#define IONew(type, count)         (new type[count])
#define IODelete(ptr, type, count) (delete[] (ptr))

#include "kits/SwitchTestStubs/SwitchTestMutexLocks.h"
#include "kits/SwitchTestStubs/SwitchTestTime.h"

constexpr IOOptionBits kIODirectionInOut = 3, kIOMemoryPageable = 0x400, kIOMemoryPurgeable = 0x40;
constexpr IOOptionBits kIOMemoryPurgeableNonVolatile = 2, kIOMemoryPurgeableVolatile = 3, kIOMemoryPurgeableEmpty = 4;
constexpr int kIOMemoryLedgerTagGraphics = 3;

struct switch_test_task {
    const char *name;
    bool transfers;  // holds com.apple.private.memory.ownership_transfer (the kernel always may)
};

using task_t = switch_test_task *;

inline switch_test_task gKernelTask{"kernel_task", true};
inline task_t kernel_task = &gKernelTask;
inline task_t gCurrentTask = &gKernelTask;

inline task_t current_task()
{
    return gCurrentTask;
}

inline uint64_t &gSwitchTimeNow = gNow;

inline int gScratchLive;
inline int gScratchDoubleComplete;

class IOBufferMemoryDescriptor {
public:
    task_t owner = nullptr;  // whose footprint its pages count in
    int tag = 0;
    IOOptionBits purgeable = 0;
    bool prepared = false;
    bool volatileWhilePrepared = false;
    bool preparedWhileVolatile = false;
    bool failSetPurgeable = false;
    bool failPrepare = false;
    uint64_t physBase = 0x100000000ULL;

    // A purgeable object is its making thread's task's from the start (vm_user.c mach_make_memory_entry_internal)
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits options, vm_size_t, vm_offset_t)
    {
        auto *md = new IOBufferMemoryDescriptor;
        if (options & kIOMemoryPurgeable) {
            md->owner = current_task();
            md->purgeable = kIOMemoryPurgeableNonVolatile;
        }
        ++gScratchLive;
        return md;
    }

    // mach_memory_entry_ownership: off the kernel's own threads, a task without the entitlement charges only itself
    IOReturn setOwnership(task_t newOwner, int newTag, IOOptionBits)
    {
        const task_t self = current_task();
        if (self != kernel_task && newOwner != self && newOwner != nullptr && !self->transfers)
            return kIOReturnNotPermitted;
        if (newOwner)
            owner = newOwner;
        tag = newTag;
        return kIOReturnSuccess;
    }

    IOReturn setPurgeable(IOOptionBits state, IOOptionBits *old)
    {
        if (state == kIOMemoryPurgeableVolatile && prepared)
            volatileWhilePrepared = true;
        if (failSetPurgeable)
            return kIOReturnNotPermitted;
        *old = purgeable;
        purgeable = state;
        return kIOReturnSuccess;
    }

    IOReturn prepare()
    {
        if (purgeable == kIOMemoryPurgeableVolatile)
            preparedWhileVolatile = true;
        if (failPrepare)
            return kIOReturnNotPermitted;
        prepared = true;
        return kIOReturnSuccess;
    }

    IOReturn complete()
    {
        if (!prepared)
            ++gScratchDoubleComplete;
        prepared = false;
        return kIOReturnSuccess;
    }

    addr64_t getPhysicalSegment(uint64_t offset, IOByteCount *, IOOptionBits)
    {
        return physBase + offset;
    }

    void release()
    {
        --gScratchLive;
        delete this;
    }
};

#endif
