// SPDX-License-Identifier: MIT
#pragma once
#include "pack.h"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace gm20b {

class SplitPassPlan {
    static constexpr uint64_t lanesPerCycle = 256, parallelWarpEstimate = 8, bytesPerCycle = 16;
    static constexpr uint64_t recordsPerLaunch = 1024, recordBytes = 272;

    struct Candidate {
        const void *key = nullptr;
        const void *owner = nullptr;
        const PackSplit *split = nullptr;
        uint64_t draws = 0, pixels = 0, fixedCycles = 0, variableCycles = 0, surplus = 0;
        uint64_t minimumPixels = UINT64_MAX;
        uint32_t ownerIndex = 0;
        bool viable = false, admitted = false;
    };

    std::vector<Candidate> candidates_;
    std::vector<size_t> index_;
    mutable const void *lastKey_ = nullptr;
    mutable size_t lastIndex_ = SIZE_MAX;

    size_t slot(const void *key) const
    {
        const uint64_t hash = (uint64_t(reinterpret_cast<uintptr_t>(key)) >> 4) * 0x9e3779b97f4a7c15ull;
        size_t at = hash & (index_.size() - 1);
        while (index_[at] != SIZE_MAX && candidates_[index_[at]].key != key)
            at = (at + 1) & (index_.size() - 1);
        return at;
    }

    size_t find(const void *key) const
    {
        return index_.empty() ? SIZE_MAX : index_[slot(key)];
    }

    static uint64_t plus(uint64_t a, uint64_t b)
    {
        uint64_t out = 0;
        return __builtin_add_overflow(a, b, &out) ? UINT64_MAX : out;
    }

    static uint64_t times(uint64_t a, uint64_t b)
    {
        uint64_t out = 0;
        return __builtin_mul_overflow(a, b, &out) ? UINT64_MAX : out;
    }

    static uint64_t ceilDiv(uint64_t value, uint64_t divisor)
    {
        return value / divisor + (value % divisor != 0);
    }

    template <unsigned Shift> static uint64_t ceilShift(uint64_t value)
    {
        constexpr uint64_t kMask = (uint64_t(1) << Shift) - 1;
        return (value >> Shift) + ((value & kMask) != 0);
    }

    static uint64_t ceilDivBatch(uint64_t value, uint32_t batch)
    {
        if (__builtin_expect((batch & (batch - 1)) == 0, 1)) {
            const unsigned shift = unsigned(__builtin_ctz(batch));
            return (value >> shift) + ((value & (uint64_t(batch) - 1)) != 0);
        }
        return value / batch + (value % batch != 0);
    }

    static uint64_t savedWork(const PackSplit &split)
    {
        const auto &cost = split.cost;
        return cost.savedPixelCycles ? std::min<uint64_t>(cost.savedPixelInstructions,
                                                          uint64_t(cost.savedPixelCycles) * parallelWarpEstimate)
                                     : cost.savedPixelInstructions;
    }

    static uint64_t variableCycles(const PackSplit &split, uint64_t draws)
    {
        const uint64_t fullLaunches = draws >> 10, tail = draws & (recordsPerLaunch - 1);
        const uint64_t warpsPerGroup = ceilShift<5>(split.batchThreads);
        const uint64_t fullWarps = times(ceilDivBatch(recordsPerLaunch, split.batchThreads), warpsPerGroup);
        const uint64_t tailWarps = times(ceilDivBatch(tail, split.batchThreads), warpsPerGroup);
        const uint64_t warps = plus(times(fullLaunches, fullWarps), tailWarps);
        const uint64_t instructions = times(warps, split.cost.prologueInstructions);
        const uint64_t waves = plus(times(fullLaunches, ceilShift<3>(fullWarps)), ceilShift<3>(tailWarps));
        const uint64_t latency = times(waves, split.cost.prologueWarpCycles);
        const uint64_t traffic = ceilShift<4>(times(draws, recordBytes + split.frontierBytes));
        return plus(std::max(ceilShift<3>(instructions), latency), traffic);
    }

    static uint64_t pixelsForCycles(const PackSplit &split, uint64_t cycles)
    {
        const uint64_t saved = savedWork(split);
        return saved && cycles <= (UINT64_MAX >> 8) ? ceilDiv(cycles << 8, saved) : UINT64_MAX;
    }

public:
    void clear()
    {
        if (candidates_.empty())
            return;
        candidates_.clear();
        std::fill(index_.begin(), index_.end(), SIZE_MAX);
        lastKey_ = nullptr;
        lastIndex_ = SIZE_MAX;
    }

