// SPDX-License-Identifier: BSD-2-Clause-Patent
// Transfer completed GPU pixels to actual firmware scanout. No CPU rendering,
// fabricated refresh event, Metal discovery or original display publication.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include "NativeGOPWire.h"
#include "../TegraGM20B/TegraGM20BLayout.h"
#include "../../kits/SwitchLock/SwitchLazySimpleLock.h"
#include "../../kits/SwitchTime/SwitchTime.h"
extern "C" {
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
volatile uint32_t native_gop_ready, native_gop_failures;
volatile uint64_t native_gop_transfers, native_gop_bytes, native_gop_physical, native_gop_virtual;
volatile uint64_t native_gop_gpu_offers, native_gop_gpu_completions, native_gop_gpu_failures, native_gop_gpu_abandoned;
/* waitSwap: [0] calls, [1] timeouts, [2] the requested timeout of the last call (ms), [3] time the last timed-out call really waited (ns), [4] the shortest
 * and [5] the longest such wait (ns), [6] total ns waited in timed-out calls. A timed wait that returns long before its deadline shows here. */
volatile uint64_t native_gop_wait_stats[7];
#endif
IOService *native_gop_presenter_create(void);
bool native_gop_gpu_offer(const IOService *, void *display, IOMemoryDescriptor *, uint64_t stride, uint32_t width,
                          uint32_t height);
void native_gop_presenter_set_source(const IOService *presenter, IOService *nub);
// Provided by the display driver: finishes (status 0) or fails the swap that was offered.
void native_legacy_gpu_complete(void *display, int status);
}
class NativeGOPClient;
class NativeGOPPresenter;
// Retained presenter in GPU mode, protected by gHandoffLock.
static NativeGOPPresenter *gHandoff = nullptr;
static IOSimpleLock *gHandoffLock = nullptr;

static IOSimpleLock *handoffLock()
{
    IOSimpleLock *lock = switch_lazy_simple_lock(gHandoffLock);
    if (__builtin_expect(!lock, 0))
        panic("NativeGOPPresenter: no memory for handoff lock");
    return lock;
}

class NativeGOPPresenter : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(NativeGOPPresenter) friend class NativeGOPClient;
    IOMemoryMap *mapping = nullptr;
    IOLock *gate = nullptr;
    IOLock *transferLock = nullptr;
    IOSimpleLock *completionLock = nullptr;
    thread_call_t completionCall = nullptr;
    IOService *owner = nullptr;
    NGPMode mode = {};
    bool online = false;
    IOService *memorySource = nullptr;
    // GPU hand-off: one offered frame at a time, from the display driver to the privileged client.
    bool gpuMode = false, gpuClient = false;

    struct Swap {
        bool offered, delivered;
        uint64_t sequence;
        void *display;
        IOMemoryDescriptor *memory;
        IOMemoryMap *map;
        uint64_t stride;
        uint32_t width, height;
    } swap = {};

    struct PendingCompletion {
        void *display;
        int status;
    };

    static constexpr unsigned kPendingCompletions = 4;
    PendingCompletion pendingCompletions[kPendingCompletions] = {};
    unsigned pendingHead = 0, pendingTail = 0;
    bool completionScheduled = false;

    uint64_t swapSequence = 0;
    uint64_t transferSequence = 0;
    static NativeGOPPresenter *retainHandoff();
    static void completeAsyncEntry(thread_call_param_t param0, thread_call_param_t param1);
    void dispatchCompletion(void *display, int status);
    void drainCompletions(bool releaseRetain);
    static void releaseSwap(const Swap &s);
    void releaseResources();
    IOReturn retainScanoutMemory(bool requireGpuMode, IOMemoryDescriptor **out);
    IOReturn waitSwap(task_t, uint64_t timeoutMs, NGPSwap *);
    IOReturn completeSwap(uint64_t sequence, int status);
    void abandonSwap();

