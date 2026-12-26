// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <string.h>
#include "SwitchNVDECJobs.h"
#include "SwitchNVDECQueue.h"
#include "SwitchNVDECSemantics.h"
#include "../TegraHost1x/SwitchHost1xResults.h"
#include "../TegraHost1x/SwitchHost1xDependencies.h"
#include "../TegraHost1x/SwitchHost1xStages.h"
#include "SwitchNVDECAccess.h"
#include "TegraNVDEC.h"
#include "TegraNVDECCheck.h"
#if SWITCH_NVDEC_PROBES
#include "SwitchNVDECDisplayProbe.h"
#endif
#include "../TegraGM20B/SwitchGpuBacking.h"
#include "../TegraHost1x/TegraHost1x.h"
#include "../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchTime/SwitchTime.h"

namespace {
constexpr uint32_t kSetupStride = 1024, kThiMethod0 = 0x40;
constexpr uint32_t kWaitBoundUs = SwitchNVDECQueue::kSlots * 400000;
constexpr uint32_t kSubmissionPool = SwitchNVDECQueue::kSlots;
constexpr uint32_t kNoSetupSlot = UINT32_MAX, kMaxSetupSlots = 32;
constexpr int kRetryAfterSuspend = -35;
static_assert(uint32_t(SWITCH_NVDEC_READ) == uint32_t(SWITCH_GPU_BACKING_READ) &&
              uint32_t(SWITCH_NVDEC_WRITE) == uint32_t(SWITCH_GPU_BACKING_WRITE));
IOLock *gLock;
SwitchNVDECQueue gQueue;
switch_dma_buffer gSetup;
uint32_t gSyncpt;
uint64_t gCompleted;
bool gSuspended, gSuspending, gFailed;
uint32_t gQueueWaiters, gSuspendWaiters;
uint32_t gSetupInUse;
uint32_t gSlotSetup[SwitchNVDECQueue::kSlots];

struct Submission {
    TegraNVDECBlock blocks[TEGRA_NVDEC_MAX_ENTRIES] = {};
    switch_gpu_backing_use uses[TEGRA_NVDEC_MAX_ENTRIES] = {};
    uint32_t *words = nullptr;
    uint32_t useCount = 0;
    uint32_t setupSlot = kNoSetupSlot;
};

Submission gSubmissions[kSubmissionPool];
uint32_t gSubmissionInUse;

Submission *acquireSubmission()
{
    uint32_t cur = __atomic_load_n(&gSubmissionInUse, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t avail = ~cur & ((1u << kSubmissionPool) - 1u);
        if (!avail) {
            auto *work = IONewZero(Submission, 1);
            if (work)
                work->setupSlot = kNoSetupSlot;
            return work;
        }
        const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(avail));
        if (__atomic_compare_exchange_n(&gSubmissionInUse, &cur, cur | (1u << slot), true, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            gSubmissions[slot].words = nullptr;
            gSubmissions[slot].useCount = 0;
            gSubmissions[slot].setupSlot = kNoSetupSlot;
            return &gSubmissions[slot];
        }
    }
}

void releaseSubmission(Submission *work)
{
    if (work >= gSubmissions && work < gSubmissions + kSubmissionPool) {
        const uint32_t slot = static_cast<uint32_t>(work - gSubmissions);
        __atomic_fetch_and(&gSubmissionInUse, ~(1u << slot), __ATOMIC_RELEASE);
        return;
    }
    IODelete(work, Submission, 1);
}

uint32_t acquireSetupSlot()
{
    const uint64_t total = gSetup.size / kSetupStride;
    const uint32_t count = static_cast<uint32_t>(total > kMaxSetupSlots ? kMaxSetupSlots : total);
    if (!count)
        return kNoSetupSlot;
    const uint32_t mask = count == 32 ? UINT32_MAX : (1u << count) - 1u;
    uint32_t cur = __atomic_load_n(&gSetupInUse, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint32_t avail = ~cur & mask;
        if (!avail)
            return kNoSetupSlot;
        const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(avail));
        if (__atomic_compare_exchange_n(&gSetupInUse, &cur, cur | (1u << slot), true, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return slot;
    }
}

void releaseSetupSlot(uint32_t slot)
{
    if (slot < kMaxSetupSlots)
        __atomic_fetch_and(&gSetupInUse, ~(1u << slot), __ATOMIC_RELEASE);
}

void releaseSetupSlotAndWake(uint32_t slot)
{
    if (slot >= kMaxSetupSlots)
        return;
    releaseSetupSlot(slot);
    // Error-path only: fence pairs with QueueWaiterGuard so a sleeping waiter never misses a slot release.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gQueueWaiters, __ATOMIC_ACQUIRE) && gLock) {
        IOLockLock(gLock);
        if (__atomic_load_n(&gQueueWaiters, __ATOMIC_RELAXED))
            IOLockWakeup(gLock, &gQueue.count, false);
        IOLockUnlock(gLock);
    }
}

void writeSetupSlot(uint32_t slot, const TegraNVDECSubmit &submit, bool sync)
{
    if (!submit.setup_bytes)
        return;
    uint8_t *dst = gSetup.va + static_cast<uint64_t>(slot) * kSetupStride;
    memcpy(dst, submit.setup, submit.setup_bytes);
    if (sync)
        switch_dcache_clean(dst, submit.setup_bytes);
    else
        switch_dcache_clean_lines(dst, submit.setup_bytes);
}

struct QueueWaiterGuard {
    QueueWaiterGuard()
    {
        __atomic_add_fetch(&gQueueWaiters, 1u, __ATOMIC_ACQ_REL);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }

    ~QueueWaiterGuard()
    {
        __atomic_sub_fetch(&gQueueWaiters, 1u, __ATOMIC_RELAXED);
    }
};

bool gCancelling, gRecovered, gRecoveredReady;  // a stalled job's cancellation (TegraNVDECCancel.cpp)

using Results = SwitchHost1xResults<SWITCH_GPU_ENGINE_NVDEC>;

struct Retirement;
using Stages = SwitchHost1xStages<Retirement, SwitchNVDECQueue::kSlots>;

// The cancelled jobs have all ended: the queue goes on from the syncpoint the engine's restart left, or refuses work
// until the gate powers the engine that did not come back on again.
void renumberLocked()
{
    const bool resumed = gRecoveredReady && gQueue.rebase(tegra_host1x_syncpt_read(gSyncpt));
    __atomic_store_n(&gFailed, !resumed, __ATOMIC_RELEASE);
    if (!resumed)
        switch_nvdec_power_lost();
    __atomic_store_n(&gCompleted, gQueue.completed, __ATOMIC_RELEASE);
    gRecovered = false;
    __atomic_store_n(&gCancelling, false, __ATOMIC_RELEASE);
    IOLockWakeup(gLock, &gCancelling, false);
    if (gQueueWaiters)
        IOLockWakeup(gLock, &gQueue.count, false);
}

struct Retirement {
    // Later fences of the same stall fail into the cancellation the first one started.
    static void fault(uint32_t slot, int status, int)
    {
        const auto &job = gQueue.jobs[slot];
        if (!__atomic_exchange_n(&gCancelling, true, __ATOMIC_ACQ_REL))
            switch_nvdec_job_stalled(Stages::stages[slot].fence.threshold, status, switch_now_us() - job.submittedUs);
    }

    // Nothing would ever end a job whose fence or bridge could not be armed.
    [[noreturn]] static void unarmed(uint32_t slot, uint32_t fence, int status)
    {
        const auto &job = gQueue.jobs[slot];
        switch_nvdec_job_fault(fence, status, switch_now_us() - job.submittedUs);
    }

    static void physical(uint32_t slot, int result)
    {
        auto &job = gQueue.jobs[slot];
        Results::physical(job.outcome, result, result < 0 ? Stages::why(slot, job.bridge) : 0);
        switch_gpu_bridge_release(&job.bridge);
        switch_nvdec_semantics_physical(0);
    }

