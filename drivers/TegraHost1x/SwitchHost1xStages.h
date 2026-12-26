// SPDX-License-Identifier: BSD-2-Clause-Patent
// A host1x engine job's retirement with no thread that sleeps per job. The job's syncpoint fence (host1x's interrupt)
// and, when its stream waits for a GPU producer, that producer's bridge (the bridge's retirement) finish in either
// order; then the job's physical result is published. That and the job's semantic completion (the events' retirement)
// finish in either order and end the job.
//
// A job's bound counts from when its inputs are in, the moment the engine could have started it: its GPU producer's
// bridge, its other host1x producers' fences, and the inputs of the job queued ahead of it on the same serialized
// channel. A job held up by an upstream stall is not stalled itself: the producer's own bound cancels the producer,
// whose released syncpoint lets the job's stream on and starts its bound. Each input is also a hardware step, so a
// job never ends, and its slot is never reused, before every input has come in.
//
// A job whose fence failed, or that cancel() failed, ends with kCancelled whatever its GPU producer reports. A job
// whose stream waited for another host1x engine's job that failed ends with that failure, as its semantic batch would
// later: a cancelled job's syncpoint is released by the CPU, so a job that read what it was to write ran on memory it
// never wrote. The engine records the cancellation before that release, so it is known by the time this job's fence
// is reached.
//
// Engine supplies, each called once per job, without the engine's lock and never inside start:
//   static void fault(uint32_t slot, int status, int producers);  the fence failed: its bound outlived, or (before
//                                                                  strict) its interrupt lost; on host1x's work loop,
//                                                                  so it takes no lock and never sleeps
//   static void physical(uint32_t slot, int result);              result: 1, the GPU producer's failure, a host1x
//                                                                  producer's, or kCancelled
//   static void ended(uint32_t slot, int result);                 result: physical()'s, for the engine to join with
//                                                                  its semantic outcome
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "SwitchHost1xFence.h"
#include "TegraHost1x.h"
#include "../TegraGM20B/SwitchGpuBridge.h"

#if !defined(KERNEL) && !defined(SWITCH_HOST1X_FENCE_REMOVE_DEFINED)
extern "C" __attribute__((weak)) bool switch_host1x_fence_remove(switch_host1x_fence *)
{
    return true;
}
#endif

// The other host1x engines' jobs a job's stream waits for by syncpoint, a slot per engine: each engine has one job
// syncpoint, so its newest job stands for every older one (the syncpoint passes them first, and a cancellation fails
// every job queued behind the one that stalled).
struct SwitchHost1xProducers {
    static constexpr uint32_t kEngines[] = {SWITCH_GPU_ENGINE_VIC, SWITCH_GPU_ENGINE_NVDEC, SWITCH_GPU_ENGINE_NVENC};
    static constexpr uint32_t kMax = sizeof(kEngines) / sizeof(kEngines[0]);
    switch_gpu_backing_token tokens[kMax] = {};

    // False: the token is not a host1x engine's job.
    bool add(const switch_gpu_backing_token &token)
    {
        for (uint32_t i = 0; i < kMax; ++i)
            if (kEngines[i] == token.engine) {
                if (!held(i) || token.value > tokens[i].value)
                    tokens[i] = token;
                return true;
            }
        return false;
    }

    bool held(uint32_t slot) const
    {
        return tokens[slot].engine != 0;
    }

    // Held, and not the job of the engine whose job syncpoint is `syncpt`: that engine's stream waits for it, where its
    // own jobs are ordered by its channel.
    bool foreign(uint32_t slot, uint32_t syncpt) const
    {
        return held(slot) && tokens[slot].queue != syncpt;
    }

    uint32_t foreignCount(uint32_t syncpt) const
    {
        uint32_t count = 0;
        for (uint32_t i = 0; i < kMax; ++i)
            count += foreign(i, syncpt);
        return count;
    }

    int failure() const
    {
        for (uint32_t i = 0; i < kMax; ++i) {
            const int physical = held(i) ? switch_gpu_backing_token_physical_status(&tokens[i], 0) : 0;
            if (physical < 0 && physical != SWITCH_GPU_BACKING_STALE)
                return physical;
        }
        return 0;
    }
};

