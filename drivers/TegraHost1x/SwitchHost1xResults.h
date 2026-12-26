// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include "../TegraGM20B/SwitchGpuBacking.h"

struct switch_gpu_bridge;
struct switch_gpu_event_waits;

struct SwitchHost1xSemanticNode {
    switch_gpu_backing_token token;
    switch_gpu_event_waits *batch;
    uint32_t slot;
};

struct SwitchHost1xSemanticState {
    static constexpr uint32_t kMaxSlots = 32;
    IOLock *lock = nullptr;
    SwitchHost1xSemanticNode nodes[kMaxSlots] = {};
    uint32_t syncpoint = 0, pending = 0;
    void (*retired)(uint32_t slot, switch_gpu_event_waits *batch) = nullptr;
};

// Kernel C++ does not coalesce template inline variables across translation units.
extern SwitchHost1xSemanticState switch_vic_semantic_state;
extern SwitchHost1xSemanticState switch_nvdec_semantic_state;

struct SwitchHost1xResult {
    SwitchHost1xResult *next = nullptr;
    uint64_t first = 0, last = 0, generation = 0;
    uint32_t references = 0, waiters = 0;
    int result = 0, physicalResult = 0;
    int why = 0;  // a failed job's: SwitchGpuBacking.h WRITER_GONE, WRITER_FAILED or WRITE_REFUSED
    bool registered = false, completed = false;
};

struct SwitchHost1xFailure {
    uint64_t first, last, generation;
    int result, physicalResult, why;
};

struct SwitchHost1xResultState {
    static constexpr uint32_t kBuckets = 256, kRecent = 64, kMaximum = 4096;
    IOLock *lock = nullptr;
    SwitchHost1xResult initial[kRecent] = {};
    SwitchHost1xResult *buckets[kBuckets] = {}, *recent[kRecent] = {}, *free = nullptr;
    uint32_t syncpoint = 0, allocated = kRecent, nextRecent = 0, nextFailure = 0, inspecting = 0;
    uint64_t generation = 1, retiredThrough = 0;
    // A completed job whose record is gone reads as completed, or as its failure while it is among the newest
    // kRecent failures kept here. An older failure pushed out by newer ones reads as completed.
    SwitchHost1xFailure failures[kRecent] = {};
};

// Kernel C++ does not coalesce template inline variables across translation units.
extern SwitchHost1xResultState switch_vic_result_state;
extern SwitchHost1xResultState switch_nvdec_result_state;

template <uint32_t Engine, SwitchHost1xResultState &State =
                               (Engine == SWITCH_GPU_ENGINE_VIC ? switch_vic_result_state : switch_nvdec_result_state)>
class SwitchHost1xResults {
    static constexpr uint32_t kBuckets = SwitchHost1xResultState::kBuckets;
    static constexpr uint32_t kRecent = SwitchHost1xResultState::kRecent;
    static constexpr uint32_t kMaximum = SwitchHost1xResultState::kMaximum;

    static SwitchHost1xResult *find(const switch_gpu_backing_token &token)
    {
        if (token.engine != Engine || token.queue != State.syncpoint)
            return nullptr;
        for (auto *record = State.buckets[token.value % kBuckets]; record; record = record->next)
            if (record->last == token.value && record->generation == token.reset_generation)
                return record;
        return nullptr;
    }

    static void retireRecord(const SwitchHost1xResult &record)
    {
        if (record.last > State.retiredThrough)
            State.retiredThrough = record.last;
        const int physical = __atomic_load_n(&record.physicalResult, __ATOMIC_ACQUIRE);
        if (record.result >= 0 && physical >= 0)
            return;
        State.failures[State.nextFailure] = {record.first,  record.last, record.generation,
                                             record.result, physical,    record.why};
        State.nextFailure = (State.nextFailure + 1) % kRecent;
    }

    static const SwitchHost1xFailure *failure(uint64_t sequence, const uint64_t *generation)
    {
        const SwitchHost1xFailure *found = nullptr;
        for (const auto &entry : State.failures)
            if (entry.generation && entry.first <= sequence && sequence <= entry.last &&
                (generation ? entry.generation == *generation : !found || found->generation < entry.generation))
                found = &entry;
        return found;
    }

    static bool retired(uint64_t sequence, const uint64_t *generation)
    {
        return sequence && sequence <= State.retiredThrough && (!generation || *generation == State.generation);
    }

