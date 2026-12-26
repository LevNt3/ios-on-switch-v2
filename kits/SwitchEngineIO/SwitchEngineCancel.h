// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_ENGINE_IO_CANCEL_H
#define SWITCH_ENGINE_IO_CANCEL_H

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include <stddef.h>
#include <stdint.h>

struct SwitchEngineCancelConfig {
    const char *tag;
    const char *retryNote;
    bool lockDuringReset;
    bool (*powerHold)();
    void (*powerRelease)();
    IOLock *(*powerLock)();
    bool (*falconFailed)(char *, size_t);
    void (*formatTimeout)(char *, size_t, uint64_t, int, int);
    void (*describeEngine)(char *, size_t);
    void (*describeHost)(char *, size_t);
    uint32_t (*syncptRead)(uint32_t);
    int (*syncptReleaseThrough)(uint32_t, uint32_t);
    void (*channelTeardown)();
    void (*channelRestart)();
    bool (*engineReset)(bool *);
    bool (*engineBoot)();
    const char *(*engineWedge)();
    uint32_t (*jobsCancel)(uint32_t);
    void (*jobsRecovered)(bool);
};

struct SwitchEngineCancel {
    const SwitchEngineCancelConfig *cfg = nullptr;
    uint32_t syncpt = 0;
    uint64_t fence = 0;
    int error = 0;
    int extra = 0;
    uint64_t elapsedUs = 0;

    bool start(const SwitchEngineCancelConfig *config, uint32_t sp,
               void (*entry)(thread_call_param_t, thread_call_param_t), thread_call_t *call)
    {
        cfg = config;
        syncpt = sp;
        *call = thread_call_allocate_with_options(entry, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
        return *call != nullptr;
    }

    static void stop(thread_call_t *call)
    {
        if (*call) {
            thread_call_cancel_wait(*call);
            thread_call_free(*call);
            *call = nullptr;
        }
    }

    void stalled(thread_call_t call, uint64_t f, int err, uint64_t us, int ex = 0)
    {
        fence = f;
        error = err;
        elapsedUs = us;
        extra = ex;
        thread_call_enter(call);
    }

    void run() const
    {
        char host[200], engine[480], reason[288], whyBuf[256];
        const bool powered = cfg->powerHold();
        IOLock *power = cfg->lockDuringReset ? cfg->powerLock() : nullptr;
        if (power)
            IOLockLock(power);
        if (!powered || !cfg->falconFailed(reason, sizeof(reason)))
            cfg->formatTimeout(reason, sizeof(reason), elapsedUs, error, extra);
        const uint32_t reached = cfg->syncptRead(syncpt);
        if (powered)
            cfg->describeEngine(engine, sizeof(engine));
        else
            snprintf(engine, sizeof(engine), "falcon powered off by sleep");
        cfg->describeHost(host, sizeof(host));
        cfg->channelTeardown();
        bool drained = true;
        const bool reset = !powered || cfg->engineReset(&drained);
        const uint32_t through = cfg->jobsCancel(cfg->syncptRead(syncpt));
        const int released = cfg->syncptReleaseThrough(syncpt, through);
        cfg->channelRestart();
        if (power)
            IOLockUnlock(power);
        const bool back = reset && !released && (!powered || cfg->engineBoot());
        const char *why = back ? "" : "its fences were not released";
        if (!back && !released) {
            IOLock *wedgeLock = power ? power : cfg->powerLock();
            IOLockLock(wedgeLock);
            snprintf(whyBuf, sizeof(whyBuf), "%s", cfg->engineWedge());
            IOLockUnlock(wedgeLock);
            why = whyBuf;
        }
        if (powered)
            cfg->powerRelease();
        IOLog("%s: job fence %llu %s (syncpoint %u at %u); %s; %s; cancelled through fence %u, memory client %s, "
              "engine reset: %s%s\n",
              cfg->tag, fence, reason, syncpt, reached, engine, host, through,
              drained ? "drained" : "did not drain in 10 ms", back ? "running again" : cfg->retryNote, why);
        cfg->jobsRecovered(back);
    }
};

#endif
