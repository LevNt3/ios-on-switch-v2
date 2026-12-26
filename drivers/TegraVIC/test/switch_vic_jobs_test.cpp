// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "switch_vic_jobs_stubs.h"
#include <algorithm>
#include <map>
#include <utility>
#include <vector>
#define SWITCH_DCACHE_OP(op, address) ((void)(address))
#define SWITCH_DCACHE_BARRIER()       ((void)0)
#include "../SwitchVICJobs.cpp"
#include "../TegraVICCancel.cpp"
#include "../../../kits/SwitchEngineGate/SwitchEngineGate.h"
#define SWITCH_ENGINE_SUBMIT_CHANNEL               TEGRA_HOST1X_CHANNEL_VIC
#define SWITCH_ENGINE_SUBMIT_LOCAL_PHYSICAL(token) ((token)->engine == SWITCH_GPU_ENGINE_VIC)
#include "kits/SwitchEngineIO/test/switch_engine_submit_model.h"

namespace {
uint32_t eventsBinds, semanticsBinds;
uint64_t lastSemanticsPhysical;
switch_gpu_event_waits *borrowedEventsBatch;
bool powerHeld = false;
}

extern "C" {
void tegra_vic_describe(char *, size_t)
{}

int switch_vic_power_use()
{
    ++powerUses;
    return testGate ? testGate->use() : powerError;
}

void switch_vic_power_done()
{
    ++powerDones;
    if (testGate)
        testGate->done();
}

void switch_vic_power_idle()
{
    if (testGate)
        testGate->idle();
}

void switch_vic_power_lost()
{
    engineSteps.emplace_back("lost");
    if (testGate)
        testGate->lost();
}

void tegra_host1x_describe_channel(uint32_t, char *buffer, size_t size)
{
    if (size)
        snprintf(buffer, size, "ch1 test");
}
}

IOLock *switch_vic_power_lock()
{
    return powerLock;
}

bool switch_vic_power_hold()
{
    EXPECT_FALSE(powerHeld);
    EXPECT_FALSE(powerLock->locked);
    powerHeld = true;
    return true;
}

void switch_vic_power_release()
{
    EXPECT_TRUE(powerHeld);
    EXPECT_FALSE(powerLock->locked);
    powerHeld = false;
}

bool switch_vic_engine_powered()
{
    EXPECT_TRUE(powerHeld);
    return true;
}

void switch_vic_engine_describe(char *text, size_t size)
{
    snprintf(text, size, "falcon CPUCTL 0");
}

bool switch_vic_engine_falcon_failed(char *text, size_t size)
{
    EXPECT_TRUE(powerHeld);
    snprintf(text, size, "%s", falconError.c_str());
    return !falconError.empty();
}

bool switch_vic_engine_reset(bool *drained)
{
    EXPECT_TRUE(powerHeld);
    EXPECT_FALSE(powerLock->locked);
    *drained = true;
    engineSteps.emplace_back("reset");
    return true;
}

bool switch_vic_engine_boot()
{
    EXPECT_TRUE(powerHeld);
    EXPECT_FALSE(powerLock->locked);
    engineSteps.emplace_back("boot");
    if (engineBoots)
        hardware += 2;
    return engineBoots;
}

const char *switch_vic_engine_wedge()
{
    EXPECT_TRUE(powerLock->locked);
    engineSteps.emplace_back("wedge");
    return "falcon did not answer";
}

bool switch_vic_semantics_start(uint32_t, void (*)(uint32_t, switch_gpu_event_waits *))
{
    return true;
}

bool switch_vic_semantics_pending()
{
    return false;
}

int switch_vic_semantics_bind(switch_gpu_event_waits *, const switch_gpu_backing_token *, uint32_t,
                              SwitchVICSemantic **out)
{
    ++semanticsBinds;
    *out = nullptr;
    return 0;
}

void switch_vic_semantics_commit(SwitchVICSemantic *)
{}

void switch_vic_semantics_physical(uint64_t completed)
{
    lastSemanticsPhysical = completed;
}

switch_gpu_event_waits *switch_vic_events_batch(SwitchVICEvents *events)
{
    return events ? borrowedEventsBatch : nullptr;
}

uint32_t switch_vic_events_tokens(SwitchVICEvents *, const switch_gpu_backing_token **out)
{
    *out = nullptr;
    return 0;
}

int switch_vic_events_bind(SwitchVICEvents *, const switch_gpu_backing_token *)
{
    ++eventsBinds;
    return 0;
}

void switch_vic_events_commit(SwitchVICEvents *)
{}

namespace {
class SwitchVICJobsTest : public SwitchEngineSubmitBase {
protected:
    uint8_t configurations[kSwitchVICConfigBytes] = {};
    TegraVICJob jobs[3] = {};
    switch_gpu_backing_use uses[1] = {{reinterpret_cast<switch_gpu_backing *>(1), SWITCH_GPU_BACKING_WRITE, 0}};

    void SetUp() override
    {
        resetSubmitModel();
        eventsBinds = semanticsBinds = 0;
        lastSemanticsPhysical = 0;
        borrowedEventsBatch = nullptr;
        switch_test_on_sleep = nullptr;
        powerHeld = false;
        ASSERT_TRUE(switch_vic_cancel_start(161));
        gLock = IOLockAlloc();
        switch_test_queue_lock = gLock;
        gSyncpt = 161;
        ASSERT_TRUE(Results::start(gSyncpt));
        gConfigs = {0x90000000, sizeof(configurations), configurations};
        gConfigBusy = 0;
        gConfigWaiters = 0;
        gCountWaiters = 0;
        for (auto &job : jobs) {
            job.count = 1;
            job.method[0] = TEGRA_VIC_M_SET_CONFIG_STRUCT_OFFSET;
        }
    }

    void TearDown() override
    {
        EXPECT_FALSE(powerHeld);
        switch_test_on_sleep = nullptr;
        if (gDoneWorker) {
            thread_call_free(gDoneWorker);
            gDoneWorker = nullptr;
        }
        if (gDoneDrainLock) {
            IOLockFree(gDoneDrainLock);
            gDoneDrainLock = nullptr;
        }
        if (gDoneLock) {
            IOSimpleLockFree(gDoneLock);
            gDoneLock = nullptr;
        }
        gDoneHead = gDoneTail = gDoneCount = gDoneDrainWaiters = 0;
        gDoneRunning = false;
        teardownSubmitModel();
    }

    int submit(uint32_t count = 1, const switch_gpu_backing_guard *guard = nullptr,
               void (*completion)(void *, int) = nullptr, void *context = nullptr)
    {
        const SwitchVICOwnership ownership = {uses, 1, guard, guard ? 1u : 0u, nullptr, 0};
        return switch_vic_submit_checked(jobs, count, nullptr, ownership, completion, context, nullptr);
    }

