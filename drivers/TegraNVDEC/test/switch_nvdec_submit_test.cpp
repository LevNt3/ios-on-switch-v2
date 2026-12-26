// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "switch_nvdec_submit_stubs.h"
#include <algorithm>
#include <map>
#include <utility>
#include <vector>
static uint32_t dcacheOps = 0, dcacheBarriers = 0, dcacheUnderQueueLock = 0;
static uint32_t cpuAcquires = 0, cpuPublishes = 0, cpuReleases = 0;
#define SWITCH_DCACHE_OP(op, address) \
    do {                              \
        (void)(op);                   \
        (void)(address);              \
        ++dcacheOps;                  \
        if (switch_test_queue_locked) \
            ++dcacheUnderQueueLock;   \
    } while (0)
#define SWITCH_DCACHE_BARRIER()       \
    do {                              \
        ++dcacheBarriers;             \
        if (switch_test_queue_locked) \
            ++dcacheUnderQueueLock;   \
    } while (0)
#include "../SwitchNVDECJobs.cpp"
#include "../TegraNVDECCancel.cpp"
#include "../../../kits/SwitchEngineGate/SwitchEngineGate.h"
#define SWITCH_ENGINE_SUBMIT_CHANNEL TEGRA_HOST1X_CHANNEL_DEFAULT
#define SWITCH_ENGINE_SUBMIT_LOCAL_PHYSICAL(token) \
    ((token)->engine == SWITCH_GPU_ENGINE_NVDEC && (token)->queue == gSyncpt && (token)->value > nextTestSequence)
#define SWITCH_ENGINE_SUBMIT_ALLOC_WAITS 1
#include "kits/SwitchEngineIO/test/switch_engine_submit_model.h"

extern "C" {
bool tegra_nvdec_ready()
{
    return true;
}

int switch_gpu_backing_cpu_acquire(switch_gpu_backing *, uint64_t, uint64_t, uint32_t)
{
    EXPECT_FALSE(switch_test_queue_locked);
    ++cpuAcquires;
    return 0;
}

int switch_gpu_backing_cpu_publish(switch_gpu_backing *, uint64_t, uint64_t)
{
    EXPECT_FALSE(switch_test_queue_locked);
    ++cpuPublishes;
    return 0;
}

int switch_gpu_backing_cpu_release(switch_gpu_backing *, uint64_t, uint64_t, uint32_t)
{
    EXPECT_FALSE(switch_test_queue_locked);
    ++cpuReleases;
    return 0;
}

void tegra_host1x_describe_channel(uint32_t, char *, size_t)
{}

void tegra_host1x_describe(char *buffer, size_t size)
{
    snprintf(buffer, size, "ch0 test");
}

IOLock *tegra_nvdec_power_lock(void)
{
    return powerLock;
}
}

bool switch_nvdec_engine_powered()
{
    EXPECT_TRUE(powerLock->locked);
    return enginePowered;
}

void switch_nvdec_engine_describe(char *text, size_t size)
{
    snprintf(text, size, "falcon CPUCTL 0 IDLESTATE 0x31");
}

bool switch_nvdec_engine_falcon_failed(char *text, size_t size)
{
    EXPECT_TRUE(powerLock->locked);
    snprintf(text, size, "%s", falconError.c_str());
    return !falconError.empty();
}

bool switch_nvdec_engine_reset(bool *drained)
{
    EXPECT_TRUE(powerLock->locked);
    *drained = true;
    engineSteps.emplace_back("reset");
    return true;
}

bool switch_nvdec_engine_boot()
{
    EXPECT_FALSE(powerLock->locked) << "the falcon's boot and proof run without the power lock NVJPG shares";
    engineSteps.emplace_back("boot");
    if (engineBoots)
        hardware += 2;
    return engineBoots;
}

const char *switch_nvdec_engine_wedge()
{
    EXPECT_TRUE(powerLock->locked);
    engineSteps.emplace_back("wedge");
    return "falcon did not answer";
}

[[noreturn]] void switch_nvdec_job_fault(uint32_t, int, uint64_t)
{
    throw std::runtime_error("decode fault");
}

int switch_nvdec_power_use()
{
    ++powerUses;
    return testGate ? testGate->use() : powerError;
}

void switch_nvdec_power_done()
{
    ++powerDones;
    if (testGate)
        testGate->done();
}

void switch_nvdec_power_idle()
{
    if (testGate)
        testGate->idle();
}

void switch_nvdec_power_lost()
{
    engineSteps.emplace_back("lost");
    if (testGate)
        testGate->lost();
}

bool switch_nvdec_power_hold()
{
    EXPECT_FALSE(powerLock->locked);
    return enginePowered;
}

void switch_nvdec_power_release()
{
    EXPECT_FALSE(powerLock->locked);
}

bool switch_nvdec_semantics_start(uint32_t, void (*)(uint32_t, switch_gpu_event_waits *))
{
    return true;
}

bool switch_nvdec_semantics_pending()
{
    return false;
}

int switch_nvdec_semantics_bind(switch_gpu_event_waits *, const switch_gpu_backing_token *, uint32_t,
                                SwitchNVDECSemantic **out)
{
    *out = nullptr;
    return 0;
}

void switch_nvdec_semantics_commit(SwitchNVDECSemantic *)
{}

void switch_nvdec_semantics_physical(uint64_t)
{}

namespace {
class SwitchNVDECSubmitTest : public SwitchEngineSubmitBase {
protected:
    uint8_t setup[SwitchNVDECQueue::kSlots * kSetupStride] = {};
    Submission work = {};
    TegraNVDECSubmit request = {};
    uint32_t fence = 0;

    void SetUp() override
    {
        resetSubmitModel();
        dcacheOps = dcacheBarriers = dcacheUnderQueueLock = 0;
        cpuAcquires = cpuPublishes = cpuReleases = 0;
        switch_test_queue_locks = switch_test_ionew_zero_calls = 0;
        gQueueWaiters = 0;
        gSetupInUse = 0;
        gSubmissionInUse = 0;
        for (uint32_t &slot : gSlotSetup)
            slot = kNoSetupSlot;
        ASSERT_TRUE(switch_nvdec_cancel_start(162));
        gLock = IOLockAlloc();
        switch_test_queue_lock = gLock;
        gSyncpt = 162;
        ASSERT_TRUE(Results::start(gSyncpt));
        gSetup = {nullptr, setup, 0x90000000, sizeof(setup)};
        request.entry_count = 1;
        request.entries[0] = {NVC5B0_EXECUTE, TEGRA_NVDEC_ENTRY_VALUE, 0, 0};
        request.setup_bytes = 4;
        work.uses[0] = {reinterpret_cast<switch_gpu_backing *>(1), SWITCH_GPU_BACKING_WRITE, 0};
        work.useCount = 1;
    }

