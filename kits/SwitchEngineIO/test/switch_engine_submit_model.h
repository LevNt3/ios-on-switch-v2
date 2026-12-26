// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared GPU-bridge, Host1x arena/fence, and SwitchEngineGate host model for engine queue tests
// (drivers/TegraNVDEC/test/switch_nvdec_submit_test.cpp, drivers/TegraVIC/test/switch_vic_jobs_test.cpp).
// Define SWITCH_ENGINE_SUBMIT_CHANNEL and SWITCH_ENGINE_SUBMIT_LOCAL_PHYSICAL(token) before including.
#pragma once
#include <gtest/gtest.h>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

struct switch_gpu_bridge {
    std::vector<switch_gpu_backing_token> tokens;
};

namespace {
inline int waitSequence(uint64_t sequence)
{
    return Results::waitLegacy(sequence);
}

std::vector<switch_gpu_backing_token> sourceTokens;
std::vector<int> bridgePhysicalAtRelease;
std::vector<switch_gpu_backing_token> promiseTokens;
std::vector<uint32_t> publishedWords;
uint32_t arena[SWITCH_HOST1X_ARENA_WORDS], reservedWords, submittedSyncpt, submittedThreshold;
uint32_t arenaShort, arenaWaits, cancels, reservedCapacity;
uint32_t begins, aborts, commits, retained, bridges, released, roomWaits, submits, powerUses, powerDones;
uint32_t settledStatusCalls, waitsReleased, waitsAborted, preparedBatches;
int bridgeError, bridgeFailed, submitError, retainError, statusError, powerError, semanticResult = 1, batchSettled = 1;
switch_gpu_event_waits *preparedBatch;
std::vector<switch_host1x_fence *> fences;
std::vector<uint32_t> fenceBounds, watchedBounds;
std::map<std::pair<uint32_t, uint64_t>, int> producerPhysical;  // by engine and value; absent: ran

struct Notification {
    void (*completed)(void *, int);
    void *context;
};

std::vector<Notification> notifications;
uint64_t nextTestSequence = 0;
bool transactionLocked, changeProducer, busyOnce, failBridgeAfterSubmit, semanticCapture;
volatile uint64_t *changeGeneration;

struct FakeBatch {};

uint32_t hardware;
std::vector<std::string> engineSteps;
bool enginePowered = true, engineBoots = true;
IOLock *powerLock;
std::string falconError;

struct TestGatePlatform {
    void (*fire)(void *) = nullptr;
    void *context = nullptr;
    uint32_t armed = 0;

    bool start(void (*callback)(void *), void *gate)
    {
        fire = callback;
        context = gate;
        return true;
    }

    void lock()
    {
        IOLockLock(powerLock);
    }

    void unlock()
    {
        IOLockUnlock(powerLock);
    }

    void sleep(void *)
    {
        throw std::runtime_error("the gate sleeps");
    }

    void wake(void *)
    {}

    void arm(uint32_t)
    {
        ++armed;
    }

    void cancel()
    {}

    void cancelWait()
    {}

    void stop()
    {}

    uint64_t nowUs()
    {
        return 0;
    }

    void log(const char *line)
    {
        switch_test_log().emplace_back(line);
    }
};

SwitchEngineGate<TestGatePlatform> *testGate;
}  // namespace

