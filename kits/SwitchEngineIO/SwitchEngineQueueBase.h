// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

template <typename JobType, uint32_t Slots> struct SwitchEngineQueueBase {
    static constexpr uint32_t kSlots = Slots;
    using Job = JobType;

    Job jobs[kSlots] = {};
    uint64_t submitted = 0, completed = 0;
    uint32_t head = 0, count = 0;

    static bool reached(uint32_t value, uint32_t threshold)
    {
        return static_cast<int32_t>(value - threshold) >= 0;
    }

    uint32_t tail() const
    {
        return (head + count) % kSlots;
    }

    bool full() const
    {
        return count == kSlots;
    }

    bool rebase(uint32_t hardware)
    {
        const uint32_t advance = hardware - static_cast<uint32_t>(submitted);
        if (count || advance > INT32_MAX || submitted > UINT64_MAX - advance)
            return false;
        submitted += advance;
        completed = submitted;
        return true;
    }

    bool legacySequence(uint32_t threshold, uint64_t *sequence) const
    {
        const uint32_t behind = static_cast<uint32_t>(submitted) - threshold;
        if (!sequence || behind > INT32_MAX || behind > submitted)
            return false;
        *sequence = submitted - behind;
        return true;
    }

    bool reset(uint32_t value)
    {
        if (count)
            return false;
        submitted = completed = value;
        return true;
    }
};