    void TearDown() override
    {
        teardownSubmitModel();
    }

    int submit(const SwitchNVDECCompletion &completion = {})
    {
        waitedForRoom = false;
        return publish(request, work, completion, &fence, &waitedForRoom);
    }

    bool waitedForRoom = false;

    static void reachedInterrupts()
    {
        reachedInterruptsFor<SwitchNVDECQueue>();
    }

    // The events' retirement reporting the job's semantic outcome.
    static void semantic(uint64_t sequence)
    {
        switch_gpu_event_waits *batch = nullptr;
        uint32_t slot = SwitchNVDECQueue::kSlots;
        for (uint32_t i = 0; i < SwitchNVDECQueue::kSlots; ++i)
            if (gQueue.jobs[i].sequence == sequence) {
                batch = gQueue.jobs[i].semantics;
                slot = i;
            }
        ASSERT_NE(batch, nullptr);
        semanticRetired(slot, batch);
    }
};

TEST_F(SwitchNVDECSubmitTest, PendingGpuUsesHardwareBridgeOutsideOwnershipLocks)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(begins, 2u);
    EXPECT_EQ(aborts, 1u);
    EXPECT_EQ(commits, 1u);
    EXPECT_EQ(fence, nextTestSequence + 1);
    ASSERT_NE(gQueue.jobs[0].bridge, nullptr);
    EXPECT_EQ(publishedWords[0], tegra_host1x_op_setclass(TEGRA_HOST1X_CLASS_HOST1X, 0x4e, 5));
    EXPECT_EQ(publishedWords[1], 0x1000001u);
    EXPECT_EQ(publishedWords[2], 170u);
}

// A writer promise on a reference picture (its job not submitted yet) is acquired by the GPU-to-host1x bridge, with no CPU
// sleep for it.
TEST_F(SwitchNVDECSubmitTest, AWriterPromiseIsAcquiredByTheBridge)
{
    promiseTokens = {{7, 0, SWITCH_GPU_ENGINE_PROMISE, 2052}};
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(commits, 1u);
    ASSERT_NE(gQueue.jobs[0].bridge, nullptr);
    ASSERT_EQ(gQueue.jobs[0].bridge->tokens.size(), 1u);
    EXPECT_EQ(gQueue.jobs[0].bridge->tokens[0].engine, uint32_t(SWITCH_GPU_ENGINE_PROMISE));
    EXPECT_EQ(publishedWords[2], 170u);
}

TEST_F(SwitchNVDECSubmitTest, AJobIsGatheredFromWhereItWasWrittenWithItsOwnFence)
{
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(submits, 1u);
    EXPECT_EQ(submittedSyncpt, gSyncpt);
    EXPECT_EQ(submittedThreshold, fence);
    EXPECT_EQ(publishedWords.back(), tegra_host1x_op_incr_syncpt(TEGRA_HOST1X_COND_OP_DONE, gSyncpt));
}

TEST_F(SwitchNVDECSubmitTest, NoArenaRoomSleepsOutsideTheQueueAndOwnershipLocks)
{
    arenaShort = 1;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(arenaWaits, 1u);
    EXPECT_EQ(begins, 2u);
    EXPECT_EQ(aborts, 1u);
    EXPECT_EQ(commits, 1u);
    EXPECT_EQ(submits, 1u);
}

TEST_F(SwitchNVDECSubmitTest, ExecutedGpuStillBridgesUntilExternalVisibility)
{
    gpu();
    ASSERT_EQ(switch_gpu_backing_token_status(&sourceTokens[0]), 1);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 1u);
}

TEST_F(SwitchNVDECSubmitTest, VicWaitKeepsFullLow32Threshold)
{
    sourceTokens = {{0x181234567ULL, 1, SWITCH_GPU_ENGINE_VIC, 161}};
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 0u);
    EXPECT_EQ(publishedWords[1], 0x81234567u);
    EXPECT_EQ(publishedWords[2], 161u);
}

TEST_F(SwitchNVDECSubmitTest, OwnQueueDependencyUsesEngineOrderWithoutCpuWait)
{
    sourceTokens = {{10, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 0u);
    EXPECT_EQ(publishedWords[0], tegra_host1x_op_setclass(TEGRA_HOST1X_CLASS_NVDEC, 0, 0));
}

TEST_F(SwitchNVDECSubmitTest, FailedVicInputInvalidatesTheDecodeChainBeforeHardwareRelease)
{
    sourceTokens = {{42, 1, SWITCH_GPU_ENGINE_VIC, 161}};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token first = {gQueue.submitted, switch_nvdec_result_state.generation,
                                            SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    sourceTokens = {first};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token second = {gQueue.submitted, switch_nvdec_result_state.generation,
                                             SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    ASSERT_EQ(fences.size(), 3u);
    const uint32_t powerDonesBeforeCancel = powerDones;
    EXPECT_TRUE(switch_nvdec_host1x_cancelled(161, 41));
    EXPECT_FALSE(switch_nvdec_host1x_cancelled(161, 41));
    EXPECT_EQ(Results::physicalStatus(&first), -5);
    EXPECT_EQ(Results::physicalStatus(&second), -5);
    EXPECT_EQ(Results::status(&second), 0);
    EXPECT_EQ(gQueue.count, 2u);
    EXPECT_EQ(fences.size(), 3u);
    EXPECT_EQ(powerDones, powerDonesBeforeCancel);
}

TEST_F(SwitchNVDECSubmitTest, FailedBridgeInputInvalidatesTheRetainedDecodeBeforeRelease)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_nvdec_result_state.generation,
                                             SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    const uint32_t powerDonesBeforeCancel = powerDones;
    EXPECT_TRUE(switch_nvdec_host1x_cancelled(170, 0x1000000));
    EXPECT_FALSE(switch_nvdec_host1x_cancelled(170, 0x1000000));
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    EXPECT_EQ(Results::status(&output), 0);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(released, 0u);
    EXPECT_EQ(powerDones, powerDonesBeforeCancel);
}

TEST_F(SwitchNVDECSubmitTest, AConsumerAdmittedAfterFailurePropagationCannotPublish)
{
    sourceTokens = {{42, 1, SWITCH_GPU_ENGINE_VIC, 161}};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_nvdec_result_state.generation,
                                             SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    ASSERT_TRUE(switch_nvdec_host1x_cancelled(161, 41));
    ASSERT_EQ(Results::status(&output), 0);
    sourceTokens = {output};
    const uint32_t submittedBeforeCancel = submits, committedBeforeCancel = commits;
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(submits, submittedBeforeCancel);
    EXPECT_EQ(commits, committedBeforeCancel);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(fences.size(), 2u);
}

TEST_F(SwitchNVDECSubmitTest, FailedOriginalGpuInputIsPublishedBeforeTheBridgeHardwarePointMoves)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_nvdec_result_state.generation,
                                             SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    producerPhysical[{SWITCH_GPU_ENGINE_GM20B, sourceTokens[0].value}] = -5;
    EXPECT_TRUE(switch_nvdec_host1x_cancelled(0, 0));
    EXPECT_FALSE(switch_nvdec_host1x_cancelled(0, 0));
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    EXPECT_EQ(Results::status(&output), 0);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(released, 0u);
    EXPECT_TRUE(bridgePhysicalAtRelease.empty());
}

TEST_F(SwitchNVDECSubmitTest, PhysicalPublicationPrecedesReleasingTheBridgeSlot)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const uint64_t sequence = gQueue.submitted;
    bridged(0, 0);
    EXPECT_TRUE(bridgePhysicalAtRelease.empty());
    interrupt(0);
    EXPECT_EQ(bridgePhysicalAtRelease, std::vector<int>{1});
    EXPECT_EQ(released, 1u);
    EXPECT_EQ(gQueue.count, 1u);
    semantic(sequence);
    EXPECT_EQ(gQueue.count, 0u);
}

