// Host test of drivers/NativeSwitchBlock/SwitchSdFlushPolicy.h: coalesced vs strict CMD49 sync policy, low-battery
// and watermark synchronous drain triggers, 250 ms flush deadline scheduling, error backoff, and 10 s idle maintenance
// throttling.
#include <gtest/gtest.h>

#include <cstdint>

#include "../SwitchSdFlushPolicy.h"

namespace {

SwitchSdSyncContext makeSyncCtx()
{
    SwitchSdSyncContext ctx = {};
    ctx.isRootWindow = true;
    ctx.writeBackEnabled = true;
    ctx.barrierOnly = false;
    ctx.lowBattery = false;
    ctx.suspendOrShutdown = false;
    ctx.forceSync = false;
    ctx.hasDirectWrites = false;
    ctx.hasSealedEpochs = false;
    ctx.cardWritesDirty = false;
    ctx.dirtyBlocks = 0;
    ctx.capacityBlocks = 1000u;
    return ctx;
}

SwitchSdFlushContext makeFlushCtx(uint64_t nowNs)
{
    SwitchSdFlushContext ctx = {};
    ctx.nowNs = nowNs;
    ctx.dirtyBlocks = 0;
    ctx.capacityBlocks = 1000u;
    ctx.hasSealedEpochs = false;
    ctx.hasDrainingSlabs = false;
    ctx.hasWaiters = false;
    ctx.hasDirectPreDrain = false;
    ctx.lowBattery = false;
    ctx.cardWritesDirty = false;
    return ctx;
}

SwitchSdMaintContext makeMaintCtx(uint64_t nowNs)
{
    SwitchSdMaintContext ctx = {};
    ctx.nowNs = nowNs;
    ctx.supported = true;
    ctx.queueIdle = true;
    ctx.cacheDirty = false;
    ctx.suspended = false;
    ctx.bootDone = true;
    ctx.fxEventPending = false;
    ctx.maintUrgency = 0;
    return ctx;
}

TEST(SdFlushPolicy, DefaultConfigAndWatermarks)
{
    SwitchSdFlushPolicy policy;
    EXPECT_EQ(policy.flushMode(), SwitchSdFlushMode::kFlushCoalesced);
    EXPECT_EQ(policy.flushWindowNs(), kSwitchSdFlushWindowNs);
    EXPECT_EQ(policy.urgentWatermark(), kSwitchSdUrgentWatermarkPct);
    EXPECT_FALSE(policy.hasDeadline());
    EXPECT_EQ(policy.flushDeadlineNs(), 0ULL);

    EXPECT_FALSE(policy.isDirtyOverUrgent(749u, 1000u));
    EXPECT_TRUE(policy.isDirtyOverUrgent(750u, 1000u));
    EXPECT_FALSE(policy.isDirtyOverUrgent(0u, 0u));
    EXPECT_TRUE(policy.isDirtyOverUrgent(1u, 0u));

    policy.configure(SwitchSdFlushMode::kFlushStrict, 0, 0, 1000ULL);
    EXPECT_EQ(policy.flushMode(), SwitchSdFlushMode::kFlushStrict);
    EXPECT_EQ(policy.flushWindowNs(), kSwitchSdFlushWindowNs);
    EXPECT_EQ(policy.urgentWatermark(), 1u);

    policy.configure(SwitchSdFlushMode::kFlushCoalesced, 50000000ULL, 150u, 1000ULL);
    EXPECT_EQ(policy.flushWindowNs(), 50000000ULL);
    EXPECT_EQ(policy.urgentWatermark(), 100u);
}

TEST(SdFlushPolicy, SyncCoalescedVsStrict)
{
    SwitchSdFlushPolicy policy;
    policy.configure(SwitchSdFlushMode::kFlushCoalesced);

    SwitchSdSyncContext ctx = makeSyncCtx();
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kNoOp);