    static void ended(uint32_t slot, int result)
    {
        auto &job = gQueue.jobs[slot];
        const uint32_t fence = Stages::stages[slot].fence.threshold;
        const auto completion = job.completion;
        job.completion = {};
        __atomic_store_n(&job.semanticState, SwitchNVDECQueue::kSlotEmpty, __ATOMIC_RELEASE);
        auto *semantics = __atomic_exchange_n(&job.semantics, nullptr, __ATOMIC_ACQ_REL);
        if (semantics) {
            const int semantic = switch_gpu_event_waits_cached_status(semantics);
            if (semantic < 0)
                result = semantic;
            switch_gpu_event_waits_release(&semantics);
        }

        // Enqueue completion before decrementing gQueue.count to 0 so switch_nvdec_jobs_park(true)
        // followed by switch_nvdec_completions_drain() cannot complete ahead of completion.done.
        if (completion.done)
            completion.done(completion.context, fence, result < 0 ? result : 0);

        IOLockLock(gLock);
        auto *outcome = job.outcome;
        job.outcome = nullptr;
        Stages::stages[slot].ended = true;
        bool retiredAny = false;
        while (gQueue.count && Stages::stages[gQueue.head].ended) {
            const uint32_t head = gQueue.head;
            const uint32_t setupSlot = gSlotSetup[head];
            gSlotSetup[head] = kNoSetupSlot;
            gQueue.retire(static_cast<uint32_t>(gQueue.jobs[head].sequence));
            releaseSetupSlot(setupSlot);
            retiredAny = true;
        }
        if (gRecovered && !gQueue.count)
            renumberLocked();
        const bool nowEmpty = !gQueue.count;
        __atomic_store_n(&gCompleted, gQueue.completed, __ATOMIC_RELEASE);
        const bool wakeWaiters = retiredAny && gQueueWaiters != 0;
        IOLockUnlock(gLock);

        Results::complete(&outcome, result);
        if (nowEmpty)
            switch_nvdec_power_idle();
        switch_gpu_backing_completed();
        if (wakeWaiters) {
            IOLockLock(gLock);
            if (gQueueWaiters)
                IOLockWakeup(gLock, &gQueue.count, false);
            IOLockUnlock(gLock);
        }
    }
};

void semanticRetired(uint32_t slot, switch_gpu_event_waits *batch)
{
    if (slot < SwitchNVDECQueue::kSlots && __atomic_load_n(&gQueue.jobs[slot].semantics, __ATOMIC_ACQUIRE) == batch) {
        const int settled = switch_gpu_event_waits_cached_status(batch);
        __atomic_store_n(&gQueue.jobs[slot].semanticState,
                         settled > 0 ? SwitchNVDECQueue::kSlotSettledOk : SwitchNVDECQueue::kSlotFailed,
                         __ATOMIC_RELEASE);
        Stages::semantic(slot);
    }
}

using Check = const char *(*)(const TegraNVDECSubmit *, const uint64_t *);

int prepare(const TegraNVDECSubmit &submit, TegraNVDECResolve resolve, void *context, Check check, Submission &work,
            const char **why)
{
    uint64_t avail[TEGRA_NVDEC_MAX_ENTRIES] = {};
    for (uint32_t i = 0; i < submit.entry_count; ++i) {
        const auto &entry = submit.entries[i];
        if (entry.kind != TEGRA_NVDEC_ENTRY_RELOC)
            continue;
        auto &block = work.blocks[i];
        block = {};
        if (!resolve(context, entry.value, &block) || !block.backing || entry.offset > block.size) {
            *why = "relocation outside a buffer";
            return -22;
        }
        avail[i] = block.size - entry.offset;
    }
    *why = check(&submit, avail);
    if (*why)
        return -22;
    for (uint32_t i = 0; i < submit.entry_count; ++i) {
        if (submit.entries[i].kind != TEGRA_NVDEC_ENTRY_RELOC)
            continue;
        const uint32_t access = switch_nvdec_entry_access(submit, i);
        if (!access) {
            *why = "unclassified buffer access";
            return -22;
        }
        work.uses[work.useCount++] = {work.blocks[i].backing, access, 0};
    }
    TegraNVDECBlock cleanBlocks[TEGRA_NVDEC_MAX_RANGES] = {};
    for (uint32_t i = 0; i < submit.clean_count; ++i) {
        const auto &range = submit.clean[i];
        bool found = false;
        for (uint32_t k = 0; k < submit.entry_count; ++k) {
            if (submit.entries[k].kind == TEGRA_NVDEC_ENTRY_RELOC && submit.entries[k].value == range.handle) {
                cleanBlocks[i] = work.blocks[k];
                found = true;
                break;
            }
        }
        if ((!found && !resolve(context, range.handle, &cleanBlocks[i])) || !cleanBlocks[i].backing ||
            static_cast<uint64_t>(range.offset) + range.length > cleanBlocks[i].size) {
            *why = "clean range";
            return -22;
        }
    }
    work.setupSlot = acquireSetupSlot();
    if (work.setupSlot != kNoSetupSlot)
        writeSetupSlot(work.setupSlot, submit, false);

    constexpr uint32_t access = SWITCH_GPU_BACKING_WRITE | SWITCH_GPU_BACKING_CPU_NO_CACHE;
    bool visited[TEGRA_NVDEC_MAX_RANGES] = {};
    bool synced = false;
    for (uint32_t i = 0; i < submit.clean_count; ++i) {
        if (visited[i] || !submit.clean[i].length)
            continue;
        switch_gpu_backing *backing = cleanBlocks[i].backing;
        uint64_t minOff = submit.clean[i].offset;
        uint64_t maxEnd = minOff + submit.clean[i].length;
        for (uint32_t j = i + 1; j < submit.clean_count; ++j) {
            if (visited[j] || !submit.clean[j].length || cleanBlocks[j].backing != backing)
                continue;
            const uint64_t start = submit.clean[j].offset;
            const uint64_t end = start + submit.clean[j].length;
            if (start < minOff)
                minOff = start;
            if (end > maxEnd)
                maxEnd = end;
        }
        int error = switch_gpu_backing_cpu_acquire(backing, minOff, maxEnd - minOff, access);
        if (error) {
            releaseSetupSlotAndWake(work.setupSlot);
            work.setupSlot = kNoSetupSlot;
            return error;
        }
        bool publishedByBacking = false;
        for (uint32_t j = i; j < submit.clean_count && !error; ++j) {
            if (visited[j] || !submit.clean[j].length || cleanBlocks[j].backing != backing)
                continue;
            visited[j] = true;
            if (cleanBlocks[j].va) {
                switch_dcache_clean_lines(cleanBlocks[j].va + submit.clean[j].offset, submit.clean[j].length);
            } else {
                error = switch_gpu_backing_cpu_publish(backing, submit.clean[j].offset, submit.clean[j].length);
                publishedByBacking = true;
                synced = true;
            }
        }
        if (!error && !publishedByBacking) {
            // 1-byte publish bumps host_epoch and provides the single DSB SY ordering all cleaned lines and gSetup.
            error = switch_gpu_backing_cpu_publish(backing, minOff, 1);
            synced = true;
        }
        const int released = switch_gpu_backing_cpu_release(backing, minOff, maxEnd - minOff, access);
        if (error || released) {
            releaseSetupSlotAndWake(work.setupSlot);
            work.setupSlot = kNoSetupSlot;
            return error ? error : released;
        }
    }
    if (work.setupSlot != kNoSetupSlot && submit.setup_bytes && !synced)
        switch_dcache_sync();
    return 0;
}

static_assert(SWITCH_HOST1X_WAIT_WORDS * (SwitchHost1xProducers::kMax + 1) + 3 * (TEGRA_NVDEC_MAX_ENTRIES + 1) + 2 <=
              SWITCH_HOST1X_ARENA_WORDS);

int publish(const TegraNVDECSubmit &submit, Submission &work, const SwitchNVDECCompletion &completion, uint32_t *fence,
            bool *waitedForRoom)
{
    SwitchHost1xDependencies dependencies;
    Results::Reservation outcome;

    struct SetupGuard {
        uint32_t &slot;

        ~SetupGuard()
        {
            if (slot != kNoSetupSlot) {
                const uint32_t s = slot;
                slot = kNoSetupSlot;
                releaseSetupSlotAndWake(s);
            }
        }

        uint32_t take()
        {
            const uint32_t s = slot;
            slot = kNoSetupSlot;
            return s;
        }
    } setupGuard{work.setupSlot};

    struct Batch {
        switch_gpu_event_waits *value = nullptr;

        ~Batch()
        {
            switch_gpu_event_waits_abort(&value);
        }
    } batch;

    bool setupWritten = work.setupSlot != kNoSetupSlot;
    if (!setupWritten) {
        work.setupSlot = acquireSetupSlot();
        if (work.setupSlot != kNoSetupSlot) {
            writeSetupSlot(work.setupSlot, submit, true);
            setupWritten = true;
        }
    }

    if (const int error = switch_gpu_event_waits_prepare(nullptr, 0, &batch.value))
        return error;
    for (;;) {
        if (const int error = outcome.renew())
            return error;
        IOLockLock(gLock);
        while (!gFailed && !gSuspending) {
            if (gSuspended || gQueue.full() || __atomic_load_n(&gCancelling, __ATOMIC_ACQUIRE)) {
                *waitedForRoom = true;
            } else if (work.setupSlot == kNoSetupSlot) {
                work.setupSlot = acquireSetupSlot();
                if (work.setupSlot != kNoSetupSlot)
                    break;
            } else {
                break;
            }
            QueueWaiterGuard waiter;
            if (!gSuspended && !gSuspending && !gQueue.full() && !__atomic_load_n(&gCancelling, __ATOMIC_ACQUIRE) &&
                work.setupSlot == kNoSetupSlot) {
                work.setupSlot = acquireSetupSlot();
                if (work.setupSlot != kNoSetupSlot)
                    break;
            }
            IOLockSleep(gLock, &gQueue.count, THREAD_UNINT);
        }
        if (gSuspending) {
            IOLockUnlock(gLock);
            return kRetryAfterSuspend;
        }
        if (gFailed || gQueue.next() == 0) {
            IOLockUnlock(gLock);
            return -19;
        }
        if (!setupWritten) {
            IOLockUnlock(gLock);
            writeSetupSlot(work.setupSlot, submit, true);
            setupWritten = true;
            continue;
        }
        switch_gpu_backing_token token = {};
        if (const int error = Results::prepare(outcome.value, gQueue.next(), gQueue.next(), &token)) {
            IOLockUnlock(gLock);
            return error;
        }
        switch_gpu_backing_transaction transaction = {};
        uint32_t needed = 0;
        int error = switch_gpu_backing_begin(work.uses, work.useCount, &token, &transaction);
        if (!error) {
            work.useCount = transaction.count;
            error = switch_gpu_backing_dependencies(&transaction, dependencies.tokens, dependencies.capacity, &needed);
        }
        if (error) {
            if (transaction.locked)
                switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            if (error != -28)
                return error;
            if (const int grown = dependencies.grow(needed))
                return grown;
            continue;
        }
        bool capture = false;
        error = dependencies.checkEventWaits(batch.value, needed, &capture);
        if (error) {
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            return error;
        }
        if (capture) {
            error = dependencies.holdAll(needed);
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            if (error)
                return error;
            if (const int merged = dependencies.mergeInferredWaits(needed, &batch.value))
                return merged;
            continue;
        }
        // writer promises on what the job reads: acquired by the GPU-to-host1x bridge, never a shared event's captured
        // dependency
        error = switch_gpu_backing_promise_dependencies(&transaction, dependencies.tokens, dependencies.capacity,
                                                        &needed, 0, 0);
        if (error) {
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            if (error != -28)
                return error;
            if (const int grown = dependencies.grow(needed))
                return grown;
            continue;
        }
        bool bridgeRequired = false;
        SwitchHost1xProducers producers;
        error = dependencies.classify(needed, producers, &bridgeRequired);
        if (error) {
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            return error;
        }
        if (bridgeRequired) {
            error = dependencies.holdGpu(needed);
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            if (error)
                return error;
            if (const int submitted = dependencies.submitBridge())
                return submitted;
            continue;
        }
        if (const int failed = dependencies.failed()) {
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            return failed;
        }
        uint32_t bridgeSyncpoint = 0, bridgeThreshold = 0;
        const bool bridged = dependencies.acquire(&bridgeSyncpoint, &bridgeThreshold);
        const uint32_t waits = (bridged ? 1 : 0) + producers.foreignCount(gSyncpt);
        const uint32_t capacity = SWITCH_HOST1X_WAIT_WORDS * waits + 3 * (submit.entry_count + 1) + 2;
        if (const int reserved = switch_host1x_job_reserve(TEGRA_HOST1X_CHANNEL_DEFAULT, capacity, &work.words)) {
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            if (reserved != TEGRA_HOST1X_EAGAIN)
                return reserved;
            if (const int waited = switch_host1x_job_wait_room(TEGRA_HOST1X_CHANNEL_DEFAULT, capacity))
                return waited;
            continue;
        }
        const uint32_t queued = gQueue.tail();
        SwitchNVDECSemantic *semantic = nullptr;
        error = switch_nvdec_semantics_bind(batch.value, &token, queued, &semantic);
        if (error) {
            switch_host1x_job_cancel(TEGRA_HOST1X_CHANNEL_DEFAULT);
            switch_gpu_backing_abort(&transaction);
            IOLockUnlock(gLock);
            return error;
        }
        uint32_t n = 0;
        if (bridged)
            n += tegra_host1x_op_wait_syncpt(work.words + n, bridgeSyncpoint, bridgeThreshold);
        for (uint32_t i = 0; i < SwitchHost1xProducers::kMax; ++i)
            if (producers.foreign(i, gSyncpt))
                n += tegra_host1x_op_wait_syncpt(work.words + n, producers.tokens[i].queue,
                                                 static_cast<uint32_t>(producers.tokens[i].value));
        const uint64_t slot = static_cast<uint64_t>(work.setupSlot) * kSetupStride;
        work.words[n++] = tegra_host1x_op_setclass(TEGRA_HOST1X_CLASS_NVDEC, 0, 0);
        const auto method = [&](uint32_t offset, uint32_t value) {
            work.words[n++] = tegra_host1x_op_incr(kThiMethod0 / 4, 2);
            work.words[n++] = offset / 4;
            work.words[n++] = value;
        };
        for (uint32_t i = 0; i < submit.entry_count; ++i) {
            const auto &entry = submit.entries[i];
            if (i + 1 == submit.entry_count)
                method(NVC5B0_SET_DRV_PIC_SETUP_OFFSET, static_cast<uint32_t>((gSetup.pa + slot) >> 8));
            method(entry.method, entry.kind == TEGRA_NVDEC_ENTRY_RELOC
                                     ? static_cast<uint32_t>((work.blocks[i].iova + entry.offset) >> 8)
                                     : entry.value);
        }
        work.words[n++] = tegra_host1x_op_incr_syncpt(TEGRA_HOST1X_COND_OP_DONE, gSyncpt);
        const uint64_t began = switch_now_us();
        error = switch_host1x_job_submit(TEGRA_HOST1X_CHANNEL_DEFAULT, work.words, n, gSyncpt,
                                         static_cast<uint32_t>(gQueue.next()));
        const uint32_t ahead = gQueue.count ? (queued + SwitchNVDECQueue::kSlots - 1) % SwitchNVDECQueue::kSlots
                                            : SwitchNVDECQueue::kSlots;
        const switch_gpu_bridge *bridge = nullptr;
        if (!error) {
            gSlotSetup[queued] = setupGuard.take();
            const uint32_t initialSemantic = !batch.value || switch_gpu_event_waits_settled_status(batch.value) == 1
                                                 ? SwitchNVDECQueue::kSlotSettledOk
                                                 : SwitchNVDECQueue::kSlotPending;
            const uint64_t seq = gQueue.stage(began, dependencies.takeBridge(), batch.value, outcome.take(), completion,
                                              initialSemantic);
            __atomic_store_n(&gQueue.jobs[queued].semantics, batch.value, __ATOMIC_RELEASE);
            if (batch.value)
                switch_gpu_event_waits_retain(batch.value);
            switch_gpu_backing_commit(&transaction);
            switch_nvdec_semantics_commit(semantic);
            switch_gpu_event_waits_commit(&batch.value);
            *fence = static_cast<uint32_t>(seq);
            const auto &job = gQueue.jobs[queued];
            bridge = job.bridge;
            if (const int failed = Stages::start(queued, gSyncpt, *fence, bridge != nullptr, job.semantics != nullptr,
                                                 kWaitBoundUs, producers, ahead, bridgeSyncpoint, bridgeThreshold))
                Retirement::unarmed(queued, *fence, failed);
            gQueue.publishSequence(queued, seq);
        } else {
            switch_gpu_backing_abort(&transaction);
        }
        IOLockUnlock(gLock);
        if (bridge)
            if (const int failed = Stages::notify(queued, bridge))
                Retirement::unarmed(queued, *fence, failed);
        return error;
    }
}
}  // namespace

