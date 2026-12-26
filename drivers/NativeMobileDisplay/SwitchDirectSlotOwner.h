// SPDX-License-Identifier: BSD-2-Clause-Patent
// Who may touch the direct slots (their reads, mappings and fields): the gate, except while prepares it posted to the
// present worker are out. From the post until the gate drains that prepare's result, only the worker's prepare touches
// them. A release of idle reads the gate wants meanwhile waits for the drain that hands the slots back, so it runs
// after the drained entry is pinned. The count drops at the gate's drain, not when the worker finishes: until the
// drain the gate has not pinned the entry the prepare made.
#pragma once
#include <stdint.h>

namespace switch_display {

class DirectSlotOwner {
public:
    // Prepares out at once at most: the worker's result queue then always has room for every one of their results
    // and for the one failed offer that can wait beside them.
    static constexpr uint32_t kMostOut = 4;

    bool gateOwns() const
    {
        return __atomic_load_n(&preparesOut_, __ATOMIC_ACQUIRE) == 0u;
    }

    bool canPost() const
    {
        return __atomic_load_n(&preparesOut_, __ATOMIC_ACQUIRE) < kMostOut;
    }

    void posted()
    {
        __atomic_fetch_add(&preparesOut_, 1u, __ATOMIC_ACQ_REL);
    }

    // A posted prepare the worker never received.
    void unposted()
    {
        drop();
    }

    // The gate drained a prepare's result. True when that hands the slots back and a release waited for it: the caller
    // releases idle reads once it has pinned what it drained.
    bool drained()
    {
        return drop() && __atomic_exchange_n(&releaseWanted_, false, __ATOMIC_ACQ_REL);
    }

    // The gate wants idle reads released. True: release now. False: the drain that hands the slots back will. Gate
    // only, as drained() is, so no drain can come between the check and the store.
    bool releaseNow()
    {
        if (gateOwns())
            return true;
        __atomic_store_n(&releaseWanted_, true, __ATOMIC_RELEASE);
        return false;
    }

    // The worker stopped; prepares it dropped unrun never come back to be drained.
    void reset()
    {
        __atomic_store_n(&preparesOut_, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&releaseWanted_, false, __ATOMIC_RELEASE);
    }

private:
    // True when this drop handed the slots back.
    bool drop()
    {
        uint32_t out = __atomic_load_n(&preparesOut_, __ATOMIC_ACQUIRE);
        while (out &&
               !__atomic_compare_exchange_n(&preparesOut_, &out, out - 1u, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
        return out == 1u;
    }

    uint32_t preparesOut_ = 0;
    bool releaseWanted_ = false;
};

}  // namespace switch_display
