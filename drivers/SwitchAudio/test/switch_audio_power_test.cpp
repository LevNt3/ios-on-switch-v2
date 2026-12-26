// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <thread>

#include "../SwitchAudioPower.h"
#include "kits/SwitchEngineGate/SwitchEngineGate.h"

namespace {

thread_local bool gHoldingRequestLock = false;

struct ThreadedPlatform {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    std::atomic<int> sleepsWhileHoldingRequestLock{0};
    std::atomic<uint64_t> now{1000};

    bool start(void (*)(void *), void *)
    {
        return true;
    }

    void lock()
    {
        pthread_mutex_lock(&mu);
    }

    void unlock()
    {
        pthread_mutex_unlock(&mu);
    }

    void sleep(void *)
    {
        if (gHoldingRequestLock)
            sleepsWhileHoldingRequestLock.fetch_add(1, std::memory_order_relaxed);
        pthread_cond_wait(&cv, &mu);
    }

    void wake(void *)
    {
        pthread_cond_broadcast(&cv);
    }

    void arm(uint32_t)
    {}

    void cancel()
    {}

    void cancelWait()
    {}

    void stop()
    {}

    uint64_t nowUs()
    {
        return now.fetch_add(10, std::memory_order_relaxed);
    }

    void log(const char *)
    {}
};

struct RequestLockGuard {
    pthread_mutex_t &mu;

    explicit RequestLockGuard(pthread_mutex_t &m) : mu(m)
    {
        pthread_mutex_lock(&mu);
        gHoldingRequestLock = true;
    }

    ~RequestLockGuard()
    {
        gHoldingRequestLock = false;
        pthread_mutex_unlock(&mu);
    }
};

struct AudioPowerModel {
    pthread_mutex_t requestLock = PTHREAD_MUTEX_INITIALIZER;
    SwitchEngineGate<ThreadedPlatform> apeGate;
    std::atomic<uint8_t> powerState{static_cast<uint8_t>(SwitchAudioPowerState::kAwake)};
    std::atomic<uint32_t> streamState{0};
    std::atomic<bool> streamApeHeld{false};
    std::atomic<int> apeOnCount{0};
    std::atomic<int> apeOffCount{0};
    std::atomic<int> hwSuspendCount{0};
    std::atomic<int> codecWakeCount{0};

    AudioPowerModel()
    {
        EXPECT_TRUE(
            apeGate.start(SwitchEngineGateOps{"AudioModel", this, &AudioPowerModel::on, &AudioPowerModel::off}));
    }

    ~AudioPowerModel()
    {
        apeGate.stop();
    }

