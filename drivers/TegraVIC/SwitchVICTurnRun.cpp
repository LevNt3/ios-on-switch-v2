// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwitchVICTurnRun.h"

#if TEGRA_VIC_PROBES
#include <IOKit/IOLib.h>
#include <os/log.h>
#include <string.h>
#include <sys/proc.h>
#include "SwitchVICTurn.h"
#include "../NativeMobileDisplay/SwitchLandscapeRunABI.h"

extern "C" void proc_selfname(char *buf, int size);
extern "C" IOReturn switch_display_landscape_run_call(const IOExternalMethodArguments *) __attribute__((weak));

namespace {
SwitchVICTurnCounters gCounters;
int gTestPid = -1;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
constexpr unsigned kShapes = 32;
uint64_t gShapes[kShapes];

uint64_t shapeOf(const TegraVICRequest &r, const TegraVICSurfaceDesc &s, const TegraVICSurfaceDesc &d, int pid)
{
    uint64_t h = 1469598103934665603ull;
    const uint64_t words[] = {uint64_t(pid),
                              r.flags & 0x7ff,
                              s.fourcc,
                              uint64_t(s.width) << 32 | s.height,
                              d.fourcc,
                              uint64_t(d.width) << 32 | d.height,
                              uint64_t(!!r.src_event_port) << 2 | uint64_t(!!r.dst_event_port) << 1 | !!r.cb_fn};
    for (const uint64_t w : words)
        h = (h ^ w) * 1099511628211ull;
    return h | 1;
}

// True the first time a shape is seen (the table full: never again).
bool firstOf(uint64_t shape)
{
    for (auto &slot : gShapes) {
        uint64_t seen = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        if (seen == shape)
            return false;
        if (!seen && __atomic_compare_exchange_n(&slot, &seen, shape, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
        if (seen == shape)
            return false;
    }
    return false;
}

void fourcc(char out[5], uint32_t f)
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = char(f >> (24 - 8 * i));
    out[4] = 0;
}
#endif
}  // namespace

void switch_vic_turn_request_seen(const TegraVICRequest &r, const TegraVICSurfaceDesc &s, const TegraVICSurfaceDesc &d,
                                  int pid)
{
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
    if (!firstOf(shapeOf(r, s, d, pid)))
        return;
    char name[32] = {}, from[5], to[5];
    proc_selfname(name, sizeof(name));
    fourcc(from, s.fourcc);
    fourcc(to, d.fourcc);
    char line[256];
    snprintf(
        line, sizeof(line),
        "TegraVIC: request shape: %s[%d] transform %llu '%s' %ux%u src %llu,%llu %llux%llu (16.16) -> '%s' %ux%u "
        "dst %u,%u %ux%u; events src %u (wait %llu signal %llu) dst %u (wait %llu signal %llu); callback %d skip %d",
        name, pid, r.flags & TEGRA_VIC_REQ_TRANSFORM, from, s.width, s.height, r.src_x, r.src_y, r.src_w, r.src_h, to,
        d.width, d.height, r.dst_x, r.dst_y, r.dst_w, r.dst_h, r.src_event_port, r.src_wait, r.src_signal,
        r.dst_event_port, r.dst_wait, r.dst_signal, r.cb_fn != 0, (r.flags & TEGRA_VIC_REQ_SKIP_CALLBACK) != 0);
    os_log(OS_LOG_DEFAULT, "%s", line);
#else
    (void)r;
    (void)s;
    (void)d;
    (void)pid;
#endif
}

bool switch_vic_is_backboardd()
{
    char name[32] = {};
    proc_selfname(name, sizeof(name));
    return strcmp(name, "backboardd") == 0;
}

uint8_t switch_vic_turn_origin_cached(bool isBackboardd, int pid)
{
    if (isBackboardd)
        return SWITCH_DISPLAY_LANDSCAPE_ORIGIN_DISPLAY_SERVER;
    return pid == __atomic_load_n(&gTestPid, __ATOMIC_RELAXED) ? SWITCH_DISPLAY_LANDSCAPE_ORIGIN_TEST
                                                               : SWITCH_DISPLAY_LANDSCAPE_ORIGIN_OTHER;
}

uint8_t switch_vic_turn_origin(int pid)
{
    return switch_vic_turn_origin_cached(switch_vic_is_backboardd(), pid);
}

void switch_vic_turn_count(uint8_t origin, bool submitted, bool turned, bool eventTurn, uint64_t ticks)
{
    const unsigned at = origin < 3 ? origin : SWITCH_DISPLAY_LANDSCAPE_ORIGIN_OTHER;
    if (submitted)
        __atomic_add_fetch(&gCounters.jobs[at], 1u, __ATOMIC_RELAXED);
    if (turned)
        __atomic_add_fetch(&gCounters.turns[at], 1u, __ATOMIC_RELAXED);
    if (eventTurn)
        __atomic_add_fetch(&gCounters.eventTurns[at], 1u, __ATOMIC_RELAXED);
    if (ticks)
        __atomic_add_fetch(&gCounters.ticks, ticks, __ATOMIC_RELAXED);
}

extern "C" void switch_vic_turn_counters(SwitchVICTurnCounters *out)
{
    for (unsigned i = 0; i != 3; ++i) {
        out->jobs[i] = __atomic_load_n(&gCounters.jobs[i], __ATOMIC_RELAXED);
        out->turns[i] = __atomic_load_n(&gCounters.turns[i], __ATOMIC_RELAXED);
        out->eventTurns[i] = __atomic_load_n(&gCounters.eventTurns[i], __ATOMIC_RELAXED);
    }
    out->ticks = __atomic_load_n(&gCounters.ticks, __ATOMIC_RELAXED);
}

// The connection that holds each of PORTRAIT and COPY, which change the display's routing until their frame ends run out
static const void *gHeldBy[2];

static int holdIndex(uint32_t op)
{
    return op == SWITCH_DISPLAY_LANDSCAPE_PORTRAIT ? 0 : op == SWITCH_DISPLAY_LANDSCAPE_COPY ? 1 : -1;
}

static void landscapeHoldEnd(uint32_t op)
{
    SwitchDisplayLandscapeRequest request = {SWITCH_DISPLAY_LANDSCAPE_RUN_MAGIC, op, 0, 0};
    SwitchDisplayLandscapeReply reply = {};
    IOExternalMethodArguments args = {};
    args.structureInput = &request;
    args.structureInputSize = sizeof(request);
    args.structureOutput = &reply;
    args.structureOutputSize = sizeof(reply);
    if (switch_display_landscape_run_call)
        (void)switch_display_landscape_run_call(&args);
}

void switch_vic_landscape_release(const void *client)
{
    static const uint32_t ops[2] = {SWITCH_DISPLAY_LANDSCAPE_PORTRAIT, SWITCH_DISPLAY_LANDSCAPE_COPY};
    for (uint32_t op : ops) {
        const void *expected = client;
        if (__atomic_compare_exchange_n(&gHeldBy[holdIndex(op)], &expected, nullptr, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            landscapeHoldEnd(op);
    }
}

// FORCE, PORTRAIT and COPY are held for the calling connection (TegraVIC drops them when that connection closes);
// SAMPLE and QUERY are the display's.
IOReturn switch_vic_landscape_call(const void *client, const IOExternalMethodArguments *a)
{
    const auto *request = static_cast<const SwitchDisplayLandscapeRequest *>(a->structureInput);
    if (a->scalarInputCount || a->scalarOutputCount || a->structureInputSize != sizeof(*request) || !request ||
        request->magic != SWITCH_DISPLAY_LANDSCAPE_RUN_MAGIC || request->reserved)
        return kIOReturnBadArgument;
    __atomic_store_n(&gTestPid, proc_selfpid(), __ATOMIC_RELAXED);
    if (request->op == SWITCH_DISPLAY_LANDSCAPE_FORCE) {
        if (request->value & ~(SWITCH_DISPLAY_TRAIT_OVERLAY_BLOCK_YUV | SWITCH_DISPLAY_TRAIT_COLUMN_SCAN_YUV |
                               SWITCH_DISPLAY_TRAIT_OFFSET_CROP))
            return kIOReturnBadArgument;
        if (request->value)
            switch_display_traits_force(request->value, client);
        else
            switch_display_traits_release(client);
        return kIOReturnSuccess;
    }
    if (!switch_display_landscape_run_call)
        return kIOReturnUnsupported;
    const IOReturn result = switch_display_landscape_run_call(a);
    if (const int hold = holdIndex(request->op); hold >= 0 && result == kIOReturnSuccess)
        __atomic_store_n(&gHeldBy[hold], request->value ? client : nullptr, __ATOMIC_RELEASE);
    return result;
}
#endif
