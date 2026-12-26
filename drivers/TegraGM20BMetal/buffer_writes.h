// SPDX-License-Identifier: MIT
// The buffer memory a command buffer's GPU work wrote so far, in encode order. A split prologue (split.cpp) runs ahead
// of all of the command buffer's 3D work, so a draw takes its split twin only where nothing before it wrote the uniform
// memory the prologue reads. One encoder owns a command buffer: no lock.
#pragma once
#include <cstdint>

namespace gm20b {

class BufferWrites {
public:
    static constexpr uint32_t kRanges = 128;

    void clear()
    {
        count_ = 0;
        unknown_ = false;
    }

    // [va, va + bytes) written; a write of no known extent, or past the list, is a write of anything
    void note(uint64_t va, uint64_t bytes)
    {
        if (!bytes || unknown_)
            return;
        if (!va) {
            unknown_ = true;
            return;
        }
        uint64_t lo = va;
        uint64_t hi = bytes > ~uint64_t(0) - va ? ~uint64_t(0) : va + bytes;
        uint32_t merged = count_;
        for (uint32_t i = 0; i < count_;) {
            const uint64_t iLo = va_[i];
            const uint64_t iHi = bytes_[i] > ~uint64_t(0) - iLo ? ~uint64_t(0) : iLo + bytes_[i];
            if (lo <= iHi && iLo <= hi) {
                if (iLo < lo)
                    lo = iLo;
                if (iHi > hi)
                    hi = iHi;
                if (merged == count_) {
                    merged = i;
                    ++i;
                } else {
                    va_[i] = va_[--count_];
                    bytes_[i] = bytes_[count_];
                }
            } else {
                ++i;
            }
        }
        if (merged != count_) {
            va_[merged] = lo;
            bytes_[merged] = hi - lo;
            return;
        }
        if (count_ == kRanges) {
            unknown_ = true;
            return;
        }
        va_[count_] = lo;
        bytes_[count_++] = hi - lo;
    }

    // a write the encode does not bound (a dispatch, an indirect command buffer's)
    void anything()
    {
        unknown_ = true;
    }

    bool meets(uint64_t va, uint64_t bytes) const
    {
        if (unknown_)
            return true;
        for (uint32_t i = 0; i < count_; i++)
            if (va < va_[i] + bytes_[i] && va_[i] < va + bytes)
                return true;
        return false;
    }

private:
    uint64_t va_[kRanges] = {}, bytes_[kRanges] = {};
    uint32_t count_ = 0;
    bool unknown_ = false;
};

// Why a draw of a state with a split did not take its twin (RenderEncoder::splitTwin), debug builds' counts
enum class SplitWhole : uint8_t {
    Forced,   // a probe forced whole programs
    Box,      // its pixel limit is empty, or the pass's plan did not admit it at that size
    Unbound,  // a uniform buffer the prologue reads is not bound
    Written,  // work before it in the command buffer wrote that buffer's memory
    Unmade,   // its twin could not be made
    Count
};

}  // namespace gm20b