extern "C" {
int switch_gpu_backing_register_engine(uint32_t, const switch_gpu_backing_engine *)
{
    return 0;
}

int switch_gpu_backing_register_filter_status(uint32_t, switch_gpu_backing_filter_status)
{
    return 0;
}

int switch_gpu_backing_register_failure(uint32_t, switch_gpu_backing_failure)
{
    return 0;
}

int switch_gpu_backing_tokens_failure(const switch_gpu_backing_token *, uint32_t)
{
    return 0;
}

int switch_gpu_bridge_why(const switch_gpu_bridge *)
{
    return 0;
}

void switch_gpu_backing_completed()
{}

int switch_gpu_backing_token_status(const switch_gpu_backing_token *)
{
    return 1;
}

int switch_gpu_backing_token_external_status(const switch_gpu_backing_token *)
{
    return statusError;
}

int switch_gpu_backing_token_physical_status(const switch_gpu_backing_token *token, int external)
{
    EXPECT_EQ(external, 0);
    if (SWITCH_ENGINE_SUBMIT_LOCAL_PHYSICAL(token))
        return Results::physicalStatus(token);
    const auto at = producerPhysical.find({token->engine, token->value});
    return at == producerPhysical.end() ? 1 : at->second;
}

int switch_gpu_backing_token_retain(const switch_gpu_backing_token *)
{
    EXPECT_TRUE(transactionLocked);
    if (retainError && retained == 1)
        return retainError;
    ++retained;
    return 0;
}

void switch_gpu_backing_token_release(const switch_gpu_backing_token *)
{
    EXPECT_GT(retained, 0u);
    --retained;
}

int switch_gpu_backing_begin_checked(switch_gpu_backing_use *uses, uint32_t count,
                                     const switch_gpu_backing_guard *guards, uint32_t guardCount,
                                     const switch_gpu_backing_token *completion,
                                     switch_gpu_backing_transaction *transaction)
{
    EXPECT_TRUE(switch_test_queue_locked);
    EXPECT_FALSE(transactionLocked);
    ++begins;
    for (uint32_t i = 0; i < guardCount; ++i)
        if (*guards[i].generation != guards[i].expected)
            return SWITCH_GPU_BACKING_STALE;
    *transaction = {};
    transaction->uses = uses;
    transaction->count = count;
    transaction->locked = 1;
    transaction->completion = *completion;
    transactionLocked = true;
    return 0;
}

int switch_gpu_backing_begin(switch_gpu_backing_use *uses, uint32_t count, const switch_gpu_backing_token *completion,
                             switch_gpu_backing_transaction *transaction)
{
    return switch_gpu_backing_begin_checked(uses, count, nullptr, 0, completion, transaction);
}

int switch_gpu_backing_begin_conversion_checked(switch_gpu_backing_use *uses, uint32_t count,
                                                switch_gpu_cpu_lease *const *, uint32_t,
                                                const switch_gpu_backing_guard *guards, uint32_t guardCount,
                                                const switch_gpu_backing_token *completion,
                                                switch_gpu_backing_transaction *transaction)
{
    return switch_gpu_backing_begin_checked(uses, count, guards, guardCount, completion, transaction);
}

int switch_gpu_backing_dependencies(const switch_gpu_backing_transaction *, switch_gpu_backing_token *out,
                                    uint32_t capacity, uint32_t *needed)
{
    EXPECT_TRUE(transactionLocked);
    *needed = static_cast<uint32_t>(sourceTokens.size());
    if (capacity < *needed)
        return -28;
    std::copy(sourceTokens.begin(), sourceTokens.end(), out);
    return 0;
}

int switch_gpu_backing_promise_dependencies(switch_gpu_backing_transaction *transaction, switch_gpu_backing_token *out,
                                            uint32_t capacity, uint32_t *needed, uint32_t ownFirst, uint32_t ownEnd)
{
    EXPECT_TRUE(transactionLocked);
    EXPECT_EQ(ownFirst, ownEnd);
    transaction->promised = 1;
    const uint32_t at = *needed;
    *needed += static_cast<uint32_t>(promiseTokens.size());
    if (capacity < *needed)
        return -28;
    std::copy(promiseTokens.begin(), promiseTokens.end(), out + at);
    return 0;
}

void switch_gpu_backing_abort(switch_gpu_backing_transaction *transaction)
{
    EXPECT_TRUE(transactionLocked);
    transactionLocked = false;
    transaction->locked = 0;
    ++aborts;
}

void switch_gpu_backing_commit(switch_gpu_backing_transaction *transaction)
{
    EXPECT_TRUE(transactionLocked);
    transactionLocked = false;
    transaction->locked = 0;
    ++commits;
}

int switch_gpu_bridge_submit(const switch_gpu_backing_token *tokens, uint32_t count, switch_gpu_bridge **out)
{
    EXPECT_FALSE(transactionLocked);
    EXPECT_FALSE(switch_test_queue_locked);
    EXPECT_EQ(retained, count);
    if (busyOnce) {
        busyOnce = false;
        return -16;
    }
    if (bridgeError)
        return bridgeError;
    *out = new switch_gpu_bridge{{tokens, tokens + count}};
    ++bridges;
    if (changeGeneration) {
        __atomic_add_fetch(changeGeneration, 1, __ATOMIC_RELEASE);
        changeGeneration = nullptr;
    }
    if (changeProducer) {
        ++sourceTokens[0].value;
        changeProducer = false;
    }
    if (failBridgeAfterSubmit) {
        bridgeFailed = -5;
        sourceTokens.clear();
        failBridgeAfterSubmit = false;
    }
    return 0;
}

void switch_gpu_bridge_syncpoint(const switch_gpu_bridge *, uint32_t *id, uint32_t *threshold)
{
    *id = 170;
    *threshold = 0x1000001;
}

int switch_gpu_bridge_failed(const switch_gpu_bridge *)
{
    return bridgeFailed;
}

int switch_gpu_bridge_covers(const switch_gpu_bridge *bridge, const switch_gpu_backing_token *token)
{
    for (const auto &held : bridge->tokens)
        if (held.queue == token->queue && held.reset_generation == token->reset_generation &&
            held.value >= token->value)
            return 1;
    return 0;
}

int switch_gpu_bridge_source_failure(const switch_gpu_bridge *bridge)
{
    for (const auto &token : bridge->tokens) {
        if (token.engine != SWITCH_GPU_ENGINE_GM20B && token.engine != SWITCH_GPU_ENGINE_PROMISE)
            continue;
        const int physical = switch_gpu_backing_token_physical_status(&token, 0);
        if (physical < 0)
            return physical;
    }
    return 0;
}

int switch_gpu_bridge_status(const switch_gpu_bridge *)
{
    return 1;
}

int switch_gpu_bridge_notify(const switch_gpu_bridge *, void (*completed)(void *, int), void *context)
{
    EXPECT_FALSE(switch_test_queue_locked);
    notifications.push_back({completed, context});
    return 0;
}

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
    EXPECT_TRUE(switch_test_queue_locked);
    fence->state = SWITCH_HOST1X_FENCE_QUEUED;
    fences.push_back(fence);
    fenceBounds.push_back(boundUs);
    return 0;
}

