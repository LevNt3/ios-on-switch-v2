// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>
#include <algorithm>
#include <functional>
#include <vector>
#include "bazel/testing/source_text.h"

#define SWITCH_HOST1X_FENCE_REMOVE_DEFINED 1
#include "../SwitchHost1xStages.h"

namespace {
std::vector<switch_host1x_fence *> gArmed;
std::vector<switch_host1x_fence *> gRemoved;
std::vector<switch_host1x_fence *> gWatched;
std::function<int(switch_host1x_fence *, uint32_t)> gOnAdd;
uint32_t gSyncptValues[192];

struct TestEngine {
    static inline std::vector<std::pair<uint32_t, int>> physicalCalls;
    static inline std::vector<std::pair<uint32_t, int>> endedCalls;
    static inline std::vector<uint32_t> faultCalls;
    static inline bool inStart = false;

    static void fault(uint32_t slot, int, int)
    {
        faultCalls.push_back(slot);
    }

    static void physical(uint32_t slot, int result)
    {
        EXPECT_FALSE(inStart) << "physical() must not run synchronously inside start()";
        physicalCalls.emplace_back(slot, result);
    }

    static void ended(uint32_t slot, int result)
    {
        EXPECT_FALSE(inStart) << "ended() must not run synchronously inside start()";
        endedCalls.emplace_back(slot, result);
    }
};

using Stages = SwitchHost1xStages<TestEngine, 32>;
}  // namespace

extern "C" {
void switch_host1x_fence_init(switch_host1x_fence *fence, uint32_t syncpt, uint32_t threshold,
                              void (*signaled)(switch_host1x_fence *, int))
{
    *fence = {};
    fence->syncpt = syncpt;
    fence->threshold = threshold;
    fence->signaled = signaled;
}

int switch_host1x_fence_add(switch_host1x_fence *fence, uint32_t boundUs)
{
    if (gOnAdd)
        return gOnAdd(fence, boundUs);
    fence->state = SWITCH_HOST1X_FENCE_QUEUED;
    gArmed.push_back(fence);
    return TEGRA_HOST1X_OK;
}

void switch_host1x_fence_watch(switch_host1x_fence *fence, uint32_t)
{
    gWatched.push_back(fence);
}

bool switch_host1x_fence_remove(switch_host1x_fence *fence)
{
    gRemoved.push_back(fence);
    auto it = std::find(gArmed.begin(), gArmed.end(), fence);
    if (it == gArmed.end())
        return false;
    gArmed.erase(it);
    fence->state = SWITCH_HOST1X_FENCE_IDLE;
    return true;
}

uint32_t tegra_host1x_syncpt_read(uint32_t id)
{
    return id < 192 ? gSyncptValues[id] : 0;
}

int switch_gpu_backing_token_physical_status(const switch_gpu_backing_token *, int)
{
    return 1;
}

int switch_gpu_backing_tokens_failure(const switch_gpu_backing_token *, uint32_t)
{
    return 0;
}

int switch_gpu_bridge_why(const switch_gpu_bridge *)
{
    return 0;
}

int switch_gpu_bridge_notify(const switch_gpu_bridge *, void (*)(void *, int), void *)
{
    return 0;
}
}

