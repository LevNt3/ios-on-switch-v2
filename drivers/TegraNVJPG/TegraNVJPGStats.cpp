// SPDX-License-Identifier: BSD-2-Clause-Patent
// See TegraNVJPGStats.h. Debug kernels only: a release kernel has none of this code or its strings.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <os/log.h>
#include "TegraNVJPGStats.h"
#if TEGRA_NVJPG_PROBES
#include "../../kits/SwitchTime/SwitchTime.h"

namespace {
IOLock *gLock;

#if TEGRA_NVJPG_STATS
struct {
    uint64_t windowStart, decodes, refused, failed, engineUs, cpuUs, pixels, bytes;
} gWindow;
#endif

struct Process {
    int pid;
    TegraNVJPGRouteCounts counts;
};

Process gByProcess[8];

uint64_t activity(const TegraNVJPGRouteCounts &c)
{
    return __atomic_load_n(&c.decodes, __ATOMIC_RELAXED) + __atomic_load_n(&c.failed, __ATOMIC_RELAXED) +
           __atomic_load_n(&c.refused, __ATOMIC_RELAXED);
}

void zeroCounts(TegraNVJPGRouteCounts &c)
{
    __atomic_store_n(&c.decodes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&c.formats, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&c.failed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&c.refused, 0, __ATOMIC_RELAXED);
    for (uint64_t &v : c.asked)
        __atomic_store_n(&v, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&c.outputMaps, 0, __ATOMIC_RELAXED);
    for (uint64_t &v : c.routes)
        __atomic_store_n(&v, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&c.cancelled, 0, __ATOMIC_RELAXED);
}

// Fast lock-free lookup for active processes; only new PIDs take gLock to claim or evict the least active slot.
TegraNVJPGRouteCounts &slotOf(int pid)
{
    if (pid > 0) {
        for (auto &entry : gByProcess) {
            if (__atomic_load_n(&entry.pid, __ATOMIC_ACQUIRE) == pid)
                return entry.counts;
        }
    }
    IOLockLock(gLock);
    Process *slot = &gByProcess[0];
    for (auto &entry : gByProcess) {
        if (__atomic_load_n(&entry.pid, __ATOMIC_RELAXED) == pid) {
            IOLockUnlock(gLock);
            return entry.counts;
        }
        if (activity(entry.counts) < activity(slot->counts))
            slot = &entry;
    }
    zeroCounts(slot->counts);
    __atomic_store_n(&slot->pid, pid, __ATOMIC_RELEASE);
    IOLockUnlock(gLock);
    return slot->counts;
}

void ask(TegraNVJPGRouteCounts &c, uint32_t format)
{
    if (format < TEGRA_NVJPG_OUT_COUNT)
        __atomic_fetch_add(&c.asked[format], 1, __ATOMIC_RELAXED);
}
}  // namespace

bool tegra_nvjpg_stats_start(void)
{
    for (auto &entry : gByProcess)
        entry.pid = -1;
    gLock = IOLockAlloc();
    return gLock != nullptr;
}

void tegra_nvjpg_count_route(int pid, uint32_t route)
{
    TegraNVJPGRouteCounts &c = slotOf(pid);
    if (route < sizeof(c.routes) / sizeof(c.routes[0]))
        __atomic_fetch_add(&c.routes[route], 1, __ATOMIC_RELAXED);
}

void tegra_nvjpg_count_cancelled(int pid)
{
    __atomic_fetch_add(&slotOf(pid).cancelled, 1, __ATOMIC_RELAXED);
}

void switch_nvjpg_count_mapping(int pid)
{
    __atomic_fetch_add(&slotOf(pid).outputMaps, 1, __ATOMIC_RELAXED);
}

void tegra_nvjpg_count_refused(int pid, uint32_t format)
{
#if TEGRA_NVJPG_STATS
    __atomic_fetch_add(&gWindow.refused, 1, __ATOMIC_RELAXED);
#endif
    TegraNVJPGRouteCounts &c = slotOf(pid);
    __atomic_fetch_add(&c.refused, 1, __ATOMIC_RELAXED);
    ask(c, format);
}

void tegra_nvjpg_count_job(int pid, uint32_t format, bool failed, uint64_t engineUs, uint64_t cpuUs, uint64_t pixels,
                           uint64_t bytes)
{
#if TEGRA_NVJPG_STATS
    __atomic_fetch_add(&gWindow.decodes, 1, __ATOMIC_RELAXED);
    if (failed)
        __atomic_fetch_add(&gWindow.failed, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gWindow.engineUs, engineUs, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gWindow.cpuUs, cpuUs, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gWindow.pixels, pixels, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gWindow.bytes, bytes, __ATOMIC_RELAXED);
#else
    (void)engineUs;
    (void)cpuUs;
    (void)pixels;
    (void)bytes;
#endif
    TegraNVJPGRouteCounts &c = slotOf(pid);
    ask(c, format);
    if (failed) {
        __atomic_fetch_add(&c.failed, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&c.decodes, 1, __ATOMIC_RELAXED);
        __atomic_fetch_or(&c.formats, 1ull << format, __ATOMIC_RELAXED);
    }
}

