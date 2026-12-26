// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure state machine for battery-aware coalesced CMD49 flush, barrier epoch scheduling, and SD 6.00 idle maintenance.
// Free of kernel types so host tests execute the exact logic used by NativeSwitchBlock.
#ifndef SWITCH_SD_FLUSH_POLICY_H
#define SWITCH_SD_FLUSH_POLICY_H

#include <stdint.h>

constexpr uint64_t kSwitchSdFlushWindowNs = 250000000ULL;
constexpr uint32_t kSwitchSdUrgentWatermarkPct = 75u;
constexpr uint64_t kSwitchSdMaintMinIntervalNs = 10000000000ULL;
constexpr uint32_t kSwitchSdLowBatteryMv = 3500u;
constexpr uint32_t kSwitchSdCacheDefaultMb = 32u;

enum class SwitchSdFlushMode : uint8_t {
    kFlushCoalesced = 0,
    kFlushStrict = 1,
};

enum class SwitchSdSyncAction : uint8_t {
    kNoOp = 0,
    kSealAsync = 1,
    kDrainSync = 2,
};

struct SwitchSdSyncContext {
    bool isRootWindow;
    bool writeBackEnabled;
    bool barrierOnly;
    bool lowBattery;
    bool suspendOrShutdown;
    bool forceSync;
    bool hasDirectWrites;
    bool hasSealedEpochs;
    bool cardWritesDirty;
    uint32_t dirtyBlocks;
    uint32_t capacityBlocks;
};

struct SwitchSdFlushContext {
    uint64_t nowNs;
    uint32_t dirtyBlocks;
    uint32_t capacityBlocks;
    bool hasSealedEpochs;
    bool hasDrainingSlabs;
    bool hasWaiters;
    bool hasDirectPreDrain;
    bool lowBattery;
    bool cardWritesDirty;
};

struct SwitchSdFlushDecision {
    bool flushCache;
    bool urgent;
    bool issueCardFlush;
    bool issuePerEpochCardFlush;
    uint64_t nextDeadlineNs;
};

struct SwitchSdMaintContext {
    uint64_t nowNs;
    bool supported;
    bool queueIdle;
    bool cacheDirty;
    bool suspended;
    bool bootDone;
    bool fxEventPending;
    uint8_t maintUrgency;
};

class SwitchSdFlushPolicy {
public:
    void configure(SwitchSdFlushMode flushMode, uint64_t flushWindowNs = kSwitchSdFlushWindowNs,
                   uint32_t urgentPct = kSwitchSdUrgentWatermarkPct,
                   uint64_t maintIntervalNs = kSwitchSdMaintMinIntervalNs)
    {
        mode = flushMode;
        windowNs = flushWindowNs ? flushWindowNs : kSwitchSdFlushWindowNs;
        if (!urgentPct) {
            urgentWatermarkPct = 1u;
        } else if (urgentPct > 100u) {
            urgentWatermarkPct = 100u;
        } else {
            urgentWatermarkPct = urgentPct;
        }
        maintMinIntervalNs = maintIntervalNs;
        dirtySinceNs = 0;
        lastMaintNs = 0;
        deadlineArmed = false;
        cardFlushPending = false;
        hasMaintRun = false;
    }

    SwitchSdFlushMode flushMode() const
    {
        return mode;
    }

    uint64_t flushWindowNs() const
    {
        return windowNs;
    }

    uint32_t urgentWatermark() const
    {
        return urgentWatermarkPct;
    }

    bool hasDeadline() const
    {
        return deadlineArmed;
    }

    bool isCardFlushPending() const
    {
        return cardFlushPending;
    }

    uint64_t flushDeadlineNs() const
    {
        if (!deadlineArmed)
            return 0;
        return addSat(dirtySinceNs, windowNs);
    }

    bool isDirtyOverUrgent(uint32_t dirtyBlocks, uint32_t capacityBlocks) const
    {
        if (!capacityBlocks)
            return dirtyBlocks != 0;
        return static_cast<uint64_t>(dirtyBlocks) * 100ULL >=
               static_cast<uint64_t>(capacityBlocks) * urgentWatermarkPct;
    }

    SwitchSdSyncAction decideSync(const SwitchSdSyncContext &ctx) const
    {
        const bool anyWork = ctx.dirtyBlocks != 0 || ctx.hasSealedEpochs || ctx.hasDirectWrites || ctx.cardWritesDirty;
        if (!anyWork)
            return SwitchSdSyncAction::kNoOp;
        if (!ctx.isRootWindow || !ctx.writeBackEnabled)
            return SwitchSdSyncAction::kDrainSync;
        const bool mustSync = (mode == SwitchSdFlushMode::kFlushStrict) || ctx.lowBattery || ctx.suspendOrShutdown ||
                              ctx.forceSync || ctx.hasDirectWrites ||
                              isDirtyOverUrgent(ctx.dirtyBlocks, ctx.capacityBlocks);
        if (mustSync)
            return SwitchSdSyncAction::kDrainSync;
        return SwitchSdSyncAction::kSealAsync;
    }

