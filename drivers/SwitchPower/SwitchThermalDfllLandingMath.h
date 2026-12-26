// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace switch_dfll_landing {

// Averaging across 16 bursts (~1.3 ms active) spans 16+ closed-loop DFLL control periods (12.5 kHz / 80 us) so
// single-step PMIC LUT limit-cycling does not alias onto a trough reading, while keeping each IRQ-off burst ~82 us.
constexpr uint32_t kProbeWarmupLoops = 64;
constexpr uint64_t kProbeBurstLoops = 16384;
constexpr uint64_t kProbeAddsPerLoop = 8;
constexpr uint64_t kProbeBurstAdds = kProbeBurstLoops * kProbeAddsPerLoop;
constexpr uint32_t kProbeBursts = 16;
constexpr uint64_t kProbeTotalAdds = kProbeBursts * kProbeBurstAdds;

template <typename MeasureBurstTicks, typename TicksToNs>
inline uint32_t measureProbeKhz(MeasureBurstTicks &&measureBurstTicks, TicksToNs &&ticksToNs)
{
    uint64_t totalTicks = 0;
    for (uint32_t burst = 0; burst < kProbeBursts; ++burst) {
        totalTicks += measureBurstTicks(burst);
    }
    const uint64_t ns = ticksToNs(totalTicks);
    return ns ? static_cast<uint32_t>((kProbeTotalAdds * 1000000ULL) / ns) : 0;
}

}  // namespace switch_dfll_landing