bool switch_nvdec_jobs_start(const switch_dma_buffer &setup, uint32_t syncpt, uint32_t completed)
{
    if (setup.size < SwitchNVDECQueue::kSlots * kSetupStride || !(gLock = IOLockAlloc()))
        return false;
    gSetup = setup;
    gSyncpt = syncpt;
    gQueueWaiters = 0;
    gSuspendWaiters = 0;
    gSuspended = false;
    gSuspending = false;
    gFailed = false;
    gSetupInUse = 0;
    gSubmissionInUse = 0;
    for (uint32_t &slot : gSlotSetup)
        slot = kNoSetupSlot;
    gQueue.submitted = gQueue.completed = completed;
    __atomic_store_n(&gCompleted, completed, __ATOMIC_RELEASE);
    const switch_gpu_backing_engine operations = Results::engineOps();
    if (switch_gpu_backing_register_engine(SWITCH_GPU_ENGINE_NVDEC, &operations) ||
        !switch_nvdec_semantics_start(syncpt, semanticRetired)) {
        IOLockFree(gLock);
        gLock = nullptr;
        return false;
    }
    (void)switch_gpu_backing_register_filter_status(SWITCH_GPU_ENGINE_NVDEC, switch_nvdec_token_filter_status);
    (void)switch_gpu_backing_register_failure(SWITCH_GPU_ENGINE_NVDEC, Results::why);
    switch_nvdec_semantics_physical(completed);
    return true;
}