void switch_host1x_fence_watch(switch_host1x_fence *, uint32_t boundUs)
{
    watchedBounds.push_back(boundUs);
}

void switch_gpu_bridge_release(switch_gpu_bridge **bridge)
{
    if (*bridge)
        for (const auto &job : gQueue.jobs)
            if (job.bridge == *bridge && job.outcome)
                bridgePhysicalAtRelease.push_back(job.outcome->physicalResult);
    if (*bridge) {
        EXPECT_FALSE(transactionLocked);
        EXPECT_FALSE(switch_test_queue_locked);
        delete *bridge;
        *bridge = nullptr;
        ++released;
    }
}

int switch_gpu_bridge_wait_room()
{
    EXPECT_FALSE(transactionLocked);
    EXPECT_FALSE(switch_test_queue_locked);
    ++roomWaits;
    return 0;
}

int switch_host1x_job_reserve(uint32_t channel, uint32_t capacity, uint32_t **words)
{
    EXPECT_EQ(channel, uint32_t(SWITCH_ENGINE_SUBMIT_CHANNEL));
    EXPECT_TRUE(switch_test_queue_locked);
    EXPECT_EQ(reservedWords, 0u) << "one reservation at a time";
    if (arenaShort) {
        --arenaShort;
        return TEGRA_HOST1X_EAGAIN;
    }
    reservedWords = reservedCapacity = capacity;
    *words = arena;
    return 0;
}

int switch_host1x_job_wait_room(uint32_t, uint32_t)
{
    EXPECT_FALSE(transactionLocked);
    EXPECT_FALSE(switch_test_queue_locked);
    ++arenaWaits;
    return 0;
}

void switch_host1x_job_cancel(uint32_t)
{
    ++cancels;
    reservedWords = 0;
}

