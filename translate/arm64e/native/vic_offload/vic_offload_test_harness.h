// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "drivers/TegraVIC/SwitchVICUserPlan.h"
#include "drivers/TegraVIC/test/vic_model.h"
#include "translate/arm64e/native/splice_test_harness.h"
#include "translate/arm64e/native/vic_offload/vic_offload_common.h"

namespace switch_vic_test {

using switch_test::LoadedUnit;
using switch_test::MockMap;
using switch_test::readU32;
using switch_test::slurp;
using switch_test::SpliceBundleFixture;
using switch_test::verifyStrictArmv80;
using switch_test::writeU32;

constexpr const char *kBundlePath = "translate/arm64e/native/vic_offload/vic_offload_24B119.a64xsplice";
constexpr uint32_t kFakeTaskPort = 0x103u;
constexpr long kFallbackSentinel = -99999L;

struct AlignedBuf {
    uint8_t *ptr = nullptr;
    size_t size = 0;

    explicit AlignedBuf(size_t bytes)
    {
        size = (bytes + 4095u) & ~4095u;
        void *p = nullptr;
        if (posix_memalign(&p, 4096u, size) == 0) {
            ptr = static_cast<uint8_t *>(p);
            std::memset(ptr, 0, size);
        }
    }

    AlignedBuf(const AlignedBuf &) = delete;
    AlignedBuf &operator=(const AlignedBuf &) = delete;

    ~AlignedBuf()
    {
        std::free(ptr);
    }
};

struct IOKitMockState {
    bool denyOpen = false;
    bool denyMatch = false;
    int32_t callReturn = 0;
    bool runModel = true;

