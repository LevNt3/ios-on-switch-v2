// SPDX-License-Identifier: MIT
// What a capture of Core Animation's passes (TegraGM20BMetalPassLog.mm) says of the fresh queue, on the facade over the
// kernel model: at each raw submission, how many textures the process has made that no submission has named yet and
// how many this one named; outside a capture nothing is kept. The per-second frame line carries the count too.
#include "glass_frame.h"
#include "../TegraGM20BMetalFresh.h"
#include "bazel/testing/fresh_process.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

std::vector<std::string> freshLines()
{
    std::vector<std::string> fresh;
    for (const std::string &line : gm20bCAPassKept())
        if (line.rfind("[switch] fresh ", 0) == 0)
            fresh.push_back(line);
    return fresh;
}

// One command buffer of one pass that clears `target`, completed: one raw submission
void drawInto(id<MTLCommandQueue> queue, id<MTLTexture> target)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    glass_frame::pass(cb, target, true, nil, 1, 0);
    [cb commit];
    [cb waitUntilCompleted];
    EXPECT_EQ(cb.status, MTLCommandBufferStatusCompleted) << cb.error.description.UTF8String;
}

TEST(GM20BFacadeFreshCount, ACaptureSaysWhatWaitsAndWhatEachSubmissionNamed)
{
    switch_ios::test::ExpectPassesInFreshProcess([] {
        const glass_frame::Opened &o = glass_frame::opened();
        ASSERT_TRUE(o.device != nil && o.state != nil);
        id<MTLCommandQueue> queue = [o.device newCommandQueue];
        ASSERT_EQ(gm20bFreshWaiting(), 0u);
        std::vector<id<MTLTexture>> made;
        for (int i = 0; i < 3; i++)
            made.push_back(
                [o.device newTextureWithDescriptor:glass_frame::descriptor(MTLPixelFormatBGRA8Unorm, 64, 64)]);
        EXPECT_EQ(gm20bFreshWaiting(), 3u);

        drawInto(queue, made[0]);
        EXPECT_EQ(gm20bFreshWaiting(), 2u);
        EXPECT_TRUE(gm20bCAPassKept().empty()) << "a line kept outside a capture";

        gm20bCAPassLogOpen.store(true);
        drawInto(queue, made[1]);
        drawInto(queue, made[1]);
        EXPECT_EQ(freshLines(),
                  (std::vector<std::string>{"[switch] fresh waiting 1 named 1", "[switch] fresh waiting 1 named 0"}));
        char rates[4096];
        const size_t n = metal_frame_rates(rates, sizeof rates);
        ASSERT_NE(n, 0u) << "no frame line in this build";
        EXPECT_NE(std::string(rates, n).find(" fresh=1"), std::string::npos) << std::string(rates, n);

        gm20bCAPassLogOpen.store(false);
        drawInto(queue, made[2]);
        EXPECT_EQ(gm20bFreshWaiting(), 0u);
        EXPECT_EQ(freshLines().size(), 2u) << "a line kept after the capture closed";
    });
}

}  // namespace