void switch_nvdec_jobs_stop()
{
    if (gLock) {
        IOLockFree(gLock);
        gLock = nullptr;
    }
}

namespace {
int run(const TegraNVDECSubmit *submit, TegraNVDECResolve resolve, void *context, Check check,
        const SwitchNVDECCompletion *completion, uint32_t *fence, bool *waitedForRoom, const char **why)
{
    if (!why || !waitedForRoom)
        return -22;
    *why = nullptr;
    *waitedForRoom = false;
    if (!gLock || !tegra_nvdec_ready())
        return -19;
    if (!submit || !resolve || !fence || submit->entry_count > TEGRA_NVDEC_MAX_ENTRIES ||
        submit->clean_count > TEGRA_NVDEC_MAX_RANGES || submit->setup_bytes > kSetupStride) {
        *why = "counts";
        return -22;
    }
    auto *work = acquireSubmission();
    if (!work)
        return -12;
    int error = prepare(*submit, resolve, context, check, *work, why);
    while (!error) {
        error = switch_nvdec_power_use();
        if (error)
            break;
        error = publish(*submit, *work, completion ? *completion : SwitchNVDECCompletion{}, fence, waitedForRoom);
        switch_nvdec_power_done();
        if (error != kRetryAfterSuspend)
            break;
        error = 0;
        IOLockLock(gLock);
        while (gSuspending) {
            ++gSuspendWaiters;
            IOLockSleep(gLock, &gSuspending, THREAD_UNINT);
            --gSuspendWaiters;
        }
        IOLockUnlock(gLock);
    }
    if (error && work->setupSlot != kNoSetupSlot) {
        releaseSetupSlotAndWake(work->setupSlot);
        work->setupSlot = kNoSetupSlot;
    }
    releaseSubmission(work);
    return error;
}

#if SWITCH_NVDEC_PROBES
const char *displayProbeCheck(const TegraNVDECSubmit *submit, const uint64_t *avail)
{
    struct Scratch {
        TegraNVDECSubmit submit;
        uint64_t avail[TEGRA_NVDEC_MAX_ENTRIES];
    };

    auto *scratch = IONew(Scratch, 1);
    if (!scratch)
        return "probe: no memory for the check";
    const char *why = switch_nvdec_check_display_probe(submit, avail, &scratch->submit, scratch->avail);
    IODelete(scratch, Scratch, 1);
    return why;
}
#endif
}  // namespace

