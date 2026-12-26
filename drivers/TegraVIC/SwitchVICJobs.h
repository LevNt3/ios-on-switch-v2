// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "TegraVIC.h"
#include "SwitchVICQueue.h"
#include "../TegraGM20B/SwitchGpuBacking.h"

constexpr uint32_t kSwitchVICConfigStride = 4096;
constexpr uint32_t kSwitchVICConfigBytes = SwitchVICQueue::kSlots * kSwitchVICConfigStride;

bool switch_vic_jobs_start(const TegraVICBuffer &configs, uint32_t syncpt, uint32_t completed);
void switch_vic_jobs_stop();
// New jobs wait until switch_vic_jobs_resume. drain: once the queued ones are done; else only if none is queued and no
// cancellation is under way.
bool switch_vic_jobs_park(bool drain);
void switch_vic_jobs_unsuspend();
void switch_vic_jobs_resume(bool ready, uint32_t completed);
void switch_vic_jobs_drain_completions();

// A stalled job's cancellation (TegraVICCancel.cpp). Stalled: the first failed fence of a stall, on host1x's work loop;
// new jobs wait from then until the cancellation has renumbered the queue.
void switch_vic_job_stalled(uint64_t fence, int error, uint64_t elapsedUs, int producers);
// The falcon's error interrupt: the cancellation starts at once for the oldest job in flight, as for a stalled fence.
// False: one is already under way.
bool switch_vic_jobs_falcon_failed();
// The engine has stopped: every queued batch the syncpoint has not reached fails, recorded as failed, and its
// completion (a display frame's conversion) gets the failure. Returns the last job's fence, through which the caller
// then releases the syncpoint.
uint32_t switch_vic_jobs_cancel(uint32_t reached);
// The engine runs again, or does not. Once the cancelled jobs have ended, the queue is renumbered from the syncpoint
// and new jobs go on; an engine that did not come back is then handed to the idle gate, whose next use powers it on.
void switch_vic_jobs_recovered(bool ready);
// Sleep: returns once no cancellation is under way.
void switch_vic_jobs_settle();
// The queued job of `fence` (switch_vic_submit_checked's) renders its background alone: slot 0 off in its staged
// configuration. For a producer cancelled before the syncpoint the job waits on is released: VIC has not read the
// configuration yet, and then writes no pixel of its source. False: no such job is queued.
bool switch_vic_job_background(uint32_t fence);

extern "C" int switch_vic_wait(uint32_t fence);
// switch_gpu_backing_token_filter_status for VIC's tokens (SwitchGpuBacking.h).
extern "C" int switch_vic_token_filter_status(const switch_gpu_backing_token *token);
int switch_vic_submit_batch(const TegraVICJob *jobs, uint32_t count, const TegraVICAcquire *acquire,
                            switch_gpu_backing_use *uses, uint32_t useCount, void (*completion)(void *, int),
                            void *context, uint32_t *fence);

// Supplied ownership leases remain held through commit and final completion of the conversion.
int switch_vic_submit_owned(const TegraVICJob *jobs, uint32_t count, const TegraVICAcquire *acquire,
                            switch_gpu_backing_use *uses, uint32_t useCount, switch_gpu_cpu_lease *const *leases,
                            uint32_t leaseCount, void (*completion)(void *, int), void *context, uint32_t *fence);

struct SwitchVICEvents;

struct SwitchVICOwnership {
    switch_gpu_backing_use *uses;
    uint32_t useCount;
    const switch_gpu_backing_guard *guards;
    uint32_t guardCount;
    switch_gpu_cpu_lease *const *leases;
    uint32_t leaseCount;
};

struct SwitchVICStagedJob {
    TegraVICMethods methods;
    uint8_t slot;
};

bool switch_vic_config_reserve(uint32_t count, uint8_t *slots, uint8_t **vas);
void switch_vic_config_release(const uint8_t *slots, uint32_t count);

int switch_vic_submit_checked(const TegraVICJob *jobs, uint32_t count, const TegraVICAcquire *acquire,
                              const SwitchVICOwnership &ownership, void (*completion)(void *, int), void *context,
                              uint32_t *fence, SwitchVICEvents *events = nullptr);
// written: the batch's token, by which a reader of what it wrote learns the batch's failure.
int switch_vic_submit_checked(const TegraVICJob *jobs, uint32_t count, const TegraVICAcquire *acquire,
                              const SwitchVICOwnership &ownership, void (*completion)(void *, int), void *context,
                              uint32_t *fence, SwitchVICEvents *events, switch_gpu_backing_token *written);
int switch_vic_submit_staged(const SwitchVICStagedJob *jobs, uint32_t count, const TegraVICAcquire *acquire,
                             const SwitchVICOwnership &ownership, void (*completion)(void *, int), void *context,
                             uint32_t *fence, SwitchVICEvents *events = nullptr,
                             switch_gpu_backing_token *written = nullptr);
// Debug kernels: which check of switch_vic_submit_checked refused the last job it refused.
const char *switch_vic_last_refusal();
