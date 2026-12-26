// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <gtest/gtest.h>
#include <cstdlib>
#include <string>
#include <vector>
#include "../TegraGM20BMetalOffline.h"
#include "../pack/direct_states.h"
#include "../pack/reflection_memo.h"

namespace {

id<MTLLibrary> loadStagesLibrary(GM20BOfflineDevice *device)
{
    const char *path = getenv("SWITCH_STAGES_METALLIB");
    EXPECT_NE(path, nullptr);
    if (!path)
        return nil;
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    EXPECT_TRUE(library != nil) << (error ? error.description.UTF8String : "nil error");
    return library;
}

probe::State parseOrFail(id<MTLLibrary> library, const std::string &line, const std::string &libraryPath = "")
{
    probe::State s;
    std::string why;
    EXPECT_TRUE(probe::parseState(library, line, s, "", &why)) << why << "\nline: " << line;
    s.library = library;
    s.libraryPath = libraryPath;
    return s;
}

const std::string kBaseAttrs = "a0=31:0:0:24:1:1 a1=29:16:0:24:1:1";
const std::string kBaseFuncs = " | v stages_vertex | f stages_fragment";

std::string renderLine(const std::string &head, const std::string &attrs = kBaseAttrs,
                       const std::string &tail = kBaseFuncs)
{
    return "R ok=1 " + head + (attrs.empty() ? "" : " " + attrs) + tail;
}

TEST(ReflectionMemo, KeyIgnoresNonReflectionFieldsAndVariantTags)
{
    GM20BOfflineDevice *device = [GM20BOfflineDevice new];
    id<MTLLibrary> library = loadStagesLibrary(device);
    ASSERT_TRUE(library != nil);

    const std::string baseLine =
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0");
    const probe::State base = parseOrFail(library, baseLine);
    const std::string baseKey = probe::renderReflectionKey(base, baseLine, false);

    const std::vector<std::string> equivalentLines = {
        renderLine("label=com.apple.coreanimation.B samples=1 topo=0 ds=0/0 c0=70:15:0:1:0:0:1:0:0"),
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=115:15:1:4:5:0:4:5:0"),
        renderLine(
            "label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:7:1:1:5:1:1:1:1 c1=80:15:0:1:0:0:1:0:0"),
        renderLine("label=com.apple.coreanimation.A samples=4 topo=3 ds=252/253 rast=0 twr=2 alphacov=1 amp=2 tier=1 "
                   "c0=80:15:0:1:0:0:1:0:0"),
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 t=1:0:1:1:2:16:1 c0=80:15:0:1:0:0:1:0:0"),
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", kBaseAttrs,
                   " | v stages_vertex | f stages_fragment | cubic s0:0000n t0:80"),
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", kBaseAttrs,
                   " | v stages_vertex | f stages_fragment | xrs=1"),
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", kBaseAttrs,
                   " | v stages_vertex | f stages_fragment | wtex=0:80"),
        renderLine("label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", kBaseAttrs,
                   " | v  stages_vertex  | f  stages_fragment "),
    };

    for (const std::string &line : equivalentLines) {
        const probe::State s = parseOrFail(library, line);
        EXPECT_EQ(probe::renderReflectionKey(s, line, false), baseKey) << line;
    }
}

