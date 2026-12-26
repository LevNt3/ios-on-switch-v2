// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>
#include "comp.h"

namespace gm20b {

// Every block-linear compressed image on GM20B aligns to at least one 4 KiB page (8 GOBs, 16 compression tiles)
// matching NIL image.rs, and every chunk has one immutable PTE kind so neighbors never share CBC state.
constexpr uint64_t kCompTileAlign = 4096;
constexpr uint64_t kCompPoolDefaultAlign = 16384;

struct CompSpan {
    uint32_t chunk = UINT32_MAX;
    uint64_t offset = 0;
    uint64_t bytes = 0;
    uint64_t va = 0;
    uint32_t kind = 0;

    bool valid() const
    {
        return chunk != UINT32_MAX && bytes != 0;
    }
};

struct CompChunk {
    Bo bo;
    uint32_t kind = 0;
    uint64_t used = 0;
    uint32_t aliasLeases = 0;
    uint64_t idleCommit = 0;
    uint64_t idleNs = 0;
    std::vector<std::pair<uint64_t, uint64_t>> free;

    bool live() const
    {
        return bo.handle != 0;
    }

    bool empty() const
    {
        return used == 0 && aliasLeases == 0;
    }
};

class CompPool {
public:
    static uint64_t normalizedAlign(uint64_t align)
    {
        uint64_t a = std::max<uint64_t>(align, kCompTileAlign);
        if (a & (a - 1)) {
            uint64_t p = kCompTileAlign;
            while (p < a && p <= (UINT64_MAX >> 1))
                p <<= 1;
            a = p;
        }
        return a;
    }

    static bool alignedSize(uint64_t bytes, uint64_t align, uint64_t &need, uint64_t &outAlign)
    {
        if (!bytes)
            return false;
        outAlign = normalizedAlign(align);
        if (bytes > UINT64_MAX - (outAlign - 1))
            return false;
        need = (bytes + outAlign - 1) & ~(outAlign - 1);
        return true;
    }

    uint32_t addChunk(const Bo &bo, uint32_t kind, uint64_t commit, uint64_t now)
    {
        return insertChunk(bo, kind, commit, now, 0);
    }

    uint32_t addAliasedChunk(const Bo &bo, uint32_t kind, uint64_t commit, uint64_t now)
    {
        return insertChunk(bo, kind, commit, now, 1);
    }

    bool alloc(uint32_t kind, uint64_t bytes, uint64_t align, CompSpan &out)
    {
        uint64_t need = 0, a = 0;
        if (!kind || !alignedSize(bytes, align, need, a))
            return false;
        // Prefer chunks already in use or leased so truly idle chunks remain eligible for idle trim.
        for (const bool wantActive : {true, false}) {
            for (uint32_t i = 0; i < chunks_.size(); ++i) {
                CompChunk &ch = chunks_[i];
                if (!ch.live() || ch.kind != kind || (!ch.empty()) != wantActive || ch.bo.bytes - ch.used < need)
                    continue;
                for (size_t j = 0; j < ch.free.size(); ++j) {
                    const uint64_t start = ch.free[j].first, len = ch.free[j].second;
                    const uint64_t at = (start + a - 1) & ~(a - 1);
                    if (at < start || at > start + len || start + len - at < need)
                        continue;
                    const uint64_t head = at - start;
                    const uint64_t tail = (start + len) - (at + need);
                    if (!head && !tail) {
                        ch.free.erase(ch.free.begin() + ptrdiff_t(j));
                    } else if (!head) {
                        ch.free[j] = {at + need, tail};
                    } else if (!tail) {
                        ch.free[j].second = head;
                    } else {
                        ch.free[j].second = head;
                        ch.free.insert(ch.free.begin() + ptrdiff_t(j) + 1, {at + need, tail});
                    }
                    ch.used += need;
                    out = {i, at, need, ch.bo.va + at, kind};
                    return true;
                }
            }
        }
        return false;
    }

    bool release(const CompSpan &s, uint64_t commit, uint64_t now, uint32_t *becameEmptyChunk = nullptr)
    {
        if (!s.valid() || s.chunk >= chunks_.size())
            return false;
        CompChunk &ch = chunks_[s.chunk];
        if (!ch.live() || ch.used < s.bytes)
            return false;
        returnSpan(ch, s.offset, s.bytes);
        if (ch.empty()) {
            ch.idleCommit = commit;
            ch.idleNs = now;
            if (becameEmptyChunk)
                *becameEmptyChunk = s.chunk;
        }
        return true;
    }

    // Returns the span for immediate reuse while pinning the chunk BO mapped until releaseAlias().
    bool releaseAliased(const CompSpan &s)
    {
        if (!s.valid() || s.chunk >= chunks_.size())
            return false;
        CompChunk &ch = chunks_[s.chunk];
        if (!ch.live() || ch.used < s.bytes)
            return false;
        returnSpan(ch, s.offset, s.bytes);
        ++ch.aliasLeases;
        return true;
    }

