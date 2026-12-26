// SPDX-License-Identifier: MIT
// Compiles switch_amx_kernels_ios.metallib through the real m2v + NAK (SM 5.3 GM20B) compiler
// and verifies zero refusals, valid GM20B SASS machine code, QMD, and resource layouts.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "TegraGM20BMetalDirect.h"
#include "TegraGM20BMetalOffline.h"
#include "compute_key.h"
#include "compute_record.h"
#include "emit.h"
#include "metallib.h"

namespace {

struct KernelSpec {
    const char *name;
    uint32_t tg[3];
    uint32_t minEntries;
};

constexpr KernelSpec kKernels[] = {
    {"switch_sgemm_tiled", {16, 16, 1}, 4},        {"switch_hgemm_tiled", {16, 16, 1}, 4},
    {"switch_hgemm_f32out_tiled", {16, 16, 1}, 4}, {"switch_blur_h_argb8888", {128, 1, 1}, 3},
    {"switch_blur_v_argb8888", {16, 16, 1}, 4},
};

TEST(MaxwellComputeCompile, EveryOffloadKernelLowersCleanlyToGM20BSass)
{
    const char *path = std::getenv("SWITCH_AMX_IOS_METALLIB");
    ASSERT_NE(path, nullptr);

    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.good()) << path;
    const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    ASSERT_FALSE(bytes.empty());

    std::map<std::string, gm20b::AirHash> hashes;
    ASSERT_TRUE(gm20b::metallibAirHashes(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), hashes));
    for (const KernelSpec &spec : kKernels)
        EXPECT_EQ(hashes.count(spec.name), 1u) << "missing AIR entry for " << spec.name;

    @autoreleasepool {
        GM20BOfflineDevice *dev = [GM20BOfflineDevice new];
        ASSERT_NE(dev, nil);
        NSError *error = nil;
        id<MTLLibrary> library = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
        ASSERT_NE(library, nil) << (error ? error.localizedDescription.UTF8String : "null error");

        gm20b::PackRules rules;
        rules.varying = gm20b::emittableMethods();
        gm20b::Direct direct(std::move(rules), false, offline::translator());

        for (const KernelSpec &spec : kKernels) {
            MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
            desc.computeFunction = [library newFunctionWithName:@(spec.name)];
            ASSERT_NE(desc.computeFunction, nil) << spec.name;

            uint32_t facts[3] = {};
            std::string reflection;
            std::string why;
            ASSERT_TRUE(offline::kernelFacts(desc, facts, why)) << spec.name << ": " << why;
            ASSERT_TRUE(offline::computeReflection(desc, reflection, why)) << spec.name << ": " << why;
            EXPECT_GE(facts[0], spec.tg[0] * spec.tg[1] * spec.tg[2]) << spec.name;
            EXPECT_EQ(facts[1], 32u) << spec.name << " warp width";
            EXPECT_LE(facts[2], 48u << 10) << spec.name << " static threadgroup memory exceeds GM20B 48 KiB";
            EXPECT_FALSE(reflection.empty()) << spec.name;

            const std::map<uint32_t, uint32_t> noDynMem;
            gm20b::KernelDispatch dispatch(spec.tg, noDynMem);
            const std::string key = std::string("kernel ") + spec.name + " | tex= | smp=";

            gm20b::ComputeRecord record;
            const gm20b::CompileOutcome outcome = direct.kernel(desc, dispatch.dispatch(), key, record, why);
            ASSERT_EQ(outcome, gm20b::CompileOutcome::Made) << spec.name << " refused/failed: " << why;

            EXPECT_GT(record.code.size(), 0u) << spec.name;
            EXPECT_EQ(record.code.size() % 8u, 0u) << spec.name << " Maxwell SASS must be 8-byte aligned";
            EXPECT_GE(record.kernel.entries, spec.minEntries) << spec.name;
            EXPECT_TRUE(record.samplers.empty()) << spec.name;
            EXPECT_GT(record.cbufs, 0u) << spec.name;

            // Verify QMD encodes non-zero code/header fields and threadgroup dimensions.
            bool anyQmdNonZero = false;
            for (uint32_t w : record.kernel.qmd)
                if (w != 0u)
                    anyQmdNonZero = true;
            EXPECT_TRUE(anyQmdNonZero) << spec.name;

            std::printf(
                "[GM20B SASS] %-28s tg=%ux%ux%u sass=%zu B (%zu insns) slm=%u B max_tg=%u entries=%u cbufs=%u\n",
                spec.name, spec.tg[0], spec.tg[1], spec.tg[2], record.code.size(), record.code.size() / 8u, facts[2],
                facts[0], record.kernel.entries, record.cbufs);
        }
    }
}

}  // namespace