TEST_F(SwitchNVDECSubmitTest, CompletedOrUnrelatedInputsKeepTheirPendingDecode)
{
    sourceTokens = {{42, 1, SWITCH_GPU_ENGINE_VIC, 161}};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_nvdec_result_state.generation,
                                             SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    EXPECT_FALSE(switch_nvdec_host1x_cancelled(163, 0));
    EXPECT_FALSE(switch_nvdec_host1x_cancelled(161, 42));
    EXPECT_EQ(Results::physicalStatus(&output), 0);
    EXPECT_EQ(gQueue.count, 1u);
}

TEST_F(SwitchNVDECSubmitTest, LargeDependencySetGrowsOutsideOwnershipAndPublishes)
{
    gpu(70);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(begins, 3u);
    EXPECT_EQ(aborts, 2u);
    ASSERT_NE(gQueue.jobs[0].bridge, nullptr);
    EXPECT_EQ(gQueue.jobs[0].bridge->tokens.size(), 70u);
}

// VIC's syncpoint passes its jobs in order, so a hundred of them are one wait on the newest, and the arena holds only
// the words written.
TEST_F(SwitchNVDECSubmitTest, ManyFramesOfOneVicProducerAreOneWaitOnTheNewest)
{
    for (uint32_t i = 0; i < 100; ++i)
        sourceTokens.push_back({0x181234567ULL + i, 1, SWITCH_GPU_ENGINE_VIC, 161});
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(publishedWords.size(), 11u) << "one wait and the decode's eight words";
    EXPECT_EQ(reservedCapacity, publishedWords.size());
    EXPECT_EQ(publishedWords[1], 0x812345cau);
    EXPECT_EQ(publishedWords[2], 161u);
}

TEST_F(SwitchNVDECSubmitTest, TooManyDependenciesRejectBeforeHardware)
{
    gpu(SWITCH_GPU_BRIDGE_MAX_TOKENS + 1);
    EXPECT_EQ(submit(), -28);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(commits, 0u);
}

TEST_F(SwitchNVDECSubmitTest, ChangedProducerDuringBridgeSetupRequiresFreshBridge)
{
    gpu();
    changeProducer = true;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 2u);
    EXPECT_EQ(released, 1u);
    EXPECT_EQ(begins, 3u);
}

TEST_F(SwitchNVDECSubmitTest, BridgePressureSleepsOnlyOutsideOwnership)
{
    gpu();
    busyOnce = true;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(roomWaits, 1u);
}

TEST_F(SwitchNVDECSubmitTest, FailedProducerNeverPublishes)
{
    gpu();
    statusError = -125;
    EXPECT_EQ(submit(), -125);
    EXPECT_EQ(submits, 0u);
}

TEST_F(SwitchNVDECSubmitTest, FailedKickUnwindsBridgeAndOwnership)
{
    gpu();
    submitError = -5;
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(commits, 0u);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(released, 1u);
}

TEST_F(SwitchNVDECSubmitTest, SemanticCaptureDropsBackingAndQueueLocksBeforeAllocation)
{
    gpu();
    semanticCapture = true;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(preparedBatches, 1u);
    EXPECT_EQ(begins, 3u);
    EXPECT_NE(gQueue.jobs[0].semantics, nullptr);
}
}