public:
    void setMemorySource(IOService *source)
    {
        memorySource = source;
    }

    static IOReturn handoffCall(uint32_t op, task_t task, const void *in, size_t inSize, void *out, size_t outSize);
    static IOMemoryDescriptor *handoffMemory();
    bool offer(void *display, IOMemoryDescriptor *, uint64_t stride, uint32_t width, uint32_t height);

private:
    IOReturn transfer(task_t, const NGPPresent &, NGPTransfer *);

public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;

    bool handleOpen(IOService *client, IOOptionBits, void *) override
    {
        if (owner)
            return false;
        owner = client;
        return true;
    }

    void handleClose(IOService *client, IOOptionBits) override
    {
        if (owner == client)
            owner = nullptr;
    }

    bool handleIsOpen(const IOService *client) const override
    {
        return client ? owner == client : owner != nullptr;
    }

    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
};

class NativeGOPClient : public IOUserClient {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(NativeGOPClient) NativeGOPPresenter *controller = nullptr;
    IOLock *clientLock = nullptr;
    task_t task = TASK_NULL;
    bool opened = false;
    NativeGOPPresenter *retainController();
    template <typename Fn>
    static IOReturn withClient(OSObject *target, IOExternalMethodArguments *a, bool needIn, bool needOut, Fn &&fn);
    static IOReturn modeAction(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn presentAction(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn waitAction(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn completeAction(OSObject *, void *, IOExternalMethodArguments *);

public:
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;

    IOReturn clientClose() override
    {
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *,
                            void *) override;
    IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) override;
};

OSDefineMetaClassAndStructors(NativeGOPPresenter, IOService)
    OSDefineMetaClassAndStructors(NativeGOPClient, IOUserClient) IOService *native_gop_presenter_create(void)
{
    return new NativeGOPPresenter;
}

NativeGOPPresenter *NativeGOPPresenter::retainHandoff()
{
    IOSimpleLock *lock = handoffLock();
    IOSimpleLockLock(lock);
    NativeGOPPresenter *p = (gHandoff && !gHandoff->isInactive()) ? gHandoff : nullptr;
    if (p)
        p->retain();
    IOSimpleLockUnlock(lock);
    return p;
}

void NativeGOPPresenter::completeAsyncEntry(thread_call_param_t param0, thread_call_param_t)
{
    static_cast<NativeGOPPresenter *>(param0)->drainCompletions(true);
}

void NativeGOPPresenter::drainCompletions(bool releaseRetain)
{
    for (;;) {
        PendingCompletion item = {};
        IOSimpleLockLock(completionLock);
        if (pendingHead == pendingTail) {
            completionScheduled = false;
            IOSimpleLockUnlock(completionLock);
            if (releaseRetain)
                release();
            return;
        }
        item = pendingCompletions[pendingHead % kPendingCompletions];
        ++pendingHead;
        IOSimpleLockUnlock(completionLock);
        if (item.display)
            native_legacy_gpu_complete(item.display, item.status);
    }
}

void NativeGOPPresenter::dispatchCompletion(void *display, int status)
{
    if (!display)
        return;
    if (!completionLock || !completionCall) {
        native_legacy_gpu_complete(display, status);
        return;
    }
    bool schedule = false;
    bool overflow = false;
    IOSimpleLockLock(completionLock);
    if (pendingTail - pendingHead < kPendingCompletions) {
        pendingCompletions[pendingTail % kPendingCompletions] = {display, status};
        ++pendingTail;
        if (!completionScheduled) {
            completionScheduled = true;
            retain();
            schedule = true;
        }
    } else {
        overflow = true;
    }
    IOSimpleLockUnlock(completionLock);
    if (schedule)
        thread_call_enter(completionCall);
    else if (overflow)
        native_legacy_gpu_complete(display, status);
}

void NativeGOPPresenter::releaseSwap(const Swap &s)
{
    if (s.map)
        s.map->release();
    if (s.memory)
        s.memory->release();
}

void NativeGOPPresenter::releaseResources()
{
    if (completionCall) {
        thread_call_free(completionCall);
        completionCall = nullptr;
    }
    if (completionLock) {
        IOSimpleLockFree(completionLock);
        completionLock = nullptr;
    }
    if (transferLock) {
        IOLockFree(transferLock);
        transferLock = nullptr;
    }
    if (gate) {
        IOLockFree(gate);
        gate = nullptr;
    }
    OSSafeReleaseNULL(mapping);
}

IOReturn NativeGOPPresenter::retainScanoutMemory(bool requireGpuMode, IOMemoryDescriptor **out)
{
    IOReturn status = kIOReturnNotReady;
    if (gate) {
        IOLockLock(gate);
        if (online && !isInactive() && mapping) {
            if (requireGpuMode && !gpuMode) {
                status = kIOReturnUnsupported;
            } else {
                *out = mapping->getMemoryDescriptor();
                if (!*out) {
                    status = kIOReturnNoMemory;
                } else {
                    (*out)->retain();
                    status = kIOReturnSuccess;
                }
            }
        }
        IOLockUnlock(gate);
    }
    return status;
}

bool NativeGOPPresenter::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    const auto fail = [&] {
        releaseResources();
        IOService::stop(provider);
        return false;
    };
    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_width > 16384 ||
        video.v_height > 16384 || video.v_depth != 32 || video.v_rotate || video.v_rowBytes < video.v_width * 4 ||
        video.v_rowBytes > UINT64_MAX / video.v_height)
        return fail();
    // The hand-off presenter is attached away from the display subsystem's node (the original display code enumerates that node's children),
    // so the framebuffer memory comes from the node it names instead of its provider.
    mapping = (memorySource ? memorySource : provider)->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
    if (!mapping || !mapping->getVirtualAddress() || mapping->getPhysicalAddress() != video.v_baseAddr ||
        mapping->getLength() != video.v_rowBytes * video.v_height)
        return fail();
    gate = IOLockAlloc();
    transferLock = IOLockAlloc();
    completionLock = IOSimpleLockAlloc();
    completionCall = thread_call_allocate_with_options(completeAsyncEntry, this, THREAD_CALL_PRIORITY_HIGH,
                                                       THREAD_CALL_OPTIONS_ONCE);
    if (!gate || !transferLock || !completionLock || !completionCall)
        return fail();
    mode = {NGP_VERSION, NGP_BGRX8888, video.v_width, video.v_height, video.v_rowBytes, mapping->getLength()};
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    native_gop_physical = mapping->getPhysicalAddress();
    native_gop_virtual = mapping->getVirtualAddress();
#endif
    __atomic_store_n(&online, true, __ATOMIC_RELEASE);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    native_gop_ready = 1;
#endif
    if (gpuMode) {
        NativeGOPPresenter *previous = nullptr;
        IOSimpleLock *lock = handoffLock();
        IOSimpleLockLock(lock);
        previous = gHandoff;
        retain();
        gHandoff = this;
        IOSimpleLockUnlock(lock);
        OSSafeReleaseNULL(previous);
    }
    registerService();
    return true;
}