    bool releaseAlias(uint32_t chunk, uint64_t commit, uint64_t now, uint32_t *becameEmptyChunk = nullptr)
    {
        if (chunk >= chunks_.size())
            return false;
        CompChunk &ch = chunks_[chunk];
        if (!ch.live() || !ch.aliasLeases)
            return false;
        --ch.aliasLeases;
        if (ch.empty()) {
            ch.idleCommit = commit;
            ch.idleNs = now;
            if (becameEmptyChunk)
                *becameEmptyChunk = chunk;
        }
        return true;
    }

    bool detachChunkIfEmpty(uint32_t index, Bo &out, uint32_t &kindOut)
    {
        if (index >= chunks_.size())
            return false;
        CompChunk &ch = chunks_[index];
        if (!ch.live() || !ch.empty())
            return false;
        out = ch.bo;
        kindOut = ch.kind;
        ch = {};
        return true;
    }

    bool hasKind(uint32_t kind) const
    {
        for (const CompChunk &ch : chunks_)
            if (ch.live() && ch.kind == kind)
                return true;
        return false;
    }

    uint64_t freeBytes(uint32_t kind) const
    {
        uint64_t total = 0;
        for (const CompChunk &ch : chunks_)
            if (ch.live() && ch.kind == kind)
                total += ch.bo.bytes - ch.used;
        return total;
    }

    bool fits(uint32_t kind, uint64_t bytes, uint64_t align = kCompTileAlign) const
    {
        uint64_t need = 0, a = 0;
        if (!kind || !alignedSize(bytes, align, need, a))
            return false;
        for (const CompChunk &ch : chunks_) {
            if (!ch.live() || ch.kind != kind || ch.bo.bytes - ch.used < need)
                continue;
            for (const auto &[start, len] : ch.free) {
                const uint64_t at = (start + a - 1) & ~(a - 1);
                if (at >= start && at <= start + len && start + len - at >= need)
                    return true;
            }
        }
        return false;
    }

    uint64_t nextIdleDeadline() const
    {
        uint64_t at = 0;
        for (const CompChunk &ch : chunks_) {
            if (!ch.live() || !ch.empty())
                continue;
            const uint64_t due = ch.idleNs + kCompIdleNs;
            at = at ? std::min(at, due) : due;
        }
        return at;
    }

    void takeIdle(uint64_t commits, uint64_t now, bool keepProbeKinds, std::vector<Bo> &out)
    {
        for (CompChunk &ch : chunks_) {
            if (!ch.live() || !ch.empty())
                continue;
            if (readyStale(commits, ch.idleCommit, now, ch.idleNs) || (!keepProbeKinds && probeOnlyKind(ch.kind))) {
                out.push_back(ch.bo);
                ch = {};
            }
        }
    }

    uint64_t takeEmptyForShortage(const CompWant &want, bool comptagExhausted, uint64_t alreadyFreed,
                                  std::vector<Bo> &out)
    {
        uint64_t freed = 0;
        for (CompChunk &ch : chunks_) {
            if (!ch.live() || !ch.empty())
                continue;
            const bool fitsWant = ch.kind == want.kind && ch.bo.bytes >= want.bytes;
            const bool needMore = comptagExhausted || alreadyFreed + freed < want.bytes;
            if (!fitsWant && needMore) {
                out.push_back(ch.bo);
                freed += ch.bo.bytes;
                ch = {};
            }
        }
        return freed;
    }

    void takeAll(std::vector<Bo> &out)
    {
        for (CompChunk &ch : chunks_)
            if (ch.live()) {
                out.push_back(ch.bo);
                ch = {};
            }
    }

    uint32_t liveChunkCount(uint32_t kind = 0) const
    {
        uint32_t n = 0;
        for (const CompChunk &ch : chunks_)
            if (ch.live() && (!kind || ch.kind == kind))
                ++n;
        return n;
    }

private:
    uint32_t insertChunk(const Bo &bo, uint32_t kind, uint64_t commit, uint64_t now, uint32_t aliasLeases)
    {
        CompChunk ch;
        ch.bo = bo;
        ch.kind = kind;
        ch.aliasLeases = aliasLeases;
        ch.idleCommit = commit;
        ch.idleNs = now;
        ch.free.reserve(16);
        ch.free.push_back({0, bo.bytes});
        for (uint32_t i = 0; i < chunks_.size(); ++i)
            if (!chunks_[i].live()) {
                chunks_[i] = std::move(ch);
                return i;
            }
        chunks_.push_back(std::move(ch));
        return uint32_t(chunks_.size() - 1);
    }

    static void returnSpan(CompChunk &ch, uint64_t offset, uint64_t bytes)
    {
        ch.used -= bytes;
        auto next = std::lower_bound(
            ch.free.begin(), ch.free.end(), offset,
            [](const std::pair<uint64_t, uint64_t> &entry, uint64_t value) {
                return entry.first < value;
            });
        const bool mergePrev = next != ch.free.begin() && (next - 1)->first + (next - 1)->second == offset;
        const bool mergeNext = next != ch.free.end() && offset + bytes == next->first;
        if (mergePrev && mergeNext) {
            (next - 1)->second += bytes + next->second;
            ch.free.erase(next);
        } else if (mergePrev) {
            (next - 1)->second += bytes;
        } else if (mergeNext) {
            next->first = offset;
            next->second += bytes;
        } else {
            ch.free.insert(next, {offset, bytes});
        }
    }

    std::vector<CompChunk> chunks_;
};

}  // namespace gm20b
