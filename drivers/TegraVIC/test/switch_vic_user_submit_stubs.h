// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using IODirection = uint32_t;
using task_t = void *;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = -536870211;
constexpr IOReturn kIOReturnBadArgument = -536870206;
constexpr IOReturn kIOReturnUnsupported = -536870201;
constexpr IOReturn kIOReturnBusy = -536870187;
constexpr IOReturn kIOReturnTimeout = -536870186;
constexpr IOReturn kIOReturnNoResources = -536870210;
constexpr IOReturn kIOReturnNotReady = -536870184;
constexpr IOReturn kIOReturnAborted = -536870165;
constexpr IOReturn kIOReturnIOError = -536870198;

constexpr IODirection kIODirectionIn = 1;
constexpr IODirection kIODirectionOut = 2;
constexpr IODirection kIODirectionInOut = 3;

#define IONew(type, count)             new (std::nothrow) type[count]
#define IONewZero(type, count)         new (std::nothrow) type[count]()
#define IODelete(pointer, type, count) delete[] (pointer)

class IOMemoryDescriptor {
public:
    uint64_t address = 0;
    uint64_t length = 0;
    IODirection direction = 0;
    task_t task = nullptr;
    bool prepared = false;
    bool completed = false;
    std::atomic<uint32_t> refs{1};

    static IOMemoryDescriptor *withAddressRange(uint64_t address, uint64_t length, IODirection direction, task_t task);
    IOReturn prepare(IODirection forDirection);
    IOReturn complete(IODirection forDirection);
    void release();
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {};

struct switch_gpu_backing {
    std::atomic<uint32_t> refs{1};
    void *owner = nullptr;
    void (*releaseOwner)(void *) = nullptr;
    uint64_t firstPa = 0;
};
