// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

struct SwitchSdWriteFence {
    struct Barrier {
        uint64_t target;
        bool failed;
        Barrier *next;
        uint64_t beganNs;
        uint8_t klass;
    };

    uint64_t submitted = 0, completed = 0;
    Barrier *waiters = nullptr;
    bool unreportedFailure = false;

    void begin(Barrier &barrier, uint64_t nowNs, uint8_t klass = 0)
    {
        barrier = {submitted, unreportedFailure, waiters, nowNs, klass};
        waiters = &barrier;
        unreportedFailure = false;
    }

    void finish(uint32_t requests, bool failed)
    {
        if (failed) {
            bool fullyReported = false;
            for (Barrier *b = waiters; b; b = b->next) {
                if (b->target > completed)
                    b->failed = true;
                if (b->target >= completed + requests)
                    fullyReported = true;
            }
            if (!fullyReported)
                unreportedFailure = true;
        }
        completed += requests;
    }

    bool awaiting() const
    {
        for (const Barrier *b = waiters; b; b = b->next) {
            if (b->target > completed)
                return true;
        }
        return false;
    }

    // Every write submitted before the newest unsatisfied barrier (with klass <= maxKlass) began is in that barrier's
    // count; 0 while no such barrier still awaits completions.
    uint64_t awaitedBeforeNs(uint8_t maxKlass = 3) const
    {
        uint64_t latest = 0;
        for (const Barrier *b = waiters; b; b = b->next) {
            if (b->target > completed && b->klass <= maxKlass && b->beganNs > latest)
                latest = b->beganNs;
        }
        return latest;
    }

    uint64_t oldestWaitingNs() const
    {
        uint64_t oldest = 0;
        for (const Barrier *b = waiters; b; b = b->next) {
            if (b->target > completed && (!oldest || b->beganNs < oldest))
                oldest = b->beganNs;
        }
        return oldest;
    }

    void end(Barrier &barrier, bool preserveFailure)
    {
        Barrier **link = &waiters;
        while (*link != &barrier)
            link = &(*link)->next;
        *link = barrier.next;
        if (barrier.failed && preserveFailure)
            unreportedFailure = true;
    }
};
