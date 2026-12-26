// SPDX-License-Identifier: MIT
// The new textures whose first contents (fresh.h) the raw channel has not written yet. A texture is added as it is made,
// before any command buffer can name it; the first raw submission that names it extracts it and writes it ahead of its own
// commands, on its own channel, so every later command on that channel (that submission's included) finds it written. A
// submission that fails gives it back for the next. A CPU transfer (replaceRegion, getBytes) extracts its texture and writes
// it in a raw submission of its own first, which the transfer follows. An entry waits as long as nothing names its
// texture, so what a submission pays is for what it extracts: nothing walks the queue for a submission that names none.
#pragma once
#include <atomic>
#include <list>
#include <mutex>
#include <utility>

namespace gm20b {

// Entries go in and come out as lists whose nodes change hands whole: under the queue's lock nothing builds, copies,
// moves or frees an entry. An entry's owner extracts it as the owner is freed, and an entry may hold a weak reference,
// whose copy or move retains and releases its object (objc_copyWeak): one touched under the lock could free its object
// there, which would lock the queue again.
template <class Entry> class FreshQueue {
public:
    using Entries = std::list<Entry>;

    void add(Entries &&entries)
    {
        if (entries.empty())
            return;
        std::lock_guard<std::mutex> l(lock_);
        pending_.splice(pending_.end(), entries);
        any_.store(true, std::memory_order_release);
    }

    bool any() const
    {
        return any_.load(std::memory_order_acquire);
    }

    const std::atomic<bool> &anyFlag() const
    {
        return any_;
    }

    // How many wait: a diagnostic's count, which takes the queue's lock
    size_t size()
    {
        std::lock_guard<std::mutex> l(lock_);
        return pending_.size();
    }

    Entries take()
    {
        Entries taken;
        if (!any())
            return taken;
        std::lock_guard<std::mutex> l(lock_);
        taken.swap(pending_);
        any_.store(false, std::memory_order_release);
        return taken;
    }

    // The pending entries `match` holds for, out of the queue, in the order they were added. `match` runs under the
    // queue's lock: it compares and frees nothing.
    template <class Match> Entries extract(Match match)
    {
        Entries taken;
        if (!any())
            return taken;
        std::lock_guard<std::mutex> l(lock_);
        for (auto next = pending_.begin(); next != pending_.end();) {
            const auto at = next++;
            if (match(std::as_const(*at)))
                taken.splice(taken.end(), pending_, at);
        }
        any_.store(!pending_.empty(), std::memory_order_release);
        return taken;
    }

    // Entries taken and not written: back, ahead of what was added since
    void settle(Entries &&taken, bool submitted)
    {
        if (submitted || taken.empty())
            return;
        std::lock_guard<std::mutex> l(lock_);
        pending_.splice(pending_.begin(), taken);
        any_.store(true, std::memory_order_release);
    }

private:
    std::mutex lock_;
    Entries pending_;
    std::atomic<bool> any_{false};
};

}  // namespace gm20b