struct SwitchHost1xInputFence {
    switch_host1x_fence fence;
    uint32_t slot;
};

struct SwitchHost1xStage {
    switch_host1x_fence fence;
    switch_host1x_fence deferred;
    SwitchHost1xProducers producers;
    SwitchHost1xInputFence produced[SwitchHost1xProducers::kMax];
    uint32_t hardware, inputs, successor, final, boundUs;
    uint32_t bridgeSyncpt, bridgeThreshold;
    int physical;
    bool ended, hasProducers, singleHardware, singleFinal;
};

template <class Engine, uint32_t Slots> class SwitchHost1xStages {
public:
    static constexpr int kCancelled = -5;
    static SwitchHost1xStage stages[Slots];

    // Under the engine's lock, once the job's slot is published and its batch committed; `ahead` is the slot of the
    // job queued just before it, or Slots. A job with a bridge has its bound started by the bridge's completion, so a
    // GPU producer that is slow, or killed by the GPU's recovery, fails only its own consumer (D8); it cannot end
    // before bridged() is called.
    static int start(uint32_t slot, uint32_t syncpt, uint32_t threshold, bool bridge, bool semantic, uint32_t boundUs,
                     const SwitchHost1xProducers &producers, uint32_t ahead, uint32_t bridgeSyncpt = 0,
                     uint32_t bridgeThreshold = 0)
    {
        auto &stage = stages[slot];
        switch_host1x_fence_init(&stage.fence, syncpt, threshold, signaled);
        stage.producers = producers;
        stage.bridgeSyncpt = bridgeSyncpt;
        stage.bridgeThreshold = bridgeThreshold;
        const uint32_t own = (bridge ? 1u : 0u) + producers.foreignCount(syncpt);
        stage.hardware = 1u + own;
        stage.inputs = own + 1u;  // and start's own hold on them, given back once every input is armed
        stage.successor = kNoSuccessor;
        stage.final = semantic ? 2u : 1u;
        stage.boundUs = boundUs;
        stage.physical = 1;
        stage.ended = false;
        stage.hasProducers = false;
        for (uint32_t i = 0; i < SwitchHost1xProducers::kMax; ++i)
            stage.hasProducers |= producers.held(i);
        stage.singleFinal = !semantic;
        bool behind = false;
        if (ahead < Slots && __atomic_load_n(&stages[ahead].successor, __ATOMIC_ACQUIRE) == kNoSuccessor) {
            ++stage.inputs;
            ++stage.hardware;
            uint32_t expected = kNoSuccessor;
            behind = __atomic_compare_exchange_n(&stages[ahead].successor, &expected, slot, false, __ATOMIC_ACQ_REL,
                                                 __ATOMIC_ACQUIRE);
            if (!behind) {
                --stage.inputs;
                --stage.hardware;
            }
        }
        stage.singleHardware = !own && !behind;
        if (stage.singleHardware) {
            stage.inputs = 0;
            stage.successor = kInputsReady;
            return switch_host1x_fence_add(&stage.fence, boundUs);
        }
        // Hold +1 on stage.hardware across start() so an instant syncpoint completion on another CPU cannot invoke
        // Engine::physical() / Engine::ended() before every input fence is armed.
        ++stage.hardware;
        if (const int error = switch_host1x_fence_add(&stage.fence, 0)) {
            if (behind) {
                uint32_t expected = slot;
                (void)__atomic_compare_exchange_n(&stages[ahead].successor, &expected, kNoSuccessor, false,
                                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
            return error;
        }
        uint32_t armedInputs = 0;
        for (uint32_t i = 0; i < SwitchHost1xProducers::kMax; ++i) {
            if (!producers.foreign(i, syncpt))
                continue;
            auto &input = stage.produced[i];
            input.slot = slot;
            switch_host1x_fence_init(&input.fence, producers.tokens[i].queue,
                                     static_cast<uint32_t>(producers.tokens[i].value), produced);
            if (const int error = switch_host1x_fence_add(&input.fence, 0)) {
                if (behind) {
                    uint32_t expected = slot;
                    (void)__atomic_compare_exchange_n(&stages[ahead].successor, &expected, kNoSuccessor, false,
                                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
                (void)switch_host1x_fence_remove(&stage.fence);
                for (uint32_t j = 0; j < i; ++j)
                    if (armedInputs & (1u << j))
                        (void)switch_host1x_fence_remove(&stage.produced[j].fence);
                return error;
            }
            armedInputs |= 1u << i;
        }
        inputStep(stage);
        if (!__atomic_sub_fetch(&stage.hardware, 1u, __ATOMIC_ACQ_REL)) {
            // Every fence and upstream input already retired while start() held its +1 ref; defer Engine::physical() /
            // Engine::ended() onto host1x's work loop so start() never invokes Engine::ended() under the engine's lock.
            stage.singleHardware = true;
            __atomic_store_n(&stage.hardware, 1u, __ATOMIC_RELEASE);
            switch_host1x_fence_init(&stage.deferred, syncpt, tegra_host1x_syncpt_read(syncpt), settled);
            if (switch_host1x_fence_add(&stage.deferred, 0))
                hardwareStep(stage);
        }
        return 0;
    }

    // After the engine's lock: the bridge's lock is held across a GPU submission's wait for channel room.
    static int notify(uint32_t slot, const switch_gpu_bridge *bridge)
    {
        return switch_gpu_bridge_notify(bridge, bridged, &stages[slot]);
    }

    static void semantic(uint32_t slot)
    {
        finalStep(stages[slot]);
    }

    // A host1x filter waiter's read (any context, no lock, host1x up): the job's syncpoint is at its fence, whose
    // callback has not run, its bridge is done and nothing failed. Its semantic step is the engine's to judge.
    static bool fenceReached(uint32_t slot)
    {
        const auto &stage = stages[slot];
        if (static_cast<int32_t>(tegra_host1x_syncpt_read(stage.fence.syncpt) - stage.fence.threshold) < 0)
            return false;
        // The syncpoint before the stage words: a cancel stores its failure before the CPU releases the syncpoint.
        __asm__ volatile("dmb sy" ::: "memory");
        return __atomic_load_n(&stage.hardware, __ATOMIC_ACQUIRE) == 1 &&
               __atomic_load_n(&stage.physical, __ATOMIC_ACQUIRE) == 1;
    }

    // Under the engine's lock, once the engine has stopped (its channel torn down, the engine reset or powered off): a
    // job whose fence the syncpoint has not reached fails. True: the engine records the failure before it releases
    // the fence, which another engine's stream may be waiting on.
    static bool cancel(uint32_t slot, uint32_t reached)
    {
        auto &stage = stages[slot];
        if (static_cast<int32_t>(reached - stage.fence.threshold) >= 0)
            return false;
        __atomic_store_n(&stage.physical, kCancelled, __ATOMIC_RELEASE);
        return true;
    }

    // Engine::physical's, for a failed result, before it releases the job's bridge: the first of the job's inputs that
    // failed says why (its GPU producers through the bridge, its host1x producers); none did, the job's own failure.
    static int why(uint32_t slot, const switch_gpu_bridge *bridge)
    {
        const int input = bridge ? switch_gpu_bridge_why(bridge) : 0;
        if (input)
            return input;
        const int host1x =
            switch_gpu_backing_tokens_failure(stages[slot].producers.tokens, SwitchHost1xProducers::kMax);
        return host1x ? host1x : SWITCH_GPU_BACKING_WRITER_FAILED;
    }

    static bool producerCancelled(uint32_t slot, uint32_t syncpt, uint32_t reached, bool sourceFailed = false)
    {
        auto &stage = stages[slot];
        bool failed = sourceFailed || __atomic_load_n(&stage.physical, __ATOMIC_ACQUIRE) < 0 ||
                      (stage.bridgeSyncpt == syncpt && static_cast<int32_t>(stage.bridgeThreshold - reached) > 0);
        for (uint32_t i = 0; i < SwitchHost1xProducers::kMax && !failed; ++i) {
            const auto &token = stage.producers.tokens[i];
            failed = stage.producers.held(i) && token.queue == syncpt &&
                     static_cast<int32_t>(uint32_t(token.value) - reached) > 0;
        }
        failed = failed || stage.producers.failure() < 0;
        if (failed)
            __atomic_store_n(&stage.physical, kCancelled, __ATOMIC_RELEASE);
        return failed;
    }

private:
    static constexpr uint32_t kNoSuccessor = Slots, kInputsReady = Slots + 1;

    static uint32_t slotOf(const SwitchHost1xStage &stage)
    {
        return static_cast<uint32_t>(&stage - stages);
    }

    static void signaled(switch_host1x_fence *fence, int status)
    {
        auto &stage = *reinterpret_cast<SwitchHost1xStage *>(fence);
        if (status) {
            const int producers = __atomic_exchange_n(&stage.physical, kCancelled, __ATOMIC_ACQ_REL);
            Engine::fault(slotOf(stage), status, producers);
        }
        hardwareStep(stage);
    }

    static void bridged(void *context, int status)
    {
        auto &stage = *static_cast<SwitchHost1xStage *>(context);
        if (status < 0 && __atomic_load_n(&stage.physical, __ATOMIC_ACQUIRE) != kCancelled)
            __atomic_store_n(&stage.physical, status, __ATOMIC_RELEASE);
        inputStep(stage);
        hardwareStep(stage);
    }

    // A host1x producer's fence: reached, or released by the CPU when its engine cancelled it. The producer's failure
    // is folded in here already, ahead of the job's own fence: a host1x filter waiter reads the job's physical result
    // with nothing but that fence left (switch_gpu_backing_token_filter_status), before hardwareStep's fold.
    static void produced(switch_host1x_fence *fence, int)
    {
        auto &stage = stages[reinterpret_cast<SwitchHost1xInputFence *>(fence)->slot];
        foldProducerFailure(stage);
        inputStep(stage);
        hardwareStep(stage);
    }

    static void settled(switch_host1x_fence *fence, int)
    {
        auto &stage = *reinterpret_cast<SwitchHost1xStage *>(reinterpret_cast<uint8_t *>(fence) -
                                                             offsetof(SwitchHost1xStage, deferred));
        hardwareStep(stage);
    }

    // The last input starts the bound, and is the next job's input from the job ahead of it.
    static void inputStep(SwitchHost1xStage &stage)
    {
        if (__atomic_sub_fetch(&stage.inputs, 1u, __ATOMIC_ACQ_REL))
            return;
        uint32_t hardwarePending[Slots];
        uint32_t hardwareCount = 0;
        SwitchHost1xStage *cur = &stage;
        for (;;) {
            switch_host1x_fence_watch(&cur->fence, cur->boundUs);
            const uint32_t next = __atomic_exchange_n(&cur->successor, kInputsReady, __ATOMIC_ACQ_REL);
            if (next >= Slots)
                break;
            if (hardwareCount < Slots)
                hardwarePending[hardwareCount++] = next;
            cur = &stages[next];
            if (__atomic_sub_fetch(&cur->inputs, 1u, __ATOMIC_ACQ_REL))
                break;
        }
        for (uint32_t i = hardwareCount; i-- > 0;)
            hardwareStep(stages[hardwarePending[i]]);
    }

    static void foldProducerFailure(SwitchHost1xStage &stage)
    {
        if (!stage.hasProducers)
            return;
        int ran = 1;
        if (__atomic_load_n(&stage.physical, __ATOMIC_ACQUIRE) == ran)
            if (const int failed = stage.producers.failure())
                __atomic_compare_exchange_n(&stage.physical, &ran, failed, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    static void hardwareStep(SwitchHost1xStage &stage)
    {
        if (stage.singleHardware)
            __atomic_store_n(&stage.hardware, 0u, __ATOMIC_RELEASE);
        else if (__atomic_sub_fetch(&stage.hardware, 1u, __ATOMIC_ACQ_REL))
            return;
        foldProducerFailure(stage);
        Engine::physical(slotOf(stage), __atomic_load_n(&stage.physical, __ATOMIC_ACQUIRE));
        finalStep(stage);
    }

    static void finalStep(SwitchHost1xStage &stage)
    {
        if (stage.singleFinal)
            stage.final = 0;
        else if (__atomic_sub_fetch(&stage.final, 1u, __ATOMIC_ACQ_REL))
            return;
        Engine::ended(slotOf(stage), __atomic_load_n(&stage.physical, __ATOMIC_ACQUIRE));
    }
};

template <class Engine, uint32_t Slots> SwitchHost1xStage SwitchHost1xStages<Engine, Slots>::stages[Slots] = {};