    static bool retiredToken(const switch_gpu_backing_token &token)
    {
        return token.engine == Engine && token.queue == State.syncpoint &&
               retired(token.value, &token.reset_generation);
    }

    static int retiredResult(uint64_t sequence, const uint64_t *generation)
    {
        const auto *entry = failure(sequence, generation);
        return entry && entry->result < 0 ? entry->result : 1;
    }

    static int retiredPhysical(const switch_gpu_backing_token &token)
    {
        const auto *entry = failure(token.value, &token.reset_generation);
        return entry && entry->physicalResult < 0 ? entry->physicalResult : 1;
    }

    static void drop(SwitchHost1xResult *record)
    {
        if (--record->references)
            return;
        if (record->completed)
            retireRecord(*record);
        if (record->registered) {
            auto **at = &State.buckets[record->last % kBuckets];
            while (*at && *at != record)
                at = &(*at)->next;
            if (*at)
                *at = record->next;
        }
        *record = {};
        record->next = State.free;
        State.free = record;
    }

public:
    static bool start(uint32_t id)
    {
        if (State.lock)
            return State.syncpoint == id;
        State.lock = IOLockAlloc();
        if (!State.lock)
            return false;
        State.syncpoint = id;
        for (auto &record : State.initial) {
            record.next = State.free;
            State.free = &record;
        }
        return true;
    }

    static SwitchHost1xResult *allocate()
    {
        IOLockLock(State.lock);
        auto *record = State.free;
        if (record)
            State.free = record->next;
        const bool grow = !record && State.allocated < kMaximum;
        if (grow)
            ++State.allocated;
        IOLockUnlock(State.lock);
        if (grow) {
            record = IONewZero(SwitchHost1xResult, 1);
            if (!record) {
                IOLockLock(State.lock);
                --State.allocated;
                IOLockUnlock(State.lock);
            }
        }
        if (record) {
            *record = {};
            record->references = 1;
        }
        return record;
    }

    static int prepareLocked(SwitchHost1xResult *record, uint64_t first, uint64_t last, switch_gpu_backing_token *token)
    {
        *token = {last, State.generation, Engine, State.syncpoint};
        const int error = !State.generation ? -75 : record->registered || find(*token) ? -16 : 0;
        if (!error) {
            record->first = first;
            record->last = last;
            record->generation = State.generation;
            record->registered = true;
            record->next = State.buckets[last % kBuckets];
            State.buckets[last % kBuckets] = record;
        }
        return error;
    }

    static int prepare(SwitchHost1xResult *record, uint64_t first, uint64_t last, switch_gpu_backing_token *token)
    {
        if (!record || !first || last < first || !token)
            return -22;
        IOLockLock(State.lock);
        const int error = prepareLocked(record, first, last, token);
        IOLockUnlock(State.lock);
        return error;
    }

    static int acquire(SwitchHost1xResult **owned, uint64_t first, uint64_t last, switch_gpu_backing_token *token)
    {
        if (!owned || !first || last < first || !token)
            return -22;
        IOLockLock(State.lock);
        auto *record = *owned;
        if (record && record->registered) {
            if (record->references > 1 && record->generation == State.generation)
                ++State.generation;
            record->result = -125;
            if (record->waiters)
                IOLockWakeup(State.lock, record, false);
            drop(record);
            *owned = record = nullptr;
        }
        if (!record) {
            record = State.free;
            if (record) {
                State.free = record->next;
            } else if (State.allocated < kMaximum) {
                ++State.allocated;
                IOLockUnlock(State.lock);
                record = IONewZero(SwitchHost1xResult, 1);
                IOLockLock(State.lock);
                if (!record) {
                    --State.allocated;
                    IOLockUnlock(State.lock);
                    return -12;
                }
            } else {
                IOLockUnlock(State.lock);
                return -12;
            }
            *record = {};
            record->references = 1;
            *owned = record;
        }
        const int error = prepareLocked(record, first, last, token);
        IOLockUnlock(State.lock);
        return error;
    }

    static void cancel(SwitchHost1xResult **owned)
    {
        if (!owned || !*owned)
            return;
        IOLockLock(State.lock);
        auto *record = *owned;
        *owned = nullptr;
        if (record->registered && record->references > 1 && record->generation == State.generation) {
            ++State.generation;
        }
        record->result = -125;
        if (record->waiters)
            IOLockWakeup(State.lock, record, false);
        drop(record);
        IOLockUnlock(State.lock);
    }