extern "C" int tegra_nvdec_run(const TegraNVDECSubmit *submit, TegraNVDECResolve resolve, void *context,
                               const SwitchNVDECCompletion *completion, uint32_t *fence, bool *waitedForRoom,
                               const char **why)
{
    return run(submit, resolve, context, tegra_nvdec_check, completion, fence, waitedForRoom, why);
}

#if SWITCH_NVDEC_PROBES
extern "C" int switch_nvdec_run_display_probe(const TegraNVDECSubmit *submit, TegraNVDECResolve resolve, void *context,
                                              const SwitchNVDECCompletion *completion, uint32_t *fence,
                                              bool *waitedForRoom, const char **why)
{
    return run(submit, resolve, context, displayProbeCheck, completion, fence, waitedForRoom, why);
}
#endif

// switch_gpu_backing_token_filter_status for NVDEC: runs in primary IRQ context without locks and never dereferences
// job.semantics. sequence is published after Stages::start() and cleared before slot reuse.
extern "C" int switch_nvdec_token_filter_status(const switch_gpu_backing_token *token)
{
    if (!token || !token->value || token->engine != SWITCH_GPU_ENGINE_NVDEC || token->queue != gSyncpt)
        return 0;
    for (uint32_t slot = 0; slot < SwitchNVDECQueue::kSlots; ++slot) {
        const auto &job = gQueue.jobs[slot];
        if (__atomic_load_n(&job.sequence, __ATOMIC_ACQUIRE) != token->value)
            continue;
        if (!Stages::fenceReached(slot))
            return 0;
        const uint32_t sem = __atomic_load_n(&job.semanticState, __ATOMIC_ACQUIRE);
        return sem == SwitchNVDECQueue::kSlotSettledOk &&
                       __atomic_load_n(&job.sequence, __ATOMIC_ACQUIRE) == token->value
                   ? 1
                   : 0;
    }
    return 0;
}

