// SPDX-License-Identifier: MIT
// Memory made ahead of need (a pool's grow) against the release that gives a pool's idle memory back (Device::trim, the
// setBytes pool's releaseRecordings). Work asked for before a release can finish after it, on a thread nothing orders
// against the release, and what it made would stay until the next release: for a daemon, past the jetsam limit the
// release was meant to keep it under. Each producer stamps the epoch when it is asked for, publishes what it made, and
// then asks whether a release began since; if one did, that release's drain may have run before the product was there,
// so the producer gives back what it made, and no more: what came into the pool after the release is not its own.
#pragma once
#include <atomic>
#include <cstdint>

namespace gm20b {

class ReleaseEpoch {
public:
    using Stamp = uint64_t;

    Stamp asked() const
    {
        return releases_.load(std::memory_order_acquire);
    }

    // A release, before its drain. The fences pair with outlived()'s: of a release's drain and a producer's check after
    // its publish, at least one sees the other, so a product is never left behind by both
    void releasing()
    {
        releases_.fetch_add(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    // Whether a release began since `asked`
    bool outlived(Stamp asked) const
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return releases_.load(std::memory_order_relaxed) != asked;
    }

    // What the work made published, then given back if a release began since it was asked for
    template <class Publish, class GiveBack> void handOver(Stamp asked, Publish publish, GiveBack giveBack)
    {
        publish();
        if (outlived(asked))
            giveBack();
    }

private:
    std::atomic<Stamp> releases_{0};
};

}  // namespace gm20b