    ctx.dirtyBlocks = 10u;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kSealAsync);

    ctx.barrierOnly = true;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kSealAsync);

    ctx.dirtyBlocks = 0;
    ctx.cardWritesDirty = true;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kSealAsync);

    ctx.isRootWindow = false;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);

    ctx.isRootWindow = true;
    ctx.writeBackEnabled = false;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);

    ctx.cardWritesDirty = false;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kNoOp);

    policy.configure(SwitchSdFlushMode::kFlushStrict);
    ctx = makeSyncCtx();
    ctx.dirtyBlocks = 1u;
    EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);
}

TEST(SdFlushPolicy, SyncMandatoryDrainTriggers)
{
    SwitchSdFlushPolicy policy;
    policy.configure(SwitchSdFlushMode::kFlushCoalesced);

    {
        SwitchSdSyncContext ctx = makeSyncCtx();
        ctx.dirtyBlocks = 10u;
        ctx.lowBattery = true;
        EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);
    }
    {
        SwitchSdSyncContext ctx = makeSyncCtx();
        ctx.dirtyBlocks = 10u;
        ctx.suspendOrShutdown = true;
        EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);
    }
    {
        SwitchSdSyncContext ctx = makeSyncCtx();
        ctx.dirtyBlocks = 10u;
        ctx.forceSync = true;
        EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);
    }
    {
        SwitchSdSyncContext ctx = makeSyncCtx();
        ctx.dirtyBlocks = 10u;
        ctx.hasDirectWrites = true;
        EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);
    }
    {
        SwitchSdSyncContext ctx = makeSyncCtx();
        ctx.dirtyBlocks = 750u;
        ctx.capacityBlocks = 1000u;
        EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kDrainSync);
    }
    {
        SwitchSdSyncContext ctx = makeSyncCtx();
        ctx.dirtyBlocks = 749u;
        ctx.capacityBlocks = 1000u;
        EXPECT_EQ(policy.decideSync(ctx), SwitchSdSyncAction::kSealAsync);
    }
}

TEST(SdFlushPolicy, FlushWindowAndUrgentTriggers)
{
    SwitchSdFlushPolicy policy;
    policy.configure(SwitchSdFlushMode::kFlushCoalesced);

    EXPECT_EQ(policy.noteDirty(0ULL), kSwitchSdFlushWindowNs);
    EXPECT_TRUE(policy.hasDeadline());
    EXPECT_EQ(policy.noteDirty(100000000ULL), kSwitchSdFlushWindowNs);

    SwitchSdFlushContext ctx = makeFlushCtx(200000000ULL);
    ctx.dirtyBlocks = 50u;
    SwitchSdFlushDecision dec = policy.evaluateFlush(ctx);
    EXPECT_FALSE(dec.flushCache);
    EXPECT_FALSE(dec.urgent);
    EXPECT_FALSE(dec.issueCardFlush);
    EXPECT_FALSE(dec.issuePerEpochCardFlush);
    EXPECT_EQ(dec.nextDeadlineNs, kSwitchSdFlushWindowNs);

    ctx.nowNs = kSwitchSdFlushWindowNs;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.flushCache);
    EXPECT_FALSE(dec.urgent);
    EXPECT_FALSE(dec.issuePerEpochCardFlush);
    EXPECT_EQ(dec.nextDeadlineNs, 0ULL);

    ctx.nowNs = 10000000ULL;
    ctx.dirtyBlocks = 750u;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.flushCache);
    EXPECT_TRUE(dec.urgent);

    ctx.dirtyBlocks = 10u;
    ctx.hasDrainingSlabs = true;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.flushCache);
    EXPECT_TRUE(dec.urgent);

    ctx.hasDrainingSlabs = false;
    ctx.hasWaiters = true;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.flushCache);
    EXPECT_TRUE(dec.urgent);
    EXPECT_TRUE(dec.issuePerEpochCardFlush);

    ctx.hasWaiters = false;
    ctx.hasDirectPreDrain = true;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.flushCache);
    EXPECT_TRUE(dec.urgent);
    EXPECT_TRUE(dec.issuePerEpochCardFlush);

    ctx.hasDirectPreDrain = false;
    ctx.lowBattery = true;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.flushCache);
    EXPECT_TRUE(dec.urgent);
    EXPECT_TRUE(dec.issuePerEpochCardFlush);
}

