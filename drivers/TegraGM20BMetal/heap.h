// SPDX-License-Identifier: MIT
// Automatic heaps reserve nonoverlapping ranges until release. Placement heaps validate caller-owned offsets and allow
// immediate aliasing without automatic occupancy accounting. Both stay within the heap's logical size and record the
// PTE kind of each placed range so aliasing across kinds triggers an L2 kind switch at use time.
#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace gm20b {

// Coalesced GOB-aligned intervals carrying the PTE kind (and an optional generation stamp) of each range's last placement
// or use. Two resources whose placements share a 512-byte GOB under different PTE kinds overlap here; side-by-side
// block-aligned resources do not.
class KindRanges {
public:
    static constexpr uint64_t kGobBytes = 512;

    struct Entry {
        uint64_t start = 0;
        uint64_t bytes = 0;
        uint32_t kind = 0;
        uint64_t stamp = 0;
    };

    static std::pair<uint64_t, uint64_t> gobRange(uint64_t offset, uint64_t bytes)
    {
        if (!bytes)
            return {0, 0};
        const uint64_t lo = offset & ~(kGobBytes - 1);
        const uint64_t end = offset > UINT64_MAX - bytes ? UINT64_MAX : offset + bytes;
        const uint64_t hi = end > UINT64_MAX - (kGobBytes - 1) ? UINT64_MAX : (end + kGobBytes - 1) & ~(kGobBytes - 1);
        return {lo, hi};
    }

    bool overlapsOther(uint64_t offset, uint64_t bytes, uint32_t kind, uint64_t minStamp = 0) const
    {
        const auto [lo, hi] = gobRange(offset, bytes);
        if (lo >= hi || spans_.empty())
            return false;
        auto it = std::lower_bound(spans_.begin(), spans_.end(), lo, [](const Entry &e, uint64_t at) {
            return e.start + e.bytes <= at;
        });
        for (; it != spans_.end() && it->start < hi; ++it)
            if (it->kind != kind && it->stamp >= minStamp)
                return true;
        return false;
    }

    bool record(uint64_t offset, uint64_t bytes, uint32_t kind, uint64_t stamp = 0)
    {
        const auto [lo, hi] = gobRange(offset, bytes);
        if (lo >= hi)
            return false;
        if (spans_.empty()) {
            spans_.push_back({lo, hi - lo, kind, stamp});
            return false;
        }
        Entry &back = spans_.back();
        const uint64_t backEnd = back.start + back.bytes;
        if (lo >= back.start && back.kind == kind && back.stamp == stamp) {
            if (lo <= backEnd) {
                if (hi > backEnd)
                    back.bytes = hi - back.start;
                return false;
            }
            spans_.push_back({lo, hi - lo, kind, stamp});
            return false;
        }
        size_t first = static_cast<size_t>(std::lower_bound(spans_.begin(), spans_.end(), lo,
                                                            [](const Entry &e, uint64_t at) {
                                                                return e.start + e.bytes <= at;
                                                            }) -
                                           spans_.begin());
        size_t last = first;
        while (last < spans_.size() && spans_[last].start < hi)
            ++last;
        bool crossed = false;
        bool hasLeft = false;
        bool hasRight = false;
        Entry left{};
        Entry right{};
        for (size_t i = first; i < last; ++i) {
            const Entry &cur = spans_[i];
            if (cur.kind != kind)
                crossed = true;
            if (i == first && cur.start < lo) {
                hasLeft = true;
                left = {cur.start, lo - cur.start, cur.kind, cur.stamp};
            }
            const uint64_t curEnd = cur.start + cur.bytes;
            if (i + 1 == last && curEnd > hi) {
                hasRight = true;
                right = {hi, curEnd - hi, cur.kind, cur.stamp};
            }
        }
        uint64_t insLo = lo;
        uint64_t insHi = hi;
        if (hasLeft && left.kind == kind && left.stamp == stamp) {
            insLo = left.start;
            hasLeft = false;
        }
        if (hasRight && right.kind == kind && right.stamp == stamp) {
            insHi = right.start + right.bytes;
            hasRight = false;
        }
        if (!hasLeft && first > 0) {
            const Entry &prev = spans_[first - 1];
            if (prev.start + prev.bytes == insLo && prev.kind == kind && prev.stamp == stamp) {
                insLo = prev.start;
                --first;
            }
        }
        if (!hasRight && last < spans_.size()) {
            const Entry &next = spans_[last];
            if (next.start == insHi && next.kind == kind && next.stamp == stamp) {
                insHi = next.start + next.bytes;
                ++last;
            }
        }
        Entry repl[3];
        size_t replCount = 0;
        if (hasLeft)
            repl[replCount++] = left;
        repl[replCount++] = {insLo, insHi - insLo, kind, stamp};
        if (hasRight)
            repl[replCount++] = right;
        const size_t oldCount = last - first;
        if (replCount <= oldCount) {
            for (size_t i = 0; i < replCount; ++i)
                spans_[first + i] = repl[i];
            if (replCount < oldCount)
                spans_.erase(spans_.begin() + static_cast<std::ptrdiff_t>(first + replCount),
                             spans_.begin() + static_cast<std::ptrdiff_t>(last));
        } else {
            for (size_t i = 0; i < oldCount; ++i)
                spans_[first + i] = repl[i];
            spans_.insert(spans_.begin() + static_cast<std::ptrdiff_t>(last), repl + oldCount, repl + replCount);
        }
        return crossed;
    }

