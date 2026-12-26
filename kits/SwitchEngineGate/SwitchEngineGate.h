// SPDX-License-Identifier: BSD-2-Clause-Patent
// A host1x engine (VIC, NVDEC, NVJPG) that is powered off when idle and on again at its next use, as mainline
// drm/tegra's runtime PM does for VIC and NVDEC (vic.c and nvdec.c: autosuspend 500 ms after the last job; a job holds
// the engine from its submission to its completion). A use powers the engine on if it is off (the engine's `on`:
// partition, clock and reset, the falcon rebooted and proven, its job queue rebased on the syncpoint). The last user
// leaving, or the engine's queue draining, arms a one-shot timer; if it fires with no user and nothing queued, the
// engine parks its queue and powers off (its `off`). Those two events are the only arms, so nothing polls.
//
// A power-on that fails fails that use (`on` logs which step and register); the engine stays off and the next use runs
// the normal power-on. An engine its driver found off outside the gate (lost(): a reset that did not bring it back) is
// off to the gate too, so its next use powers it on. A power-off the hardware refuses is one line and leaves the engine
// parked and unpowered; the next use powers it on and the next idle period powers it off as usual. No failure is held
// for later: nothing is counted, delayed or refused for having failed before.
// Sleep (SC7) goes through the gate too: suspend parks the engine once its queue drains and powers it off, holding new
// users until resume, which powers it on only for a user already waiting.
//
// Platform is SwitchEngineGateKernel.h in the kernel and a model in the host test: lock, unlock, sleep and wake on an
// event under the lock, arm(ms), nowUs(), log(line), and start(fire, context, args...).
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#if ((defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
#define SWITCH_ENGINE_GATE_STATS 1
#else
#define SWITCH_ENGINE_GATE_STATS 0
#endif

enum {
    SWITCH_ENGINE_GATE_OFF = 0,   // off: the engine is powered down
    SWITCH_ENGINE_GATE_BUSY = 1,  // off: work is queued, nothing was done
};

struct SwitchEngineGateOps {
    const char *name;  // the engine's log prefix
    void *engine;
    int (*on)(void *engine);               // 0, or a negative errno (one line saying why): the engine stays off
    int (*off)(void *engine, bool drain);  // SWITCH_ENGINE_GATE_*, or < 0: the hardware refused (parked, unpowered)
};

struct SwitchEngineGateStats {
    uint64_t gates, ungates, lastResumeUs, maxResumeUs;
};