    static void complete(SwitchHost1xResult **owned, int result)
    {
        if (!owned || !*owned)
            return;
        IOLockLock(State.lock);
        auto *record = *owned;
        *owned = nullptr;
        record->result = result < 0 ? result : 1;
        // failed with its hardware done: its semantic batch failed, a shared event's signaller with it
        if (result < 0 && !record->why)
            record->why = SWITCH_GPU_BACKING_WRITER_GONE;
        record->completed = true;
        if (auto *old = State.recent[State.nextRecent])
            drop(old);
        State.recent[State.nextRecent] = record;
        State.nextRecent = (State.nextRecent + 1) % kRecent;
        if (record->waiters)
            IOLockWakeup(State.lock, record, false);
        IOLockUnlock(State.lock);
    }

    // why: a failed result's (SwitchHost1xStages why)
    static bool physical(SwitchHost1xResult *record, int result, int why = SWITCH_GPU_BACKING_WRITER_FAILED)
    {
        if (!record)
            return false;
        // Lock-free fast path for normal success; pairs with sourceFailure()'s State.inspecting Dekker fence.
        if (result >= 0 && !__atomic_load_n(&State.inspecting, __ATOMIC_ACQUIRE)) {
            int expected = 0;
            if (__atomic_compare_exchange_n(&record->physicalResult, &expected, 1, false, __ATOMIC_SEQ_CST,
                                            __ATOMIC_ACQUIRE)) {
                if (__atomic_load_n(&State.inspecting, __ATOMIC_SEQ_CST)) {
                    IOLockLock(State.lock);
                    IOLockUnlock(State.lock);
                }
                return false;
            }
            if (expected != 0)
                return false;
        }
        IOLockLock(State.lock);
        bool failed = false;
        int cur = __atomic_load_n(&record->physicalResult, __ATOMIC_ACQUIRE);
        while (cur >= 0) {
            const int next = result < 0 ? result : 1;
            if (__atomic_compare_exchange_n(&record->physicalResult, &cur, next, false, __ATOMIC_SEQ_CST,
                                            __ATOMIC_ACQUIRE)) {
                failed = result < 0;
                if (failed)
                    record->why = why;
                break;
            }
        }
        IOLockUnlock(State.lock);
        return failed;
    }

    // switch_gpu_backing_register_failure's: why a failed job failed, kept with its result; 0 once neither its record
    // nor its failure is kept (the backing then reads its status)
    static int why(const switch_gpu_backing_token *token)
    {
        if (!token)
            return 0;
        IOLockLock(State.lock);
        const auto *record = find(*token);
        const auto *retired =
            !record && retiredToken(*token) ? failure(token->value, &token->reset_generation) : nullptr;
        const int found = record ? record->why : retired ? retired->why : 0;
        IOLockUnlock(State.lock);
        return found;
    }

    // Physical completion publishes before releasing the job's bridge; inspection excludes that publication.
    static int sourceFailure(SwitchHost1xResult *record, switch_gpu_bridge *const *bridge,
                             int (*inspect)(const switch_gpu_bridge *))
    {
        if (!record)
            return 0;
        IOLockLock(State.lock);
        __atomic_add_fetch(&State.inspecting, 1u, __ATOMIC_SEQ_CST);
        const int physical = __atomic_load_n(&record->physicalResult, __ATOMIC_SEQ_CST);
        const int result = physical ? physical : *bridge ? inspect(*bridge) : 0;
        __atomic_sub_fetch(&State.inspecting, 1u, __ATOMIC_RELEASE);
        IOLockUnlock(State.lock);
        return result < 0 ? result : 0;
    }

    static int physicalStatus(const switch_gpu_backing_token *token)
    {
        if (!token)
            return -22;
        IOLockLock(State.lock);
        const auto *record = find(*token);
        const int result = record                 ? __atomic_load_n(&record->physicalResult, __ATOMIC_ACQUIRE)
                           : retiredToken(*token) ? retiredPhysical(*token)
                                                  : SWITCH_GPU_BACKING_STALE;
        IOLockUnlock(State.lock);
        return result;
    }

    static void semantic(const switch_gpu_backing_token &token, int result)
    {
        IOLockLock(State.lock);
        if (auto *record = find(token)) {
            record->result = result < 0 ? result : 1;
            if (record->waiters)
                IOLockWakeup(State.lock, record, false);
        }
        IOLockUnlock(State.lock);
    }