    void pruneBefore(uint64_t minStamp)
    {
        spans_.erase(std::remove_if(spans_.begin(), spans_.end(),
                                    [minStamp](const Entry &e) {
                                        return e.stamp < minStamp;
                                    }),
                     spans_.end());
    }

    bool empty() const
    {
        return spans_.empty();
    }

    void clear()
    {
        spans_.clear();
    }

    template <class F> void each(F &&f) const
    {
        for (const Entry &span : spans_)
            f(span.start, span.bytes, span.kind, span.stamp);
    }

private:
    std::vector<Entry> spans_;
};

class HeapPlacement {
public:
    explicit HeapPlacement(uint64_t bytes = 0, bool explicitPlacement = false)
        : bytes_(bytes), explicitPlacement_(explicitPlacement)
    {
        if (bytes && !explicitPlacement)
            free_.push_back({0, bytes});
    }

    // `align` a power of two; `kind` is the PTE kind of the view the placed resource uses
    bool place(uint64_t bytes, uint64_t align, uint64_t &offset, uint32_t kind = 0, bool *crossedKind = nullptr)
    {
        if (explicitPlacement_ || !bytes || !align || (align & (align - 1)))
            return false;
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            if (it->offset > UINT64_MAX - (align - 1))
                continue;
            const uint64_t start = it->offset, end = start + it->bytes, at = (start + align - 1) & ~(align - 1);
            if (at > end || end - at < bytes)
                continue;
            const uint64_t tailStart = at + bytes;
            if (at == start && tailStart == end) {
                free_.erase(it);
            } else if (at == start) {
                it->offset = tailStart;
                it->bytes = end - tailStart;
            } else if (tailStart == end) {
                it->bytes = at - start;
            } else {
                it->bytes = at - start;
                free_.insert(it + 1, {tailStart, end - tailStart});
            }
            used_ += bytes;
            offset = at;
            const bool crossed = kinds_.record(at, bytes, kind);
            multiKind_ |= crossed;
            if (crossedKind)
                *crossedKind = crossed;
            return true;
        }
        return false;
    }

    // Placement resources may overlap from creation; their owner orders alias use on the GPU.
    bool placeAt(uint64_t bytes, uint64_t align, uint64_t offset, uint32_t kind = 0, bool *crossedKind = nullptr)
    {
        if (!explicitPlacement_ || !bytes || !align || (align & (align - 1)) || (offset & (align - 1)) ||
            offset > bytes_ || bytes > bytes_ - offset)
            return false;
        const bool crossed = kinds_.record(offset, bytes, kind);
        multiKind_ |= crossed;
        if (crossedKind)
            *crossedKind = crossed;
        return true;
    }

    bool multiKind() const
    {
        return multiKind_;
    }

    void release(uint64_t offset, uint64_t bytes)
    {
        if (explicitPlacement_)
            return;
        used_ -= bytes;
        auto next = std::lower_bound(free_.begin(), free_.end(), offset, [](const FreeRange &r, uint64_t at) {
            return r.offset < at;
        });
        const bool mergeNext = next != free_.end() && offset + bytes == next->offset;
        const bool mergePrev = next != free_.begin() && (next - 1)->offset + (next - 1)->bytes == offset;
        if (mergePrev && mergeNext) {
            (next - 1)->bytes += bytes + next->bytes;
            free_.erase(next);
        } else if (mergePrev) {
            (next - 1)->bytes += bytes;
        } else if (mergeNext) {
            next->offset = offset;
            next->bytes += bytes;
        } else {
            free_.insert(next, {offset, bytes});
        }
    }

    uint64_t used() const
    {
        return used_;
    }

    uint64_t bytes() const
    {
        return bytes_;
    }

    bool explicitPlacement() const
    {
        return explicitPlacement_;
    }

    // Each free range in offset order: f(offset, bytes)
    template <class F> void forEachFree(F &&f) const
    {
        for (const FreeRange &range : free_)
            f(range.offset, range.bytes);
    }

    // The largest placement `align` allows (maxAvailableSizeWithAlignment)
    uint64_t largestFree(uint64_t align) const
    {
        if (!align || (align & (align - 1)))
            return 0;
        uint64_t best = 0;
        for (const FreeRange &range : free_) {
            if (range.offset > UINT64_MAX - (align - 1))
                continue;
            const uint64_t at = (range.offset + align - 1) & ~(align - 1);
            if (at < range.offset + range.bytes && range.offset + range.bytes - at > best)
                best = range.offset + range.bytes - at;
        }
        return best;
    }

private:
    struct FreeRange {
        uint64_t offset = 0;
        uint64_t bytes = 0;
    };

    uint64_t bytes_ = 0, used_ = 0;
    bool explicitPlacement_ = false, multiKind_ = false;
    std::vector<FreeRange> free_;  // sorted by offset, coalesced
    KindRanges kinds_;
};

}  // namespace gm20b