extern "C" int tegra_nvdec_wait(uint32_t fence)
{
    return Results::waitLegacyFence(gLock, gQueue, fence);
}

bool switch_nvdec_jobs_park(bool drain)
{
    IOLockLock(gLock);
    const bool parked = drain || (!gQueue.count && !__atomic_load_n(&gCancelling, __ATOMIC_ACQUIRE));
    if (parked) {
        gSuspended = true;
        if (drain) {
            gSuspending = true;
            if (__atomic_load_n(&gQueueWaiters, __ATOMIC_RELAXED))
                IOLockWakeup(gLock, &gQueue.count, false);
        }
    }
    if (parked && gQueue.count) {
        QueueWaiterGuard waiter;
        while (gQueue.count)
            IOLockSleep(gLock, &gQueue.count, THREAD_UNINT);
    }
    IOLockUnlock(gLock);
    return parked;
}

void switch_nvdec_jobs_unsuspend()
{
    IOLockLock(gLock);
    gSuspending = false;
    if (gSuspendWaiters)
        IOLockWakeup(gLock, &gSuspending, false);
    IOLockUnlock(gLock);
}

void switch_nvdec_jobs_resume(bool ready, uint32_t completed)
{
    IOLockLock(gLock);
    if (!gQueue.rebase(completed))
        panic("SwitchNVDEC: syncpoint reset lost its completed timeline");
    __atomic_store_n(&gCompleted, gQueue.completed, __ATOMIC_RELEASE);
    switch_nvdec_semantics_physical(gQueue.completed);
    __atomic_store_n(&gFailed, !ready, __ATOMIC_RELEASE);
    gSuspended = false;
    gSuspending = false;
    if (__atomic_load_n(&gQueueWaiters, __ATOMIC_RELAXED))
        IOLockWakeup(gLock, &gQueue.count, false);
    if (gSuspendWaiters)
        IOLockWakeup(gLock, &gSuspending, false);
    IOLockUnlock(gLock);
    switch_gpu_backing_completed();
}

