// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_WAKE_HOLD_H
#define SWITCH_WAKE_HOLD_H

#include <stdbool.h>
#include <stdint.h>

namespace switchsuspend {

struct WakeHoldState {
    enum class Phase : uint8_t {
        Idle,
        Acquiring,
        Held,
        Releasing,
    };

    Phase phase = Phase::Idle;
    bool wanted = false;
    uint64_t expireAt = 0;
    uint64_t assertion = 0;

    bool request(uint64_t deadline)
    {
        wanted = true;
        expireAt = deadline;
        return phase == Phase::Idle;
    }

    bool beginStart()
    {
        if (!wanted || phase != Phase::Idle)
            return false;
        phase = Phase::Acquiring;
        return true;
    }

    // Returns a nonzero assertion ID if a release arrived during creation and the caller must release it immediately.
    uint64_t beginFinish(uint64_t id)
    {
        if (phase != Phase::Acquiring)
            return id;
        if (!id) {
            phase = Phase::Idle;
            return 0;
        }
        if (!wanted) {
            phase = Phase::Releasing;
            return id;
        }
        assertion = id;
        phase = Phase::Held;
        return 0;
    }

    bool requestRelease()
    {
        wanted = false;
        expireAt = 0;
        return phase == Phase::Held;
    }

    // For endWakeHold: returns assertion ID to release now, or 0. Sets *rearmDeadline when a newer hold is active.
    uint64_t releaseStart(uint64_t now, uint64_t *rearmDeadline)
    {
        if (rearmDeadline)
            *rearmDeadline = 0;
        if (wanted && now < expireAt) {
            if (rearmDeadline)
                *rearmDeadline = expireAt;
            return 0;
        }
        wanted = false;
        expireAt = 0;
        if (phase != Phase::Held)
            return 0;
        const uint64_t id = assertion;
        assertion = 0;
        phase = Phase::Releasing;
        return id;
    }

    bool releaseFinish()
    {
        phase = Phase::Idle;
        return wanted;
    }

    uint64_t drainForStop()
    {
        wanted = false;
        expireAt = 0;
        const uint64_t id = assertion;
        assertion = 0;
        phase = Phase::Idle;
        return id;
    }
};

}  // namespace switchsuspend

#endif