    static void reachedInterrupts()
    {
        reachedInterruptsFor<SwitchVICQueue>();
    }
};

TEST_F(SwitchVICJobsTest, PendingGpuProducerUsesHardwareBridgeOutsideOwnershipLocks)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(begins, 2u);
    EXPECT_EQ(aborts, 1u);
    EXPECT_EQ(commits, 1u);
    EXPECT_EQ(bridges, 1u);
    ASSERT_NE(gQueue.jobs[0].bridge, nullptr);
    ASSERT_GE(publishedWords.size(), 3u);
    EXPECT_EQ(publishedWords[0], tegra_host1x_op_setclass(TEGRA_HOST1X_CLASS_HOST1X, 0x4e, 5));
    EXPECT_EQ(publishedWords[1], 0x1000001u);
    EXPECT_EQ(publishedWords[2], 170u);
}

// A writer promise on what the job reads (its job not submitted yet) is acquired by the GPU-to-host1x bridge, as a pending
// GM20B producer is: no CPU sleep for it, and VIC's own wait is on the bridge's syncpoint.
TEST_F(SwitchVICJobsTest, AWriterPromiseIsAcquiredByTheBridge)
{
    promiseTokens = {{7, 0, SWITCH_GPU_ENGINE_PROMISE, 2052}};
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 1u);
    EXPECT_EQ(commits, 1u);
    ASSERT_NE(gQueue.jobs[0].bridge, nullptr);
    ASSERT_EQ(gQueue.jobs[0].bridge->tokens.size(), 1u);
    EXPECT_EQ(gQueue.jobs[0].bridge->tokens[0].engine, uint32_t(SWITCH_GPU_ENGINE_PROMISE));
    ASSERT_GE(publishedWords.size(), 3u);
    EXPECT_EQ(publishedWords[2], 170u);
}

TEST_F(SwitchVICJobsTest, ABatchIsGatheredFromWhereItWasWrittenWithItsLastJobsFence)
{
    ASSERT_EQ(submit(3), 0);
    EXPECT_EQ(submits, 1u);
    EXPECT_EQ(submittedSyncpt, gSyncpt);
    EXPECT_EQ(submittedThreshold, static_cast<uint32_t>(nextTestSequence + 3));
    EXPECT_EQ(publishedWords.size(), 3u * (2 + 3));
}

// A cancelled producer's queued job renders its background alone (NVJPG's cancelled re-pack): slot 0 goes off in that
// job's staged configuration, cleaned for VIC, and no other job's changes
TEST_F(SwitchVICJobsTest, AQueuedJobOfACancelledProducerRendersItsBackgroundAlone)
{
    for (auto &job : jobs)
        TEGRA_VIC_SET(job.config, TEGRA_VIC_SLOTS, SLOT_ENABLE, 1);
    const SwitchVICOwnership ownership = {uses, 1, nullptr, 0, nullptr, 0};
    uint32_t first = 0, second = 0;
    ASSERT_EQ(switch_vic_submit_checked(jobs, 1, nullptr, ownership, nullptr, nullptr, &first), 0);
    ASSERT_EQ(switch_vic_submit_checked(jobs + 1, 1, nullptr, ownership, nullptr, nullptr, &second), 0);
    const auto enabled = [&](uint32_t fence) {
        for (uint32_t i = 0; i < gQueue.count; ++i) {
            const uint32_t slot = (gQueue.head + i) % SwitchVICQueue::kSlots;
            if (static_cast<uint32_t>(gQueue.jobs[slot].fence) == fence)
                return TEGRA_VIC_GET(configurations + uint64_t(slot) * kSwitchVICConfigStride, TEGRA_VIC_SLOTS,
                                     SLOT_ENABLE);
        }
        return uint64_t(~0ull);
    };
    ASSERT_EQ(enabled(second), 1u);
    EXPECT_TRUE(switch_vic_job_background(second));
    EXPECT_EQ(enabled(second), 0u) << "the cancelled producer's job writes none of its source";
    EXPECT_EQ(enabled(first), 1u) << "another job keeps its source";
    EXPECT_FALSE(switch_vic_job_background(second + 7)) << "no job of that fence";
}

TEST_F(SwitchVICJobsTest, NoArenaRoomSleepsOutsideTheQueueAndOwnershipLocks)
{
    arenaShort = 1;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(arenaWaits, 1u);
    EXPECT_EQ(begins, 2u);
    EXPECT_EQ(aborts, 1u);
    EXPECT_EQ(commits, 1u);
    EXPECT_EQ(submits, 1u);
}

TEST_F(SwitchVICJobsTest, ExecutedGpuWriterStillBridgesUntilItsPixelsAreExternallyVisible)
{
    gpu();
    ASSERT_EQ(switch_gpu_backing_token_status(&sourceTokens[0]), 1);
    ASSERT_EQ(switch_gpu_backing_token_external_status(&sourceTokens[0]), 0);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 1u);
    EXPECT_EQ(commits, 1u);
}