bool switch_nvdec_jobs_falcon_failed()
{
    uint32_t fence = 0;
    uint64_t submittedUs = 0;
    IOLockLock(gLock);
    if (gQueue.count) {
        fence = static_cast<uint32_t>(gQueue.jobs[gQueue.head].sequence);
        submittedUs = gQueue.jobs[gQueue.head].submittedUs;
    }
    IOLockUnlock(gLock);
    if (__atomic_exchange_n(&gCancelling, true, __ATOMIC_ACQ_REL))
        return false;
    switch_nvdec_job_stalled(fence, TEGRA_HOST1X_EFALCON, submittedUs ? switch_now_us() - submittedUs : 0);
    return true;
}

extern "C" bool switch_nvdec_host1x_cancelled(uint32_t syncpt, uint32_t reached)
{
    if (!gLock)
        return false;
    bool changed = false;
    IOLockLock(gLock);
    for (uint32_t i = 0; i < gQueue.count; ++i) {
        const uint32_t slot = (gQueue.head + i) % SwitchNVDECQueue::kSlots;
        const auto &job = gQueue.jobs[slot];
        const int source = Results::sourceFailure(job.outcome, &job.bridge, switch_gpu_bridge_source_failure);
        if (Stages::producerCancelled(slot, syncpt, reached, source < 0))
            changed |= Results::physical(job.outcome, Stages::kCancelled, Stages::why(slot, job.bridge));
    }
    IOLockUnlock(gLock);
    return changed;
}

uint32_t switch_nvdec_jobs_cancel(uint32_t reached)
{
    IOLockLock(gLock);
    for (uint32_t i = 0; i < gQueue.count; ++i) {
        const uint32_t slot = (gQueue.head + i) % SwitchNVDECQueue::kSlots;
        if (Stages::cancel(slot, reached))
            Results::physical(gQueue.jobs[slot].outcome, Stages::kCancelled);
    }
    const auto through = static_cast<uint32_t>(gQueue.submitted);
    IOLockUnlock(gLock);
    return through;
}

void switch_nvdec_jobs_recovered(bool ready)
{
    IOLockLock(gLock);
    gRecovered = true;
    gRecoveredReady = ready;
    const bool drained = !gQueue.count;
    if (drained)
        renumberLocked();
    IOLockUnlock(gLock);
    if (drained)
        switch_nvdec_power_idle();
}

void switch_nvdec_jobs_settle()
{
    IOLockLock(gLock);
    while (__atomic_load_n(&gCancelling, __ATOMIC_ACQUIRE))
        IOLockSleep(gLock, &gCancelling, THREAD_UNINT);
    IOLockUnlock(gLock);
}