// The display's host1x filter waiter, the work loop not yet run: certain only with the decode's syncpoint at its
// fence, its bridge done, nothing failed and its events batch settled. Every decode carries a batch, which retires
// only after its physical result: one with no waits counts as settled.
TEST_F(SwitchNVDECSubmitTest, TheFilterStatusIsCertainOnlyOnceTheSyncpointIsAtTheFenceWithNothingElseLeft)
{
    const auto lastToken = [] {
        return switch_gpu_backing_token{gQueue.submitted, 1, SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    };
    ASSERT_EQ(submit(), 0);
    auto plain = lastToken();
    EXPECT_NE(gQueue.jobs[gQueue.head].semantics, nullptr);
    const uint32_t settledCallsAfterSubmit = settledStatusCalls;
    EXPECT_EQ(switch_nvdec_token_filter_status(&plain), 0) << "its syncpoint short of its fence";
    hardware = static_cast<uint32_t>(plain.value);
    EXPECT_EQ(switch_nvdec_token_filter_status(&plain), 1) << "a batch with no waits, before its retirement";
    EXPECT_EQ(settledStatusCalls, settledCallsAfterSubmit) << "filter must never dereference job.semantics";
    auto zero = plain;
    zero.value = 0;
    EXPECT_EQ(switch_nvdec_token_filter_status(&zero), 0);
    auto other = plain;
    other.queue = gSyncpt + 1;
    EXPECT_EQ(switch_nvdec_token_filter_status(&other), 0);
    interrupt(0);
    semantic(plain.value);
    EXPECT_EQ(switch_nvdec_token_filter_status(&plain), 0) << "retired: its slot is no longer the job's";

    // A batch with waits still out at submit stays pending until semanticRetired updates the scalar slot state.
    batchSettled = 0;
    ASSERT_EQ(submit(), 0);
    batchSettled = 1;
    auto pending = lastToken();
    hardware = static_cast<uint32_t>(pending.value);
    const uint32_t settledCallsBeforePendingFilter = settledStatusCalls;
    EXPECT_EQ(switch_nvdec_token_filter_status(&pending), 0) << "a batch with waits still out";
    semantic(pending.value);
    EXPECT_EQ(switch_nvdec_token_filter_status(&pending), 1) << "settled OK via atomic scalar state";
    EXPECT_EQ(settledStatusCalls, settledCallsBeforePendingFilter) << "filter never dereferences job.semantics";
    interrupt(1);
    EXPECT_EQ(switch_nvdec_token_filter_status(&pending), 0) << "retired";

    gpu();
    ASSERT_EQ(submit(), 0);
    auto bridgedDecode = lastToken();
    hardware = static_cast<uint32_t>(bridgedDecode.value);
    EXPECT_EQ(switch_nvdec_token_filter_status(&bridgedDecode), 0) << "its GPU producer's bridge still out";
    bridged(0, -5);
    EXPECT_EQ(switch_nvdec_token_filter_status(&bridgedDecode), 0);
    interrupt(2);
    semantic(bridgedDecode.value);
}

TEST_F(SwitchNVDECSubmitTest, DrainParkAllowsCancelAndSuspendRetryWithoutHoldingPowerLock)
{
    ASSERT_EQ(submit(), 0);
    const uint64_t stalled = gQueue.submitted;
    ASSERT_EQ(submit(), 0);
    const uint64_t behind = gQueue.submitted;
    semantic(stalled);
    semantic(behind);
    outlived(0);
    switch_test_while_asleep = [] {
        EXPECT_FALSE(powerLock->locked);
        runCancellation();
        reachedInterrupts();
    };
    ASSERT_TRUE(switch_nvdec_jobs_park(true));
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_TRUE(gSuspended);
    EXPECT_TRUE(gSuspending);
    EXPECT_EQ(submit(), kRetryAfterSuspend) << "publish backs out so run() drops gGate before suspend";
    switch_nvdec_jobs_unsuspend();
    EXPECT_FALSE(gSuspending);
    switch_nvdec_jobs_resume(true, hardware);
    EXPECT_FALSE(gSuspended);
    ASSERT_EQ(submit(), 0);
}

TEST_F(SwitchNVDECSubmitTest, CompletedHardwareWithFailedProducerRetiresOnlyItsOwnJob)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const uint64_t failed = gQueue.submitted;
    bridged(0, -5);
    interrupt(0);
    semantic(failed);
    EXPECT_EQ(waitSequence(failed), -5);
    sourceTokens.clear();
    ASSERT_EQ(submit(), 0);
    const uint64_t independent = gQueue.submitted;
    interrupt(1);
    semantic(independent);
    EXPECT_EQ(waitSequence(independent), 0);
    EXPECT_EQ(waitSequence(failed), -5);
    EXPECT_EQ(gQueue.count, 0u);
}

// A decode's bound covers the whole queue ahead of it, from its submission or, behind a GPU producer, from that
// producer's completion (D8); it ends on the interrupt, the bridge and the events' retirement, in any order, on no
// thread of its own.
TEST_F(SwitchNVDECSubmitTest, ADecodeEndsWhenItsFenceBridgeAndSemanticOutcomeAreAllIn)
{
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(fenceBounds.back(), kWaitBoundUs);
    EXPECT_EQ(fences.back()->threshold, fence);
    const uint64_t plain = gQueue.submitted;
    gpu();
    ASSERT_EQ(submit(), 0);
    const uint64_t bridgedDecode = gQueue.submitted;
    EXPECT_EQ(fenceBounds.back(), 0u);
    semantic(plain);
    EXPECT_EQ(gQueue.count, 2u);
    interrupt(0);
    EXPECT_EQ(gQueue.count, 1u);
    interrupt(1);
    semantic(bridgedDecode);
    EXPECT_EQ(gQueue.count, 1u);
    bridged(0, 0);
    EXPECT_EQ(watchedBounds, std::vector<uint32_t>{kWaitBoundUs});
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(gQueue.completed, bridgedDecode);
    EXPECT_EQ(released, 1u);
}

// A decode past its bound fails, never a panic: the jobs behind it fail too, the channel is torn down and restarted
// around the engine's reset, their fences are released, and the next decode runs on the renumbered queue.
TEST_F(SwitchNVDECSubmitTest, AStalledDecodeIsCancelledAndTheNextDecodeRuns)
{
    ASSERT_EQ(submit(), 0);
    const uint64_t stalled = gQueue.submitted;
    ASSERT_EQ(submit(), 0);
    const uint64_t behind = gQueue.submitted;
    semantic(stalled);
    semantic(behind);
    outlived(0);
    EXPECT_EQ(waitSequence(stalled), -5);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_THROW(submit(), std::runtime_error) << "new decodes wait for the cancellation";
    IOLockUnlock(gLock);
    runCancellation();
    EXPECT_EQ(engineSteps, (std::vector<std::string>{"teardown", "reset", "release " + std::to_string(uint32_t(behind)),
                                                     "restart", "boot"}));
    EXPECT_EQ(gQueue.count, 1u) << "the cancelled job ends on its released fence";
    EXPECT_TRUE(gCancelling);
    reachedInterrupts();
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(waitSequence(behind), -5);
    EXPECT_FALSE(gCancelling);
    ASSERT_EQ(switch_test_log().size(), 1u);
    EXPECT_NE(switch_test_log()[0].find("TegraNVDEC: job fence " + std::to_string(uint32_t(stalled)) + " not reached"),
              std::string::npos);
    EXPECT_NE(switch_test_log()[0].find("engine reset: running again"), std::string::npos);
    ASSERT_EQ(submit(), 0);
    const uint64_t next = gQueue.submitted;
    EXPECT_EQ(fence, uint32_t(behind) + 3) << "after the proof's two increments";
    semantic(next);
    hardware = fence;
    reachedInterrupts();
    EXPECT_EQ(waitSequence(next), 0);
    EXPECT_EQ(gQueue.count, 0u);
}