void NativeGOPPresenter::stop(IOService *provider)
{
    NativeGOPPresenter *dropped = nullptr;
    if (IOSimpleLock *lock = __atomic_load_n(&gHandoffLock, __ATOMIC_ACQUIRE)) {
        IOSimpleLockLock(lock);
        if (gHandoff == this) {
            dropped = gHandoff;
            gHandoff = nullptr;
        }
        IOSimpleLockUnlock(lock);
    }
    if (gate)
        IOLockLock(gate);
    __atomic_store_n(&online, false, __ATOMIC_RELEASE);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    native_gop_ready = 0;
#endif
    if (gate) {
        IOLockWakeup(gate, &swap, false);
        IOLockUnlock(gate);
    }
    abandonSwap();
    if (completionCall) {
        const bool cancelled = thread_call_cancel_wait(completionCall);
        drainCompletions(cancelled);
    }
    OSSafeReleaseNULL(dropped);
    IOService::stop(provider);
}

void NativeGOPPresenter::free()
{
    releaseResources();
    IOService::free();
}

IOReturn NativeGOPPresenter::transfer(task_t task, const NGPPresent &q, NGPTransfer *result)
{
    if (gpuMode)
        return kIOReturnUnsupported;  // in GPU mode no CPU copy exists, not even on request
    if (!q.address || q.bytes != mode.bytes || q.width != mode.width || q.height != mode.height ||
        q.stride != mode.stride || q.format != mode.format || q.address > UINT64_MAX - q.bytes)
        return kIOReturnBadArgument;
    IOMemoryDescriptor *input = IOMemoryDescriptor::withAddressRange(q.address, q.bytes, kIODirectionIn, task);
    if (!input)
        return kIOReturnNoMemory;
    IOReturn status = input->prepare(kIODirectionIn);
    if (status == kIOReturnSuccess) {
        // A range inside a block-linear surface holds its texels tiled: the rows come from the GPU driver's scratch, taken
        // before the gate since that call sleeps. Past the surface's end the range is read as it is.
        void *rows = nullptr;
        void *rowsMemory = nullptr;
        uint64_t rowsOffset = 0;
        uint64_t fromRows = 0;
        const addr64_t pa = input->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        const int tiled = pa ? tegra_gm20b_surface_rows(pa, &rows, &rowsMemory, &rowsOffset) : 0;
        IOMemoryDescriptor *rowsSource = static_cast<IOMemoryDescriptor *>(rowsMemory);
        if (rows && rowsSource->getLength() > rowsOffset)
            fromRows = rowsSource->getLength() - rowsOffset < q.bytes ? rowsSource->getLength() - rowsOffset : q.bytes;
        IOMemoryMap *fbMap = nullptr;
        IOLockLock(gate);
        if (online && !isInactive() && mapping) {
            fbMap = mapping;
            fbMap->retain();
        }
        IOLockUnlock(gate);
        if (!fbMap) {
            status = kIOReturnNotReady;
        } else if (tiled < 0) {
            status = kIOReturnNoMemory;
        } else {
            uint8_t *frame = reinterpret_cast<uint8_t *>(fbMap->getVirtualAddress());
            IOLockLock(transferLock);
            if (!__atomic_load_n(&online, __ATOMIC_ACQUIRE) || isInactive()) {
                status = kIOReturnNotReady;
            } else if ((fromRows != 0 && rowsSource->readBytes(rowsOffset, frame, fromRows) != fromRows) ||
                       input->readBytes(fromRows, frame + fromRows, q.bytes - fromRows) != q.bytes - fromRows) {
                status = kIOReturnUnderrun;
            } else {
                __asm__ volatile("dsb oshst" ::: "memory");
                result->sequence = ++transferSequence;
                result->bytes = q.bytes;
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
                native_gop_transfers = transferSequence;
                native_gop_bytes = native_gop_bytes + q.bytes;
#endif
            }
            IOLockUnlock(transferLock);
        }
        OSSafeReleaseNULL(fbMap);
        if (rows != nullptr) {
            tegra_gm20b_surface_rows_done(rows);
        }
        const IOReturn completion = input->complete(kIODirectionIn);
        if (status == kIOReturnSuccess)
            status = completion;
    }
    input->release();
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    if (status != kIOReturnSuccess)
        __atomic_fetch_add(&native_gop_failures, 1, __ATOMIC_RELAXED);
#endif
    return status;
}

