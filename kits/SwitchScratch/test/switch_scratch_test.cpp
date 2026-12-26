// SwitchScratch.cpp against a stand-in descriptor that keeps XNU's ownership rule: a scratch for the kernel asked for on
// the thread of a task that may not move memory to the kernel (iconservicesagent's, SwitchHWTest's) is made and charged
// to that task instead of refused, the kernel's own threads and an entitled task still charge the kernel, and a kept
// scratch goes to whichever task takes it next.
#include "kits/SwitchScratch/SwitchScratch.h"

#include <gtest/gtest.h>

namespace {
switch_test_task gApp{"iconservicesagent", false}, gOther{"SwitchHWTest", false}, gCompositor{"backboardd", true};

class SwitchScratch : public ::testing::Test {
protected:
    void TearDown() override
    {
        gCurrentTask = kernel_task;
    }
};

// One size per test: a kept scratch serves sizes from half its own up, so no test takes another's
constexpr uint64_t kIcon = 110 * 110 * 8, kTarget = 720 * 1280 * 4, kLock = 4ULL << 20, kKernel = 1ULL << 20;

TEST_F(SwitchScratch, AKernelScratchOnAnUnentitledTasksThreadIsThatTasks)
{
    gCurrentTask = &gApp;
    switch_scratch *s = switch_scratch_get(kIcon, kernel_task);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->bytes, 128u << 10);
    EXPECT_EQ(s->npages, 32u);
    EXPECT_EQ(s->memory->owner, &gApp);
    EXPECT_EQ(s->memory->tag, kIOMemoryLedgerTagGraphics);
    EXPECT_TRUE(s->memory->prepared);
    switch_scratch_put(s);
    EXPECT_EQ(s->memory->owner, &gApp);
    EXPECT_EQ(s->memory->purgeable, kIOMemoryPurgeableVolatile);
}

TEST_F(SwitchScratch, TheKernelsThreadsAndAnEntitledTaskChargeTheKernel)
{
    switch_scratch *s = switch_scratch_get(kKernel, kernel_task);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->memory->owner, kernel_task);
    switch_scratch_put(s);

    gCurrentTask = &gCompositor;
    switch_scratch *t = switch_scratch_get(kTarget, kernel_task);
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->memory->owner, kernel_task);
    switch_scratch_put(t);
    EXPECT_EQ(t->memory->owner, kernel_task);
}

TEST_F(SwitchScratch, AKeptScratchGoesToTheTaskThatTakesIt)
{
    gCurrentTask = &gApp;
    switch_scratch *s = switch_scratch_get(kLock, &gApp);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->memory->owner, &gApp);
    switch_scratch_put(s);
    gCurrentTask = &gOther;
    switch_scratch *again = switch_scratch_get(kLock, &gOther);
    ASSERT_EQ(again, s);
    EXPECT_EQ(again->memory->owner, &gOther);
    EXPECT_EQ(again->memory->purgeable, kIOMemoryPurgeableNonVolatile);
    switch_scratch_discard(again);
    uint64_t held = 0, peak = 0;
    switch_scratch_stats(&held, &peak);
    EXPECT_EQ(held, 0u);
}

// A lock that gives its rows back and locks again gets the same scratch, its rows kept unless the VM emptied it; one
// another get took meanwhile is not reclaimed, whatever it holds now.
TEST_F(SwitchScratch, AScratchGivenBackIsReclaimedOnlyIfNoOneTookItMeanwhile)
{
    constexpr uint64_t kRows = 6ULL << 20;
    gCurrentTask = &gApp;
    switch_scratch *s = switch_scratch_get(kRows, &gApp);
    ASSERT_NE(s, nullptr);
    const uint64_t handout = s->handout;
    switch_scratch_put(s);
    bool intact = false;
    ASSERT_EQ(switch_scratch_reclaim(s, handout, &gApp, &intact), s);
    EXPECT_TRUE(intact);
    EXPECT_EQ(s->memory->purgeable, kIOMemoryPurgeableNonVolatile);
    EXPECT_EQ(s->memory->owner, &gApp);
    EXPECT_NE(s->handout, handout);
    const uint64_t again = s->handout;
    switch_scratch_put(s);
    s->memory->purgeable = kIOMemoryPurgeableEmpty;
    ASSERT_EQ(switch_scratch_reclaim(s, again, &gApp, &intact), s);
    EXPECT_FALSE(intact);
    const uint64_t third = s->handout;
    switch_scratch_put(s);
    switch_scratch *other = switch_scratch_get(kRows, &gOther);
    ASSERT_EQ(other, s);
    EXPECT_EQ(switch_scratch_reclaim(s, third, &gApp, &intact), nullptr);
    switch_scratch_put(other);
    EXPECT_EQ(switch_scratch_reclaim(s, third, &gApp, &intact), nullptr);
    switch_scratch_discard(switch_scratch_get(kRows, &gApp));
}