// NVDEC's falcon raises an error and parks (TRM 15.4.1.7): its line starts the cancellation at once, and the decode in
// flight fails with the firmware's reason in the cancellation's one line.
TEST_F(SwitchNVDECSubmitTest, AFalconErrorCancelsTheDecodeInFlightAtOnceWithItsReason)
{
    ASSERT_EQ(submit(), 0);
    const uint64_t failed = gQueue.submitted;
    semantic(failed);
    falconError = "falcon error interrupt: MAILBOX0 0x8 (MSDECOS_ERROR_APPLICATION) MAILBOX1 0x9";
    EXPECT_TRUE(switch_nvdec_jobs_falcon_failed());
    EXPECT_FALSE(switch_nvdec_jobs_falcon_failed()) << "one cancellation at a time";
    runCancellation();
    falconError.clear();
    EXPECT_EQ(engineSteps, (std::vector<std::string>{"teardown", "reset", "release " + std::to_string(uint32_t(failed)),
                                                     "restart", "boot"}));
    reachedInterrupts();
    EXPECT_EQ(waitSequence(failed), -5);
    EXPECT_EQ(gQueue.count, 0u);
    ASSERT_EQ(switch_test_log().size(), 1u);
    EXPECT_NE(switch_test_log()[0].find("TegraNVDEC: job fence " + std::to_string(uint32_t(failed)) +
                                        " falcon error interrupt: MAILBOX0 0x8 (MSDECOS_ERROR_APPLICATION)"),
              std::string::npos)
        << switch_test_log()[0];
}

TEST_F(SwitchNVDECSubmitTest, EveryFenceOfOneStallJoinsOneCancellation)
{
    ASSERT_EQ(submit(), 0);
    ASSERT_EQ(submit(), 0);
    semantic(gQueue.submitted - 1);
    semantic(gQueue.submitted);
    outlived(0);
    outlived(1);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_TRUE(gCancelling) << "the queue holds new jobs until the engine is back";
    EXPECT_FALSE(switch_nvdec_jobs_park(false)) << "and the idle gate leaves it powered";
    runCancellation();
    EXPECT_FALSE(gCancelling);
    EXPECT_EQ(switch_test_log().size(), 1u);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(fence, static_cast<uint32_t>(nextTestSequence) + 5);
}

// An engine the cancellation's reset does not bring back is parked, and handed to the idle gate once the cancelled jobs
// have ended (switch_nvdec_power_lost): each later decode runs the normal power-on, and the first whose power-on boots
// the engine runs on the rebased queue.
TEST_F(SwitchNVDECSubmitTest, AnEngineTheResetDoesNotBringBackIsPoweredOnByALaterDecode)
{
    SwitchEngineGate<TestGatePlatform> gate;
    const SwitchEngineGateOps ops = {
        "TegraNVDEC",
        nullptr,
        [](void *) -> int {
            engineSteps.emplace_back("power on");
            if (engineBoots)
                hardware += 2;
            switch_nvdec_jobs_resume(engineBoots, hardware);
            return engineBoots ? 0 : -19;
        },
        [](void *, bool drain) -> int {
            return switch_nvdec_jobs_park(drain) ? SWITCH_ENGINE_GATE_OFF : SWITCH_ENGINE_GATE_BUSY;
        },
    };
    ASSERT_TRUE(gate.start(ops));
    testGate = &gate;
    ASSERT_EQ(submit(), 0);
    semantic(gQueue.submitted);
    engineBoots = false;
    outlived(0);
    runCancellation();
    EXPECT_EQ(engineSteps.back(), "lost");
    ASSERT_EQ(switch_test_log().size(), 1u);
    EXPECT_NE(switch_test_log()[0].find("it did not come back, the next decode powers it on again: falcon did not "
                                        "answer"),
              std::string::npos);
    EXPECT_FALSE(gate.powered());
    const TegraNVDECResolve resolve = [](void *, uint32_t, TegraNVDECBlock *) {
        return false;
    };
    const Check check = [](const TegraNVDECSubmit *, const uint64_t *) -> const char * {
        return nullptr;
    };
    const char *why = nullptr;
    EXPECT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), -19);
    EXPECT_EQ(engineSteps.back(), "power on") << "the next decode tried the engine";
    engineSteps.clear();
    EXPECT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), -19);
    ASSERT_FALSE(engineSteps.empty());
    EXPECT_EQ(engineSteps.back(), "power on") << "the decode after it runs the power-on again, with no wait";
    engineBoots = true;
    EXPECT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), 0);
    EXPECT_EQ(engineSteps.back(), "power on");
    EXPECT_TRUE(gate.powered());
    EXPECT_EQ(fence, hardware + 1) << "the queue rebased on the power-on's proof";
    testGate = nullptr;
    semantic(gQueue.submitted);
    hardware = fence;
    reachedInterrupts();
    EXPECT_EQ(waitSequence(gQueue.submitted), 0);
}

// A decode that arrives while a cancelled job has not ended finds the gate still holding the parked engine: no power-on
// rebases a queue that still holds jobs. Once the last cancelled job ends, the gate is told and the next decode powers
// the engine on.
TEST_F(SwitchNVDECSubmitTest, AWedgedEngineIsHandedToTheGateOnlyOnceItsCancelledJobsHaveEnded)
{
    SwitchEngineGate<TestGatePlatform> gate;
    const SwitchEngineGateOps ops = {
        "TegraNVDEC",
        nullptr,
        [](void *) -> int {
            engineSteps.emplace_back("power on");
            if (engineBoots)
                hardware += 2;
            switch_nvdec_jobs_resume(engineBoots, hardware);
            return engineBoots ? 0 : -19;
        },
        [](void *, bool drain) -> int {
            return switch_nvdec_jobs_park(drain) ? SWITCH_ENGINE_GATE_OFF : SWITCH_ENGINE_GATE_BUSY;
        },
    };
    ASSERT_TRUE(gate.start(ops));
    testGate = &gate;
    ASSERT_EQ(submit(), 0);
    ASSERT_EQ(submit(), 0);
    semantic(gQueue.submitted - 1);
    semantic(gQueue.submitted);
    engineBoots = false;
    outlived(0);
    runCancellation();
    ASSERT_GT(gQueue.count, 0u) << "the second job has not ended";
    EXPECT_TRUE(gate.powered()) << "the gate does not hear of the wedge yet";
    engineSteps.clear();
    ASSERT_EQ(gate.use(), 0);
    gate.done();
    EXPECT_TRUE(engineSteps.empty()) << "no power-on while the queue holds a job";
    reachedInterrupts();
    EXPECT_EQ(gQueue.count, 0u);
    ASSERT_FALSE(engineSteps.empty());
    EXPECT_EQ(engineSteps.back(), "lost");
    EXPECT_FALSE(gate.powered());
    engineBoots = true;
    const TegraNVDECResolve resolve = [](void *, uint32_t, TegraNVDECBlock *) {
        return false;
    };
    const Check check = [](const TegraNVDECSubmit *, const uint64_t *) -> const char * {
        return nullptr;
    };
    const char *why = nullptr;
    EXPECT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), 0);
    EXPECT_EQ(engineSteps.back(), "power on");
    testGate = nullptr;
    semantic(gQueue.submitted);
    hardware = fence;
    reachedInterrupts();
    EXPECT_EQ(waitSequence(gQueue.submitted), 0);
}