    static int on(void *ctx)
    {
        static_cast<AudioPowerModel *>(ctx)->apeOnCount.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    static int off(void *ctx, bool)
    {
        static_cast<AudioPowerModel *>(ctx)->apeOffCount.fetch_add(1, std::memory_order_relaxed);
        return SWITCH_ENGINE_GATE_OFF;
    }

    bool acquireApe()
    {
        const auto ps = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (!switch_audio_can_acquire_ape(ps))
            return false;
        return apeGate.use() == 0;
    }

    void releaseApe()
    {
        apeGate.done();
    }

    bool realizeWakeLocked()
    {
        const auto cur = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (cur == SwitchAudioPowerState::kShuttingDown)
            return false;
        if (cur == SwitchAudioPowerState::kAwake)
            return true;
        apeGate.resume();
        powerState.store(static_cast<uint8_t>(SwitchAudioPowerState::kAwake), std::memory_order_release);
        if (!acquireApe())
            return false;
        if (streamState.load(std::memory_order_acquire) != 0u && !streamApeHeld.load(std::memory_order_relaxed))
            streamApeHeld.store(true, std::memory_order_relaxed);
        else
            releaseApe();
        codecWakeCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void suspend()
    {
        const RequestLockGuard lock(requestLock);
        const auto prev = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (prev == SwitchAudioPowerState::kShuttingDown || prev == SwitchAudioPowerState::kAsleep)
            return;
        powerState.store(static_cast<uint8_t>(SwitchAudioPowerState::kAsleep), std::memory_order_release);
        if (prev == SwitchAudioPowerState::kDarkDeferred) {
            apeGate.drainAndSuspend();
            return;
        }
        hwSuspendCount.fetch_add(1, std::memory_order_relaxed);
        if (streamApeHeld.exchange(false, std::memory_order_acq_rel))
            releaseApe();
        apeGate.drainAndSuspend();
    }

    void resume(bool darkWake)
    {
        const auto initial = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (initial == SwitchAudioPowerState::kShuttingDown)
            return;
        if (!darkWake && initial != SwitchAudioPowerState::kAwake)
            apeGate.resume();
        const RequestLockGuard lock(requestLock);
        const auto cur = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (cur == SwitchAudioPowerState::kShuttingDown) {
            if (!darkWake)
                apeGate.drainAndSuspend();
            return;
        }
        const bool hasStream = streamState.load(std::memory_order_acquire) != 0u;
        const SwitchAudioResumeAction action = switch_audio_resume_action(cur, darkWake, hasStream);
        if (action == SwitchAudioResumeAction::kDeferDark) {
            powerState.store(static_cast<uint8_t>(SwitchAudioPowerState::kDarkDeferred), std::memory_order_release);
            return;
        }
        if (action == SwitchAudioResumeAction::kRealizeWake)
            (void)realizeWakeLocked();
    }

    void shutdown()
    {
        const RequestLockGuard lock(requestLock);
        const auto prev = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (prev == SwitchAudioPowerState::kShuttingDown)
            return;
        powerState.store(static_cast<uint8_t>(SwitchAudioPowerState::kShuttingDown), std::memory_order_release);
        if (streamApeHeld.exchange(false, std::memory_order_acq_rel))
            releaseApe();
        apeGate.drainAndSuspend();
    }

    bool request(bool run)
    {
        const RequestLockGuard lock(requestLock);
        const auto ps = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        const SwitchAudioRequestAction action = switch_audio_request_action(ps, run);
        if (action == SwitchAudioRequestAction::kRejectNotReady)
            return false;
        if (action == SwitchAudioRequestAction::kRealizeWakeThenProceed && !realizeWakeLocked())
            return false;
        if (run) {
            if (!acquireApe())
                return false;
            streamState.store(1, std::memory_order_release);
            if (!streamApeHeld.exchange(true, std::memory_order_acq_rel))
                return true;
            releaseApe();
            return true;
        }
        streamState.store(0, std::memory_order_release);
        if (streamApeHeld.exchange(false, std::memory_order_acq_rel))
            releaseApe();
        return true;
    }

    bool setRate()
    {
        const RequestLockGuard lock(requestLock);
        const auto ps = static_cast<SwitchAudioPowerState>(powerState.load(std::memory_order_acquire));
        if (ps == SwitchAudioPowerState::kShuttingDown)
            return false;
        if (switch_audio_can_acquire_ape(ps) && apeGate.powered()) {
            if (acquireApe())
                releaseApe();
        }
        return true;
    }
};

TEST(SwitchAudioPower, StateTransitionRules)
{
    EXPECT_TRUE(switch_audio_can_acquire_ape(SwitchAudioPowerState::kAwake));
    EXPECT_FALSE(switch_audio_can_acquire_ape(SwitchAudioPowerState::kAsleep));
    EXPECT_FALSE(switch_audio_can_acquire_ape(SwitchAudioPowerState::kDarkDeferred));
    EXPECT_FALSE(switch_audio_can_acquire_ape(SwitchAudioPowerState::kShuttingDown));

    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kAsleep, true, false),
              SwitchAudioResumeAction::kDeferDark);
    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kAsleep, true, true),
              SwitchAudioResumeAction::kRealizeWake);
    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kAsleep, false, false),
              SwitchAudioResumeAction::kRealizeWake);
    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kDarkDeferred, true, false),
              SwitchAudioResumeAction::kNone);
    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kDarkDeferred, false, false),
              SwitchAudioResumeAction::kRealizeWake);
    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kAwake, false, false), SwitchAudioResumeAction::kNone);
    EXPECT_EQ(switch_audio_resume_action(SwitchAudioPowerState::kShuttingDown, false, true),
              SwitchAudioResumeAction::kNone);

    EXPECT_EQ(switch_audio_request_action(SwitchAudioPowerState::kAsleep, true),
              SwitchAudioRequestAction::kRejectNotReady);
    EXPECT_EQ(switch_audio_request_action(SwitchAudioPowerState::kAsleep, false), SwitchAudioRequestAction::kProceed);
    EXPECT_EQ(switch_audio_request_action(SwitchAudioPowerState::kDarkDeferred, true),
              SwitchAudioRequestAction::kRealizeWakeThenProceed);
    EXPECT_EQ(switch_audio_request_action(SwitchAudioPowerState::kShuttingDown, true),
              SwitchAudioRequestAction::kRejectNotReady);
}