namespace {
struct StagesTest : testing::Test {
    void SetUp() override
    {
        gArmed.clear();
        gRemoved.clear();
        gWatched.clear();
        gOnAdd = nullptr;
        for (auto &v : gSyncptValues)
            v = 0;
        for (auto &s : Stages::stages)
            s = {};
        TestEngine::physicalCalls.clear();
        TestEngine::endedCalls.clear();
        TestEngine::faultCalls.clear();
        TestEngine::inStart = false;
    }
};

TEST_F(StagesTest, InstantCompletionDuringStartDefersRetirementAndPreservesFenceThreshold)
{
    SwitchHost1xProducers producers;
    producers.add({10, 1, SWITCH_GPU_ENGINE_NVDEC, 162});
    gSyncptValues[161] = 77;
    std::vector<switch_host1x_fence *> deferred;
    uint32_t adds = 0;
    gOnAdd = [&](switch_host1x_fence *fence, uint32_t) {
        ++adds;
        if (adds <= 2) {
            // Simulate instant completion on another CPU before start() finishes.
            fence->state = SWITCH_HOST1X_FENCE_IDLE;
            fence->signaled(fence, 0);
            return TEGRA_HOST1X_OK;
        }
        fence->state = SWITCH_HOST1X_FENCE_QUEUED;
        deferred.push_back(fence);
        return TEGRA_HOST1X_OK;
    };

    TestEngine::inStart = true;
    ASSERT_EQ(Stages::start(0, 161, 42, false, false, 1000, producers, 32), 0);
    TestEngine::inStart = false;

    EXPECT_TRUE(TestEngine::physicalCalls.empty()) << "physical() held until after start()";
    EXPECT_TRUE(TestEngine::endedCalls.empty()) << "ended() never called synchronously inside start()";
    EXPECT_EQ(Stages::stages[0].fence.threshold, 42u) << "original job threshold preserved";
    ASSERT_EQ(deferred.size(), 1u);
    deferred[0]->state = SWITCH_HOST1X_FENCE_IDLE;
    deferred[0]->signaled(deferred[0], 0);
    ASSERT_EQ(TestEngine::physicalCalls.size(), 1u);
    EXPECT_EQ(TestEngine::physicalCalls[0].first, 0u);
    EXPECT_EQ(TestEngine::physicalCalls[0].second, 1);
    ASSERT_EQ(TestEngine::endedCalls.size(), 1u);
    EXPECT_EQ(TestEngine::endedCalls[0].first, 0u);
}

TEST_F(StagesTest, PartialFenceAddFailureRollsBackArmedFencesAndSuccessor)
{
    SwitchHost1xProducers aheadProducers;
    aheadProducers.add({5, 1, SWITCH_GPU_ENGINE_NVDEC, 162});
    ASSERT_EQ(Stages::start(0, 161, 10, true, false, 1000, aheadProducers, 32), 0);
    EXPECT_EQ(gArmed.size(), 2u);

    SwitchHost1xProducers producers;
    producers.add({6, 1, SWITCH_GPU_ENGINE_NVDEC, 162});
    producers.add({7, 1, SWITCH_GPU_ENGINE_NVENC, 163});
    uint32_t call = 0;
    gOnAdd = [&](switch_host1x_fence *fence, uint32_t) {
        if (++call == 3)
            return TEGRA_HOST1X_ENODEV;
        fence->state = SWITCH_HOST1X_FENCE_QUEUED;
        gArmed.push_back(fence);
        return TEGRA_HOST1X_OK;
    };

    ASSERT_EQ(Stages::start(1, 161, 11, false, false, 1000, producers, 0), TEGRA_HOST1X_ENODEV);
    EXPECT_EQ(gRemoved.size(), 2u) << "stage.fence and first producer fence cleanly unlinked";
    EXPECT_EQ(gArmed.size(), 2u) << "only slot 0 fences remain armed";
    EXPECT_EQ(Stages::stages[0].successor, 32u) << "ahead successor rolled back to kNoSuccessor";
    EXPECT_TRUE(TestEngine::physicalCalls.empty());
    EXPECT_TRUE(TestEngine::endedCalls.empty());
}

TEST_F(StagesTest, DeepChainAdvancesIterativelyWithoutRecursion)
{
    SwitchHost1xProducers firstProducers;
    firstProducers.add({1, 1, SWITCH_GPU_ENGINE_NVDEC, 162});
    ASSERT_EQ(Stages::start(0, 161, 1, false, false, 1000, firstProducers, 32), 0);
    SwitchHost1xProducers none;
    for (uint32_t slot = 1; slot < 32; ++slot)
        ASSERT_EQ(Stages::start(slot, 161, slot + 1, false, false, 1000, none, slot - 1), 0);

    // Fire slot 0's foreign producer fence: all 32 stages' bounds watch iteratively.
    auto *producerFence = &Stages::stages[0].produced[1].fence;
    gWatched.clear();
    producerFence->signaled(producerFence, 0);
    EXPECT_EQ(gWatched.size(), 32u) << "every chained stage watched iteratively";

    // Now fire every stage's own syncpoint fence: all 32 retire cleanly.
    for (uint32_t slot = 0; slot < 32; ++slot)
        Stages::stages[slot].fence.signaled(&Stages::stages[slot].fence, 0);
    EXPECT_EQ(TestEngine::physicalCalls.size(), 32u);
    EXPECT_EQ(TestEngine::endedCalls.size(), 32u);
}

TEST(StagesLinkageSource, NoInlineStaticMembersInTemplateHeaders)
{
    const std::string stages = switch_ios::test::SourceText("../SwitchHost1xStages.h");
    const std::string semantics = switch_ios::test::SourceText("../SwitchHost1xSemantics.h");
    EXPECT_EQ(stages.find("inline static"), std::string::npos);
    EXPECT_EQ(semantics.find("inline static"), std::string::npos);
}
}  // namespace