// After an idle power-off (SwitchEngineGate expire), the next decode powers NVDEC on: the power-on's proof moves the
// syncpoint by two, the queue rebases on it, and the decode runs on the next fence.
TEST_F(SwitchNVDECSubmitTest, AnIdleGatedEngineIsPoweredOnByTheNextDecode)
{
    SwitchEngineGate<TestGatePlatform> gate;
    const SwitchEngineGateOps ops = {
        "TegraNVDEC",
        nullptr,
        [](void *) -> int {
            hardware += 2;
            switch_nvdec_jobs_resume(true, hardware);
            return 0;
        },
        [](void *, bool drain) -> int {
            return switch_nvdec_jobs_park(drain) ? SWITCH_ENGINE_GATE_OFF : SWITCH_ENGINE_GATE_BUSY;
        },
    };
    ASSERT_TRUE(gate.start(ops));
    testGate = &gate;
    gate.expire();
    EXPECT_FALSE(gate.powered());
    EXPECT_TRUE(gSuspended);
    const TegraNVDECResolve resolve = [](void *, uint32_t, TegraNVDECBlock *) {
        return false;
    };
    const Check check = [](const TegraNVDECSubmit *, const uint64_t *) -> const char * {
        return nullptr;
    };
    const char *why = nullptr;
    bool waitedForRoom = false;
    EXPECT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), 0);
    testGate = nullptr;
    EXPECT_TRUE(gate.powered());
    EXPECT_FALSE(gSuspended);
    EXPECT_EQ(fence, static_cast<uint32_t>(nextTestSequence) + 3);
    semantic(gQueue.submitted);
    hardware = fence;
    reachedInterrupts();
    EXPECT_EQ(waitSequence(gQueue.submitted), 0);
    EXPECT_EQ(gQueue.count, 0u);
}

// Idle power gating (TegraNVDEC.cpp, SwitchEngineGate.h): a run holds the powered engine across its publication, an
// idle power-off parks only an empty queue, and the power-on's proof stream moves the syncpoint the queue rebases on.
TEST_F(SwitchNVDECSubmitTest, EveryRunHoldsThePowerOnceAndReleasesIt)
{
    const TegraNVDECResolve resolve = [](void *, uint32_t, TegraNVDECBlock *) {
        return false;
    };
    const Check check = [](const TegraNVDECSubmit *, const uint64_t *) -> const char * {
        return nullptr;
    };
    const char *why = nullptr;
    ASSERT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), 0);
    EXPECT_EQ(powerUses, 1u);
    EXPECT_EQ(powerDones, 1u);
    powerError = -19;
    const uint32_t before = submits;
    EXPECT_EQ(run(&request, resolve, nullptr, check, nullptr, &fence, &waitedForRoom, &why), -19);
    EXPECT_EQ(submits, before);
    EXPECT_EQ(powerDones, 1u);
}

TEST_F(SwitchNVDECSubmitTest, AnIdlePowerOffParksOnlyAnEmptyQueue)
{
    ASSERT_EQ(submit(), 0);
    EXPECT_FALSE(switch_nvdec_jobs_park(false));
    EXPECT_FALSE(gSuspended);
}

TEST_F(SwitchNVDECSubmitTest, AParkedQueueHoldsTheNextJobUntilAResumeRebasesIt)
{
    ASSERT_TRUE(switch_nvdec_jobs_park(false));
    EXPECT_THROW(submit(), std::runtime_error) << "the job sleeps until resume";
    IOLockUnlock(gLock);
    switch_nvdec_jobs_resume(true, static_cast<uint32_t>(nextTestSequence) + 2);
    EXPECT_FALSE(gSuspended);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(fence, static_cast<uint32_t>(nextTestSequence + 3));
}

namespace {
struct Completed {
    uint32_t fence;
    int result, recordStatus;
    bool queueLocked;
};

std::vector<Completed> completed;

void recordCompletion(void *context, uint32_t fence, int result)
{
    const switch_gpu_backing_token token = {*static_cast<uint64_t *>(context), switch_nvdec_result_state.generation,
                                            SWITCH_GPU_ENGINE_NVDEC, gSyncpt};
    completed.push_back({fence, result, Results::status(&token), switch_test_queue_locked});
}
}  // namespace

// The AVD plug-in's emission hangs off this: a job's completion runs once from its fence-driven retirement, off the
// queue lock, while a Wait on the job would still sleep (its Results record not yet complete).
TEST_F(SwitchNVDECSubmitTest, ACompletionRunsOnceFromRetirementBeforeItsRecordCompletes)
{
    completed.clear();
    uint64_t sequence = nextTestSequence + 1;
    ASSERT_EQ(submit({recordCompletion, &sequence}), 0);
    interrupt(0);
    EXPECT_TRUE(completed.empty()) << "the semantic outcome is not in yet";
    semantic(sequence);
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].fence, fence);
    EXPECT_EQ(completed[0].result, 0);
    EXPECT_EQ(completed[0].recordStatus, 0) << "the record completes after the completion";
    EXPECT_FALSE(completed[0].queueLocked);
    EXPECT_EQ(waitSequence(sequence), 0);
    EXPECT_EQ(gQueue.jobs[0].completion.done, nullptr);
}