int switch_host1x_job_submit(uint32_t, const uint32_t *first, uint32_t count, uint32_t syncpt, uint32_t threshold)
{
    ++submits;
    EXPECT_EQ(first, arena);
    EXPECT_LE(count, reservedWords);
    reservedWords = 0;
    publishedWords.assign(first, first + count);
    submittedSyncpt = syncpt;
    submittedThreshold = threshold;
    return submitError;
}

int tegra_host1x_syncpt_wait(uint32_t, uint32_t, uint32_t)
{
    throw std::runtime_error("unexpected producer wait");
}

uint32_t tegra_host1x_syncpt_read(uint32_t id)
{
    EXPECT_EQ(id, gSyncpt);
    return hardware;
}

int tegra_host1x_syncpt_release_failed(uint32_t id, uint32_t threshold, uint32_t maxIncrements)
{
    EXPECT_EQ(id, gSyncpt);
    const auto distance = static_cast<int32_t>(threshold - hardware);
    if (distance > static_cast<int32_t>(maxIncrements))
        return -22;
    if (distance > 0)
        hardware = threshold;
    engineSteps.emplace_back("release " + std::to_string(threshold));
    return 0;
}

void tegra_host1x_channel_teardown(uint32_t channel)
{
    EXPECT_EQ(channel, uint32_t(SWITCH_ENGINE_SUBMIT_CHANNEL));
    engineSteps.emplace_back("teardown");
}

void tegra_host1x_channel_restart(uint32_t channel)
{
    EXPECT_EQ(channel, uint32_t(SWITCH_ENGINE_SUBMIT_CHANNEL));
    engineSteps.emplace_back("restart");
}

void switch_gpu_event_waits_retain(switch_gpu_event_waits *)
{}

void switch_gpu_event_waits_release(switch_gpu_event_waits **batch)
{
#ifdef SWITCH_ENGINE_SUBMIT_ALLOC_WAITS
    delete reinterpret_cast<FakeBatch *>(*batch);
    *batch = nullptr;
#else
    if (batch && *batch) {
        ++waitsReleased;
        *batch = nullptr;
    }
#endif
}

void switch_gpu_event_waits_abort(switch_gpu_event_waits **batch)
{
#ifdef SWITCH_ENGINE_SUBMIT_ALLOC_WAITS
    switch_gpu_event_waits_release(batch);
#else
    if (batch && *batch) {
        ++waitsAborted;
        *batch = nullptr;
    }
#endif
}

void switch_gpu_event_waits_commit(switch_gpu_event_waits **batch)
{
    if (batch)
        *batch = nullptr;
}

int switch_gpu_event_waits_cached_status(const switch_gpu_event_waits *)
{
    return semanticResult;
}

int switch_gpu_event_waits_settled_status(const switch_gpu_event_waits *)
{
    ++settledStatusCalls;
    return batchSettled;
}

int switch_gpu_event_waits_covers_token(switch_gpu_event_waits *, const switch_gpu_backing_token *)
{
    return !semanticCapture || preparedBatches ? 1 : 0;
}

int switch_gpu_event_waits_prepare_tokens(const switch_gpu_backing_token *, uint32_t, switch_gpu_event_waits **out)
{
#ifdef SWITCH_ENGINE_SUBMIT_ALLOC_WAITS
    EXPECT_FALSE(transactionLocked);
    EXPECT_FALSE(switch_test_queue_locked);
    *out = nullptr;
    ++preparedBatches;
#else
    (void)out;
#endif
    return 0;
}

int switch_gpu_event_waits_prepare(switch_gpu_event_use *const *, uint32_t, switch_gpu_event_waits **out)
{
#ifdef SWITCH_ENGINE_SUBMIT_ALLOC_WAITS
    EXPECT_FALSE(transactionLocked);
    EXPECT_FALSE(switch_test_queue_locked);
    *out = reinterpret_cast<switch_gpu_event_waits *>(new FakeBatch);
#else
    *out = preparedBatch;
#endif
    return 0;
}

int switch_gpu_event_waits_merge_uncommitted(switch_gpu_event_waits *, switch_gpu_event_waits *)
{
    return 0;
}
}