TEST(SdFlushPolicy, CardFlushCoalescingAndBackoff)
{
    SwitchSdFlushPolicy policy;
    policy.configure(SwitchSdFlushMode::kFlushCoalesced);

    const uint64_t t0 = 1000000000ULL;
    EXPECT_EQ(policy.noteBarrierSealed(t0, true), t0 + kSwitchSdFlushWindowNs);
    EXPECT_TRUE(policy.isCardFlushPending());

    SwitchSdFlushContext ctx = makeFlushCtx(t0 + 100000000ULL);
    ctx.cardWritesDirty = true;
    SwitchSdFlushDecision dec = policy.evaluateFlush(ctx);
    EXPECT_FALSE(dec.flushCache);
    EXPECT_FALSE(dec.issueCardFlush);
    EXPECT_EQ(dec.nextDeadlineNs, t0 + kSwitchSdFlushWindowNs);

    ctx.nowNs = t0 + kSwitchSdFlushWindowNs;
    dec = policy.evaluateFlush(ctx);
    EXPECT_TRUE(dec.issueCardFlush);
    EXPECT_EQ(dec.nextDeadlineNs, 0ULL);

    ctx.cardWritesDirty = false;
    dec = policy.evaluateFlush(ctx);
    EXPECT_FALSE(dec.issueCardFlush);

    policy.noteCardFlushed();
    policy.noteClean();
    EXPECT_FALSE(policy.isCardFlushPending());
    EXPECT_FALSE(policy.hasDeadline());

    const uint64_t nearMax = ~0ULL - 10ULL;
    EXPECT_EQ(policy.backoffDeadline(nearMax), ~0ULL);
    EXPECT_TRUE(policy.hasDeadline());
}

TEST(SdFlushPolicy, IdleMaintenanceEligibilityAndThrottle)
{
    SwitchSdFlushPolicy policy;
    policy.configure(SwitchSdFlushMode::kFlushCoalesced);

    SwitchSdMaintContext ctx = makeMaintCtx(1000000000ULL);
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    EXPECT_EQ(policy.nextMaintenanceAtNs(ctx), 0ULL);

    ctx.fxEventPending = true;
    EXPECT_TRUE(policy.shouldRunMaintenance(ctx));
    EXPECT_EQ(policy.nextMaintenanceAtNs(ctx), ctx.nowNs);

    ctx.fxEventPending = false;
    ctx.maintUrgency = 1u;
    EXPECT_TRUE(policy.shouldRunMaintenance(ctx));

    ctx.cacheDirty = true;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    ctx.cacheDirty = false;

    ctx.queueIdle = false;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    ctx.queueIdle = true;

    ctx.suspended = true;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    ctx.suspended = false;

    ctx.bootDone = false;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    ctx.bootDone = true;

    ctx.supported = false;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    ctx.supported = true;

    policy.noteMaintenanceRun(ctx.nowNs);
    ctx.nowNs += kSwitchSdMaintMinIntervalNs - 1ULL;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
    EXPECT_EQ(policy.nextMaintenanceAtNs(ctx), 1000000000ULL + kSwitchSdMaintMinIntervalNs);

    ctx.nowNs += 1ULL;
    EXPECT_TRUE(policy.shouldRunMaintenance(ctx));
    EXPECT_EQ(policy.nextMaintenanceAtNs(ctx), ctx.nowNs);

    ctx.nowNs = 500ULL;
    EXPECT_FALSE(policy.shouldRunMaintenance(ctx));
}

}  // namespace
