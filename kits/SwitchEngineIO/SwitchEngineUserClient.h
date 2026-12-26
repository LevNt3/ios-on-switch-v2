// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared IOUserClient lifecycle, tunnel header parsing, and IOService publishing helpers.
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <stdint.h>
#include <string.h>
#include "SwitchEngineErrno.h"

struct SwitchEngineTunnelCall {
    uint32_t method;
    const void *in;
    uint32_t inSize;
    void *out;
    uint32_t outSize;
};

inline IOReturn switch_engine_parse_tunnel(const IOExternalMethodArguments *arguments, uint32_t magic,
                                           uint32_t probeMethod, bool *isProbe, SwitchEngineTunnelCall *call)
{
    if (!arguments || arguments->structureInputDescriptor || arguments->structureOutputDescriptor ||
        arguments->scalarInputCount || arguments->scalarOutputCount || arguments->structureInputSize < 8)
        return kIOReturnBadArgument;
    const auto *header = static_cast<const uint32_t *>(arguments->structureInput);
    if (header[0] != magic)
        return kIOReturnBadArgument;
    *isProbe = (header[1] == probeMethod);
    if (*isProbe)
        return kIOReturnSuccess;
    call->method = header[1];
    call->in = header + 2;
    call->inSize = arguments->structureInputSize - 8;
    call->out = arguments->structureOutput;
    call->outSize = arguments->structureOutputSize;
    return kIOReturnSuccess;
}