    uint64_t noteDirty(uint64_t nowNs)
    {
        if (!deadlineArmed) {
            dirtySinceNs = nowNs;
            deadlineArmed = true;
        }
        return flushDeadlineNs();
    }

    uint64_t noteBarrierSealed(uint64_t nowNs, bool cardWritesDirty)
    {
        if (cardWritesDirty)
            cardFlushPending = true;
        return noteDirty(nowNs);
    }

    void noteCardFlushed()
    {
        cardFlushPending = false;
    }

    void noteClean()
    {
        deadlineArmed = false;
        dirtySinceNs = 0;
    }

    uint64_t backoffDeadline(uint64_t nowNs)
    {
        dirtySinceNs = nowNs;
        deadlineArmed = true;
        return flushDeadlineNs();
    }

    SwitchSdFlushDecision evaluateFlush(const SwitchSdFlushContext &ctx) const
    {
        SwitchSdFlushDecision out = {};
        const bool hasCacheWork = ctx.dirtyBlocks != 0 || ctx.hasSealedEpochs;
        const bool strictWork = (mode == SwitchSdFlushMode::kFlushStrict) && (ctx.hasSealedEpochs || cardFlushPending);
        const bool urgentTrigger = isDirtyOverUrgent(ctx.dirtyBlocks, ctx.capacityBlocks) || ctx.hasDrainingSlabs ||
                                   ctx.hasWaiters || ctx.hasDirectPreDrain || ctx.lowBattery || strictWork;
        const bool deadlineDue = deadlineArmed && (ctx.nowNs >= flushDeadlineNs());
        const bool flushDue = urgentTrigger || deadlineDue;

        out.urgent = urgentTrigger;
        out.issuePerEpochCardFlush =
            (mode == SwitchSdFlushMode::kFlushStrict) || ctx.lowBattery || ctx.hasWaiters || ctx.hasDirectPreDrain;

        if (hasCacheWork) {
            out.flushCache = flushDue;
            if (!out.flushCache && deadlineArmed)
                out.nextDeadlineNs = flushDeadlineNs();
            return out;
        }

        const bool cardWorkRequested = cardFlushPending || deadlineArmed || ctx.hasWaiters || ctx.hasDirectPreDrain;
        if (ctx.cardWritesDirty && cardWorkRequested) {
            out.issueCardFlush = flushDue;
            if (!out.issueCardFlush && deadlineArmed)
                out.nextDeadlineNs = flushDeadlineNs();
        }
        return out;
    }

    bool shouldRunMaintenance(const SwitchSdMaintContext &ctx) const
    {
        if (!maintEligible(ctx))
            return false;
        if (!hasMaintRun)
            return true;
        return ctx.nowNs >= lastMaintNs && (ctx.nowNs - lastMaintNs) >= maintMinIntervalNs;
    }

    uint64_t nextMaintenanceAtNs(const SwitchSdMaintContext &ctx) const
    {
        if (!maintEligible(ctx))
            return 0;
        if (!hasMaintRun)
            return ctx.nowNs;
        if (ctx.nowNs >= lastMaintNs && (ctx.nowNs - lastMaintNs) >= maintMinIntervalNs)
            return ctx.nowNs;
        return addSat(lastMaintNs, maintMinIntervalNs);
    }

    void noteMaintenanceRun(uint64_t nowNs)
    {
        hasMaintRun = true;
        lastMaintNs = nowNs;
    }

private:
    SwitchSdFlushMode mode = SwitchSdFlushMode::kFlushCoalesced;
    uint64_t windowNs = kSwitchSdFlushWindowNs;
    uint32_t urgentWatermarkPct = kSwitchSdUrgentWatermarkPct;
    uint64_t maintMinIntervalNs = kSwitchSdMaintMinIntervalNs;
    uint64_t dirtySinceNs = 0;
    uint64_t lastMaintNs = 0;
    bool deadlineArmed = false;
    bool cardFlushPending = false;
    bool hasMaintRun = false;

    static uint64_t addSat(uint64_t base, uint64_t delta)
    {
        return base > ~0ULL - delta ? ~0ULL : base + delta;
    }

    static bool maintEligible(const SwitchSdMaintContext &ctx)
    {
        if (!ctx.supported || !ctx.queueIdle || ctx.cacheDirty || ctx.suspended || !ctx.bootDone)
            return false;
        return ctx.fxEventPending || ctx.maintUrgency >= 1u;
    }
};

#endif
