// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>

#if !defined(KERNEL)
#include <stdio.h>
#endif

namespace armcpu {

// MPIDR_EL1 affinity fields only (Aff3[39:32], Aff2[23:16], Aff1[15:8], Aff0[7:0]); excludes RES1 bit 31, U, and MT.
constexpr uint64_t kMpidrAffinityMask = 0xff00ffffffULL;

constexpr uint64_t mpidrAffinity(uint64_t mpidr)
{
    return mpidr & kMpidrAffinityMask;
}

constexpr bool isCanonicalAffinity(uint64_t value)
{
    return (value & ~kMpidrAffinityMask) == 0;
}

constexpr uint32_t flowCtrlCpuCsrOffset(uint32_t cpu)
{
    return cpu == 0 ? 0x08u : (0x18u + (cpu - 1u) * 8u);
}

constexpr uint32_t flowCtrlCpuHaltOffset(uint32_t cpu)
{
    return cpu == 0 ? 0x00u : (0x14u + (cpu - 1u) * 8u);
}

struct SmpStartTimeoutSnapshot {
    bool hasSmp = false;
    int32_t psciRc = 0;
    uint32_t step = 0;
    uint32_t fail = 0;
    bool hasAffinityInfo = false;
    int64_t affinityInfo = 0;
    bool hasRecord = false;
    uint64_t stage = 0;
    uint64_t error = 0;
    uint64_t esr = 0;
    uint64_t elr = 0;
    uint64_t far = 0;
    uint64_t sctlr = 0;
    bool hasSoc = false;
    uint32_t pmcPwrgateStatus = 0;
    uint32_t flowCsr = 0;
    uint32_t flowHalt = 0;
    uint32_t carCpuCmplxStatus = 0;
    uint32_t carCclkgBurst = 0;
};

inline void formatSmpTimeoutDetail(const SmpStartTimeoutSnapshot &snap, char *buf, size_t size)
{
    if (buf == nullptr || size == 0) {
        return;
    }
    buf[0] = '\0';
    size_t used = 0;
    auto append = [&](int written) {
        if (written > 0) {
            const size_t n = static_cast<size_t>(written);
            used = (used + n < size) ? (used + n) : (size - 1);
        }
    };
    if (snap.hasSmp && used + 1 < size) {
        append(snprintf(buf + used, size - used, "; smp rc=%d step=%u fail=%u", snap.psciRc, snap.step, snap.fail));
    }
    if (snap.hasAffinityInfo && used + 1 < size) {
        append(snprintf(buf + used, size - used, " aff=%lld", static_cast<long long>(snap.affinityInfo)));
    }
    if (snap.hasRecord && used + 1 < size) {
        append(snprintf(buf + used, size - used, " stg=%llu err=%llu esr=%#llx elr=%#llx far=%#llx sctlr=%#llx",
                        static_cast<unsigned long long>(snap.stage), static_cast<unsigned long long>(snap.error),
                        static_cast<unsigned long long>(snap.esr), static_cast<unsigned long long>(snap.elr),
                        static_cast<unsigned long long>(snap.far), static_cast<unsigned long long>(snap.sctlr)));
    }
    if (snap.hasSoc && used + 1 < size) {
        append(snprintf(buf + used, size - used, "; soc pg=%#x fc=%#x/%#x car=%#x/%#x", snap.pmcPwrgateStatus,
                        snap.flowCsr, snap.flowHalt, snap.carCpuCmplxStatus, snap.carCclkgBurst));
    }
}

}  // namespace armcpu
