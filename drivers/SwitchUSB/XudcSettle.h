// SPDX-License-Identifier: BSD-2-Clause-Patent
// Non-blocking register settle and per-DCI async state machine for XUDC endpoint transitions (EP_RELOAD, EP_STCHG,
// EP_THREAD_ACTIVE, EP_STOPPED): immediate check and brief microsecond check for normal hardware completion, then
// timer-driven continuation on the work loop without ever sleeping or releasing the work-loop gate.
#pragma once
#include <stdint.h>

namespace xudc {

constexpr uint32_t kFastSettleUs = 20;
constexpr uint32_t kStateChangeMs = 1;
constexpr uint32_t kSettlePollUs = 200;
constexpr uint8_t kSettleMaxTicks = 5;  // 5 * 200 us = 1 ms (kStateChangeMs)

enum class SettleStatus : uint8_t {
    Done,
    Pending,
    TimedOut
};

enum class SettleOp : uint8_t {
    None = 0,
    SetHalt,
    HaltAfterBabble,
    ResetSequence,
    DropQueued,
    Disable,
    Enable,
    Reload,
    ResetEp0,
};

struct SettleWait {
    uint32_t reg = 0;
    uint32_t mask = 0;
    uint32_t value = 0;
    uint32_t ackReg = 0;
    uint32_t ackBits = 0;
    uint8_t ticksLeft = 0;
    bool active = false;
};

struct DciSettle {
    SettleOp op = SettleOp::None;
    uint8_t step = 0;
    uint8_t dci = 0;
    bool failed = false;
    uint32_t epType = 0;
    uint32_t epMaxPacket = 0;
    uint32_t epInterval = 0;
    uint32_t epMaxBurst = 0;
    uint32_t pauseMask = 0;
    uint32_t pausedMask = 0;
    uint32_t busyMask = 0;
    SettleWait wait = {};

    bool active() const
    {
        return op != SettleOp::None;
    }

    void reset()
    {
        *this = {};
    }
};

template <typename Read, typename NowNs>
bool trySettleFast(uint32_t mask, uint32_t value, uint32_t fastUs, Read read, NowNs nowNs, uint32_t *seenOut = nullptr)
{
    uint32_t seen = read() & mask;
    if (seen == value) {
        if (seenOut)
            *seenOut = seen;
        return true;
    }
    if (fastUs > 0) {
        const uint64_t fastDeadline = nowNs() + static_cast<uint64_t>(fastUs) * 1000ULL;
        while (nowNs() < fastDeadline) {
            seen = read() & mask;
            if (seen == value) {
                if (seenOut)
                    *seenOut = seen;
                return true;
            }
        }
        seen = read() & mask;
        if (seen == value) {
            if (seenOut)
                *seenOut = seen;
            return true;
        }
    }
    if (seenOut)
        *seenOut = seen;
    return false;
}

template <typename Read, typename NowNs>
SettleStatus pollSettleWait(SettleWait &wait, bool allowFastPoll, Read read, NowNs nowNs, uint32_t *seenOut = nullptr)
{
    if (!wait.active)
        return SettleStatus::Done;
    uint32_t seen = 0;
    if (allowFastPoll) {
        if (trySettleFast(wait.mask, wait.value, kFastSettleUs, read, nowNs, &seen)) {
            wait.active = false;
            if (seenOut)
                *seenOut = seen;
            return SettleStatus::Done;
        }
        wait.ticksLeft = kSettleMaxTicks;
        if (seenOut)
            *seenOut = seen;
        return SettleStatus::Pending;
    }
    seen = read() & wait.mask;
    if (seenOut)
        *seenOut = seen;
    if (seen == wait.value) {
        wait.active = false;
        return SettleStatus::Done;
    }
    if (wait.ticksLeft > 1u) {
        --wait.ticksLeft;
        return SettleStatus::Pending;
    }
    wait.ticksLeft = 0;
    wait.active = false;
    return SettleStatus::TimedOut;
}

}  // namespace xudc
