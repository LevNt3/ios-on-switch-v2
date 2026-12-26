// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <cstdint>

namespace gm20b {
struct ComputeRegion {
    std::array<uint32_t, 3> local{}, groups{}, base{};
};

struct ComputeDispatch {
    enum Reason {
        Ready,
        Edge,
        Range
    } reason = Ready;

    std::array<uint64_t, 3> groups{};
    std::array<uint32_t, 3> grid{}, nominal{};
    std::array<ComputeRegion, 8> regions{};
    uint8_t count = 0, axis = 0;
    bool multi = false;
    bool masked = false;
};

inline void copyComputeDispatch(ComputeDispatch &dst, const ComputeDispatch &src)
{
    dst.reason = src.reason;
    dst.groups = src.groups;
    dst.grid = src.grid;
    dst.nominal = src.nominal;
    dst.count = src.count;
    dst.axis = src.axis;
    dst.multi = src.multi;
    dst.masked = src.masked;
    for (uint8_t i = 0; i < src.count; ++i)
        dst.regions[i] = src.regions[i];
}

inline ComputeDispatch computeDispatch(std::array<uint64_t, 3> grid, const std::array<uint32_t, 3> &threads,
                                       bool perThread, uint32_t maxThreads = 1024, bool maskEdge = false)
{
    ComputeDispatch out;
    out.nominal = threads;
    const uint32_t t0 = threads[0], t1 = threads[1], t2 = threads[2];
    if (__builtin_expect(!t0 || t0 > 1024 || t0 > maxThreads, 0)) {
        out.reason = ComputeDispatch::Edge;
        out.axis = 0;
        return out;
    }
    const uint64_t lt01 = uint64_t(t0) * t1;
    if (__builtin_expect(!t1 || t1 > 1024 || lt01 > 1024 || lt01 > maxThreads, 0)) {
        out.reason = ComputeDispatch::Edge;
        out.axis = 1;
        return out;
    }
    const uint64_t lt012 = lt01 * t2;
    if (__builtin_expect(!t2 || t2 > 1024 || lt012 > 1024 || lt012 > maxThreads, 0)) {
        out.reason = ComputeDispatch::Edge;
        out.axis = 2;
        return out;
    }
    if (__builtin_expect(!perThread, 1)) {
        for (uint8_t i = 0; i < 3; ++i) {
            const uint64_t g = grid[i];
            if (__builtin_expect(g > UINT32_MAX, 0)) {
                out.reason = ComputeDispatch::Range;
                return out;
            }
            const uint64_t total = g * uint64_t(threads[i]);
            if (__builtin_expect(total > UINT32_MAX, 0)) {
                out.reason = ComputeDispatch::Range;
                return out;
            }
            out.grid[i] = uint32_t(total);
            out.groups[i] = g;
        }
        if (__builtin_expect(!out.grid[0] || !out.grid[1] || !out.grid[2], 0))
            return out;
        out.regions[0] = {
            threads,
            {uint32_t(grid[0]), uint32_t(grid[1]), uint32_t(grid[2])},
            {0, 0, 0},
        };
        out.count = 1;
        return out;
    }
    std::array<uint32_t, 3> full{}, edge{};
    for (uint8_t i = 0; i < 3; ++i) {
        const uint64_t total = grid[i];
        if (__builtin_expect(total > UINT32_MAX, 0)) {
            out.reason = ComputeDispatch::Range;
            return out;
        }
        const uint32_t tot32 = uint32_t(total);
        out.grid[i] = tot32;
        const uint32_t ti = threads[i];
        if (ti == 1) {
            full[i] = tot32;
            edge[i] = 0;
        } else if ((ti & (ti - 1)) == 0) {
            const uint32_t shift = uint32_t(__builtin_ctz(ti));
            full[i] = tot32 >> shift;
            edge[i] = tot32 & (ti - 1);
        } else {
            full[i] = tot32 / ti;
            edge[i] = tot32 - full[i] * ti;
        }
        out.groups[i] = uint64_t(full[i]) + (edge[i] != 0);
        out.multi |= edge[i] != 0;
    }
    if (__builtin_expect(!out.grid[0] || !out.grid[1] || !out.grid[2], 0))
        return out;
    if (!out.multi) {
        out.regions[0] = {threads, full, {0, 0, 0}};
        out.count = 1;
        return out;
    }
    if (maskEdge) {
        out.masked = true;
        out.regions[0] = {
            threads,
            {uint32_t(out.groups[0]), uint32_t(out.groups[1]), uint32_t(out.groups[2])},
            {0, 0, 0},
        };
        out.count = 1;
        return out;
    }
    for (uint8_t mask = 0; mask < 8; ++mask) {
        ComputeRegion region;
        bool live = true;
        for (uint8_t axis = 0; axis < 3; ++axis) {
            const bool tail = mask & (1u << axis);
            region.local[axis] = tail ? edge[axis] : threads[axis];
            region.groups[axis] = tail ? 1 : full[axis];
            region.base[axis] = tail ? full[axis] : 0;
            live &= region.local[axis] && region.groups[axis];
        }
        if (live)
            out.regions[out.count++] = region;
    }
    return out;
}

inline bool computeRegionWords(const std::array<uint32_t, 3> &base, const std::array<uint32_t, 3> &grid,
                               const std::array<uint32_t, 3> &nominal, uint32_t out[8])
{
    uint32_t packed = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        if (!nominal[i] || nominal[i] > 1024)
            return false;
        out[i] = base[i];
        out[4 + i] = grid[i];
        packed |= (nominal[i] - 1) << (10 * i);
    }
    out[3] = packed;
    out[7] = 0;
    return true;
}
}  // namespace gm20b