TEST(ReflectionMemo, KeyDistinguishesEveryReflectionInput)
{
    GM20BOfflineDevice *device = [GM20BOfflineDevice new];
    id<MTLLibrary> libraryA = loadStagesLibrary(device);
    id<MTLLibrary> libraryB = loadStagesLibrary(device);
    ASSERT_TRUE(libraryA != nil && libraryB != nil);

    const std::string head = "label=com.apple.coreanimation.A samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0";
    const std::string baseLine = renderLine(head);
    const probe::State base = parseOrFail(libraryA, baseLine);
    const std::string baseKey = probe::renderReflectionKey(base, baseLine, false);

    EXPECT_NE(probe::renderReflectionKey(base, baseLine, true), baseKey);
    EXPECT_NE(probe::renderReflectionKey(parseOrFail(libraryB, baseLine), baseLine, false), baseKey);
    EXPECT_NE(probe::renderReflectionKey(
                  parseOrFail(libraryA, baseLine, "/System/Library/Frameworks/RenderBox.framework/default.metallib"),
                  baseLine, false),
              baseKey);

    probe::State vertexDepth = parseOrFail(libraryA, baseLine);
    vertexDepth.d.maxVertexCallStackDepth = 3;
    EXPECT_NE(probe::renderReflectionKey(vertexDepth, baseLine, false), baseKey);

    probe::State fragmentDepth = parseOrFail(libraryA, baseLine);
    fragmentDepth.d.maxFragmentCallStackDepth = 3;
    EXPECT_NE(probe::renderReflectionKey(fragmentDepth, baseLine, false), baseKey);

    const std::vector<std::string> distinctLines = {
        renderLine(head, ""),
        renderLine(head, "a0=31:0:0:48:1:1 a1=29:16:0:48:1:1"),
        renderLine(head, "a0=31:0:0:18446744073709551615:1:1 a1=29:16:0:18446744073709551615:1:1"),
        renderLine(head, "a0=31:0:0:24:2:1 a1=29:16:0:24:2:1"),
        renderLine(head, "a0=31:0:0:24:1:2 a1=29:16:0:24:1:2"),
        renderLine(head, "a0=31:0:0:32:1:1 a1=29:20:0:32:1:1"),
        renderLine(head, "a0=31:0:0:24:1:1 a1=25:16:0:24:1:1"),
        renderLine(head, "a0=31:0:0:24:1:1 a1=29:16:1:24:1:1"),
        renderLine(head, kBaseAttrs, " | v stages_vertex | f stages_fetch_fragment"),
        renderLine(head, kBaseAttrs, " | v stages_vertex | f -"),
    };

    for (const std::string &line : distinctLines) {
        const probe::State s = parseOrFail(libraryA, line);
        EXPECT_NE(probe::renderReflectionKey(s, line, false), baseKey) << line;
    }

    const std::string linkedA = baseLine + " | fl helper_a";
    const std::string linkedB = baseLine + " | fl helper_b";
    const std::string linkedAWithCubic = baseLine + " | fl helper_a | cubic s0:0000n t0:80";
    EXPECT_NE(probe::renderReflectionKey(base, linkedA, false), baseKey);
    EXPECT_NE(probe::renderReflectionKey(base, linkedA, false), probe::renderReflectionKey(base, linkedB, false));
    EXPECT_EQ(probe::renderReflectionKey(base, linkedA, false),
              probe::renderReflectionKey(base, linkedAWithCubic, false));
}

TEST(ReflectionMemo, ProducesByteIdenticalBlobsAndDeduplicatesCalls)
{
    GM20BOfflineDevice *device = [GM20BOfflineDevice new];
    id<MTLLibrary> library = loadStagesLibrary(device);
    ASSERT_TRUE(library != nil);

    const std::vector<std::string> lines = {
        renderLine("samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0"),
        renderLine("samples=1 topo=0 ds=0/0 c0=70:15:1:4:5:0:4:5:0"),
        renderLine("samples=4 topo=3 ds=252/0 c0=115:7:1:1:5:0:1:5:0 c1=80:15:0:1:0:0:1:0:0"),
        renderLine("samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", kBaseAttrs,
                   " | v stages_vertex | f stages_fragment | xrs=1 | wtex=0:80"),
        renderLine("samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", "a0=31:0:0:48:1:1 a1=29:16:0:48:1:1"),
        renderLine("samples=1 topo=0 ds=0/0 c0=70:15:1:4:5:0:4:5:0", "a0=31:0:0:48:1:1 a1=29:16:0:48:1:1"),
        renderLine("samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0", kBaseAttrs,
                   " | v stages_vertex | f stages_fetch_fragment"),
        renderLine("samples=1 topo=0 ds=0/0 c0=70:15:1:4:5:0:4:5:0", kBaseAttrs,
                   " | v stages_vertex | f stages_fetch_fragment"),
    };

    probe::RenderReflectionMemo memo;
    size_t calls = 0;
    for (const std::string &line : lines) {
        const probe::State s = parseOrFail(library, line);
        std::string directBlob, directWhy;
        const bool directOk = offline::renderReflection(s.d, directBlob, directWhy);
        ASSERT_TRUE(directOk) << directWhy;
        ASSERT_FALSE(directBlob.empty());

        std::string memoBlob, memoWhy;
        const bool memoOk = memo.reflect(s, line, false, memoBlob, memoWhy,
                                         [&](MTLRenderPipelineDescriptor *d, std::string &blob, std::string &why) {
                                             ++calls;
                                             return offline::renderReflection(d, blob, why);
                                         });
        EXPECT_EQ(memoOk, directOk);
        EXPECT_EQ(memoBlob, directBlob) << line;
        EXPECT_EQ(memoWhy, directWhy) << line;
    }

    EXPECT_EQ(calls, 3u);
    EXPECT_EQ(memo.entries(), 3u);

    const std::string failedLine = renderLine("samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0");
    const probe::State failedState = parseOrFail(library, failedLine);
    probe::RenderReflectionMemo failMemo;
    size_t failCalls = 0;
    for (int i = 0; i < 2; ++i) {
        std::string blob, why;
        const bool ok = failMemo.reflect(failedState, failedLine, false, blob, why,
                                         [&](MTLRenderPipelineDescriptor *, std::string &, std::string &reason) {
                                             ++failCalls;
                                             reason = "synthetic failure";
                                             return false;
                                         });
        EXPECT_FALSE(ok);
        EXPECT_TRUE(blob.empty());
        EXPECT_EQ(why, "synthetic failure");
    }
    EXPECT_EQ(failCalls, 1u);
}

}  // namespace