// The display driver offers a finished frame. Accepted only while the privileged GPU client is alive and waiting for work; otherwise the
// display driver keeps its own path (counted by it as a fallback).
bool NativeGOPPresenter::offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width,
                               uint32_t height)
{
    if (!gpuMode || !memory || !display || !gate || isInactive())
        return false;
    IOLockLock(gate);
    const bool accepted = online && !isInactive() && gpuClient && !swap.offered;
    if (accepted) {
        memory->retain();
        swap = {true, false, ++swapSequence, display, memory, nullptr, stride, width, height};
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        native_gop_gpu_offers = native_gop_gpu_offers + 1;
#endif
        IOLockWakeup(gate, &swap, false);
    }
    IOLockUnlock(gate);
    return accepted;
}

IOReturn NativeGOPPresenter::waitSwap(task_t task, uint64_t timeoutMs, NGPSwap *out)
{
    if (!gpuMode)
        return kIOReturnUnsupported;
    if (timeoutMs > 1000)
        timeoutMs = 1000;
    const uint64_t deadline = switch_deadline_ms(static_cast<uint32_t>(timeoutMs));
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    const uint64_t began = mach_absolute_time();
    native_gop_wait_stats[0] = native_gop_wait_stats[0] + 1;
    native_gop_wait_stats[2] = timeoutMs;
#endif
    IOLockLock(gate);
    gpuClient = true;
    while (online && !isInactive() && (!swap.offered || swap.delivered)) {
        const int waitResult = IOLockSleepDeadline(gate, &swap, deadline, THREAD_ABORTSAFE);
        if (waitResult != THREAD_AWAKENED) {
            IOLockUnlock(gate);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
            if (waitResult == THREAD_TIMED_OUT) {
                const uint64_t ns = switch_ns_since(began);
                native_gop_wait_stats[1] = native_gop_wait_stats[1] + 1;
                native_gop_wait_stats[3] = ns;
                if (!native_gop_wait_stats[4] || ns < native_gop_wait_stats[4])
                    native_gop_wait_stats[4] = ns;
                if (ns > native_gop_wait_stats[5])
                    native_gop_wait_stats[5] = ns;
                native_gop_wait_stats[6] = native_gop_wait_stats[6] + ns;
            }
#endif
            return waitResult == THREAD_INTERRUPTED ? kIOReturnAborted : kIOReturnTimeout;
        }
    }
    if (!online || isInactive()) {
        IOLockUnlock(gate);
        return kIOReturnNotReady;
    }
    swap.delivered = true;
    IOMemoryDescriptor *memory = swap.memory;
    memory->retain();
    const uint64_t sequence = swap.sequence;
    const uint64_t stride = swap.stride;
    const uint32_t width = swap.width;
    const uint32_t height = swap.height;
    IOLockUnlock(gate);
    // The frame's pages go into the client's task here, writable like any import (the GPU maps them for reading; the kernel pins and maintains them).
    IOMemoryMap *map = memory->createMappingInTask(task, 0, kIOMapAnywhere);
    memory->release();
    IOLockLock(gate);
    if (!map || !map->getVirtualAddress() || !online || isInactive() || !swap.offered || swap.sequence != sequence) {
        Swap failed = {};
        const bool ownedFailure = swap.offered && swap.sequence == sequence;
        if (ownedFailure) {
            failed = swap;
            swap = {};
            IOLockWakeup(gate, &swap, false);
        }
        const bool offline = !online || isInactive();
        IOLockUnlock(gate);
        OSSafeReleaseNULL(map);
        if (ownedFailure) {
            releaseSwap(failed);
            dispatchCompletion(failed.display, offline ? kIOReturnAborted : kIOReturnNoMemory);
        }
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
        __atomic_fetch_add(&native_gop_gpu_failures, 1, __ATOMIC_RELAXED);
#endif
        return offline ? kIOReturnNotReady : kIOReturnNoMemory;
    }
    swap.map = map;
    out->sequence = sequence;
    out->address = map->getVirtualAddress();
    out->bytes = map->getLength();
    out->stride = stride;
    out->width = width;
    out->height = height;
    out->format = NGP_BGRX8888;
    out->reserved = 0;
    IOLockUnlock(gate);
    return kIOReturnSuccess;
}

