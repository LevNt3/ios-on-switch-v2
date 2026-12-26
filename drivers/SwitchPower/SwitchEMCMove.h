// SPDX-License-Identifier: BSD-2-Clause-Patent
// What SwitchEMC::moveTo (SwitchEMCClock.h) did: true when the EMC is at the rate asked or above. kAsleep is the
// governor's pause, from SC7 entry to its wake and for good from Shut Down (switch_emc_suspend), when no rate change
// may reach the BPMP; kNotReached is the display memory plan or the BPMP refusing it, or the BPMP setting less.
#pragma once
#include <stdint.h>

struct SwitchEMCMove {
    enum Why : uint8_t {
        kMoved,
        kAsleep,
        kNotReached
    } why;

    explicit operator bool() const
    {
        return why == kMoved;
    }
};

// A reservation call's answer for kAsleep (EAGAIN), apart from a plan that does not fit or a refused rate.
constexpr int kSwitchEMCAsleep = -35;
