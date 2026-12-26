// SPDX-License-Identifier: BSD-2-Clause-Patent
// The CPU governor's state, shared by SwitchPerfGovernor.cpp (the scheduler's callouts, the hints, the owner's take)
// and SwitchPerfGovernorLimits.cpp (the thread side). Each part has one writer, or one lock its writers share that no
// callout and no interrupt filter takes:
//   * the table, built by start() and swapped whole (gConfig[gGeneration & 1]);
//   * each CPU's load slot (SwitchCpuLoad.h), written by that CPU's context-switch callout;
//   * each boost's deadline: the touch filter's, the display gate's, and exec's in the slot of the CPU it ran on with
//     interrupts masked; a foreground role's launch bound the same way;
//   * the tick's stepping state and its published decision: XNU runs deadline_passed on one CPU at a time;
//   * the thermal floor and caps, thermalmonitord's ceiling, the budget, Low Power Mode and the boot window: the thread
//     side under gThreadLock, which publishes them to the callouts as one limits word and one deadline;
//   * the index the DFLL runs: the owner's work loop.
#ifndef SWITCH_PERF_GOVERNOR_STATE_H
#define SWITCH_PERF_GOVERNOR_STATE_H

#include <IOKit/IOLib.h>
#include <stdint.h>
#include "SwitchCpuLoad.h"
#include "SwitchGovernor.h"
#include "SwitchPerfGovernor.h"
#include "SwitchWaitWindows.h"

namespace switchperf {

constexpr unsigned kCpus = kSignalCpus;

struct Config {
    uint32_t khz[SWITCH_GOV_MAX_OPPS];
    uint32_t mv[SWITCH_GOV_MAX_OPPS];
    unsigned count, top, start, cpus;
    switch_gov_tunables tunables;
    switch_wait_tunables waitTunables;
    uint64_t window, logWindow, touchHold, frameHold, launchHold, launchWait;
};

extern Config gConfig[2];
extern uint32_t gGeneration;  // start() only: the config in force is gConfig[gGeneration & 1]
extern bool gRunning;         // start() and stop() only
extern Signal gSignal;
extern void *gCtx;

extern switch_cpu_load gLoad[kCpus];
#if SWITCH_STATS_POWER
// Busy with a utility or background thread (XNU's perfcontrol classes: base priority at or below BASEPRI_UTILITY), the
// work CLPC would keep off the performance cores: logged beside the busy share, not part of the decision.
extern switch_cpu_load gLoadEfficiency[kCpus];
#endif

// A boost's deadline, one writer each: the touch filter, the display gate, exec and a foreground role in the slot of the
// CPU they ran on.
struct alignas(64) Boost {
    uint64_t until;
#if SWITCH_STATS_POWER
    uint32_t hints, wakes;  // since boot, by the same writer
    uint32_t foreground;    // a launch slot's hints from a foreground role
#endif
};

extern Boost gTouch, gFrame, gLaunch[kCpus];

// The launch wait window's bound (SwitchWaitWindows.h), from a foreground role in the slot of the CPU it ran on, and
// whether SpringBoard has started: exec's store, once.
extern uint64_t gLaunchWaitUntil[kCpus];
extern bool gShellStarted;

extern IOLock *gThreadLock;
alignas(64) extern uint32_t gLimits;  // lo | hi << 8
extern uint64_t gBootUntil;           // the boot window's end, 0 once it closed
extern uint64_t gBootSettleUntil;     // post-boot SFI settle cap after System Boot Complete, 0 once quiet or expired
extern bool gBootDone;                // read from any context; written under gThreadLock
extern bool gLowPowerMode;
extern bool gLowLatencyAudio;
extern uint32_t gGameGroupCount;

alignas(64) extern uint32_t gApplied;
extern uint32_t gAppliedKhz;

alignas(64) extern uint32_t gDecided;  // the tick's index | gGeneration << 8
extern uint32_t gWaitWanted;           // SWITCH_WAIT_*: the tick's
extern uint32_t gWaitApplied;          // what the owner last handed to XNU

#if SWITCH_STATS_POWER
extern uint32_t gBootHints;  // under gThreadLock
#endif

inline const Config &config()
{
    return gConfig[__atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE) & 1];
}

inline uint32_t packLimits(unsigned lo, unsigned hi)
{
    return lo | hi << 8;
}

inline unsigned limitsLo(uint32_t limits)
{
    return limits & 0xffu;
}

inline unsigned limitsHi(uint32_t limits)
{
    return limits >> 8 & 0xffu;
}

// The latest boost deadline of any source.
uint64_t boostUntil();
// The latest of the touch's and the missed frame's boosts, and of the launch wait bounds.
uint64_t touchUntil();
uint64_t launchWaitUntil();

// What the owner applies now: the tick's decision, or the top while a boost runs, inside the limits published last.
unsigned indexNow(uint64_t now);

// Wakes the owner from thread context (interrupts masked around it, so this CPU's source has one producer).
void signalHere();

// The thread side (SwitchPerfGovernorLimits.cpp). start(): the boot window, the limits.
void startLimits(IOLock *lock, uint64_t now);
// The owner: the boot window's fallback passed (true once per boot: that take logs it).
bool closeBootWindow(uint64_t now);
// System Boot Complete.
void bootDone();
// The highest index the published limits allow.
unsigned ceiling();

}  // namespace switchperf

#endif