TEST_F(SwitchNVDECSubmitTest, CompletionEnqueuesBeforeQueueCountDropsToZero)
{
    uint32_t countDuringCompletion = 0;
    bool parkAllowedDuringCompletion = true;

    struct Probe {
        uint32_t *count;
        bool *parkAllowed;
    } probe{&countDuringCompletion, &parkAllowedDuringCompletion};

    uint64_t sequence = nextTestSequence + 1;
    ASSERT_EQ(submit({[](void *ctx, uint32_t, int) {
                          auto *p = static_cast<Probe *>(ctx);
                          *p->count = gQueue.count;
                          *p->parkAllowed = switch_nvdec_jobs_park(false);
                      },
                      &probe}),
              0);
    interrupt(0);
    semantic(sequence);
    EXPECT_EQ(countDuringCompletion, 1u) << "completion.done must run before gQueue.count decrements to 0";
    EXPECT_FALSE(parkAllowedDuringCompletion) << "park must not observe an empty queue before completion.done";
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_TRUE(switch_nvdec_jobs_park(false));
}

TEST_F(SwitchNVDECSubmitTest, AFailedProducersJobCompletesWithItsError)
{
    completed.clear();
    gpu();
    uint64_t sequence = nextTestSequence + 1;
    ASSERT_EQ(submit({recordCompletion, &sequence}), 0);
    bridged(0, -5);
    interrupt(0);
    semantic(sequence);
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].result, -5);
}

TEST_F(SwitchNVDECSubmitTest, SuccessfulHardwareAfterEarlyFailureCannotReviveTheDecodeOrMaskItsSemanticError)
{
    completed.clear();
    gpu();
    uint64_t sequence = nextTestSequence + 1;
    ASSERT_EQ(submit({recordCompletion, &sequence}), 0);
    const switch_gpu_backing_token output = {sequence, switch_nvdec_result_state.generation, SWITCH_GPU_ENGINE_NVDEC,
                                             gSyncpt};
    ASSERT_TRUE(switch_nvdec_host1x_cancelled(170, 0x1000000));
    EXPECT_FALSE(Results::physical(gQueue.jobs[0].outcome, 1));
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    interrupt(0);
    EXPECT_TRUE(completed.empty());
    bridged(0, 0);
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    EXPECT_EQ(bridgePhysicalAtRelease, std::vector<int>{-5});
    EXPECT_TRUE(completed.empty());
    semanticResult = -71;
    semantic(sequence);
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].result, -71);
    EXPECT_FALSE(completed[0].queueLocked);
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    EXPECT_EQ(waitSequence(sequence), -71);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_FALSE(switch_nvdec_host1x_cancelled(170, 0x1000000));
}

// The AVD plug-in's pictures of a stalled decode and of the decodes queued behind it fail and none is left unanswered:
// each job's completion runs once with the failure, off the queue lock, from its fence (the stalled one's bound, the
// others' released fences) and its semantic outcome in either order.
TEST_F(SwitchNVDECSubmitTest, AStalledDecodeAndTheDecodesBehindItCompleteWithTheFailure)
{
    completed.clear();
    uint64_t stalled = nextTestSequence + 1, behind = nextTestSequence + 2, after = nextTestSequence + 3;
    ASSERT_EQ(submit({recordCompletion, &stalled}), 0);
    ASSERT_EQ(submit({recordCompletion, &behind}), 0);
    ASSERT_EQ(submit({recordCompletion, &after}), 0);
    semantic(behind);
    outlived(0);
    EXPECT_TRUE(completed.empty()) << "the stalled decode's semantic outcome is not in yet";
    semantic(stalled);
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].fence, uint32_t(stalled));
    EXPECT_EQ(completed[0].result, -5);
    EXPECT_FALSE(completed[0].queueLocked);
    runCancellation();
    reachedInterrupts();
    ASSERT_EQ(completed.size(), 2u) << "the decode whose semantic outcome came first ends on its released fence";
    EXPECT_EQ(completed[1].fence, uint32_t(behind));
    EXPECT_EQ(completed[1].result, -5);
    EXPECT_TRUE(gCancelling) << "the last cancelled decode has not ended";
    semantic(after);
    ASSERT_EQ(completed.size(), 3u) << "the decode whose semantic outcome came last ends on it";
    EXPECT_EQ(completed[2].fence, uint32_t(after));
    EXPECT_EQ(completed[2].result, -5);
    for (const auto &job : completed)
        EXPECT_FALSE(job.queueLocked);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_FALSE(gCancelling);
    uint64_t next = 0;
    ASSERT_EQ(submit({recordCompletion, &next}), 0);
    next = gQueue.submitted;
    semantic(next);
    hardware = fence;
    reachedInterrupts();
    ASSERT_EQ(completed.size(), 4u);
    EXPECT_EQ(completed[3].result, 0) << "the decode after the cancellation";
}

// A decode whose stream waited for a picture VIC wrote, in a VIC job VIC then cancelled, ran on memory VIC never wrote:
// the job ends with VIC's failure, recorded before VIC's syncpoint was released.
TEST_F(SwitchNVDECSubmitTest, ADecodeAfterACancelledVicJobEndsWithItsFailure)
{
    completed.clear();
    const switch_gpu_backing_token placed = {0x200000009ULL, 1, SWITCH_GPU_ENGINE_VIC, 161};
    sourceTokens = {placed};
    uint64_t sequence = nextTestSequence + 1;
    ASSERT_EQ(submit({recordCompletion, &sequence}), 0);
    ASSERT_EQ(fences.size(), 2u) << "the decode's fence and VIC's";
    EXPECT_EQ(fences[1]->syncpt, 161u);
    EXPECT_EQ(fences[1]->threshold, 9u);
    producerPhysical[{SWITCH_GPU_ENGINE_VIC, placed.value}] = -5;
    interrupt(1);
    interrupt(0);
    semantic(sequence);
    ASSERT_EQ(completed.size(), 1u);
    EXPECT_EQ(completed[0].result, -5);
    const switch_gpu_backing_token decode = {sequence, switch_nvdec_result_state.generation, SWITCH_GPU_ENGINE_NVDEC,
                                             gSyncpt};
    EXPECT_EQ(Results::physicalStatus(&decode), -5);
    EXPECT_EQ(waitSequence(sequence), -5);
}

