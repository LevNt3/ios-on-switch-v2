// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLocks.h>
#include "../TegraGM20B/SwitchGpuSharedEvent.h"
#include "SwitchHost1xResults.h"

template <uint32_t Engine, uint32_t Slots,
          SwitchHost1xSemanticState &State =
              (Engine == SWITCH_GPU_ENGINE_VIC ? switch_vic_semantic_state : switch_nvdec_semantic_state)>
class SwitchHost1xSemantics {
public:
    static_assert(Slots <= SwitchHost1xSemanticState::kMaxSlots);
    using Node = SwitchHost1xSemanticNode;
    using Results = SwitchHost1xResults<Engine>;

private:
    static int snapshot(const switch_gpu_backing_token *token, switch_gpu_event_waits **out)
    {
        *out = nullptr;
        const int status = Results::status(token);
        if (status)
            return status < 0 ? status : 0;
        IOLockLock(State.lock);
        for (uint32_t i = 0; i < Slots; ++i) {
            auto &node = State.nodes[i];
            if (node.batch && node.token.value == token->value &&
                node.token.reset_generation == token->reset_generation) {
                *out = node.batch;
                switch_gpu_event_waits_retain(*out);
                break;
            }
        }
        IOLockUnlock(State.lock);
        return *out ? 1 : 0;
    }

    static int physicalStatus(const switch_gpu_backing_token *token, int)
    {
        return Results::physicalStatus(token);
    }

    static int hasPending()
    {
        return __atomic_load_n(&State.pending, __ATOMIC_ACQUIRE) != 0;
    }

    static void completed(void *context, int result)
    {
        auto *node = static_cast<Node *>(context);
        IOLockLock(State.lock);
        auto *batch = node->batch;
        const auto token = node->token;
        const uint32_t slot = node->slot;
        Results::semantic(token, result);
        node->batch = nullptr;
        __atomic_store_n(&State.pending, State.pending - 1u, __ATOMIC_RELEASE);
        IOLockUnlock(State.lock);
        switch_gpu_events_completed();
        if (State.retired)
            State.retired(slot, batch);
        switch_gpu_event_waits_release(&batch);
    }

public:
    // onRetired: the engine's step for a job whose batch's semantic outcome is known and whose node is free again; it
    // runs in the events' retirement and must not sleep.
    static bool start(uint32_t id, void (*onRetired)(uint32_t slot, switch_gpu_event_waits *batch))
    {
        if (State.lock)
            return State.syncpoint == id;
        if (!Results::start(id))
            return false;
        State.lock = IOLockAlloc();
        if (!State.lock)
            return false;
        State.syncpoint = id;
        State.retired = onRetired;
        const switch_gpu_backing_semantics adapter = {snapshot, physicalStatus, hasPending};
        if (!switch_gpu_backing_register_semantics(Engine, &adapter))
            return true;
        IOLockFree(State.lock);
        State.lock = nullptr;
        return false;
    }

    static bool hasPendingWork()
    {
        return hasPending();
    }

    static int bind(switch_gpu_event_waits *batch, const switch_gpu_backing_token *token, uint32_t slot, Node **out)
    {
        *out = nullptr;
        if (!batch)
            return 0;
        IOLockLock(State.lock);
        Node *free = nullptr;
        for (uint32_t i = 0; i < Slots; ++i)
            if (!State.nodes[i].batch && !free)
                free = &State.nodes[i];
        int error = free ? 0 : -16;
        if (!error)
            error = switch_gpu_event_waits_bind(batch, token);
        if (!error)
            error = switch_gpu_event_waits_completion(batch, completed, free);
        if (!error) {
            free->token = *token;
            free->batch = batch;
            free->slot = slot;
            switch_gpu_event_waits_retain(batch);
            __atomic_store_n(&State.pending, State.pending + 1u, __ATOMIC_RELEASE);
            *out = free;
        }
        IOLockUnlock(State.lock);
        return error;
    }

    static void commit(Node *)
    {}
};