void tegra_nvjpg_counts_of(int pid, TegraNVJPGRouteCounts *out)
{
    *out = {};
    IOLockLock(gLock);
    for (const auto &entry : gByProcess) {
        if (__atomic_load_n(&entry.pid, __ATOMIC_ACQUIRE) == pid) {
            out->decodes = __atomic_load_n(&entry.counts.decodes, __ATOMIC_RELAXED);
            out->formats = __atomic_load_n(&entry.counts.formats, __ATOMIC_RELAXED);
            out->failed = __atomic_load_n(&entry.counts.failed, __ATOMIC_RELAXED);
            out->refused = __atomic_load_n(&entry.counts.refused, __ATOMIC_RELAXED);
            for (size_t i = 0; i < TEGRA_NVJPG_OUT_COUNT; ++i)
                out->asked[i] = __atomic_load_n(&entry.counts.asked[i], __ATOMIC_RELAXED);
            out->outputMaps = __atomic_load_n(&entry.counts.outputMaps, __ATOMIC_RELAXED);
            for (size_t i = 0; i < 4; ++i)
                out->routes[i] = __atomic_load_n(&entry.counts.routes[i], __ATOMIC_RELAXED);
            out->cancelled = __atomic_load_n(&entry.counts.cancelled, __ATOMIC_RELAXED);
        }
    }
    IOLockUnlock(gLock);
}

#if TEGRA_NVJPG_STATS
void tegra_nvjpg_stats_line(void)
{
    const uint64_t now = switch_now_us();
    const uint64_t start = __atomic_load_n(&gWindow.windowStart, __ATOMIC_RELAXED);
    if (start && now - start < 5000000)
        return;
    IOLockLock(gLock);
    if (!gWindow.windowStart)
        __atomic_store_n(&gWindow.windowStart, now, __ATOMIC_RELAXED);
    const uint64_t decodes = __atomic_load_n(&gWindow.decodes, __ATOMIC_RELAXED);
    const uint64_t refused = __atomic_load_n(&gWindow.refused, __ATOMIC_RELAXED);
    if (now - gWindow.windowStart < 5000000 || !(decodes + refused)) {
        IOLockUnlock(gLock);
        return;
    }
    const uint64_t windowStart = gWindow.windowStart;
    __atomic_store_n(&gWindow.windowStart, now, __ATOMIC_RELAXED);
    const uint64_t wDecodes = __atomic_exchange_n(&gWindow.decodes, 0, __ATOMIC_RELAXED);
    const uint64_t wRefused = __atomic_exchange_n(&gWindow.refused, 0, __ATOMIC_RELAXED);
    const uint64_t wFailed = __atomic_exchange_n(&gWindow.failed, 0, __ATOMIC_RELAXED);
    const uint64_t wEngineUs = __atomic_exchange_n(&gWindow.engineUs, 0, __ATOMIC_RELAXED);
    const uint64_t wCpuUs = __atomic_exchange_n(&gWindow.cpuUs, 0, __ATOMIC_RELAXED);
    const uint64_t wPixels = __atomic_exchange_n(&gWindow.pixels, 0, __ATOMIC_RELAXED);
    const uint64_t wBytes = __atomic_exchange_n(&gWindow.bytes, 0, __ATOMIC_RELAXED);
    IOLockUnlock(gLock);
    uint64_t waitsUnlocked = 0;
    tegra_nvjpg_lock_counts(&waitsUnlocked);
    char line[280];
    const uint64_t n = wDecodes ? wDecodes : 1;
    snprintf(line, sizeof(line),
             "TegraNVJPG: %llus decodes=%llu refused=%llu failed=%llu engine=%lluus/decode cpu=%lluus/decode "
             "pixels=%lluK/decode scan=%lluKB/decode unlocked_waits=%llu",
             (now - windowStart) / 1000000, wDecodes, wRefused, wFailed, wEngineUs / n, wCpuUs / n, wPixels / n / 1000,
             wBytes / n / 1024, waitsUnlocked);
    os_log(OS_LOG_DEFAULT, "%s", line);
}

void tegra_nvjpg_note_route(uint32_t route, bool held, uint32_t rowBytes, uint32_t yLog2, uint32_t pages,
                            const nvjpg_dec_drv_pic_setup_s *setup, uint32_t width, uint32_t height)
{
    static uint32_t noted;
    static const char *const kRoutes[] = {"rows", "copy engine into rows", "copy engine into blocks", "tile probe"};
    const uint32_t bit = 1u << (((route & 15) << 1) | (held ? 1u : 0u));
    if (__atomic_fetch_or(&noted, bit, __ATOMIC_RELAXED) & bit)
        return;
    char line[280];
    snprintf(line, sizeof(line),
             "TegraNVJPG: decode by %s: %ux%u into a destination GM20B %s (row bytes %u, y_log2 %u), %u backing pages; "
             "NVJPG told tile mode %d block height %d, its rows %d bytes apart",
             route < sizeof(kRoutes) / sizeof(kRoutes[0]) ? kRoutes[route] : "?", width, height,
             held ? "decided block-linear" : "did not lay out block-linear", rowBytes, yLog2, pages, setup->tile_mode,
             setup->block_linear_height, setup->output_stride_luma);
    if (held)
        os_log(OS_LOG_DEFAULT, "%s", line);
    else
        IOLog("%s\n", line);
}
#endif
#endif