TEST_F(SwitchScratch, PutCompletesBeforeVolatileAndGetRefreshesPhysicalPages)
{
    constexpr uint64_t kStage = 256ULL << 10;
    gScratchDoubleComplete = 0;
    switch_scratch *s = switch_scratch_get(kStage, kernel_task);
    ASSERT_NE(s, nullptr);
    EXPECT_TRUE(s->memory->prepared);
    EXPECT_EQ(s->pas[0], 0x100000000ULL);

    switch_scratch_put(s);
    EXPECT_FALSE(s->memory->prepared);
    EXPECT_FALSE(s->memory->volatileWhilePrepared);
    EXPECT_EQ(s->memory->purgeable, kIOMemoryPurgeableVolatile);

    s->memory->physBase = 0x200000000ULL;
    switch_scratch *again = switch_scratch_get(kStage, kernel_task);
    ASSERT_EQ(again, s);
    EXPECT_TRUE(again->memory->prepared);
    EXPECT_FALSE(again->memory->preparedWhileVolatile);
    EXPECT_EQ(again->memory->purgeable, kIOMemoryPurgeableNonVolatile);
    EXPECT_EQ(again->pas[0], 0x200000000ULL);
    EXPECT_EQ(again->pas[again->npages - 1], 0x200000000ULL + static_cast<uint64_t>(again->npages - 1) * 4096);
    switch_scratch_discard(again);
    EXPECT_EQ(gScratchDoubleComplete, 0);
}

TEST_F(SwitchScratch, ReclaimRefreshesPhysicalPagesAndRejectsFailedTransition)
{
    constexpr uint64_t kStage = 384ULL << 10;
    gScratchDoubleComplete = 0;
    switch_scratch *s = switch_scratch_get(kStage, &gApp);
    ASSERT_NE(s, nullptr);
    const uint64_t handout = s->handout;
    switch_scratch_put(s);
    EXPECT_FALSE(s->memory->prepared);
    EXPECT_FALSE(s->memory->volatileWhilePrepared);

    s->memory->physBase = 0x300000000ULL;
    s->memory->purgeable = kIOMemoryPurgeableEmpty;
    bool intact = true;
    ASSERT_EQ(switch_scratch_reclaim(s, handout, &gApp, &intact), s);
    EXPECT_FALSE(intact);
    EXPECT_TRUE(s->memory->prepared);
    EXPECT_FALSE(s->memory->preparedWhileVolatile);
    EXPECT_EQ(s->pas[0], 0x300000000ULL);
    EXPECT_EQ(s->pas[s->npages - 1], 0x300000000ULL + static_cast<uint64_t>(s->npages - 1) * 4096);

    const uint64_t second = s->handout;
    switch_scratch_put(s);
    s->memory->failSetPurgeable = true;
    EXPECT_EQ(switch_scratch_reclaim(s, second, &gApp, &intact), nullptr);
    EXPECT_EQ(gScratchDoubleComplete, 0);
}

TEST_F(SwitchScratch, TrimEvictsLeastRecentlyUsedNotNewest)
{
    gScratchDoubleComplete = 0;
    gSwitchTimeNow += kSwitchScratchIdleNs + 1;
    switch_scratch_discard(switch_scratch_get(64ULL << 10, kernel_task));

    constexpr uint64_t kChunk = 12ULL << 20;
    switch_scratch *a = switch_scratch_get(kChunk, kernel_task);
    switch_scratch *b = switch_scratch_get(kChunk, kernel_task);
    switch_scratch *c = switch_scratch_get(kChunk, kernel_task);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);

    gSwitchTimeNow += 1000;
    const uint64_t ha = a->handout;
    switch_scratch_put(a);
    gSwitchTimeNow += 1000;
    const uint64_t hb = b->handout;
    switch_scratch_put(b);

    bool intact = false;
    ASSERT_EQ(switch_scratch_reclaim(a, ha, kernel_task, &intact), a);
    gSwitchTimeNow += 1000;
    const uint64_t ha2 = a->handout;
    switch_scratch_put(a);

    gSwitchTimeNow += 1000;
    const uint64_t hc = c->handout;
    switch_scratch_put(c);

    EXPECT_EQ(switch_scratch_reclaim(b, hb, kernel_task, &intact), nullptr);
    ASSERT_EQ(switch_scratch_reclaim(a, ha2, kernel_task, &intact), a);
    ASSERT_EQ(switch_scratch_reclaim(c, hc, kernel_task, &intact), c);
    switch_scratch_discard(a);
    switch_scratch_discard(c);
    EXPECT_EQ(gScratchDoubleComplete, 0);
}
}  // namespace
