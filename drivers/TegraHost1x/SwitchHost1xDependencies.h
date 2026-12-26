// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include "../TegraGM20B/SwitchGpuBridge.h"

class SwitchHost1xDependencies {
    static constexpr uint32_t kInline = 32;
    switch_gpu_backing_token inlineTokens[kInline] = {};
    uint32_t retained = 0;
    switch_gpu_bridge *bridge = nullptr;

public:
    switch_gpu_backing_token *tokens = inlineTokens;
    uint32_t capacity = kInline;

    SwitchHost1xDependencies() = default;
    SwitchHost1xDependencies(const SwitchHost1xDependencies &) = delete;
    SwitchHost1xDependencies &operator=(const SwitchHost1xDependencies &) = delete;

    ~SwitchHost1xDependencies()
    {
        dropTokens();
        switch_gpu_bridge_release(&bridge);
        if (tokens != inlineTokens)
            IODelete(tokens, switch_gpu_backing_token, capacity);
    }

    int grow(uint32_t needed)
    {
        if (needed > SWITCH_GPU_BRIDGE_MAX_TOKENS)
            return -28;
        if (needed <= capacity)
            return 0;
        auto *replacement = IONew(switch_gpu_backing_token, needed);
        if (!replacement)
            return -12;
        if (tokens != inlineTokens)
            IODelete(tokens, switch_gpu_backing_token, capacity);
        tokens = replacement;
        capacity = needed;
        return 0;
    }

    int covered(const switch_gpu_backing_token &token) const
    {
        return bridge ? switch_gpu_bridge_covers(bridge, &token) : 0;
    }

    int holdGpu(uint32_t count)
    {
        retained = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (tokens[i].engine != SWITCH_GPU_ENGINE_GM20B && tokens[i].engine != SWITCH_GPU_ENGINE_PROMISE)
                continue;
            const auto token = tokens[i];
            const int error = switch_gpu_backing_token_retain(&token);
            if (error) {
                dropTokens();
                return error;
            }
            tokens[retained++] = token;
        }
        return retained ? 0 : -22;
    }

    int holdAll(uint32_t count)
    {
        retained = 0;
        for (; retained < count; ++retained) {
            const int error = switch_gpu_backing_token_retain(&tokens[retained]);
            if (error) {
                dropTokens();
                return error;
            }
        }
        return 0;
    }

    void releaseTokens()
    {
        dropTokens();
    }

    template <class EventWaits> int checkEventWaits(EventWaits *batch, uint32_t needed, bool *capture) const
    {
        *capture = false;
        for (uint32_t i = 0; i < needed; ++i) {
            const int covered = switch_gpu_event_waits_covers_token(batch, &tokens[i]);
            if (covered < 0)
                return covered;
            *capture |= covered == 0;
        }
        return 0;
    }

    template <class EventWaits> int mergeInferredWaits(uint32_t needed, EventWaits **batch, bool *owned = nullptr)
    {
        EventWaits *inferred = nullptr;
        int error = switch_gpu_event_waits_prepare_tokens(tokens, needed, &inferred);
        dropTokens();
        if (!error && !*batch) {
            error = switch_gpu_event_waits_prepare(nullptr, 0, batch);
            if (owned)
                *owned = error == 0;
        }
        if (!error && inferred)
            error = switch_gpu_event_waits_merge_uncommitted(*batch, inferred);
        switch_gpu_event_waits_abort(&inferred);
        return error;
    }

    template <class Producers> int classify(uint32_t needed, Producers &producers, bool *bridgeRequired)
    {
        *bridgeRequired = false;
        for (uint32_t i = 0; i < needed; ++i) {
            auto &dependency = tokens[i];
            const int physical = switch_gpu_backing_token_physical_status(&dependency, 0);
            const int ready = physical < 0 ? physical : switch_gpu_backing_token_external_status(&dependency);
            if (ready == 1) {
                dependency = {};
                continue;
            }
            if (!ready && producers.add(dependency))
                continue;
            if (!ready &&
                (dependency.engine == SWITCH_GPU_ENGINE_GM20B || dependency.engine == SWITCH_GPU_ENGINE_PROMISE)) {
                const int cov = covered(dependency);
                if (cov >= 0) {
                    *bridgeRequired |= cov == 0;
                    continue;
                }
                return cov;
            }
            return ready < 0 ? ready : -95;
        }
        return 0;
    }

    int submitBridge()
    {
        return submitWith(switch_gpu_bridge_submit);
    }

    // For a stream that waits on the bridge with no completion callback (SwitchGpuBridge.h): the hang check covers its
    // producers from the submit until the bridge retires, which can be after the stream lets go of it
    int submitWatchedBridge()
    {
        return submitWith(switch_gpu_bridge_submit_watched);
    }

    int failed() const
    {
        if (!bridge)
            return 0;
        if (const int error = switch_gpu_bridge_failed(bridge))
            return error;
        const int source = switch_gpu_bridge_source_failure(bridge);
        return source < 0 ? source : 0;
    }

    bool acquire(uint32_t *syncpoint, uint32_t *threshold) const
    {
        if (!bridge)
            return false;
        switch_gpu_bridge_syncpoint(bridge, syncpoint, threshold);
        return true;
    }

    switch_gpu_bridge *takeBridge()
    {
        auto *result = bridge;
        bridge = nullptr;
        return result;
    }

private:
    template <class Submit> int submitWith(Submit submit)
    {
        switch_gpu_bridge_release(&bridge);
        int error;
        for (;;) {
            error = submit(tokens, retained, &bridge);
            if (error != -16)
                break;
            error = switch_gpu_bridge_wait_room();
            if (error)
                break;
        }
        dropTokens();
        return error;
    }

    void dropTokens()
    {
        while (retained)
            switch_gpu_backing_token_release(&tokens[--retained]);
    }
};