template <class Platform> class SwitchEngineGate {
public:
    static constexpr uint32_t kIdleMs = 3000;

    // The engine is up, idle and powered. False: no lock or timer, and the engine must not publish.
    template <class... Args> bool start(const SwitchEngineGateOps &ops, Args... args)
    {
        ops_ = ops;
        if (!platform_.start(&SwitchEngineGate::fired, this, args...))
            return false;
        asleep_ = false;
        stopped_ = false;
        started_ = true;
        __atomic_store_n(&lastActivityUs_, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&state_, kPowered | kTimerArmed, __ATOMIC_RELEASE);
        armTimerLocked(platform_.nowUs(), kIdleMs);
        return true;
    }

    // Before a job is built for the engine: 0 with the engine powered and held until done(), or why it cannot run.
    int use()
    {
        uint32_t cur = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        while ((cur & (kPowered | kBlocked)) == kPowered) {
            if (__atomic_compare_exchange_n(&state_, &cur, cur + 1, true, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
                return 0;
        }
        return useSlow();
    }

    // The engine's driver found it off outside the gate (a reset that did not bring it back): the next use powers it
    // on. Takes no lock: the driver may hold its own, or the gate's, when it finds out.
    void lost()
    {
        __atomic_fetch_and(&state_, ~kPowered, __ATOMIC_RELEASE);
    }

    void done()
    {
        uint32_t cur = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        uint64_t now = 0;
        bool stamped = false;
        for (;;) {
            const uint32_t users = cur & kUserMask;
            if (users == 1 && !stamped) {
                now = platform_.nowUs();
                __atomic_store_n(&lastActivityUs_, now, __ATOMIC_RELEASE);
                stamped = true;
            }
            const bool needArm = (users == 1) && (cur & kPowered) && !(cur & (kBlocked | kTimerArmed));
            const bool needWake = (users == 1) && (cur & kBlocked);
            if (__atomic_compare_exchange_n(&state_, &cur, cur - 1, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (needArm)
                    armTimer(now, kIdleMs);
                else if (needWake)
                    wakeUsers();
                return;
            }
        }
    }

    // The gate's lock held: the engine stays as it is until release(), with no power-on: no idle power-off, and sleep
    // waits for the release. For a driver's recovery that runs part of its sequence (a falcon's reboot and proof)
    // without the lock.
    void holdLocked()
    {
        __atomic_fetch_add(&state_, 1u, __ATOMIC_ACQ_REL);
        held_++;
    }

    bool holdIfPowered()
    {
        platform_.lock();
        const bool up = powered();
        if (up)
            holdLocked();
        platform_.unlock();
        return up;
    }

    void release()
    {
        platform_.lock();
        const uint64_t now = platform_.nowUs();
        __atomic_store_n(&lastActivityUs_, now, __ATOMIC_RELEASE);
        bool arm = false;
        bool wakeUsersFlag = false;
        uint32_t cur = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint32_t users = cur & kUserMask;
            arm = !asleep_ && !stopped_ && (users == 1) && (cur & kPowered) && !(cur & (kBlocked | kTimerArmed));
            wakeUsersFlag = (users == 1) && (cur & kBlocked);
            const uint32_t next = (cur - 1) | (arm ? kTimerArmed : 0);
            if (__atomic_compare_exchange_n(&state_, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
        }
        if (arm)
            armTimerLocked(now, kIdleMs);
        if (!--held_)
            platform_.wake(&held_);
        if (wakeUsersFlag)
            platform_.wake(&state_);
        platform_.unlock();
    }

    // The engine's queue drained. Takes no lock: the engine may call it under its own.
    void idle()
    {
        const uint64_t now = platform_.nowUs();
        // Sequential consistency orders storing activity before observing kBlocked against expire() setting kBlocked
        // before reading lastActivityUs_.
        __atomic_store_n(&lastActivityUs_, now, __ATOMIC_SEQ_CST);
        uint32_t cur = __atomic_load_n(&state_, __ATOMIC_SEQ_CST);
        for (;;) {
            if (!(cur & kPowered))
                return;
            if (cur & kBlocked) {
                if (cur & kIdlePending)
                    return;
                if (__atomic_compare_exchange_n(&state_, &cur, cur | kIdlePending, true, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE))
                    return;
                continue;
            }
            if (cur & kTimerArmed)
                return;
            if (__atomic_compare_exchange_n(&state_, &cur, cur | kTimerArmed | kIdleArming, true, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                armTimerLocked(now, kIdleMs);
                __atomic_fetch_and(&state_, ~kIdleArming, __ATOMIC_RELEASE);
                return;
            }
        }
    }

    void expire()
    {
        char line[160];
        line[0] = 0;
        platform_.lock();
        if (asleep_ || stopped_ || !(__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kPowered)) {
            waitIdleArming();
            __atomic_fetch_and(&state_, ~(kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
            platform_.unlock();
            return;
        }
        uint32_t cur = __atomic_fetch_or(&state_, kBlocked, __ATOMIC_SEQ_CST) | kBlocked;
        waitIdleArming();
        if (cur & kUserMask) {
            uint32_t rearmMs = 0;
            for (;;) {
                if (!(cur & kPowered)) {
                    __atomic_fetch_and(&state_, ~(kBlocked | kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
                    platform_.unlock();
                    return;
                }
                if (!(cur & kUserMask)) {
                    rearmMs = kIdleMs;
                    const uint32_t next = (cur & ~(kBlocked | kIdlePending)) | kTimerArmed;
                    if (__atomic_compare_exchange_n(&state_, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                        break;
                    continue;
                }
                const uint32_t next = cur & ~(kBlocked | kTimerArmed | kIdlePending);
                if (__atomic_compare_exchange_n(&state_, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    break;
            }
            if (rearmMs)
                armTimerLocked(platform_.nowUs(), rearmMs);
            platform_.unlock();
            return;
        }
        const uint64_t deadline = __atomic_load_n(&deadlineUs_, __ATOMIC_ACQUIRE);
        const uint64_t activity = __atomic_load_n(&lastActivityUs_, __ATOMIC_SEQ_CST);
        if (activity) {
            const uint64_t now = platform_.nowUs();
            // now < deadline only occurs in host tests firing the timer directly without advancing a stub clock.
            if (now >= deadline && now >= activity && now - activity < kIdleUs) {
                const uint64_t remUs = kIdleUs - (now - activity);
                const uint32_t remMs = static_cast<uint32_t>((remUs + 999) / 1000);
                const uint32_t rearmMs = remMs ? remMs : 1;
                armTimerLocked(now, rearmMs);
                cur = __atomic_load_n(&state_, __ATOMIC_RELAXED);
                while (!__atomic_compare_exchange_n(&state_, &cur, (cur & ~(kBlocked | kIdlePending)) | kTimerArmed,
                                                    true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                }
                platform_.unlock();
                return;
            }
        }
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kPowered) {
            const int result = ops_.off(ops_.engine, false);
            if (result == SWITCH_ENGINE_GATE_OFF) {
                __atomic_store_n(&lastActivityUs_, 0, __ATOMIC_RELAXED);
                __atomic_fetch_and(&state_, ~(kPowered | kBlocked | kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
                count(line, sizeof(line));
            } else if (result < 0) {
                __atomic_store_n(&lastActivityUs_, 0, __ATOMIC_RELAXED);
                __atomic_fetch_and(&state_, ~(kPowered | kBlocked | kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
                snprintf(line, sizeof(line),
                         "%s: idle power-off refused by the hardware (%d); parked unpowered, the next use powers it on",
                         ops_.name, result);
            } else {
                uint32_t rearmMs = 0;
                cur = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
                for (;;) {
                    const bool idleRaced = (cur & kIdlePending) != 0;
                    rearmMs = idleRaced ? kIdleMs : 0;
                    uint32_t next = cur & ~(kBlocked | kIdlePending);
                    if (idleRaced)
                        next |= kTimerArmed;
                    else
                        next &= ~kTimerArmed;
                    if (__atomic_compare_exchange_n(&state_, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                        break;
                }
                if (rearmMs)
                    armTimerLocked(platform_.nowUs(), rearmMs);
            }
        } else {
            __atomic_fetch_and(&state_, ~(kBlocked | kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
        }
        platform_.unlock();
        if (line[0])
            platform_.log(line);
    }

    int suspend()
    {
        return suspendImpl(false);
    }

    int drainAndSuspend()
    {
        return suspendImpl(true);
    }

    // The engine's `on` restores what its own resume could not (its address space).
    void resume()
    {
        platform_.lock();
        if (stopped_) {
            platform_.unlock();
            return;
        }
        asleep_ = false;
        int error = 0;
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kUserMask)
            error = powerOn(0);
        if (error != 0)
            __atomic_fetch_and(&state_, ~kPowered, __ATOMIC_RELEASE);
        bool arm = false;
        uint32_t cur = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        for (;;) {
            arm = !error && (cur & kPowered) && !(cur & kUserMask) && !(cur & kTimerArmed);
            const uint32_t next = (cur & ~(kBlocked | kIdlePending)) | (arm ? kTimerArmed : 0);
            if (__atomic_compare_exchange_n(&state_, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
        }
        if (arm)
            armTimerLocked(platform_.nowUs(), kIdleMs);
        platform_.wake(&asleep_);
        platform_.unlock();
    }

    void stop()
    {
        if (!started_)
            return;
        platform_.lock();
        if (stopped_) {
            platform_.unlock();
            return;
        }
        stopped_ = true;
        asleep_ = true;
        __atomic_fetch_or(&state_, kBlocked, __ATOMIC_SEQ_CST);
        waitIdleArming();
        platform_.cancel();
        __atomic_fetch_and(&state_, ~(kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
        platform_.wake(&asleep_);
        platform_.wake(&held_);
        platform_.wake(&state_);
        platform_.unlock();
        // Unlock before thread_call_cancel_wait so an active expire() waiting on platform_.lock() can exit.
        platform_.stop();
        started_ = false;
    }

    // For lines that read the engine's registers: they must not while it is off.
    bool powered() const
    {
        return (__atomic_load_n(&state_, __ATOMIC_RELAXED) & kPowered) != 0;
    }

    SwitchEngineGateStats stats() const
    {
        return stats_;
    }

    Platform &platform()
    {
        return platform_;
    }

private:
    static constexpr uint64_t kIdleUs = static_cast<uint64_t>(kIdleMs) * 1000;
    static constexpr uint32_t kPowered = 1u << 31;
    static constexpr uint32_t kBlocked = 1u << 30;
    static constexpr uint32_t kTimerArmed = 1u << 29;
    static constexpr uint32_t kIdlePending = 1u << 28;
    static constexpr uint32_t kIdleArming = 1u << 27;
    static constexpr uint32_t kUserMask = kIdleArming - 1;

    static void fired(void *gate)
    {
        static_cast<SwitchEngineGate *>(gate)->expire();
    }

    void waitIdleArming()
    {
        while (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kIdleArming) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
        }
    }

    void armTimerLocked(uint64_t now, uint32_t ms)
    {
        __atomic_store_n(&deadlineUs_, now + static_cast<uint64_t>(ms) * 1000, __ATOMIC_RELEASE);
        platform_.arm(ms);
    }

    void armTimer(uint64_t now, uint32_t ms)
    {
        platform_.lock();
        if (!asleep_ && !stopped_) {
            uint32_t cur = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
            for (;;) {
                if (!(cur & kPowered) || (cur & (kBlocked | kTimerArmed | kUserMask)))
                    break;
                if (__atomic_compare_exchange_n(&state_, &cur, cur | kTimerArmed, true, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE)) {
                    armTimerLocked(now, ms);
                    break;
                }
            }
        }
        platform_.unlock();
    }

    void wakeUsers()
    {
        platform_.lock();
        platform_.wake(&state_);
        platform_.unlock();
    }

    int suspendImpl(bool drainUsers)
    {
        platform_.lock();
        asleep_ = true;
        __atomic_fetch_or(&state_, kBlocked, __ATOMIC_SEQ_CST);
        waitIdleArming();
        platform_.cancel();
        __atomic_fetch_and(&state_, ~(kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
        // Unlock around cancelWait so an already-dispatched expire() blocked on platform_.lock() can observe asleep_
        // and exit before suspend returns, preventing it from running after resume().
        platform_.unlock();
        platform_.cancelWait();
        platform_.lock();
        while (held_ || (drainUsers && (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kUserMask) != 0)) {
            if (held_)
                platform_.sleep(&held_);
            else
                platform_.sleep(&state_);
        }
        int result = 0;
        char line[160];
        line[0] = 0;
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kPowered) {
            result = ops_.off(ops_.engine, true);
            if (result == SWITCH_ENGINE_GATE_OFF) {
                __atomic_store_n(&lastActivityUs_, 0, __ATOMIC_RELAXED);
                __atomic_fetch_and(&state_, ~(kPowered | kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
            } else {
                __atomic_fetch_and(&state_, ~(kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
                snprintf(line, sizeof(line), "%s: suspend power-off failed (%d); engine stays marked powered",
                         ops_.name, result);
            }
        } else {
            __atomic_store_n(&lastActivityUs_, 0, __ATOMIC_RELAXED);
            __atomic_fetch_and(&state_, ~(kTimerArmed | kIdlePending), __ATOMIC_RELEASE);
        }
        platform_.unlock();
        if (line[0])
            platform_.log(line);
        return result;
    }

    int useSlow()
    {
        platform_.lock();
        while (asleep_ && !stopped_)
            platform_.sleep(&asleep_);
        if (stopped_) {
            platform_.unlock();
            return -19;
        }
        const int error = powerOn(1);
        platform_.unlock();
        return error;
    }

    int powerOn(uint32_t addUsers)
    {
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) & kPowered) {
            if (addUsers)
                __atomic_fetch_add(&state_, addUsers, __ATOMIC_ACQ_REL);
            return 0;
        }
#if SWITCH_ENGINE_GATE_STATS
        const uint64_t began = platform_.nowUs();
#endif
        if (const int error = ops_.on(ops_.engine))
            return error;
        uint32_t cur = __atomic_load_n(&state_, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&state_, &cur, (cur | kPowered) + addUsers, true, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED)) {
        }
#if SWITCH_ENGINE_GATE_STATS
        const uint64_t us = platform_.nowUs() - began;
        stats_.ungates++;
        stats_.lastResumeUs = us;
        stats_.maxResumeUs = us > stats_.maxResumeUs ? us : stats_.maxResumeUs;
#endif
        return 0;
    }

    // The DEVELOPMENT line for a power-off: cycles so far, the last and the longest power-on.
    void count(char *line, size_t size)
    {
#if SWITCH_ENGINE_GATE_STATS
        stats_.gates++;
        snprintf(line, size, "%s: idle power off: gates=%llu ungates=%llu resume=%lluus max=%lluus", ops_.name,
                 static_cast<unsigned long long>(stats_.gates), static_cast<unsigned long long>(stats_.ungates),
                 static_cast<unsigned long long>(stats_.lastResumeUs),
                 static_cast<unsigned long long>(stats_.maxResumeUs));
#else
        (void)line, (void)size;
#endif
    }

    Platform platform_;
    SwitchEngineGateOps ops_ = {};
    SwitchEngineGateStats stats_ = {};
    uint64_t lastActivityUs_ = 0, deadlineUs_ = 0;
    uint32_t state_ = 0, held_ = 0;
    bool asleep_ = false, stopped_ = false, started_ = false;
};
