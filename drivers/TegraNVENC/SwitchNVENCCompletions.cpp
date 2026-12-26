// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchNVENCCompletions.h"
#include <string.h>
#include "nvidia/clc5b7.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "nvidia/nvenc_drv.h"
#pragma clang diagnostic pop
#include "../TegraGM20B/SwitchGpuBacking.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"

namespace {
constexpr uint32_t kCleanupRing = 64;

struct Record {
    SwitchNVENCCompletions *owner;
    Record *next;
    switch_gpu_backing *statusBacking;  // null: free
    switch_gpu_backing *bitsBacking;
    const volatile uint8_t *status;
    const volatile uint8_t *bits;
    uint32_t bitsStartPos;
    uint32_t bitsLimit;
    uint32_t fence;
    int jobResult;
};
}  // namespace

struct SwitchNVENCCompletions
    : SwitchEngineCompletionSet<SwitchNVENCCompletions, Record, kSwitchNVENCCompletionRecords,
                                SWITCH_NVENC_COMPLETION_ARGS> {};

namespace {
SwitchEngineCompletionWorker<Record, kCleanupRing> gWorker;

void deliver(Record *record)
{
    auto *completions = record->owner;
    auto *statusBacking = record->statusBacking;
    auto *bitsBacking = record->bitsBacking;
    SwitchNVENCOutputStatus stat = {};
    if (!record->jobResult)
        switch_nvenc_invalidate_output(record->status, record->bits, record->bitsStartPos, record->bitsLimit, false,
                                       &stat);
    io_user_reference_t arguments[SWITCH_NVENC_COMPLETION_ARGS] = {record->fence, stat.errorStatus,
                                                                   stat.ucodeErrorStatus, stat.totalBitCount};
    const IOReturn ioResult = record->jobResult ? kIOReturnIOError : kIOReturnSuccess;

    completions->sendUnlocked(ioResult, arguments, [&] {
        record->statusBacking = nullptr;
        record->bitsBacking = nullptr;
    });
    switch_gpu_backing_release(statusBacking);
    switch_gpu_backing_release(bitsBacking);
    completions->drop();
}

void completed(void *context, uint32_t fence, int result)
{
    auto *record = static_cast<Record *>(context);
    record->fence = fence;
    record->jobResult = result;
    gWorker.submit(record);
}
}  // namespace

bool switch_nvenc_completions_start()
{
    return gWorker.start(deliver);
}

void switch_nvenc_completions_drain()
{
    gWorker.drain();
}

void switch_nvenc_completions_stop()
{
    gWorker.stop();
}

void switch_nvenc_completions_enqueue_cleanup(void (*fn)(void *, void *), void *a, void *b)
{
    gWorker.enqueueCleanup(fn, a, b);
}

bool switch_nvenc_output_spec(const TegraNVENCSubmit *submit, SwitchNVENCOutputSpec *out)
{
    if (!submit || !out)
        return false;
    const TegraNVENCEntry *statusEntry = nullptr;
    const TegraNVENCEntry *bitsEntry = nullptr;
    for (uint32_t i = 0; i < submit->entry_count && i < TEGRA_NVENC_MAX_ENTRIES; ++i) {
        const auto &e = submit->entries[i];
        if (e.kind != TEGRA_NVENC_ENTRY_RELOC)
            continue;
        if (e.method == NVC5B7_SET_OUT_ENC_STATUS)
            statusEntry = &e;
        else if (e.method == NVC5B7_SET_OUT_BITSTREAM)
            bitsEntry = &e;
    }
    if (!statusEntry || !bitsEntry)
        return false;
    uint32_t limit = 0;
    uint32_t startPos = 0;
    if (submit->codec == TEGRA_NVENC_CODEC_H264) {
        if (submit->setup_bytes < sizeof(nvenc_h264_drv_pic_setup_s))
            return false;
        nvenc_h264_drv_pic_setup_s setup;
        memcpy(&setup, submit->setup, sizeof(setup));
        limit = setup.pic_control.bitstream_buf_size;
        startPos = setup.pic_control.bitstream_start_pos;
    } else if (submit->codec == TEGRA_NVENC_CODEC_H265) {
        if (submit->setup_bytes < sizeof(nvenc_h265_drv_pic_setup_s))
            return false;
        nvenc_h265_drv_pic_setup_s setup;
        memcpy(&setup, submit->setup, sizeof(setup));
        limit = setup.pic_control.bitstream_buf_size;
        startPos = setup.pic_control.bitstream_start_pos;
    } else {
        return false;
    }
    if (!limit || startPos >= limit)
        return false;
    *out = {statusEntry->value, statusEntry->offset, bitsEntry->value, bitsEntry->offset, startPos, limit};
    return true;
}

bool switch_nvenc_status_range_covered(const SwitchNVENCOutputSpec *spec, uint32_t handle, uint32_t offset,
                                       uint32_t length)
{
    if (!spec || handle != spec->statusHandle || offset > spec->statusOffset)
        return false;
    return static_cast<uint64_t>(offset) + length >=
           static_cast<uint64_t>(spec->statusOffset) + sizeof(nvenc_pic_stat_s);
}