    int matchCalls = 0;
    int getMatchingCalls = 0;
    int openCalls = 0;
    int releaseCalls = 0;
    int closeCalls = 0;
    int connectCallCount = 0;
    int fallbackCalls = 0;
    uint32_t lastSelector = 0;
    SwitchVICUserTransformRequest lastReq = {};
    uint64_t lastModelFaults = 0;
};

inline IOKitMockState gIO;

inline void *mockIOServiceMatching(const char *name)
{
    ++gIO.matchCalls;
    EXPECT_STREQ(name, "AppleM2ScalerCSCDriver");
    return reinterpret_cast<void *>(0xdeadbeefULL);
}

inline uint32_t mockIOServiceGetMatchingService(uint32_t mainPort, void *matching)
{
    ++gIO.getMatchingCalls;
    EXPECT_EQ(mainPort, 0u);
    EXPECT_EQ(matching, reinterpret_cast<void *>(0xdeadbeefULL));
    return gIO.denyMatch ? 0u : 0x5501u;
}

inline int32_t mockIOServiceOpen(uint32_t service, uint32_t owningTask, uint32_t type, uint32_t *connect)
{
    ++gIO.openCalls;
    EXPECT_EQ(service, 0x5501u);
    EXPECT_EQ(owningTask, kFakeTaskPort);
    EXPECT_EQ(type, 0u);
    if (gIO.denyOpen) {
        *connect = 0u;
        return -536870207;
    }
    *connect = 0x7702u;
    return 0;
}

inline int32_t mockIOObjectRelease(uint32_t object)
{
    ++gIO.releaseCalls;
    EXPECT_EQ(object, 0x5501u);
    return 0;
}

inline int32_t mockIOServiceClose(uint32_t connect)
{
    ++gIO.closeCalls;
    EXPECT_EQ(connect, 0x7702u);
    return 0;
}

inline int32_t mockIOConnectCallMethod(uint32_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
                                       const void *inputStruct, size_t inputStructCnt, uint64_t *output,
                                       uint32_t *outputCnt, void *outputStruct, size_t *outputStructCnt)
{
    ++gIO.connectCallCount;
    gIO.lastSelector = selector;
    EXPECT_EQ(connection, 0x7702u);
    EXPECT_EQ(selector, SWITCH_VIC_SEL_USER_TRANSFORM);
    EXPECT_EQ(input, nullptr);
    EXPECT_EQ(inputCnt, 0u);
    EXPECT_EQ(output, nullptr);
    EXPECT_EQ(outputCnt, nullptr);
    EXPECT_EQ(outputStruct, nullptr);
    EXPECT_EQ(outputStructCnt, nullptr);
    EXPECT_EQ(inputStructCnt, sizeof(SwitchVICUserTransformRequest));
    if (gIO.callReturn != 0)
        return gIO.callReturn;

    std::memcpy(&gIO.lastReq, inputStruct, sizeof(gIO.lastReq));
    if (!gIO.runModel)
        return 0;

    SwitchVICUserPlaneWindow srcWin[TEGRA_VIC_MAX_PLANES] = {};
    SwitchVICUserPlaneWindow dstWin[TEGRA_VIC_MAX_PLANES] = {};
    uint32_t srcPlanes = 0, dstPlanes = 0, totalPages = 0;
    const char *why = switch_vic_user_transform_validate(&gIO.lastReq, &kTegraVICTraits, srcWin, &srcPlanes, dstWin,
                                                         &dstPlanes, &totalPages);
    EXPECT_EQ(why, nullptr) << (why ? why : "");
    if (why)
        return -536870201;

    uint64_t srcIova[TEGRA_VIC_MAX_PLANES] = {};
    uint64_t dstIova[TEGRA_VIC_MAX_PLANES] = {};
    VicModel m = {};
    uint64_t nextIova = 0x10000000ULL;
    for (uint32_t p = 0; p < srcPlanes; ++p) {
        srcIova[p] = nextIova;
        m.region[m.regions++] = {nextIova, reinterpret_cast<uint8_t *>(srcWin[p].alignedAddr), srcWin[p].alignedBytes};
        nextIova += (srcWin[p].alignedBytes + 0x100000ULL) & ~0xfffffULL;
    }
    for (uint32_t p = 0; p < dstPlanes; ++p) {
        dstIova[p] = nextIova;
        m.region[m.regions++] = {nextIova, reinterpret_cast<uint8_t *>(dstWin[p].alignedAddr), dstWin[p].alignedBytes};
        nextIova += (dstWin[p].alignedBytes + 0x100000ULL) & ~0xfffffULL;
    }

    auto job = std::make_unique<TegraVICJob>();
    why = switch_vic_user_transform_build(&gIO.lastReq, &kTegraVICTraits, srcIova, srcWin, dstIova, dstWin,
                                          0x01000000ULL, 0x01002000ULL, job.get());
    EXPECT_EQ(why, nullptr) << (why ? why : "");
    if (why)
        return -536870201;

    vic_model_run(&m, job.get());
    gIO.lastModelFaults = m.faults;
    EXPECT_EQ(m.faults, 0u);
    return 0;
}

inline long mockVImageFallback()
{
    ++gIO.fallbackCalls;
    return kFallbackSentinel;
}

inline void mockCGBltFallback()
{
    ++gIO.fallbackCalls;
}

inline SwitchVImageYpCbCrToARGB makeYccToArgbInfo(bool fullRange, uint32_t matrix)
{
    SwitchVImageYpCbCrToARGB info = {};
    info.magic = SWITCH_VIMAGE_YCC_TO_ARGB_MAGIC;
    const int32_t video[8] = {16, 128, 219, 224, 235, 16, 240, 16};
    const int32_t full[8] = {0, 128, 255, 255, 255, 0, 255, 0};
    std::memcpy(info.range, fullRange ? full : video, sizeof(info.range));
    if (matrix == SWITCH_VIC_MATRIX_601) {
        const uint32_t c[5] = {0x3f800000u, 0x3fb374bcu, 0xbf36d1a3u, 0xbeb032a2u, 0x3fe2d0e5u};
        std::memcpy(info.coeffs, c, sizeof(c));
    } else if (matrix == SWITCH_VIC_MATRIX_709) {
        const uint32_t c[5] = {0x3f800000u, 0x3fc9930cu, 0xbeefadfcu, 0xbe3fd1efu, 0x3fed844du};
        std::memcpy(info.coeffs, c, sizeof(c));
    } else {
        const uint32_t c[5] = {0x3f800000u, 0x3fbcbfb1u, 0xbf124433u, 0xbe28809du, 0x3ff0d1b7u};
        std::memcpy(info.coeffs, c, sizeof(c));
    }
    return info;
}

inline SwitchVImageARGBToYpCbCr makeArgbToYccInfo(bool fullRange, uint32_t matrix)
{
    SwitchVImageARGBToYpCbCr info = {};
    info.magic = SWITCH_VIMAGE_ARGB_TO_YCC_MAGIC;
    const int32_t video[8] = {16, 128, 219, 224, 235, 16, 240, 16};
    const int32_t full[8] = {0, 128, 255, 255, 255, 0, 255, 0};
    std::memcpy(info.range, fullRange ? full : video, sizeof(info.range));
    if (matrix == SWITCH_VIC_MATRIX_601) {
        const uint32_t c[8] = {0x3e991687u, 0x3f1645a2u, 0x3de978d5u, 0xbe2cc91au,
                               0xbea99b73u, 0x3f000000u, 0xbed65e38u, 0xbda6871fu};
        std::memcpy(info.coeffs, c, sizeof(c));
    } else if (matrix == SWITCH_VIC_MATRIX_709) {
        const uint32_t c[8] = {0x3e59b3d0u, 0x3f371759u, 0x3d93dd98u, 0xbdeaa4c8u,
                               0xbec556ceu, 0x3f000000u, 0xbee886bbu, 0xbd3bca29u};
        std::memcpy(info.coeffs, c, sizeof(c));
    } else {
        const uint32_t c[8] = {0x3e86809du, 0x3f2d9168u, 0x3d72e48fu, 0xbe0efb2fu,
                               0xbeb88269u, 0x3f000000u, 0xbeeb6908u, 0xbd24b7bfu};
        std::memcpy(info.coeffs, c, sizeof(c));
    }
    return info;
}

}  // namespace switch_vic_test