namespace {
class SwitchEngineSubmitBase : public testing::Test {
protected:
    void resetSubmitModel()
    {
        begins = aborts = commits = retained = bridges = released = roomWaits = submits = preparedBatches = 0;
        reservedWords = submittedSyncpt = submittedThreshold = arenaShort = arenaWaits = cancels = reservedCapacity = 0;
        powerUses = powerDones = settledStatusCalls = waitsReleased = waitsAborted = 0;
        bridgeError = bridgeFailed = submitError = retainError = statusError = powerError = 0;
        semanticResult = batchSettled = 1;
        preparedBatch = nullptr;
        fences.clear();
        fenceBounds.clear();
        watchedBounds.clear();
        producerPhysical.clear();
        notifications.clear();
        for (auto &stage : Stages::stages)
            stage = {};
        transactionLocked = changeProducer = busyOnce = failBridgeAfterSubmit = semanticCapture = false;
        changeGeneration = nullptr;
        sourceTokens.clear();
        bridgePhysicalAtRelease.clear();
        promiseTokens.clear();
        publishedWords.clear();
        gQueue = {};
        nextTestSequence += 4096;
        gQueue.submitted = gQueue.completed = nextTestSequence;
        gCompleted = nextTestSequence;
        gFailed = gSuspended = gSuspending = gCancelling = gRecovered = gRecoveredReady = false;
        gSuspendWaiters = 0;
        hardware = static_cast<uint32_t>(nextTestSequence);
        engineSteps.clear();
        switch_test_log().clear();
        enginePowered = engineBoots = true;
        testGate = nullptr;
        powerLock = IOLockAlloc();
    }

    void teardownSubmitModel()
    {
        EXPECT_FALSE(transactionLocked);
        EXPECT_FALSE(switch_test_queue_locked);
        EXPECT_EQ(retained, 0u);
        for (auto &job : gQueue.jobs) {
            switch_gpu_bridge_release(&job.bridge);
#ifdef SWITCH_ENGINE_SUBMIT_ALLOC_WAITS
            switch_gpu_event_waits_release(&job.semantics);
#endif
            Results::cancel(&job.outcome);
        }
        EXPECT_EQ(bridges, released);
        EXPECT_EQ(reservedWords, 0u) << "every reservation submitted or cancelled";
        IOLockFree(gLock);
        gLock = nullptr;
        switch_test_queue_lock = nullptr;
        EXPECT_FALSE(powerLock->locked);
        IOLockFree(powerLock);
        delete gCancel;
        gCancel = nullptr;
    }

    void gpu(uint32_t count = 1)
    {
        for (uint32_t i = 0; i < count; ++i)
            sourceTokens.push_back({10, 1, SWITCH_GPU_ENGINE_GM20B, i + 1});
    }

    static void interrupt(size_t which)
    {
        auto *fence = fences.at(which);
        fence->state = SWITCH_HOST1X_FENCE_IDLE;
        fence->signaled(fence, 0);
    }

    static void outlived(size_t which)
    {
        auto *fence = fences.at(which);
        ASSERT_EQ(fence->state, SWITCH_HOST1X_FENCE_QUEUED);
        fence->state = SWITCH_HOST1X_FENCE_IDLE;
        fence->signaled(fence, TEGRA_HOST1X_ETIMEDOUT);
    }

    template <typename Queue> static void reachedInterruptsFor()
    {
        for (auto *fence : fences)
            if (fence->state == SWITCH_HOST1X_FENCE_QUEUED && fence->syncpt == gSyncpt &&
                Queue::reached(hardware, fence->threshold)) {
                fence->state = SWITCH_HOST1X_FENCE_IDLE;
                fence->signaled(fence, 0);
            }
    }

    static void runCancellation()
    {
        ASSERT_EQ(gCancel->entered, 1u);
        gCancel->entered = 0;
        gCancel->fire(gCancel->param, nullptr);
    }

    static void bridged(size_t which, int status)
    {
        const auto notification = notifications.at(which);
        notification.completed(notification.context, status);
    }
};
}  // namespace