void switch_nvenc_invalidate_output(const volatile uint8_t *statusVA, const volatile uint8_t *bitsVA,
                                    uint32_t bitsStartPos, uint32_t bitsLimit, bool statusInvalidated,
                                    SwitchNVENCOutputStatus *out)
{
    if (!statusVA)
        return;
    if (!statusInvalidated)
        switch_dcache_invalidate(statusVA, sizeof(nvenc_pic_stat_s));
    nvenc_pic_stat_s stat;
    memcpy(&stat, const_cast<const uint8_t *>(statusVA), sizeof(stat));
    if (out)
        *out = {stat.error_status, stat.ucode_error_status, stat.total_bit_count};
    const uint64_t produced = (static_cast<uint64_t>(stat.total_bit_count) + 7) / 8;
    if (!stat.ucode_error_status && produced && bitsVA && bitsStartPos < bitsLimit) {
        const uint64_t room = static_cast<uint64_t>(bitsLimit) - bitsStartPos;
        const size_t bytes = static_cast<size_t>(produced < room ? produced : room);
        switch_dcache_invalidate(bitsVA + bitsStartPos, bytes);
    }
}

bool switch_nvenc_invalidate_spec(const SwitchNVENCOutputSpec *spec, TegraNVENCResolve resolve, void *context,
                                  bool statusInvalidated, SwitchNVENCOutputStatus *out)
{
    TegraNVENCBlock statusBlock = {};
    TegraNVENCBlock bitsBlock = {};
    if (!spec || !resolve || !resolve(context, spec->statusHandle, &statusBlock) ||
        statusBlock.size < sizeof(nvenc_pic_stat_s) ||
        spec->statusOffset > statusBlock.size - sizeof(nvenc_pic_stat_s) ||
        !resolve(context, spec->bitsHandle, &bitsBlock) || bitsBlock.size < spec->bitsLimit ||
        spec->bitsOffset > bitsBlock.size - spec->bitsLimit)
        return false;
    switch_nvenc_invalidate_output(statusBlock.va + spec->statusOffset, bitsBlock.va + spec->bitsOffset,
                                   spec->bitsStartPos, spec->bitsLimit, statusInvalidated, out);
    return true;
}

SwitchNVENCCompletions *switch_nvenc_completions_create(const SwitchNVENCCompletionPort &ops)
{
    return SwitchNVENCCompletions::create(ops);
}

void switch_nvenc_completions_release(SwitchNVENCCompletions *completions)
{
    if (completions)
        completions->release();
}

IOReturn switch_nvenc_completions_listen(SwitchNVENCCompletions *completions, mach_port_t port, task_t task)
{
    return completions ? completions->listen(port, task) : kIOReturnBadArgument;
}

void switch_nvenc_completions_close(SwitchNVENCCompletions *completions)
{
    if (completions)
        completions->close();
}

int switch_nvenc_completions_arm(SwitchNVENCCompletions *completions, const TegraNVENCSubmit *submit,
                                 TegraNVENCResolve resolve, void *context, SwitchNVENCCompletion *out)
{
    *out = {};
    if (!completions || !completions->listeningFast())
        return 0;
    SwitchNVENCOutputSpec spec = {};
    TegraNVENCBlock statusBlock = {};
    TegraNVENCBlock bitsBlock = {};
    if (!resolve || !switch_nvenc_output_spec(submit, &spec) || !resolve(context, spec.statusHandle, &statusBlock) ||
        !statusBlock.backing || statusBlock.size < sizeof(nvenc_pic_stat_s) ||
        spec.statusOffset > statusBlock.size - sizeof(nvenc_pic_stat_s) ||
        !resolve(context, spec.bitsHandle, &bitsBlock) || !bitsBlock.backing || bitsBlock.size < spec.bitsLimit ||
        spec.bitsOffset > bitsBlock.size - spec.bitsLimit)
        return 0;
    Record *record = nullptr;
    const int err = completions->arm(
        [](const Record &r) {
            return !r.statusBacking;
        },
        [&](Record &r) {
            r.statusBacking = statusBlock.backing;
            r.bitsBacking = bitsBlock.backing;
            r.status = statusBlock.va + spec.statusOffset;
            r.bits = bitsBlock.va + spec.bitsOffset;
            r.bitsStartPos = spec.bitsStartPos;
            r.bitsLimit = spec.bitsLimit;
            switch_gpu_backing_retain(statusBlock.backing);
            switch_gpu_backing_retain(bitsBlock.backing);
        },
        &record);
    if (record)
        *out = {completed, record};
    return err;
}

void switch_nvenc_completions_disarm(const SwitchNVENCCompletion *armed)
{
    if (!armed || armed->done != completed)
        return;
    auto *record = static_cast<Record *>(armed->context);
    auto *statusBacking = record->statusBacking;
    auto *bitsBacking = record->bitsBacking;
    record->owner->disarm([&] {
        record->statusBacking = nullptr;
        record->bitsBacking = nullptr;
    });
    switch_gpu_backing_release(statusBacking);
    switch_gpu_backing_release(bitsBacking);
}
