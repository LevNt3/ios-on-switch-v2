// SPDX-License-Identifier: BSD-2-Clause-Patent
// No-op GPU backing/bridge/event-wait stand-ins for Host1x host tests that do not exercise GPU bridges.
#pragma once
#include <stdexcept>

extern "C" {
int switch_gpu_bridge_why(const switch_gpu_bridge *)
{
    return 0;
}

int switch_gpu_backing_token_status(const switch_gpu_backing_token *)
{
    return 1;
}

int switch_gpu_backing_token_physical_status(const switch_gpu_backing_token *token, int)
{
#ifdef SWITCH_ENGINE_GPU_NOOP_LOCAL_PHYSICAL
    return SWITCH_ENGINE_GPU_NOOP_LOCAL_PHYSICAL(token);
#else
    (void)token;
    return 0;
#endif
}

void switch_gpu_bridge_syncpoint(const switch_gpu_bridge *, uint32_t *syncpoint, uint32_t *threshold)
{
    *syncpoint = *threshold = 0;
}

int switch_gpu_bridge_failed(const switch_gpu_bridge *)
{
    return 0;
}

int switch_gpu_bridge_source_failure(const switch_gpu_bridge *)
{
    return 0;
}

int switch_gpu_bridge_status(const switch_gpu_bridge *)
{
    return 1;
}

void switch_gpu_bridge_release(switch_gpu_bridge **bridge)
{
    *bridge = nullptr;
}

#ifdef SWITCH_ENGINE_GPU_NOOP_FULL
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

void switch_gpu_backing_completed()
{}

int switch_gpu_backing_token_external_status(const switch_gpu_backing_token *)
{
    return 0;
}

int switch_gpu_backing_token_retain(const switch_gpu_backing_token *)
{
    return 0;
}

void switch_gpu_backing_token_release(const switch_gpu_backing_token *)
{}

int switch_gpu_backing_begin_checked(switch_gpu_backing_use *uses, uint32_t count, const switch_gpu_backing_guard *,
                                     uint32_t, const switch_gpu_backing_token *completion,
                                     switch_gpu_backing_transaction *transaction)
{
    *transaction = {};
    transaction->uses = uses;
    transaction->count = count;
    transaction->locked = 1;
    transaction->completion = *completion;
    return 0;
}

int switch_gpu_backing_begin_conversion_checked(switch_gpu_backing_use *uses, uint32_t count,
                                                switch_gpu_cpu_lease *const *, uint32_t,
                                                const switch_gpu_backing_guard *guards, uint32_t guardCount,
                                                const switch_gpu_backing_token *completion,
                                                switch_gpu_backing_transaction *transaction)
{
    return switch_gpu_backing_begin_checked(uses, count, guards, guardCount, completion, transaction);
}

int switch_gpu_backing_dependencies(const switch_gpu_backing_transaction *, switch_gpu_backing_token *, uint32_t,
                                    uint32_t *needed)
{
    *needed = 0;
    return 0;
}

int switch_gpu_backing_promise_dependencies(switch_gpu_backing_transaction *transaction, switch_gpu_backing_token *,
                                            uint32_t, uint32_t *, uint32_t, uint32_t)
{
    transaction->promised = 1;
    return 0;
}

void switch_gpu_backing_abort(switch_gpu_backing_transaction *transaction)
{
    transaction->locked = 0;
}

void switch_gpu_backing_commit(switch_gpu_backing_transaction *transaction)
{
    transaction->locked = 0;
}

int switch_gpu_bridge_submit(const switch_gpu_backing_token *, uint32_t, switch_gpu_bridge **)
{
    throw std::runtime_error("the job has no GPU producer to bridge");
}

int switch_gpu_bridge_covers(const switch_gpu_bridge *, const switch_gpu_backing_token *)
{
    return 0;
}

int switch_gpu_bridge_notify(const switch_gpu_bridge *, void (*)(void *, int), void *)
{
    return 0;
}

int switch_gpu_bridge_wait_room()
{
    return 0;
}

void switch_gpu_event_waits_retain(switch_gpu_event_waits *)
{}

void switch_gpu_event_waits_release(switch_gpu_event_waits **)
{}

void switch_gpu_event_waits_abort(switch_gpu_event_waits **)
{}

void switch_gpu_event_waits_commit(switch_gpu_event_waits **)
{}

int switch_gpu_event_waits_cached_status(const switch_gpu_event_waits *)
{
    return 1;
}

int switch_gpu_event_waits_settled_status(const switch_gpu_event_waits *)
{
    return 1;
}

int switch_gpu_event_waits_covers_token(switch_gpu_event_waits *, const switch_gpu_backing_token *)
{
    return 1;
}

int switch_gpu_event_waits_prepare_tokens(const switch_gpu_backing_token *, uint32_t, switch_gpu_event_waits **)
{
    return 0;
}

int switch_gpu_event_waits_prepare(switch_gpu_event_use *const *, uint32_t, switch_gpu_event_waits **out)
{
    *out = nullptr;
    return 0;
}

int switch_gpu_event_waits_merge_uncommitted(switch_gpu_event_waits *, switch_gpu_event_waits *)
{
    return 0;
}
#endif
}
