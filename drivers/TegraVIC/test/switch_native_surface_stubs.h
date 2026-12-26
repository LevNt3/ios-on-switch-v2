// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <switch/memory_attachment.h>
#include "kits/SwitchEngineIO/test/switch_engine_mutex_lock_stubs.h"

class IOBufferMemoryDescriptor;
#ifndef PAGE_SIZE
#define PAGE_SIZE 16384
#endif

inline void panic(const char *)
{
    std::abort();
}

#undef OSDeclareDefaultStructors
#define OSDeclareDefaultStructors(type) \
public:                                 \
    type() = default;                   \
    ~type() override = default;
#define IOMallocType(type)       new (std::nothrow) type()
#define IOFreeType(object, type) delete object

inline void IOLog(const char *, ...)
{}

class OSObject {
public:
    std::atomic<unsigned> refs{1};
    virtual ~OSObject() = default;

    bool init()
    {
        return true;
    }

    virtual void free()
    {
        delete this;
    }

    void retain()
    {
        ++refs;
    }

    void release()
    {
        if (--refs == 0)
            free();
    }

    int getRetainCount() const
    {
        return static_cast<int>(refs.load());
    }
};

struct IOMemoryDescriptorReserved {
    OSObject *switchAttachment = nullptr;
    OSObject *switchGpuRecord = nullptr;
    uint32_t switchCpuUsers = 0;
    bool switchExclusive = false;
    uint64_t switchGeneration = 0;
};
struct switch_gpu_backing;

class IOMemoryDescriptor : public OSObject {
    friend class SwitchMemoryAttachment;
    IOMemoryDescriptorReserved *reserved = nullptr;

    IOMemoryDescriptorReserved *getKernelReserved()
    {
        return SwitchMemoryAttachment::prepare(this);
    }

public:
    uint64_t length = 0;
    switch_gpu_backing *backing = nullptr;

    uint64_t getLength() const
    {
        return length;
    }

    ~IOMemoryDescriptor() override
    {
        SwitchMemoryAttachment::clear(reserved);
        delete reserved;
    }
};
