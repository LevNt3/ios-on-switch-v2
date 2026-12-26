// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchNVDECCompletions.h"
#include <string.h>
#include "nvidia/clc5b0.h"
#include "nvidia/nvdec_drv.h"
#include "../TegraGM20B/SwitchGpuBacking.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"

namespace {
// A connection's submits are serialized, so at most one waits for queue room beside the queue's own jobs.
constexpr uint32_t kRecords = 2 * SwitchNVDECQueue::kSlots;

struct Record {
    SwitchNVDECCompletions *owner;
    Record *next;
    switch_gpu_backing *backing;  // null: free
    const volatile uint8_t *status;
    size_t statusBytes;
    io_user_reference_t arguments[SWITCH_NVDEC_COMPLETION_ARGS];
    IOReturn result;
};
}  // namespace

struct SwitchNVDECCompletions
    : SwitchEngineCompletionSet<SwitchNVDECCompletions, Record, kRecords, SWITCH_NVDEC_COMPLETION_ARGS> {};

namespace {
SwitchEngineCompletionWorker<Record> gWorker;

void deliver(Record *record)
{
    auto *completions = record->owner;
    auto *backing = record->backing;
    io_user_reference_t arguments[SWITCH_NVDEC_COMPLETION_ARGS];
    memcpy(arguments, record->arguments, sizeof(arguments));
    const IOReturn result = record->result;

    completions->sendUnlocked(result, arguments, [&] {
        record->backing = nullptr;
    });
    switch_gpu_backing_release(backing);
    completions->drop();
}

void completed(void *context, uint32_t fence, int result)
{
    auto *record = static_cast<Record *>(context);
    nvdec_status_s status;
    switch_dcache_invalidate(record->status, record->statusBytes);
    memcpy(&status, const_cast<const uint8_t *>(record->status), sizeof(status));
    record->arguments[0] = fence;
    record->arguments[1] = status.error_status;
    record->arguments[2] = status.mbs_correctly_decoded;
    record->result = result ? kIOReturnIOError : kIOReturnSuccess;
    gWorker.submit(record);
}

const TegraNVDECEntry *statusEntry(const TegraNVDECSubmit &submit)
{
    for (uint32_t i = 0; i < submit.entry_count && i < TEGRA_NVDEC_MAX_ENTRIES; ++i)
        if (submit.entries[i].method == NVC5B0_SET_NVDEC_STATUS_OFFSET &&
            submit.entries[i].kind == TEGRA_NVDEC_ENTRY_RELOC)
            return &submit.entries[i];
    return nullptr;
}
}  // namespace

bool switch_nvdec_completions_start()
{
    return gWorker.start(deliver);
}

void switch_nvdec_completions_drain()
{
    gWorker.drain();
}

void switch_nvdec_completions_stop()
{
    gWorker.stop();
}

SwitchNVDECCompletions *switch_nvdec_completions_create(const SwitchNVDECCompletionPort &ops)
{
    return gWorker.started() ? SwitchNVDECCompletions::create(ops) : nullptr;
}

void switch_nvdec_completions_release(SwitchNVDECCompletions *completions)
{
    if (completions)
        completions->release();
}

IOReturn switch_nvdec_completions_listen(SwitchNVDECCompletions *completions, mach_port_t port, task_t task)
{
    return completions ? completions->listen(port, task) : kIOReturnBadArgument;
}

void switch_nvdec_completions_close(SwitchNVDECCompletions *completions)
{
    if (completions)
        completions->close();
}

int switch_nvdec_completions_arm(SwitchNVDECCompletions *completions, const TegraNVDECSubmit *submit,
                                 TegraNVDECResolve resolve, void *context, SwitchNVDECCompletion *out)
{
    *out = {};
    if (!completions || !completions->listeningFast())
        return 0;
    const TegraNVDECEntry *entry = submit ? statusEntry(*submit) : nullptr;
    TegraNVDECBlock block = {};
    if (!entry || !resolve(context, entry->value, &block) || !block.backing || block.size < sizeof(nvdec_status_s) ||
        entry->offset > block.size - sizeof(nvdec_status_s))
        return 0;
    // nvdec_status_s is 56 bytes in a 256-byte-aligned slot; rounding up to a full 64-byte line lets
    // switch_dcache_invalidate issue dc ivac instead of dc civac on the tail line.
    const size_t statusBytes =
        !(entry->offset & (SWITCH_DCACHE_LINE - 1)) && entry->offset + SWITCH_DCACHE_LINE <= block.size
            ? SWITCH_DCACHE_LINE
            : sizeof(nvdec_status_s);
    Record *record = nullptr;
    const int err = completions->arm(
        [](const Record &r) {
            return !r.backing;
        },
        [&](Record &r) {
            r.backing = block.backing;
            r.status = block.va + entry->offset;
            r.statusBytes = statusBytes;
            switch_gpu_backing_retain(block.backing);
        },
        &record);
    if (record)
        *out = {completed, record};
    return err;
}

void switch_nvdec_completions_disarm(const SwitchNVDECCompletion *armed)
{
    if (!armed || armed->done != completed)
        return;
    auto *record = static_cast<Record *>(armed->context);
    auto *backing = record->backing;
    record->owner->disarm([&] {
        record->backing = nullptr;
    });
    switch_gpu_backing_release(backing);
}