TEST_F(SwitchVICJobsTest, PendingNvdecUsesFullWidthWaitWithoutGpuBridge)
{
    sourceTokens = {{0x181234567ULL, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 0u);
    EXPECT_EQ(begins, 1u);
    EXPECT_EQ(publishedWords[1], 0x81234567u);
    EXPECT_EQ(publishedWords[2], 162u);
}

// A decoder's syncpoint passes its jobs in order, so a hundred of them are one wait on the newest, and the arena holds
// only the words written.
TEST_F(SwitchVICJobsTest, ManyPicturesOfOneDecoderAreOneWaitOnTheNewest)
{
    for (uint64_t value = 100; value >= 1; --value)
        sourceTokens.push_back({0x100000000ULL + value, 1, SWITCH_GPU_ENGINE_NVDEC, 162});
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(publishedWords.size(), SWITCH_HOST1X_WAIT_WORDS + 2u + 3u);
    EXPECT_EQ(reservedCapacity, publishedWords.size());
    EXPECT_EQ(publishedWords[1], 100u);
    EXPECT_EQ(publishedWords[2], 162u);
    ASSERT_EQ(fences.size(), 2u) << "the job's fence and the newest picture's";
    EXPECT_EQ(fences[1]->threshold, 100u);
}

TEST_F(SwitchVICJobsTest, AJobWaitsOnEachOtherEnginesNewestJobAndNeverOnItsOwn)
{
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token own = {gQueue.submitted, switch_vic_result_state.generation, SWITCH_GPU_ENGINE_VIC,
                                          gSyncpt};
    sourceTokens = {own,
                    {40, 1, SWITCH_GPU_ENGINE_NVDEC, 162},
                    {7, 1, SWITCH_GPU_ENGINE_NVENC, 163},
                    {41, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(publishedWords.size(), 2 * SWITCH_HOST1X_WAIT_WORDS + 2u + 3u);
    EXPECT_EQ(reservedCapacity, publishedWords.size());
    EXPECT_EQ((std::vector<uint32_t>{publishedWords[1], publishedWords[2], publishedWords[4], publishedWords[5]}),
              (std::vector<uint32_t>{41, 162, 7, 163}));
}

TEST(SwitchHost1xProducersTest, EachEngineKeepsItsNewestJobInItsOwnSlot)
{
    SwitchHost1xProducers producers;
    EXPECT_TRUE(producers.add({5, 1, SWITCH_GPU_ENGINE_VIC, 161}));
    EXPECT_TRUE(producers.add({7, 1, SWITCH_GPU_ENGINE_NVDEC, 162}));
    EXPECT_TRUE(producers.add({9, 1, SWITCH_GPU_ENGINE_NVENC, 163}));
    EXPECT_TRUE(producers.add({8, 1, SWITCH_GPU_ENGINE_NVDEC, 162}));
    EXPECT_TRUE(producers.add({4, 1, SWITCH_GPU_ENGINE_VIC, 161}));
    EXPECT_FALSE(producers.add({11, 1, SWITCH_GPU_ENGINE_GM20B, 3}));
    EXPECT_FALSE(producers.add({12, 0, SWITCH_GPU_ENGINE_PROMISE, 2052}));
    std::map<uint32_t, uint64_t> held;
    for (uint32_t i = 0; i < SwitchHost1xProducers::kMax; ++i)
        if (producers.held(i))
            held[producers.tokens[i].engine] = producers.tokens[i].value;
    EXPECT_EQ(held, (std::map<uint32_t, uint64_t>{
                        {SWITCH_GPU_ENGINE_VIC, 5}, {SWITCH_GPU_ENGINE_NVDEC, 8}, {SWITCH_GPU_ENGINE_NVENC, 9}}));
    EXPECT_EQ(producers.foreignCount(161), 2u) << "VIC's own job is ordered by its channel";
}

TEST_F(SwitchVICJobsTest, FailedNvdecInputInvalidatesTheVicChainBeforeHardwareRelease)
{
    sourceTokens = {{42, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token first = {gQueue.submitted, switch_vic_result_state.generation, SWITCH_GPU_ENGINE_VIC,
                                            gSyncpt};
    sourceTokens = {first};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token second = {gQueue.submitted, switch_vic_result_state.generation,
                                             SWITCH_GPU_ENGINE_VIC, gSyncpt};
    ASSERT_EQ(fences.size(), 3u);
    const uint32_t powerDonesBeforeCancel = powerDones;
    switch_vic_host1x_cancelled(162, 41);
    EXPECT_EQ(Results::physicalStatus(&first), -5);
    EXPECT_EQ(Results::physicalStatus(&second), -5);
    EXPECT_EQ(gQueue.count, 2u);
    EXPECT_EQ(fences.size(), 3u);
    EXPECT_EQ(powerDones, powerDonesBeforeCancel);
}

TEST_F(SwitchVICJobsTest, FailedBridgeInputInvalidatesTheRetainedOutputBeforeRelease)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_vic_result_state.generation,
                                             SWITCH_GPU_ENGINE_VIC, gSyncpt};
    const uint32_t powerDonesBeforeCancel = powerDones;
    switch_vic_host1x_cancelled(170, 0x1000000);
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(released, 0u);
    EXPECT_EQ(powerDones, powerDonesBeforeCancel);
}

TEST_F(SwitchVICJobsTest, AConsumerAdmittedAfterFailurePropagationCannotPublishAControllerProducer)
{
    sourceTokens = {{42, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_vic_result_state.generation,
                                             SWITCH_GPU_ENGINE_VIC, gSyncpt};
    switch_vic_host1x_cancelled(162, 41);
    ASSERT_EQ(Results::physicalStatus(&output), -5);
    ASSERT_EQ(Results::status(&output), 0);
    const uint32_t submittedBeforeCancel = submits, committedBeforeCancel = commits;
    sourceTokens = {output};
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(submits, submittedBeforeCancel);
    EXPECT_EQ(commits, committedBeforeCancel);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(fences.size(), 2u);
}

TEST_F(SwitchVICJobsTest, FailedOriginalGpuInputIsPublishedBeforeTheBridgeHardwarePointMoves)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_vic_result_state.generation,
                                             SWITCH_GPU_ENGINE_VIC, gSyncpt};
    producerPhysical[{SWITCH_GPU_ENGINE_GM20B, sourceTokens[0].value}] = -5;
    EXPECT_TRUE(switch_vic_host1x_cancelled(0, 0));
    EXPECT_FALSE(switch_vic_host1x_cancelled(0, 0));
    EXPECT_EQ(Results::physicalStatus(&output), -5);
    EXPECT_EQ(Results::status(&output), 0);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(released, 0u);
    EXPECT_TRUE(bridgePhysicalAtRelease.empty());
}

TEST_F(SwitchVICJobsTest, PhysicalPublicationPrecedesReleasingTheBridgeSlot)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    bridged(0, 0);
    EXPECT_TRUE(bridgePhysicalAtRelease.empty());
    interrupt(0);
    EXPECT_EQ(bridgePhysicalAtRelease, std::vector<int>{1});
    EXPECT_EQ(released, 1u);
    EXPECT_EQ(gQueue.count, 0u);
}

TEST_F(SwitchVICJobsTest, CompletedOrUnrelatedInputsKeepTheirPendingOutput)
{
    sourceTokens = {{42, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(), 0);
    const switch_gpu_backing_token output = {gQueue.submitted, switch_vic_result_state.generation,
                                             SWITCH_GPU_ENGINE_VIC, gSyncpt};
    switch_vic_host1x_cancelled(163, 0);
    switch_vic_host1x_cancelled(162, 42);
    EXPECT_EQ(Results::physicalStatus(&output), 0);
    EXPECT_EQ(gQueue.count, 1u);
}

TEST_F(SwitchVICJobsTest, MoreThanInlineDependenciesGrowAndPublishWithoutCpuProducerWait)
{
    gpu(65);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(begins, 3u);
    EXPECT_EQ(aborts, 2u);
    EXPECT_EQ(commits, 1u);
    ASSERT_NE(gQueue.jobs[0].bridge, nullptr);
    EXPECT_EQ(gQueue.jobs[0].bridge->tokens.size(), 65u);
}

TEST_F(SwitchVICJobsTest, TooManyDependenciesRefuseBeforeHardwarePublication)
{
    gpu(SWITCH_GPU_BRIDGE_MAX_TOKENS + 1);
    EXPECT_EQ(submit(), -28);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(bridges, 0u);
}

TEST_F(SwitchVICJobsTest, ChangedGenerationAfterBridgeSubmissionRefusesStaleRepresentation)
{
    gpu();
    volatile uint64_t generation = 1;
    changeGeneration = &generation;
    const switch_gpu_backing_guard guard = {uses[0].backing, &generation, 1};
    EXPECT_EQ(submit(1, &guard), SWITCH_GPU_BACKING_STALE);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(commits, 0u);
    EXPECT_EQ(released, 1u);
}

TEST_F(SwitchVICJobsTest, NewProducerDuringBridgeSetupRequiresReplacement)
{
    gpu();
    changeProducer = true;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(bridges, 2u);
    EXPECT_EQ(released, 1u);
    EXPECT_EQ(begins, 3u);
    EXPECT_EQ(gQueue.jobs[0].bridge->tokens[0].value, 11u);
}

TEST_F(SwitchVICJobsTest, BridgeRoomWaitRunsWithoutBackingOrQueueLocks)
{
    gpu();
    busyOnce = true;
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(roomWaits, 1u);
    EXPECT_EQ(commits, 1u);
}

TEST_F(SwitchVICJobsTest, BridgeAndTokenFailuresUnwindBeforePublication)
{
    gpu(2);
    retainError = -5;
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(bridges, 0u);
    retainError = 0;
    bridgeError = -19;
    EXPECT_EQ(submit(), -19);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(retained, 0u);
}

TEST_F(SwitchVICJobsTest, FailedHostSubmissionDropsBridgeAndAbortsOwnership)
{
    gpu();
    submitError = -5;
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(released, 1u);
    EXPECT_EQ(commits, 0u);
    EXPECT_EQ(gQueue.count, 0u);
}

TEST_F(SwitchVICJobsTest, BatchRetainsBridgeThroughItsFinalCompletion)
{
    gpu();
    ASSERT_EQ(submit(3), 0);
    EXPECT_EQ(gQueue.count, 3u);
    EXPECT_EQ(gQueue.jobs[0].bridge, nullptr);
    EXPECT_EQ(gQueue.jobs[1].bridge, nullptr);
    EXPECT_NE(gQueue.jobs[2].bridge, nullptr);
}

TEST_F(SwitchVICJobsTest, FailedProducerDoesNotPublishConsumer)
{
    gpu();
    statusError = -125;
    EXPECT_EQ(submit(), -125);
    EXPECT_EQ(submits, 0u);
    EXPECT_EQ(commits, 0u);
}
}  // namespace

TEST_F(SwitchVICJobsTest, AJobRetiresFromItsFenceOnTheWorkLoopWithNoThread)
{
    jobs[0].pixels = 8000;
    int heard = 1;
    const auto record = [](void *context, int status) {
        *static_cast<int *>(context) = status;
    };
    ASSERT_EQ(submit(1, nullptr, record, &heard), 0);
    ASSERT_EQ(fences.size(), 1u);
    EXPECT_EQ(fences[0]->syncpt, 161u);
    EXPECT_EQ(fences[0]->threshold, static_cast<uint32_t>(gQueue.submitted));
    EXPECT_EQ(fenceBounds[0], 2000000u + 1000u);
    EXPECT_TRUE(notifications.empty());
    EXPECT_EQ(heard, 1);
    const uint64_t fence = gQueue.submitted;
    interrupt(0);
    EXPECT_EQ(heard, 0);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(gQueue.completed, fence);
    EXPECT_EQ(waitSequence(fence), 0);
}

// A job whose stream waited for an NVDEC picture whose decode was then cancelled ran on memory NVDEC never wrote: the
// decode is recorded failed before NVDEC's syncpoint is released, and the job ends with that failure, its completion
// and its own hardware outcome both, so neither its frame nor a consumer on VIC's syncpoint takes the picture as good.
TEST_F(SwitchVICJobsTest, AJobThatRanOnACancelledDecodesPictureEndsWithTheDecodesFailure)
{
    const switch_gpu_backing_token decode = {0x181234567ULL, 1, SWITCH_GPU_ENGINE_NVDEC, 162};
    sourceTokens = {decode, {decode.value - 1, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    int heard = 1;
    const auto record = [](void *context, int status) {
        *static_cast<int *>(context) = status;
    };
    ASSERT_EQ(submit(1, nullptr, record, &heard), 0);
    const uint64_t placed = gQueue.submitted;
    const switch_gpu_backing_token token = {placed, switch_vic_result_state.generation, SWITCH_GPU_ENGINE_VIC, gSyncpt};
    ASSERT_EQ(fences.size(), 2u) << "the job's fence and the newest decode's";
    EXPECT_EQ(fences[1]->syncpt, 162u);
    EXPECT_EQ(fences[1]->threshold, 0x81234567u);
    producerPhysical[{SWITCH_GPU_ENGINE_NVDEC, decode.value}] = -5;
    interrupt(1);
    hardware = static_cast<uint32_t>(placed);
    EXPECT_EQ(switch_vic_token_filter_status(&token), 0) << "a host1x filter waiter sees the decode's failure";
    interrupt(0);
    EXPECT_EQ(heard, -5);
    EXPECT_EQ(Results::physicalStatus(&token), -5);
    EXPECT_EQ(waitSequence(placed), -5);

    sourceTokens = {{decode.value + 1, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    ASSERT_EQ(submit(1, nullptr, record, &heard), 0);
    interrupt(3);
    interrupt(2);
    EXPECT_EQ(heard, 0) << "a later decode that ran is not this job's failure";
}

// A job behind a stalled decode is held up upstream, not stalled: its bound, and that of the job queued behind it,
// starts only once the decode's fence comes in (here NVDEC's cancellation releasing it), so NVDEC's own bound decides
// and VIC is never reset for it. The jobs then run and fail with the decode's failure, and the one behind runs.
TEST_F(SwitchVICJobsTest, AnUpstreamStallNeverResetsVic)
{
    const switch_gpu_backing_token decode = {0x181234567ULL, 1, SWITCH_GPU_ENGINE_NVDEC, 162};
    sourceTokens = {decode};
    int placed = 1, behind = 1;
    const auto record = [](void *context, int status) {
        *static_cast<int *>(context) = status;
    };
    ASSERT_EQ(submit(1, nullptr, record, &placed), 0);
    sourceTokens.clear();
    ASSERT_EQ(submit(1, nullptr, record, &behind), 0);
    ASSERT_EQ(fences.size(), 3u);
    EXPECT_EQ(fenceBounds, (std::vector<uint32_t>{0, 0, 0})) << "no bound runs while the decode has not come in";
    EXPECT_TRUE(watchedBounds.empty());
    producerPhysical[{SWITCH_GPU_ENGINE_NVDEC, decode.value}] = -5;
    interrupt(1);
    EXPECT_EQ(watchedBounds.size(), 2u) << "both bounds start with the decode's released fence";
    hardware = static_cast<uint32_t>(gQueue.submitted);
    reachedInterrupts();
    EXPECT_EQ(placed, -5);
    EXPECT_EQ(behind, 0);
    EXPECT_EQ(gCancel->entered, 0u);
    EXPECT_TRUE(engineSteps.empty());
    EXPECT_EQ(gQueue.count, 0u);
}

// The same job whose decode came in and which then stops making progress is VIC's own stall: its bound runs from the
// decode's fence, and when it passes VIC is reset and the job fails.
TEST_F(SwitchVICJobsTest, AStallAfterTheInputsCameInStillResetsVic)
{
    sourceTokens = {{0x181234567ULL, 1, SWITCH_GPU_ENGINE_NVDEC, 162}};
    int heard = 1;
    ASSERT_EQ(submit(
                  1, nullptr,
                  [](void *context, int status) {
                      *static_cast<int *>(context) = status;
                  },
                  &heard),
              0);
    interrupt(1);
    ASSERT_EQ(watchedBounds.size(), 1u);
    outlived(0);
    EXPECT_EQ(heard, -5);
    runCancellation();
    EXPECT_EQ(engineSteps.front(), "teardown");
    EXPECT_NE(std::find(engineSteps.begin(), engineSteps.end(), "reset"), engineSteps.end());
}

// The bound times VIC alone: it starts when the GPU producer is done (D8), whichever of the two finishes first.
TEST_F(SwitchVICJobsTest, ABridgedJobEndsWhenItsFenceAndItsBridgeHaveBothFinishedInEitherOrder)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    ASSERT_EQ(fences.size(), 1u);
    EXPECT_EQ(fenceBounds[0], 0u);
    ASSERT_EQ(notifications.size(), 1u);
    interrupt(0);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(released, 0u);
    bridged(0, 0);
    EXPECT_EQ(watchedBounds, std::vector<uint32_t>{2000000u + 2000000u});
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(released, 1u);

    sourceTokens.clear();
    gpu();
    ASSERT_EQ(submit(), 0);
    bridged(1, 0);
    EXPECT_EQ(gQueue.count, 1u);
    interrupt(1);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(waitSequence(gQueue.completed), 0);
}

TEST_F(SwitchVICJobsTest, CompletedHardwareWithFailedProducerRetiresOnlyItsOwnJob)
{
    gpu();
    ASSERT_EQ(submit(), 0);
    const uint64_t failed = gQueue.submitted;
    bridged(0, -5);
    interrupt(0);
    EXPECT_EQ(waitSequence(failed), -5);
    sourceTokens.clear();
    ASSERT_EQ(submit(), 0);
    const uint64_t independent = gQueue.submitted;
    interrupt(1);
    EXPECT_EQ(waitSequence(independent), 0);
    EXPECT_EQ(waitSequence(failed), -5);
}

TEST_F(SwitchVICJobsTest, ABatchRetiresWholeOnItsLastJobsFence)
{
    jobs[0].pixels = jobs[1].pixels = jobs[2].pixels = 0;
    int heard = 1;
    ASSERT_EQ(submit(
                  3, nullptr,
                  [](void *context, int status) {
                      *static_cast<int *>(context) = status;
                  },
                  &heard),
              0);
    ASSERT_EQ(fences.size(), 1u);
    EXPECT_EQ(fences[0]->threshold, static_cast<uint32_t>(gQueue.submitted));
    EXPECT_EQ(fenceBounds[0], 3u * 2000000u);
    interrupt(0);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(heard, 0);
}

// The semantic outcome comes from the events' retirement after the physical result is published; the job ends there.
TEST_F(SwitchVICJobsTest, AJobWithASemanticBatchEndsOnItsSemanticCompletion)
{
    preparedBatch = reinterpret_cast<switch_gpu_event_waits *>(uintptr_t(0x50));
    int heard = 1;
    ASSERT_EQ(submit(
                  1, nullptr,
                  [](void *context, int status) {
                      *static_cast<int *>(context) = status;
                  },
                  &heard),
              0);
    const uint64_t fence = gQueue.submitted;
    interrupt(0);
    EXPECT_EQ(gQueue.count, 1u);
    EXPECT_EQ(heard, 1);
    const uint32_t slot = gQueue.head;
    semanticRetired(slot, reinterpret_cast<switch_gpu_event_waits *>(uintptr_t(0x60)));
    EXPECT_EQ(gQueue.count, 1u);
    semanticResult = -125;
    semanticRetired(slot, preparedBatch);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(heard, -125);
    EXPECT_EQ(waitSequence(fence), -125);
}

// The display's host1x filter waiter, with the syncpoint at the job's fence and the work loop not yet run: certain
// only once nothing but the fence is left (no bridge out, no semantic wait), and only for a job that did not fail.
// The display's host1x filter waiter, the work loop not yet run: certain only with the job's syncpoint at its fence,
// its bridge done, nothing failed and its events batch settled.
TEST_F(SwitchVICJobsTest, TheFilterStatusIsCertainOnlyOnceTheSyncpointIsAtTheFenceWithNothingElseLeft)
{
    const auto lastToken = [] {
        return switch_gpu_backing_token{gQueue.submitted, 1, SWITCH_GPU_ENGINE_VIC, gSyncpt};
    };
    ASSERT_EQ(submit(), 0);
    auto plain = lastToken();
    EXPECT_EQ(switch_vic_token_filter_status(&plain), 0) << "its syncpoint short of its fence";
    hardware = static_cast<uint32_t>(plain.value);
    EXPECT_EQ(switch_vic_token_filter_status(&plain), 1);
    auto other = plain;
    other.queue = gSyncpt + 1;
    EXPECT_EQ(switch_vic_token_filter_status(&other), 0);
    interrupt(0);
    EXPECT_EQ(switch_vic_token_filter_status(&plain), 0) << "retired: its slot is no longer the job's";

    gpu();
    ASSERT_EQ(submit(), 0);
    auto bridgedJob = lastToken();
    hardware = static_cast<uint32_t>(bridgedJob.value);
    EXPECT_EQ(switch_vic_token_filter_status(&bridgedJob), 0) << "its GPU producer's bridge still out";
    bridged(0, 0);
    EXPECT_EQ(switch_vic_token_filter_status(&bridgedJob), 1);
    interrupt(1);

    ASSERT_EQ(submit(), 0);
    auto failedJob = lastToken();
    hardware = static_cast<uint32_t>(failedJob.value);
    bridged(1, -5);
    EXPECT_EQ(switch_vic_token_filter_status(&failedJob), 0);
    interrupt(2);

    sourceTokens.clear();
    preparedBatch = reinterpret_cast<switch_gpu_event_waits *>(uintptr_t(0x50));
    batchSettled = 0;
    ASSERT_EQ(submit(), 0);
    auto semantic = lastToken();
    hardware = static_cast<uint32_t>(semantic.value);
    EXPECT_EQ(switch_vic_token_filter_status(&semantic), 0) << "its semantic wait still out";
    batchSettled = 1;
    EXPECT_EQ(switch_vic_token_filter_status(&semantic), 1);
    const uint32_t slot = gQueue.head;
    interrupt(3);
    semanticRetired(slot, preparedBatch);
}

TEST_F(SwitchVICJobsTest, JobsRetireAndCompleteInSubmissionOrder)
{
    std::vector<int> order;
    const auto record = [](void *context, int) {
        auto *pair = static_cast<std::pair<std::vector<int> *, int> *>(context);
        pair->first->push_back(pair->second);
    };
    std::pair<std::vector<int> *, int> first{&order, 1}, second{&order, 2};
    gpu();
    ASSERT_EQ(submit(1, nullptr, record, &first), 0);
    sourceTokens.clear();
    ASSERT_EQ(submit(1, nullptr, record, &second), 0);
    interrupt(0);
    interrupt(1);
    EXPECT_TRUE(order.empty());
    EXPECT_EQ(gQueue.count, 2u);
    bridged(0, 0);
    EXPECT_EQ(order, (std::vector<int>{1, 2}));
    EXPECT_EQ(gQueue.count, 0u);
}

// A job past its bound fails its frame, never a panic: the batch behind it fails too (its completion hears the
// failure, so the display does not show that frame), the channel is torn down and restarted around the engine's
// reset, their fences are released, and the next frame's job runs on the renumbered queue.
TEST_F(SwitchVICJobsTest, AStalledFrameIsCancelledAndTheNextFrameRuns)
{
    const auto heard = [](void *context, int status) {
        *static_cast<int *>(context) = status;
    };
    int stalledFrame = 1, behindFrame = 1, nextFrame = 1;
    ASSERT_EQ(submit(1, nullptr, heard, &stalledFrame), 0);
    const uint64_t stalled = gQueue.submitted;
    ASSERT_EQ(submit(2, nullptr, heard, &behindFrame), 0);
    const uint64_t behind = gQueue.submitted;
    outlived(0);
    EXPECT_EQ(stalledFrame, -5);
    EXPECT_EQ(waitSequence(stalled), -5);
    EXPECT_EQ(gQueue.count, 2u);
    EXPECT_THROW(submit(), std::runtime_error) << "new jobs wait for the cancellation";
    IOLockUnlock(gLock);
    runCancellation();
    EXPECT_EQ(engineSteps, (std::vector<std::string>{"teardown", "reset", "release " + std::to_string(uint32_t(behind)),
                                                     "restart", "boot"}))
        << "one release through the cancelled batch's last job";
    EXPECT_EQ(behindFrame, 1) << "the cancelled batch ends on its released fence";
    reachedInterrupts();
    EXPECT_EQ(behindFrame, -5);
    EXPECT_EQ(waitSequence(behind), -5);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_FALSE(gCancelling);
    ASSERT_EQ(switch_test_log().size(), 1u);
    EXPECT_NE(switch_test_log()[0].find("TegraVIC: job fence " + std::to_string(stalled) + " not reached"),
              std::string::npos);
    EXPECT_NE(switch_test_log()[0].find("engine reset: running again"), std::string::npos);
    ASSERT_EQ(submit(1, nullptr, heard, &nextFrame), 0);
    EXPECT_EQ(gQueue.submitted, behind + 3) << "after the proof's two increments";
    hardware = static_cast<uint32_t>(gQueue.submitted);
    reachedInterrupts();
    EXPECT_EQ(nextFrame, 0);
    EXPECT_EQ(gQueue.count, 0u);
}

// VIC's falcon raises an error and parks (TRM 15.4.1.4): its line starts the cancellation at once, before any bound,
// and the job in flight fails with the firmware's reason in the cancellation's one line. A second error while it is
// under way joins it.
TEST_F(SwitchVICJobsTest, AFalconErrorCancelsTheJobInFlightAtOnceWithItsReason)
{
    const auto heard = [](void *context, int status) {
        *static_cast<int *>(context) = status;
    };
    int frame = 1;
    ASSERT_EQ(submit(1, nullptr, heard, &frame), 0);
    const uint64_t fence = gQueue.submitted;
    falconError = "falcon error interrupt: MAILBOX0 0x3 (MSDECOS_ERROR_INVALID_METHOD) MAILBOX1 0x55";
    EXPECT_TRUE(switch_vic_jobs_falcon_failed());
    EXPECT_FALSE(switch_vic_jobs_falcon_failed()) << "one cancellation at a time";
    EXPECT_THROW(submit(), std::runtime_error) << "new jobs wait for the cancellation";
    IOLockUnlock(gLock);
    runCancellation();
    falconError.clear();
    EXPECT_EQ(engineSteps, (std::vector<std::string>{"teardown", "reset", "release " + std::to_string(uint32_t(fence)),
                                                     "restart", "boot"}));
    reachedInterrupts();
    EXPECT_EQ(frame, -5);
    EXPECT_EQ(gQueue.count, 0u);
    ASSERT_EQ(switch_test_log().size(), 1u);
    EXPECT_NE(switch_test_log()[0].find("TegraVIC: job fence " + std::to_string(fence) +
                                        " falcon error interrupt: MAILBOX0 0x3 (MSDECOS_ERROR_INVALID_METHOD)"),
              std::string::npos)
        << switch_test_log()[0];
    EXPECT_NE(switch_test_log()[0].find("engine reset: running again"), std::string::npos);
}

// The idle gate of TegraVIC.cpp on this queue: its power-on boots the engine (the proof moves the syncpoint by two)
// and rebases the queue, or fails when the engine does not boot.
const SwitchEngineGateOps kGateOps = {
    "TegraVIC",
    nullptr,
    [](void *) -> int {
        engineSteps.emplace_back("power on");
        if (engineBoots)
            hardware += 2;
        switch_vic_jobs_resume(engineBoots, hardware);
        return engineBoots ? 0 : -19;
    },
    [](void *, bool drain) -> int {
        return switch_vic_jobs_park(drain) ? SWITCH_ENGINE_GATE_OFF : SWITCH_ENGINE_GATE_BUSY;
    },
};

static void heardStatus(void *context, int status)
{
    *static_cast<int *>(context) = status;
}

// An engine the cancellation's reset does not bring back is parked, and handed to the idle gate once the cancelled job
// has ended (switch_vic_power_lost): each later job runs the normal power-on, and the first whose power-on boots the
// engine runs on the rebased queue.
TEST_F(SwitchVICJobsTest, AnEngineTheResetDoesNotBringBackIsPoweredOnByALaterJob)
{
    SwitchEngineGate<TestGatePlatform> gate;
    ASSERT_TRUE(gate.start(kGateOps));
    testGate = &gate;
    ASSERT_EQ(submit(), 0);
    engineBoots = false;
    outlived(0);
    EXPECT_FALSE(switch_vic_jobs_park(false)) << "the idle gate leaves a cancelling engine powered";
    runCancellation();
    EXPECT_EQ(engineSteps.back(), "lost");
    ASSERT_EQ(switch_test_log().size(), 1u);
    EXPECT_NE(switch_test_log()[0].find("it did not come back, the next job powers it on again: falcon did not answer"),
              std::string::npos);
    EXPECT_FALSE(gate.powered());
    EXPECT_EQ(submit(), -19);
    EXPECT_EQ(engineSteps.back(), "power on") << "the next job tried the engine";
    engineSteps.clear();
    EXPECT_EQ(submit(), -19);
    ASSERT_FALSE(engineSteps.empty());
    EXPECT_EQ(engineSteps.back(), "power on") << "the job after it runs the power-on again, with no wait";
    engineBoots = true;
    const uint32_t proven = hardware + 2;
    int frame = 1;
    ASSERT_EQ(submit(1, nullptr, heardStatus, &frame), 0);
    EXPECT_EQ(engineSteps.back(), "power on");
    EXPECT_TRUE(gate.powered());
    EXPECT_EQ(static_cast<uint32_t>(gQueue.submitted), proven + 1) << "the queue rebased on the power-on's proof";
    testGate = nullptr;
    hardware = static_cast<uint32_t>(gQueue.submitted);
    reachedInterrupts();
    EXPECT_EQ(frame, 0);
    EXPECT_EQ(gQueue.count, 0u);
}

// A job that arrives while a cancelled job has not ended finds the gate still holding the parked engine: no power-on
// rebases a queue that still holds jobs. Once the last cancelled job ends, the gate is told and the next job powers the
// engine on.
TEST_F(SwitchVICJobsTest, AWedgedEngineIsHandedToTheGateOnlyOnceItsCancelledJobsHaveEnded)
{
    SwitchEngineGate<TestGatePlatform> gate;
    ASSERT_TRUE(gate.start(kGateOps));
    testGate = &gate;
    ASSERT_EQ(submit(), 0);
    ASSERT_EQ(submit(), 0);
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
    int frame = 1;
    ASSERT_EQ(submit(1, nullptr, heardStatus, &frame), 0);
    EXPECT_EQ(engineSteps.back(), "power on");
    testGate = nullptr;
    hardware = static_cast<uint32_t>(gQueue.submitted);
    reachedInterrupts();
    EXPECT_EQ(frame, 0);
    EXPECT_EQ(gQueue.count, 0u);
}

// After an idle power-off (SwitchEngineGate expire), the next job powers VIC on: the power-on's proof moves the
// syncpoint by two, the queue rebases on it, and the job runs on the next fence.
TEST_F(SwitchVICJobsTest, AnIdleGatedEngineIsPoweredOnByTheNextJob)
{
    SwitchEngineGate<TestGatePlatform> gate;
    const SwitchEngineGateOps ops = {
        "TegraVIC",
        nullptr,
        [](void *) -> int {
            hardware += 2;
            switch_vic_jobs_resume(true, hardware);
            return 0;
        },
        [](void *, bool drain) -> int {
            return switch_vic_jobs_park(drain) ? SWITCH_ENGINE_GATE_OFF : SWITCH_ENGINE_GATE_BUSY;
        },
    };
    ASSERT_TRUE(gate.start(ops));
    testGate = &gate;
    gate.expire();
    EXPECT_FALSE(gate.powered());
    EXPECT_TRUE(gSuspended);
    const uint64_t base = gQueue.submitted;
    int frame = 1;
    EXPECT_EQ(submit(
                  1, nullptr,
                  [](void *context, int status) {
                      *static_cast<int *>(context) = status;
                  },
                  &frame),
              0);
    testGate = nullptr;
    EXPECT_TRUE(gate.powered());
    EXPECT_FALSE(gSuspended);
    EXPECT_EQ(gQueue.submitted, base + 3);
    hardware = static_cast<uint32_t>(gQueue.submitted);
    reachedInterrupts();
    EXPECT_EQ(frame, 0);
    EXPECT_EQ(gQueue.count, 0u);
}

// A submission records its output as a write, or VIC refuses it: an unrecorded write would leave the GPU's L2 lines of the
// allocation valid for its next reader.
TEST_F(SwitchVICJobsTest, ASubmissionWithoutAWriteUseIsRefused)
{
    switch_gpu_backing_use readOnly[1] = {{uses[0].backing, SWITCH_GPU_BACKING_READ, 0}};
    EXPECT_EQ(
        switch_vic_submit_checked(jobs, 1, nullptr, {nullptr, 0, nullptr, 0, nullptr, 0}, nullptr, nullptr, nullptr),
        -22);
    EXPECT_EQ(
        switch_vic_submit_checked(jobs, 1, nullptr, {readOnly, 1, nullptr, 0, nullptr, 0}, nullptr, nullptr, nullptr),
        -22);
    EXPECT_EQ(gQueue.submitted, gQueue.completed);
}

// Idle power gating (TegraVIC.cpp, SwitchEngineGate.h): a submission holds the powered engine for the whole call, an
// idle power-off parks only an empty queue, and the power-on's proof stream moves the syncpoint the queue rebases on.
TEST_F(SwitchVICJobsTest, EverySubmissionHoldsThePowerOnceAndReleasesIt)
{
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(powerUses, 1u);
    EXPECT_EQ(powerDones, 1u);
    submitError = -5;
    EXPECT_EQ(submit(), -5);
    EXPECT_EQ(powerUses, 2u);
    EXPECT_EQ(powerDones, 2u);
    submitError = 0;
    powerError = -19;
    const uint32_t before = submits;
    EXPECT_EQ(submit(), -19);
    EXPECT_EQ(submits, before);
    EXPECT_EQ(powerDones, 2u);
}

TEST_F(SwitchVICJobsTest, AnIdlePowerOffParksOnlyAnEmptyQueue)
{
    ASSERT_EQ(submit(), 0);
    EXPECT_FALSE(switch_vic_jobs_park(false));
    EXPECT_FALSE(gSuspended);
    interrupt(0);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_TRUE(switch_vic_jobs_park(false));
    EXPECT_TRUE(gSuspended);
}

TEST_F(SwitchVICJobsTest, AParkedQueueHoldsTheNextSubmissionUntilAResumeRebasesIt)
{
    ASSERT_TRUE(switch_vic_jobs_park(false));
    EXPECT_THROW(submit(), std::runtime_error) << "the submission sleeps until resume";
    IOLockUnlock(gLock);
    const uint64_t base = gQueue.submitted;
    switch_vic_jobs_resume(true, static_cast<uint32_t>(base) + 2);
    EXPECT_FALSE(gSuspended);
    ASSERT_EQ(submit(), 0);
    EXPECT_EQ(gQueue.submitted, base + 3);
    EXPECT_EQ(powerUses, powerDones);
}

TEST_F(SwitchVICJobsTest, AFailedBridgeBetweenPassesRefusesSubmissionBeforeHardwarePublication)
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

TEST_F(SwitchVICJobsTest, StagedSubmitUsesReservedConfigSlotDirectlyAndReleasesOnRetire)
{
    uint8_t slot = 0xff;
    uint8_t *va = nullptr;
    ASSERT_TRUE(switch_vic_config_reserve(1, &slot, &va));
    ASSERT_EQ(slot, 0u);
    ASSERT_EQ(va, configurations);
    memset(va, 0x5a, TEGRA_VIC_CONFIG_BYTES);

    SwitchVICStagedJob staged = {};
    staged.slot = slot;
    staged.methods.count = 1;
    staged.methods.method[0] = TEGRA_VIC_M_SET_CONFIG_STRUCT_OFFSET;
    staged.methods.pixels = 1280u * 720u;

    const SwitchVICOwnership ownership = {uses, 1, nullptr, 0, nullptr, 0};
    ASSERT_EQ(switch_vic_submit_staged(&staged, 1, nullptr, ownership, nullptr, nullptr, nullptr), 0);
    EXPECT_EQ(gConfigBusy, 1u);
    EXPECT_EQ(configurations[0], 0x5a);
    ASSERT_EQ(publishedWords.size(), 5u);
    EXPECT_EQ(publishedWords[3], static_cast<uint32_t>(gConfigs.pa >> 8));

    interrupt(0);
    EXPECT_EQ(gQueue.count, 0u);
    EXPECT_EQ(gConfigBusy, 0u);
}

TEST_F(SwitchVICJobsTest, CompletionOffloadsToDoneWorkerWithoutTakingQueueLockOnHost1xLoop)
{
    gDoneLock = IOSimpleLockAlloc();
    gDoneDrainLock = IOLockAlloc();
    gDoneWorker = thread_call_allocate_with_options(doneWorkerRun, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                    THREAD_CALL_OPTIONS_ONCE);
    ASSERT_NE(gDoneWorker, nullptr);

    int heardStatus = 1;
    const auto heard = [](void *ctx, int status) {
        *static_cast<int *>(ctx) = status;
    };
    ASSERT_EQ(submit(1, nullptr, heard, &heardStatus), 0);

    // Pre-locking gLock proves interrupt(0) -> Retirement::ended does not touch gLock on Host1x's work loop.
    IOLockLock(gLock);
    interrupt(0);
    IOLockUnlock(gLock);
    EXPECT_EQ(heardStatus, 1);
    EXPECT_EQ(gDoneCount, 1u);
    EXPECT_EQ(gDoneWorker->entered, 1u);
    EXPECT_EQ(gQueue.count, 1u);

    gDoneWorker->entered = 0;
    gDoneWorker->fire(gDoneWorker->param, nullptr);
    EXPECT_EQ(heardStatus, 0);
    EXPECT_EQ(gDoneCount, 0u);
    EXPECT_EQ(gQueue.count, 0u);
    switch_vic_jobs_drain_completions();
}

TEST_F(SwitchVICJobsTest, SuspendParksAndReleasesSubmitterPowerUseBeforeSleeping)
{
    ASSERT_TRUE(switch_vic_jobs_park(true));
    EXPECT_TRUE(gSuspended);
    EXPECT_TRUE(gSuspending);

    const uint64_t base = gQueue.submitted;
    bool sleptOnSuspending = false;
    switch_test_on_sleep = [&](void *event) {
        ASSERT_EQ(event, &gSuspending);
        sleptOnSuspending = true;
        EXPECT_EQ(powerUses, powerDones) << "submitter must drop SwitchVICPowerUse before sleeping on suspend";
        switch_vic_jobs_unsuspend();
        switch_vic_jobs_resume(true, static_cast<uint32_t>(base) + 2);
    };

    ASSERT_EQ(submit(), 0);
    EXPECT_TRUE(sleptOnSuspending);
    EXPECT_EQ(powerUses, 2u);
    EXPECT_EQ(powerDones, 2u);
    EXPECT_EQ(gQueue.submitted, base + 3);
}

TEST_F(SwitchVICJobsTest, SubmitFailureReleasesBorrowedEventsBatchWithoutAbortOrBindingSignals)
{
    auto *fakeEvents = reinterpret_cast<SwitchVICEvents *>(0x1000);
    borrowedEventsBatch = reinterpret_cast<switch_gpu_event_waits *>(0x2000);
    submitError = -5;

    const SwitchVICOwnership ownership = {uses, 1, nullptr, 0, nullptr, 0};
    EXPECT_EQ(switch_vic_submit_checked(jobs, 1, nullptr, ownership, nullptr, nullptr, nullptr, fakeEvents), -5);
    EXPECT_EQ(waitsAborted, 0u) << "borrowed events->batch must not be aborted on submit failure";
    EXPECT_EQ(waitsReleased, 1u);
    EXPECT_EQ(eventsBinds, 0u) << "signals must not be bound before hardware submission succeeds";
    EXPECT_EQ(semanticsBinds, 0u);
}

TEST_F(SwitchVICJobsTest, ResumePublishesRebasedCompletedToSemantics)
{
    const uint64_t base = gQueue.submitted;
    ASSERT_TRUE(switch_vic_jobs_park(false));
    switch_vic_jobs_resume(true, static_cast<uint32_t>(base) + 5);
    EXPECT_EQ(lastSemanticsPhysical, base + 5);
}
