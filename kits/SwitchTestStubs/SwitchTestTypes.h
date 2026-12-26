// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_TYPES_H
#define SWITCH_TEST_STUBS_TYPES_H

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#ifndef LIBKERN_RETURNS_NOT_RETAINED
#define LIBKERN_RETURNS_NOT_RETAINED
#endif

using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using IOByteCount = uint64_t;
using IODirection = uint32_t;
using IOInterruptState = int;
using UInt8 = uint8_t;
using UInt16 = uint16_t;
using UInt32 = uint32_t;
using UInt64 = uint64_t;
using SInt32 = int32_t;
using vm_offset_t = uintptr_t;
using vm_size_t = size_t;
using vm_map_address_t = uint64_t;
using mach_vm_address_t = uint64_t;
using addr64_t = uint64_t;
using IOPhysicalAddress = uint64_t;
using ppnum_t = uint32_t;
using boolean_t = int;
using kern_return_t = int;
using wait_result_t = int;
using wait_interrupt_t = int;
using event_t = void *;
#ifndef SWITCH_TEST_CUSTOM_TASK_T
using task_t = void *;
#endif
using IOPMPowerFlags = unsigned long;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bd);
constexpr IOReturn kIOReturnNoResources = static_cast<IOReturn>(0xe00002be);
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnNotOpen = static_cast<IOReturn>(0xe00002cd);
constexpr IOReturn kIOReturnNoFrames = static_cast<IOReturn>(0xe00002d0);
constexpr IOReturn kIOReturnNotAttached = static_cast<IOReturn>(0xe00002d9);
constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8);
constexpr IOReturn kIOReturnBusy = static_cast<IOReturn>(0xe00002d5);
constexpr IOReturn kIOReturnTimeout = static_cast<IOReturn>(0xe00002d6);
constexpr IOReturn kIOReturnOffline = static_cast<IOReturn>(0xe00002d7);
constexpr IOReturn kIOReturnNotPermitted = static_cast<IOReturn>(0xe00002e2);
constexpr IOReturn kIOReturnIOError = static_cast<IOReturn>(0xe00002ca);
constexpr IOReturn kIOReturnDeviceError = static_cast<IOReturn>(0xe00002e9);
constexpr IOReturn kIOReturnOverrun = static_cast<IOReturn>(0xe00002e8);
constexpr IOReturn kIOReturnUnderrun = static_cast<IOReturn>(0xe00002e7);
constexpr IOReturn kIOReturnAborted = static_cast<IOReturn>(0xe00002eb);

constexpr kern_return_t KERN_SUCCESS = 0;
constexpr kern_return_t KERN_FAILURE = 5;

constexpr wait_interrupt_t THREAD_UNINT = 0;
constexpr wait_result_t THREAD_AWAKENED = 0;
constexpr wait_result_t THREAD_TIMED_OUT = 1;

constexpr uint32_t kNanosecondScale = 1u;
constexpr uint32_t kMicrosecondScale = 1000u;
constexpr uint32_t kMillisecondScale = 1000000u;
constexpr uint32_t kSecondScale = 1000000000u;

#ifndef NSEC_PER_USEC
#define NSEC_PER_USEC 1000ull
#endif
#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000ull
#endif
#ifndef NSEC_PER_SEC
#define NSEC_PER_SEC 1000000000ull
#endif

constexpr uint32_t kIOTimeOptionsWithLeeway = 1u;
constexpr uint32_t kIOTimerEventSourceOptionsPriorityKernel = 0u;

constexpr UInt32 kIOMessageSystemWillPowerOff = 0xe0000250u;
constexpr UInt32 kIOMessageSystemPagingOff = 0xe0000255u;
constexpr UInt32 kIOMessageSystemWillSleep = 0xe0000280u;
constexpr UInt32 kIOMessageSystemWillNotSleep = 0xe0000290u;
constexpr UInt32 kIOMessageSystemHasPoweredOn = 0xe0000300u;
constexpr UInt32 kIOMessageSystemWillRestart = 0xe0000310u;
constexpr UInt32 kIOMessageSystemWillPowerOn = 0xe0000320u;

constexpr IODirection kIODirectionNone = 0;
constexpr IODirection kIODirectionIn = 1;
constexpr IODirection kIODirectionOut = 2;
constexpr IODirection kIODirectionOutIn = 3;
constexpr IOOptionBits kIOMemoryMapperNone = 0x8000u;

#ifndef OSDeclareDefaultStructors
#define OSDeclareDefaultStructors(cls) \
public:                                \
    cls() = default;
#endif
#ifndef OSDefineMetaClassAndStructors
#define OSDefineMetaClassAndStructors(cls, super)
#endif
#ifndef OSTypeAlloc
#ifdef SWITCH_TEST_STACK_OS_OBJECTS
#define OSTypeAlloc(cls)      \
    ([] {                     \
        auto *p = new cls;    \
        p->heapOwned_ = true; \
        return p;             \
    }())
#else
#define OSTypeAlloc(cls) (new cls)
#endif
#endif
#ifndef OSDynamicCast
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(const_cast<OSObject *>(static_cast<const OSObject *>(obj)))
#endif
#ifndef OSSafeReleaseNULL
#define OSSafeReleaseNULL(obj) \
    do {                       \
        if (obj) {             \
            (obj)->release();  \
            (obj) = nullptr;   \
        }                      \
    } while (0)
#endif

#ifndef IONew
#define IONew(type, count) static_cast<type *>(std::malloc((count) * sizeof(type)))
#endif
#ifndef IONewZero
#define IONewZero(type, count) static_cast<type *>(std::calloc((count), sizeof(type)))
#endif
#ifndef IODelete
#define IODelete(ptr, type, count) \
    do {                           \
        (void)sizeof(type);        \
        (void)(count);             \
        std::free(ptr);            \
    } while (0)
#endif
#ifndef IONewZeroData
#define IONewZeroData(type, count) static_cast<type *>(std::calloc((count), sizeof(type)))
#endif
#ifndef IODeleteData
#define IODeleteData(ptr, type, count) \
    do {                               \
        (void)sizeof(type);            \
        (void)(count);                 \
        std::free(ptr);                \
    } while (0)
#endif

inline bool OSCompareAndSwapPtr(void *oldValue, void *newValue, void *volatile *address)
{
    return __atomic_compare_exchange_n(address, &oldValue, newValue, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

template <typename T> inline bool OSCompareAndSwapPtr(void *oldValue, T *newValue, T *volatile *address)
{
    T *expected = static_cast<T *>(oldValue);
    return __atomic_compare_exchange_n(address, &expected, newValue, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

#ifndef SWITCH_TEST_CUSTOM_ALLOC
inline void *IOMalloc(size_t size)
{
    return std::malloc(size);
}

inline void *IOMallocData(size_t size)
{
    return std::malloc(size);
}

inline void *IOMallocZero(size_t size)
{
    return std::calloc(1, size);
}

inline void *IOMallocZeroData(size_t size)
{
    return std::calloc(1, size);
}

inline void IOFree(void *ptr, size_t)
{
    std::free(ptr);
}

inline void IOFreeData(void *ptr, size_t)
{
    std::free(ptr);
}
#endif

#endif  // SWITCH_TEST_STUBS_TYPES_H