IOReturn NativeGOPPresenter::completeSwap(uint64_t sequence, int status)
{
    IOLockLock(gate);
    if (!swap.offered || !swap.delivered || swap.sequence != sequence) {
        IOLockUnlock(gate);
        return kIOReturnBadArgument;
    }
    const Swap done = swap;
    swap = {};
    IOLockWakeup(gate, &swap, false);
    IOLockUnlock(gate);
    releaseSwap(done);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    if (status) {
        __atomic_fetch_add(&native_gop_gpu_failures, 1, __ATOMIC_RELAXED);
    } else {
        native_gop_gpu_completions = native_gop_gpu_completions + 1;
    }
#endif
    dispatchCompletion(done.display, status);
    return kIOReturnSuccess;
}

// The client went away with a frame outstanding: the display driver is told it failed, so it can use its own path instead of waiting forever.
void NativeGOPPresenter::abandonSwap()
{
    if (!gate)
        return;
    IOLockLock(gate);
    gpuClient = false;
    const Swap done = swap;
    swap = {};
    IOLockWakeup(gate, &swap, false);
    IOLockUnlock(gate);
    if (!done.offered)
        return;
    releaseSwap(done);
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    __atomic_fetch_add(&native_gop_gpu_abandoned, 1, __ATOMIC_RELAXED);
#endif
    dispatchCompletion(done.display, kIOReturnAborted);
}