TEST(SwitchAudioPower, LazyDarkWakeDefersApeUntilStreamOrFullWake)
{
    AudioPowerModel model;
    model.suspend();
    EXPECT_FALSE(model.apeGate.powered());
    EXPECT_EQ(model.hwSuspendCount.load(), 1);
    EXPECT_FALSE(model.request(true));

    model.resume(true);
    EXPECT_EQ(static_cast<SwitchAudioPowerState>(model.powerState.load()), SwitchAudioPowerState::kDarkDeferred);
    EXPECT_FALSE(model.apeGate.powered());
    EXPECT_EQ(model.apeOnCount.load(), 0);
    EXPECT_EQ(model.codecWakeCount.load(), 0);

    model.suspend();
    EXPECT_EQ(static_cast<SwitchAudioPowerState>(model.powerState.load()), SwitchAudioPowerState::kAsleep);
    EXPECT_EQ(model.hwSuspendCount.load(), 1);
    EXPECT_EQ(model.apeOnCount.load(), 0);

    model.resume(true);
    EXPECT_TRUE(model.request(true));
    EXPECT_EQ(static_cast<SwitchAudioPowerState>(model.powerState.load()), SwitchAudioPowerState::kAwake);
    EXPECT_TRUE(model.apeGate.powered());
    EXPECT_EQ(model.apeOnCount.load(), 1);
    EXPECT_EQ(model.codecWakeCount.load(), 1);

    model.resume(false);
    EXPECT_EQ(model.codecWakeCount.load(), 1);
    EXPECT_TRUE(model.request(false));

    model.suspend();
    model.resume(true);
    EXPECT_EQ(model.apeOnCount.load(), 1);
    model.resume(false);
    EXPECT_EQ(static_cast<SwitchAudioPowerState>(model.powerState.load()), SwitchAudioPowerState::kAwake);
    EXPECT_EQ(model.apeOnCount.load(), 2);
    EXPECT_EQ(model.codecWakeCount.load(), 2);

    model.shutdown();
    model.shutdown();
    EXPECT_FALSE(model.apeGate.powered());
    model.resume(false);
    EXPECT_FALSE(model.apeGate.powered());
    EXPECT_FALSE(model.request(true));
    EXPECT_FALSE(model.setRate());
}

TEST(SwitchAudioPower, LockOrderStressNeverDeadlocksOrSleepsUnderRequestLock)
{
    AudioPowerModel model;
    std::atomic<bool> stop{false};

    std::thread client([&] {
        bool run = true;
        while (!stop.load(std::memory_order_relaxed)) {
            (void)model.request(run);
            run = !run;
            (void)model.setRate();
        }
    });

    for (int i = 0; i < 400; ++i) {
        model.suspend();
        if (i % 2 == 0) {
            model.resume(true);
            if (i % 4 == 0)
                model.resume(false);
        } else {
            model.resume(false);
        }
    }
    model.shutdown();
    stop.store(true, std::memory_order_relaxed);
    client.join();

    EXPECT_EQ(model.apeGate.platform().sleepsWhileHoldingRequestLock.load(), 0);
    EXPECT_FALSE(model.apeGate.powered());
}

}  // namespace