    static int status(const switch_gpu_backing_token *token)
    {
        if (!token)
            return -22;
        IOLockLock(State.lock);
        const auto *record = find(*token);
        const int result = record                 ? record->result
                           : retiredToken(*token) ? retiredResult(token->value, &token->reset_generation)
                                                  : SWITCH_GPU_BACKING_STALE;
        IOLockUnlock(State.lock);
        return result;
    }

    static int retain(const switch_gpu_backing_token *token)
    {
        if (!token)
            return -22;
        IOLockLock(State.lock);
        auto *record = find(*token);
        int result = record || retiredToken(*token) ? 0 : SWITCH_GPU_BACKING_STALE;
        if (record) {
            if (record->references == UINT32_MAX)
                result = -75;
            else
                ++record->references;
        }
        IOLockUnlock(State.lock);
        return result;
    }

    static void release(const switch_gpu_backing_token *token)
    {
        if (!token)
            return;
        IOLockLock(State.lock);
        if (auto *record = find(*token))
            drop(record);
        IOLockUnlock(State.lock);
    }

    static int wait(const switch_gpu_backing_token *token)
    {
        if (!token)
            return -22;
        IOLockLock(State.lock);
        auto *record = find(*token);
        if (!record) {
            const int result =
                retiredToken(*token) ? retiredResult(token->value, &token->reset_generation) : SWITCH_GPU_BACKING_STALE;
            IOLockUnlock(State.lock);
            return result;
        }
        if (record->references == UINT32_MAX) {
            IOLockUnlock(State.lock);
            return -75;
        }
        ++record->references;
        ++record->waiters;
        while (!record->result)
            IOLockSleep(State.lock, record, THREAD_UNINT);
        --record->waiters;
        const int result = record->result;
        drop(record);
        IOLockUnlock(State.lock);
        return result;
    }

    static int waitLegacy(uint64_t sequence)
    {
        if (!sequence)
            return 0;
        IOLockLock(State.lock);
        SwitchHost1xResult *found = nullptr;
        for (auto *record = State.buckets[sequence % kBuckets]; record; record = record->next)
            if (record->last == sequence && (!found || found->generation < record->generation))
                found = record;
        if (!found)
            for (auto *bucket : State.buckets)
                for (auto *record = bucket; record; record = record->next)
                    if (record->first <= sequence && sequence <= record->last &&
                        (!found || found->generation < record->generation))
                        found = record;
        if (!found) {
            const int result = retired(sequence, nullptr) ? retiredResult(sequence, nullptr) : SWITCH_GPU_BACKING_STALE;
            IOLockUnlock(State.lock);
            return result == 1 ? 0 : result;
        }
        if (found->references == UINT32_MAX) {
            IOLockUnlock(State.lock);
            return -75;
        }
        ++found->references;
        ++found->waiters;
        while (!found->result)
            IOLockSleep(State.lock, found, THREAD_UNINT);
        --found->waiters;
        const int result = found->result;
        drop(found);
        IOLockUnlock(State.lock);
        return result == 1 ? 0 : result;
    }

    static constexpr switch_gpu_backing_engine engineOps(uint32_t alignment = 64)
    {
        return {status, wait, retain, release, alignment};
    }

    template <class Queue> static int waitLegacyFence(IOLock *lock, const Queue &queue, uint32_t fence)
    {
        if (!lock)
            return -19;
        uint64_t sequence = 0;
        IOLockLock(lock);
        const bool valid = queue.legacySequence(fence, &sequence);
        IOLockUnlock(lock);
        return valid ? waitLegacy(sequence) : -22;
    }

    class Reservation {
    public:
        Reservation() = default;
        Reservation(const Reservation &) = delete;
        Reservation &operator=(const Reservation &) = delete;
        SwitchHost1xResult *value = nullptr;

        ~Reservation()
        {
            cancel(&value);
        }

        int renew()
        {
            cancel(&value);
            value = allocate();
            return value ? 0 : -12;
        }

        int acquire(uint64_t first, uint64_t last, switch_gpu_backing_token *token)
        {
            return SwitchHost1xResults::acquire(&value, first, last, token);
        }

        SwitchHost1xResult *take()
        {
            auto *result = value;
            value = nullptr;
            return result;
        }
    };
};