extern "C" void native_gop_presenter_set_source(const IOService *presenter, IOService *nub)
{
    if (NativeGOPPresenter *p = OSDynamicCast(NativeGOPPresenter, presenter))
        p->setMemorySource(nub);
}

extern "C" bool native_gop_gpu_offer(const IOService *presenter, void *display, IOMemoryDescriptor *memory,
                                     uint64_t stride, uint32_t width, uint32_t height)
{
    NativeGOPPresenter *p = OSDynamicCast(NativeGOPPresenter, presenter);
    return (p != nullptr) && p->offer(display, memory, stride, width, height);
}

// Entry points for the GPU client that reaches the hand-off through an already admitted connection (the Adreno accelerator's user client, which
// the original sandbox profiles allow where they do not allow this service): op 0 mode, 2 wait for a frame, 3 complete it (the NGP_METHOD_*
// numbers). Same checks as the service's own methods; sizes are the wire records'.
IOReturn NativeGOPPresenter::handoffCall(uint32_t op, task_t task, const void *in, size_t inSize, void *out,
                                         size_t outSize)
{
    NativeGOPPresenter *p = retainHandoff();
    if (!p)
        return kIOReturnNotReady;
    IOReturn status = kIOReturnNotReady;
    if (p->gpuMode && __atomic_load_n(&p->online, __ATOMIC_ACQUIRE) && !p->isInactive()) {
        switch (op) {
        case NGP_METHOD_MODE:
            if (inSize || !out || outSize != sizeof(NGPMode)) {
                status = kIOReturnBadArgument;
            } else {
                memcpy(out, &p->mode, sizeof(NGPMode));
                status = kIOReturnSuccess;
            }
            break;
        case NGP_METHOD_WAIT_SWAP:
            if (!in || inSize != sizeof(NGPWait) || !out || outSize != sizeof(NGPSwap)) {
                status = kIOReturnBadArgument;
            } else {
                NGPWait q = {};
                NGPSwap offeredSwap = {};
                memcpy(&q, in, sizeof(q));
                status = p->waitSwap(task, q.timeout_ms, &offeredSwap);
                if (status == kIOReturnSuccess)
                    memcpy(out, &offeredSwap, sizeof(offeredSwap));
            }
            break;
        case NGP_METHOD_COMPLETE_SWAP:
            if (!in || inSize != sizeof(NGPComplete) || outSize) {
                status = kIOReturnBadArgument;
            } else {
                NGPComplete q = {};
                memcpy(&q, in, sizeof(q));
                status = p->completeSwap(q.sequence, static_cast<int>(q.status));
            }
            break;
        default:
            status = kIOReturnUnsupported;
            break;
        }
    }
    p->release();
    return status;
}

