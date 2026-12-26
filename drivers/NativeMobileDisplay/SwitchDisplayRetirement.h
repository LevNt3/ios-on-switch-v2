// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace switch_display {
struct RetiredFrame {
    uint64_t sequence = 0;
    uint64_t shownAt = 0;
};

class Retirement {
public:
    static constexpr unsigned kMaxPending = 8;

    void observe(uint64_t sequence, uint64_t shownAt)
    {
        if (!sequence || sequence <= retired)
            return;
        for (unsigned i = 0; i < count; ++i) {
            if (entries[i].sequence == sequence) {
                if (shownAt > entries[i].shownAt)
                    entries[i].shownAt = shownAt;
                return;
            }
        }
        if (count == kMaxPending) {
            if (sequence > entries[count - 1].sequence)
                entries[count - 1].sequence = sequence;
            if (shownAt > entries[count - 1].shownAt)
                entries[count - 1].shownAt = shownAt;
            return;
        }
        unsigned pos = count++;
        while (pos > 0 && entries[pos - 1].sequence > sequence) {
            entries[pos] = entries[pos - 1];
            --pos;
        }
        entries[pos] = {sequence, shownAt};
    }

    unsigned takeAll(uint64_t oldestPending, RetiredFrame out[kMaxPending])
    {
        if (!count)
            return 0;
        unsigned ready = 0;
        while (ready < count && (!oldestPending || entries[ready].sequence < oldestPending))
            ++ready;
        if (!ready)
            return 0;
        uint64_t stamp = lastShownAt;
        for (unsigned i = 0; i < ready; ++i) {
            if (entries[i].shownAt > stamp)
                stamp = entries[i].shownAt;
            out[i] = {entries[i].sequence, stamp};
        }
        retired = entries[ready - 1].sequence;
        lastShownAt = stamp;
        const unsigned remain = count - ready;
        for (unsigned i = 0; i < remain; ++i)
            entries[i] = entries[ready + i];
        count = remain;
        return ready;
    }

    RetiredFrame take(uint64_t oldestPending)
    {
        RetiredFrame ready[kMaxPending];
        const unsigned n = takeAll(oldestPending, ready);
        return n ? ready[n - 1] : RetiredFrame{};
    }

private:
    RetiredFrame entries[kMaxPending] = {};
    unsigned count = 0;
    uint64_t retired = 0;
    uint64_t lastShownAt = 0;
};

// The accepted swap (the family's swap id) the kick last left at the queue head, first deferred at frame end `since`.
// A kick at a later frame end that defers it again finds it held past a frame: reported once. Its hold ends when it is
// taken or when another swap is at the head (the family let it go): reported too, with how long it lasted.
class HeldHead {
public:
    struct Ended {
        uint32_t swap = 0;  // 0: no reported hold ended
        uint64_t ticks = 0;
        bool taken = false;
    };

    // True when this deferral finds `swap` held past a frame; `ended` gets a reported hold of an earlier head.
    bool defer(uint32_t swap, uint64_t frameEnd, uint64_t now, Ended &ended)
    {
        ended = settle(swap, false, now);
        if (swap != held) {
            held = swap;
            since = frameEnd;
            at = now;
        }
        if (reported || frameEnd == since)
            return false;
        reported = true;
        ++count;
        return true;
    }

    // `swap` was taken: the reported hold this ends.
    Ended take(uint32_t swap, uint64_t now)
    {
        return settle(swap, true, now);
    }

    bool recording() const
    {
        return held != 0;
    }

    uint32_t heldSinceBoot() const
    {
        return count;
    }

private:
    Ended settle(uint32_t swap, bool taken, uint64_t now)
    {
        Ended ended;
        if (!held || (swap == held && !taken))
            return ended;
        if (reported)
            ended = {held, now - at, swap == held};
        held = 0;
        reported = false;
        return ended;
    }

    uint32_t held = 0, count = 0;
    uint64_t since = 0, at = 0;
    bool reported = false;
};
}  // namespace switch_display
