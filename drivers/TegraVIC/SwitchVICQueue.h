// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "../../kits/SwitchEngineIO/SwitchEngineQueueBase.h"

struct SwitchHost1xResult;
struct switch_gpu_bridge;
struct switch_gpu_event_waits;

struct SwitchVICJob {
    using Completion = void (*)(void *, int);
    uint64_t fence = 0;
    uint64_t submittedUs = 0;
    Completion completion = nullptr;
    void *context = nullptr;
    switch_gpu_bridge *bridge = nullptr;
    switch_gpu_event_waits *semantics = nullptr;
    SwitchHost1xResult *outcome = nullptr;
    uint32_t toBatchEnd = 0;  // jobs after this one in its batch: the last holds the batch's bridge
};

struct SwitchVICQueue : SwitchEngineQueueBase<SwitchVICJob, 16> {
    using Completion = SwitchVICJob::Completion;

    bool canPublish(uint32_t amount) const
    {
        return amount && amount <= kSlots - count && submitted <= UINT64_MAX - amount;
    }

    uint32_t batchEnd() const
    {
        return (head + jobs[head].toBatchEnd) % kSlots;
    }

    uint32_t last() const
    {
        return (tail() + kSlots - 1) % kSlots;
    }

    uint32_t configurationSlot(uint32_t job) const
    {
        return (tail() + job) % kSlots;
    }

    bool publish(Job job)
    {
        if (!canPublish(1))
            return false;
        job.fence = ++submitted;
        jobs[tail()] = job;
        ++count;
        return true;
    }

    bool retire(uint32_t value)
    {
        if (!count || !reached(value, static_cast<uint32_t>(jobs[head].fence)))
            return false;
        completed = jobs[head].fence;
        jobs[head] = {};
        head = (head + 1) % kSlots;
        --count;
        return true;
    }
};