// The scanout as a writable, retained descriptor (GPU mode only); the caller maps it into its task.
IOMemoryDescriptor *NativeGOPPresenter::handoffMemory()
{
    NativeGOPPresenter *p = retainHandoff();
    if (!p)
        return nullptr;
    IOMemoryDescriptor *memory = nullptr;
    (void)p->retainScanoutMemory(true, &memory);
    p->release();
    return memory;
}

extern "C" IOReturn native_gop_handoff_call(uint32_t op, task_t task, const void *in, size_t inSize, void *out,
                                            size_t outSize)
{
    return NativeGOPPresenter::handoffCall(op, task, in, inSize, out, outSize);
}

extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void)
{
    return NativeGOPPresenter::handoffMemory();
}

IOReturn NativeGOPPresenter::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties,
                                           IOUserClient **out)
{
    if (!out || type)
        return kIOReturnBadArgument;
    if (isInactive() || !__atomic_load_n(&online, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    *out = nullptr;
    NativeGOPClient *client = new NativeGOPClient;
    if (!client)
        return kIOReturnNoMemory;
    bool attached = false;
    bool started = client->initWithTask(task, security, type, properties);
    if (started) {
        attached = client->attach(this);
        started = attached && client->start(this);
    }
    if (!started) {
        if (attached)
            client->detach(this);
        client->release();
        return kIOReturnNotOpen;
    }
    *out = client;
    return kIOReturnSuccess;
}

NativeGOPPresenter *NativeGOPClient::retainController()
{
    if (isInactive() || !clientLock)
        return nullptr;
    IOLockLock(clientLock);
    NativeGOPPresenter *c = (!isInactive() && opened && controller && !controller->isInactive()) ? controller : nullptr;
    if (c)
        c->retain();
    IOLockUnlock(clientLock);
    return c;
}

bool NativeGOPClient::initWithTask(task_t ownerTask, void *security, UInt32 type, OSDictionary *properties)
{
    if (!ownerTask || type || clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess ||
        !IOUserClient::initWithTask(ownerTask, security, type, properties))
        return false;
    clientLock = IOLockAlloc();
    if (!clientLock)
        return false;
    task = ownerTask;
    task_reference(task);
    return true;
}

bool NativeGOPClient::start(IOService *provider)
{
    if (!clientLock)
        return false;
    NativeGOPPresenter *presenter = OSDynamicCast(NativeGOPPresenter, provider);
    if (!presenter || !IOUserClient::start(provider))
        return false;
    if (!presenter->open(this)) {
        IOUserClient::stop(provider);
        return false;
    }
    IOLockLock(clientLock);
    controller = presenter;
    opened = true;
    IOLockUnlock(clientLock);
    return true;
}

void NativeGOPClient::stop(IOService *provider)
{
    NativeGOPPresenter *closing = nullptr;
    if (clientLock) {
        IOLockLock(clientLock);
        if (opened) {
            closing = controller;
            if (closing)
                closing->retain();
            opened = false;
        }
        controller = nullptr;
        IOLockUnlock(clientLock);
    }
    if (closing) {
        closing->abandonSwap();
        closing->close(this);
        closing->release();
    }
    IOUserClient::stop(provider);
}

void NativeGOPClient::free()
{
    if (clientLock) {
        IOLockFree(clientLock);
        clientLock = nullptr;
    }
    if (task) {
        task_deallocate(task);
        task = TASK_NULL;
    }
    IOUserClient::free();
}

template <typename Fn>
IOReturn NativeGOPClient::withClient(OSObject *target, IOExternalMethodArguments *a, bool needIn, bool needOut, Fn &&fn)
{
    NativeGOPClient *client = OSDynamicCast(NativeGOPClient, target);
    if (!client)
        return kIOReturnNotOpen;
    if ((needIn && (a->structureInputDescriptor || !a->structureInput)) ||
        (needOut && (a->structureOutputDescriptor || !a->structureOutput)) ||
        (!needOut && a->structureOutputDescriptor))
        return kIOReturnUnsupported;
    NativeGOPPresenter *presenter = client->retainController();
    if (!presenter)
        return kIOReturnNotOpen;
    const IOReturn status = fn(client, presenter);
    presenter->release();
    return status;
}

IOReturn NativeGOPClient::modeAction(OSObject *target, void *, IOExternalMethodArguments *a)
{
    return withClient(target, a, false, true, [&](NativeGOPClient *, NativeGOPPresenter *presenter) {
        memcpy(a->structureOutput, &presenter->mode, sizeof(NGPMode));
        return kIOReturnSuccess;
    });
}

IOReturn NativeGOPClient::presentAction(OSObject *target, void *, IOExternalMethodArguments *a)
{
    return withClient(target, a, true, true, [&](NativeGOPClient *client, NativeGOPPresenter *presenter) {
        NGPPresent q = {};
        NGPTransfer result = {};
        memcpy(&q, a->structureInput, sizeof(q));
        const IOReturn status = presenter->transfer(client->task, q, &result);
        if (status == kIOReturnSuccess)
            memcpy(a->structureOutput, &result, sizeof(result));
        return status;
    });
}

IOReturn NativeGOPClient::waitAction(OSObject *target, void *, IOExternalMethodArguments *a)
{
    return withClient(target, a, true, true, [&](NativeGOPClient *client, NativeGOPPresenter *presenter) {
        NGPWait q = {};
        NGPSwap swap = {};
        memcpy(&q, a->structureInput, sizeof(q));
        const IOReturn status = presenter->waitSwap(client->task, q.timeout_ms, &swap);
        if (status == kIOReturnSuccess)
            memcpy(a->structureOutput, &swap, sizeof(swap));
        return status;
    });
}

IOReturn NativeGOPClient::completeAction(OSObject *target, void *, IOExternalMethodArguments *a)
{
    return withClient(target, a, true, false, [&](NativeGOPClient *, NativeGOPPresenter *presenter) {
        NGPComplete q = {};
        memcpy(&q, a->structureInput, sizeof(q));
        return presenter->completeSwap(q.sequence, static_cast<int>(q.status));
    });
}

IOReturn NativeGOPClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                                         OSObject *, void *)
{
    static const IOExternalMethodDispatch methods[] = {{modeAction, 0, 0, 0, sizeof(NGPMode)},
                                                       {presentAction, 0, sizeof(NGPPresent), 0, sizeof(NGPTransfer)},
                                                       {waitAction, 0, sizeof(NGPWait), 0, sizeof(NGPSwap)},
                                                       {completeAction, 0, sizeof(NGPComplete), 0, 0}};
    if (isInactive())
        return kIOReturnNotOpen;
    if (selector >= 4)
        return kIOReturnUnsupported;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): IOUserClient::externalMethod takes a non-const dispatch
    return IOUserClient::externalMethod(selector, a, const_cast<IOExternalMethodDispatch *>(methods + selector), this,
                                        nullptr);
}

IOReturn NativeGOPClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    if (isInactive())
        return kIOReturnNotOpen;
    if (type > NGP_MEMORY_SCANOUT_RW || !options || !memory)
        return kIOReturnBadArgument;
    *memory = nullptr;
    NativeGOPPresenter *presenter = retainController();
    if (!presenter)
        return kIOReturnNotReady;
    const IOReturn status = presenter->retainScanoutMemory(type == NGP_MEMORY_SCANOUT_RW, memory);
    if (status == kIOReturnSuccess && type != NGP_MEMORY_SCANOUT_RW)
        *options |= kIOMapReadOnly;
    presenter->release();
    return status;
}