    void add(const void *key, const PackSplit &split, uint32_t draws, uint64_t pixelsPerDraw,
             const void *owner = nullptr)
    {
        if (!key || !draws || !pixelsPerDraw || split.cost.version != 1 || !split.batchThreads)
            return;
        if (index_.empty() || (candidates_.size() + 1) * 2 > index_.size()) {
            index_.assign(std::max<size_t>(16, index_.size() * 2), SIZE_MAX);
            for (size_t i = 0; i < candidates_.size(); ++i)
                index_[slot(candidates_[i].key)] = i;
        }
        const size_t at = slot(key);
        if (index_[at] == SIZE_MAX) {
            index_[at] = candidates_.size();
            candidates_.push_back({key, owner ? owner : key, &split});
        }
        auto &candidate = candidates_[index_[at]];
        candidate.draws = plus(candidate.draws, draws);
        candidate.pixels = plus(candidate.pixels, times(draws, pixelsPerDraw));
    }

    void finish()
    {
        if (candidates_.empty())
            return;
        lastKey_ = nullptr;
        lastIndex_ = SIZE_MAX;

        struct OwnerAgg {
            const void *owner;
            uint64_t maxSurplus;
            uint64_t maxDrain;
        };

        constexpr size_t kInlineOwners = 16;
        OwnerAgg inlineOwners[kInlineOwners];
        size_t ownerCount = 0;
        std::vector<OwnerAgg> spillOwners;
        const auto ownersData = [&]() -> OwnerAgg * {
            return spillOwners.empty() ? inlineOwners : spillOwners.data();
        };
        const auto ownersSize = [&]() -> size_t {
            return spillOwners.empty() ? ownerCount : spillOwners.size();
        };
        // Static instruction counts and clipped raster extents estimate work; launch/drain and
        // bandwidth constants are heuristics until device timing qualifies this compiler identity.
        for (auto &candidate : candidates_) {
            const auto &split = *candidate.split;
            candidate.fixedCycles = times(ceilShift<10>(candidate.draws), split.cost.launchCycles);
            candidate.variableCycles = variableCycles(split, candidate.draws);
            const uint64_t cost = plus(candidate.fixedCycles, candidate.variableCycles);
            const uint64_t saved = times(candidate.pixels, savedWork(split)) >> 8;
            candidate.viable = saved > cost;
            candidate.surplus = candidate.viable ? saved - cost : 0;
            if (!candidate.viable) {
                candidate.admitted = false;
                candidate.minimumPixels = UINT64_MAX;
                continue;
            }
            OwnerAgg *list = ownersData();
            const size_t n = ownersSize();
            size_t found = n;
            for (size_t j = 0; j < n; ++j) {
                if (list[j].owner == candidate.owner) {
                    found = j;
                    break;
                }
            }
            if (found == n) {
                const OwnerAgg agg{candidate.owner, candidate.surplus, split.cost.drainCycles};
                if (spillOwners.empty() && ownerCount < kInlineOwners) {
                    inlineOwners[ownerCount++] = agg;
                } else {
                    if (spillOwners.empty()) {
                        spillOwners.reserve(kInlineOwners * 2);
                        spillOwners.assign(inlineOwners, inlineOwners + ownerCount);
                    }
                    spillOwners.push_back(agg);
                }
            } else {
                list[found].maxSurplus = std::max(list[found].maxSurplus, candidate.surplus);
                list[found].maxDrain = std::max<uint64_t>(list[found].maxDrain, split.cost.drainCycles);
            }
            candidate.ownerIndex = uint32_t(found);
        }
        const OwnerAgg *list = ownersData();
        const size_t nOwners = ownersSize();
        uint64_t surplus = 0, drain = 0;
        for (size_t j = 0; j < nOwners; ++j) {
            surplus = plus(surplus, list[j].maxSurplus);
            drain = std::max(drain, list[j].maxDrain);
        }
        for (auto &candidate : candidates_) {
            if (!candidate.viable)
                continue;
            const uint64_t ownerMaxSurplus = list[candidate.ownerIndex].maxSurplus;
            const uint64_t otherOwnersSurplus = surplus >= ownerMaxSurplus ? surplus - ownerMaxSurplus : 0;
            const uint64_t effectiveSurplus = plus(otherOwnersSurplus, candidate.surplus);
            candidate.admitted = effectiveSurplus > drain;
            if (!candidate.admitted) {
                candidate.minimumPixels = UINT64_MAX;
                continue;
            }
            const auto &split = *candidate.split;
            const uint64_t marginal =
                plus(ceilShift<5>(split.cost.prologueWarpCycles), ceilShift<4>(recordBytes + split.frontierBytes));
            candidate.minimumPixels = pixelsForCycles(split, marginal);
        }
    }

    bool accepts(const void *key, const PackSplit &split, uint64_t pixels) const
    {
        if (split.cost.version > 1)
            return false;
        if (split.cost.version != 1 || !split.batchThreads)
            return pixels >= split.thresholdPixels;
        if (key != lastKey_) {
            lastKey_ = key;
            lastIndex_ = find(key);
        }
        if (lastIndex_ != SIZE_MAX) {
            const auto &candidate = candidates_[lastIndex_];
            return candidate.admitted && pixels >= candidate.minimumPixels;
        }
        const uint64_t cycles = plus(plus(split.cost.launchCycles, split.cost.drainCycles), variableCycles(split, 1));
        return pixels >= pixelsForCycles(split, cycles);
    }
};

}  // namespace gm20b