template <class Client, class SetupFn>
inline IOReturn switch_engine_new_user_client(IOService *service, volatile uint32_t *connections,
                                              uint32_t maxConnections, task_t task, void *securityID, UInt32 type,
                                              OSDictionary *properties, IOUserClient **handler, SetupFn &&setup)
{
    if (__atomic_add_fetch(connections, 1, __ATOMIC_SEQ_CST) > maxConnections) {
        __atomic_sub_fetch(connections, 1, __ATOMIC_SEQ_CST);
        return kIOReturnNoResources;
    }
    Client *client = OSTypeAlloc(Client);
    if (!client || !client->initWithTask(task, securityID, type, properties)) {
        if (client)
            client->release();
        __atomic_sub_fetch(connections, 1, __ATOMIC_SEQ_CST);
        return kIOReturnNoMemory;
    }
    if (!setup(client) || !client->attach(service)) {
        client->release();
        return kIOReturnNoMemory;
    }
    if (!client->start(service)) {
        client->detach(service);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

inline bool switch_engine_publish_service(IOService *service, IOService *resources, const char *driverName,
                                          const char *stage)
{
    if (!service->attach(resources)) {
        service->release();
        IOLog("%s: %s FAIL could not attach the service\n", driverName, stage);
        return false;
    }
    if (!service->start(resources)) {
        service->detach(resources);
        service->release();
        IOLog("%s: %s FAIL could not start the service\n", driverName, stage);
        return false;
    }
    service->registerService();
    return true;
}

template <class Snapshot, class BufferTable, class Submit, class RetainFn>
inline void switch_engine_snapshot_submit(Snapshot &snapshot, const BufferTable &buffers, const Submit &submit,
                                          uint32_t maxEntries, uint32_t relocKind, uint32_t maxRanges,
                                          RetainFn &&retain)
{
    snapshot.clear();
    const uint32_t entries = submit.entry_count <= maxEntries ? submit.entry_count : 0;
    for (uint32_t i = 0; i < entries; ++i) {
        if (submit.entries[i].kind == relocKind)
            snapshot.addHandle(buffers, submit.entries[i].value, retain);
    }
    const uint32_t cleans = submit.clean_count <= maxRanges ? submit.clean_count : 0;
    for (uint32_t i = 0; i < cleans; ++i)
        snapshot.addHandle(buffers, submit.clean[i].handle, retain);
}

inline void switch_engine_wait_submitting_locked(IOLock *lock, const bool &submitting, uint32_t &submitWaiters,
                                                 const bool *stopWhen = nullptr)
{
    while (submitting && (!stopWhen || !*stopWhen)) {
        ++submitWaiters;
        IOLockSleep(lock, const_cast<bool *>(&submitting), THREAD_UNINT);
        --submitWaiters;
    }
}

template <class AllocReq, class BufferReply, class Block, class BufferTable, class AllocFn, class FreeFn>
inline IOReturn switch_engine_buffer_alloc_method(IOLock *lock, const bool &closing, BufferTable &buffers,
                                                  uint64_t maxBytes, task_t task, uint32_t mapOptions, AllocFn &&alloc,
                                                  FreeFn &&freeBlock, const void *in, uint32_t inSize, void *out,
                                                  uint32_t *outSize)
{
    if (inSize != sizeof(AllocReq) || *outSize < sizeof(BufferReply) || !out)
        return kIOReturnBadArgument;
    AllocReq request;
    memcpy(&request, in, sizeof(request));
    const uint64_t size = request.size;
    if (!size || size > maxBytes)
        return kIOReturnBadArgument;

    IOLockLock(lock);
    if (closing) {
        IOLockUnlock(lock);
        return kIOReturnNotOpen;
    }
    const bool hasSlot = buffers.hasFree();
    IOLockUnlock(lock);
    if (!hasSlot)
        return kIOReturnNoResources;

    Block block = {};
    const IOReturn allocated = switch_errno_to_ioreturn(alloc(size, &block));
    if (allocated)
        return allocated;
    auto *map = block.pages.memory->createMappingInTask(task, 0, mapOptions);
    if (!map) {
        freeBlock(&block);
        return kIOReturnNoMemory;
    }

    IOLockLock(lock);
    auto *slot = closing ? nullptr : buffers.findFree();
    if (!slot) {
        const bool isClosing = closing;
        IOLockUnlock(lock);
        map->unmap();
        map->release();
        freeBlock(&block);
        return isClosing ? kIOReturnNotOpen : kIOReturnNoResources;
    }
    slot->handle = buffers.allocateHandle();
    slot->block = block;
    slot->map = map;
    const BufferReply reply = {slot->handle, 0, slot->block.size, slot->map->getAddress()};
    IOLockUnlock(lock);

    *static_cast<BufferReply *>(out) = reply;
    *outSize = sizeof(BufferReply);
    return kIOReturnSuccess;
}

template <class FreeReq, class Buffer, class BufferTable, class Snapshot, class NeedsWaitFn, class QuiesceFn,
          class DropFn>
inline IOReturn
switch_engine_buffer_free_method(IOLock *lock, const bool &closing, const bool &submitting, uint32_t &submitWaiters,
                                 const bool &submitted, const uint32_t &lastFence, BufferTable &buffers,
                                 const Snapshot &snapshot, NeedsWaitFn &&needsWait, QuiesceFn &&quiesceFence,
                                 DropFn &&drop, const void *in, uint32_t inSize, uint32_t *outSize)
{
    if (inSize != sizeof(FreeReq))
        return kIOReturnBadArgument;
    *outSize = 0;
    FreeReq request;
    memcpy(&request, in, sizeof(request));
    IOLockLock(lock);
    if (closing) {
        IOLockUnlock(lock);
        return kIOReturnNotOpen;
    }
    Buffer *b = buffers.find(request.handle);
    while (b && !closing && submitting && b->block.backing && snapshot.containsBacking(b->block.backing)) {
        ++submitWaiters;
        IOLockSleep(lock, const_cast<bool *>(&submitting), THREAD_UNINT);
        --submitWaiters;
        b = buffers.find(request.handle);
    }
    if (closing) {
        IOLockUnlock(lock);
        return kIOReturnNotOpen;
    }
    if (!b) {
        IOLockUnlock(lock);
        return kIOReturnBadArgument;
    }
    Buffer victim = *b;
    *b = {};
    const bool waitNeeded = needsWait(victim);
    const bool hadSubmit = submitted;
    const uint32_t fence = lastFence;
    IOLockUnlock(lock);
    drop(&victim, !waitNeeded || quiesceFence(hadSubmit, fence));
    return kIOReturnSuccess;
}