// A decode behind a stalled VIC job is held up upstream: no bound runs for it, or for the decode queued behind it,
// until VIC's fence comes in (VIC's cancellation releasing it), so NVDEC is never reset for VIC's stall.
TEST_F(SwitchNVDECSubmitTest, AnUpstreamStallNeverResetsNVDEC)
{
    completed.clear();
    const switch_gpu_backing_token placed = {0x200000009ULL, 1, SWITCH_GPU_ENGINE_VIC, 161};
    sourceTokens = {placed};
    uint64_t first = nextTestSequence + 1, second = nextTestSequence + 2;
    ASSERT_EQ(submit({recordCompletion, &first}), 0);
    sourceTokens.clear();
    ASSERT_EQ(submit({recordCompletion, &second}), 0);
    ASSERT_EQ(fences.size(), 3u);
    EXPECT_EQ(fenceBounds, (std::vector<uint32_t>{0, 0, 0})) << "no bound runs while VIC's job has not come in";
    EXPECT_TRUE(watchedBounds.empty());
    producerPhysical[{SWITCH_GPU_ENGINE_VIC, placed.value}] = -5;
    interrupt(1);
    EXPECT_EQ(watchedBounds, (std::vector<uint32_t>{kWaitBoundUs, kWaitBoundUs}));
    semantic(first);
    semantic(second);
    hardware = static_cast<uint32_t>(gQueue.submitted);
    reachedInterrupts();
    ASSERT_EQ(completed.size(), 2u);
    EXPECT_EQ(completed[0].result, -5);
    EXPECT_EQ(completed[1].result, 0);
    EXPECT_EQ(gCancel->entered, 0u);
    EXPECT_TRUE(engineSteps.empty());
}

// The decode whose VIC input came in and which then stops making progress is NVDEC's own stall: it is cancelled.
TEST_F(SwitchNVDECSubmitTest, AStallAfterTheInputsCameInStillResetsNVDEC)
{
    sourceTokens = {{0x200000009ULL, 1, SWITCH_GPU_ENGINE_VIC, 161}};
    ASSERT_EQ(submit(), 0);
    semantic(gQueue.submitted);
    interrupt(1);
    ASSERT_EQ(watchedBounds, std::vector<uint32_t>{kWaitBoundUs});
    outlived(0);
    EXPECT_EQ(waitSequence(gQueue.submitted), -5);
    runCancellation();
    EXPECT_EQ(engineSteps.front(), "teardown");
    EXPECT_NE(std::find(engineSteps.begin(), engineSteps.end(), "reset"), engineSteps.end());
}

// A client whose ring of input buffers is one deeper than the queue never writes one a job still reads: the submit that
// finds the queue full sleeps until the oldest job retires, and says so.
TEST_F(SwitchNVDECSubmitTest, ASubmitIntoAFullQueueSleepsUntilTheOldestRetiresAndSaysSo)
{
    for (uint32_t i = 0; i < SwitchNVDECQueue::kSlots; ++i) {
        ASSERT_EQ(submit(), 0);
        EXPECT_FALSE(waitedForRoom);
    }
    ASSERT_TRUE(gQueue.full());
    switch_test_while_asleep = [] {
        interrupt(0);
        semantic(nextTestSequence + 1);
    };
    ASSERT_EQ(submit(), 0);
    EXPECT_TRUE(waitedForRoom);
    EXPECT_EQ(gQueue.completed, nextTestSequence + 1);
    EXPECT_EQ(fence, nextTestSequence + SwitchNVDECQueue::kSlots + 1);
}

TEST_F(SwitchNVDECSubmitTest, AFailedBridgeBetweenPassesRefusesSubmissionBeforeHardwarePublication)
{
    gpu();
    failBridgeAfterSubmit = true;
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(commits, 0u);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(bridges, 1u);
    EXPECT_EQ(released, 1u);
}

TEST_F(SwitchNVDECSubmitTest, RunPoolsSubmissionBatchesCleanLinesAndDoesZeroDcacheUnderQueueLock)
{
    alignas(64) uint8_t bufferA[4096] = {};
    alignas(64) uint8_t bufferB[4096] = {};
    auto *backingA = reinterpret_cast<switch_gpu_backing *>(0x1000);
    auto *backingB = reinterpret_cast<switch_gpu_backing *>(0x2000);

    struct Context {
        uint8_t *vaA, *vaB;
        switch_gpu_backing *bA, *bB;
    } ctx{bufferA, bufferB, backingA, backingB};

    const TegraNVDECResolve resolve = [](void *c, uint32_t handle, TegraNVDECBlock *out) -> bool {
        auto *x = static_cast<Context *>(c);
        *out = {};
        if (handle == 1) {
            out->va = x->vaA;
            out->iova = 0x40000000;
            out->size = 4096;
            out->backing = x->bA;
            return true;
        }
        if (handle == 2) {
            out->va = x->vaB;
            out->iova = 0x50000000;
            out->size = 4096;
            out->backing = x->bB;
            return true;
        }
        return false;
    };
    const Check check = [](const TegraNVDECSubmit *, const uint64_t *) -> const char * {
        return nullptr;
    };

    TegraNVDECSubmit job = {};
    job.entry_count = 1;
    job.entries[0] = {NVC5B0_EXECUTE, TEGRA_NVDEC_ENTRY_VALUE, 0, 0};
    job.setup_bytes = 256;
    job.clean_count = 3;
    job.clean[0] = {1, 0, 128, 0};
    job.clean[1] = {1, 512, 256, 0};
    job.clean[2] = {2, 64, 128, 0};

    const char *why = nullptr;
    for (uint32_t i = 0; i < 16; ++i) {
        dcacheUnderQueueLock = 0;
        cpuAcquires = cpuPublishes = cpuReleases = 0;
        switch_test_ionew_zero_calls = 0;
        ASSERT_EQ(run(&job, resolve, &ctx, check, nullptr, &fence, &waitedForRoom, &why), 0);
        EXPECT_EQ(switch_test_ionew_zero_calls, 0u);
        EXPECT_EQ(dcacheUnderQueueLock, 0u);
        EXPECT_EQ(cpuAcquires, 2u);
        EXPECT_EQ(cpuPublishes, 2u);
        EXPECT_EQ(cpuReleases, 2u);
        const uint32_t locksBefore = switch_test_queue_locks;
        const uint64_t seq = gQueue.submitted;
        interrupt(fences.size() - 1);
        semantic(seq);
        EXPECT_EQ(switch_test_queue_locks - locksBefore, 1u);
    }
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(gSetupInUse, 0u);
    EXPECT_EQ(gSubmissionInUse, 0u);
}
