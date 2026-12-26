// SPDX-License-Identifier: BSD-2-Clause-Patent

#if SWITCH_STATS_POWER
namespace {
constexpr uint32_t kMcLatencyAllowanceDc = 0x2e8, kMcDisPtsaRate = 0x41c;
}
#endif

unsigned SwitchEMC::reconcileRate(uint32_t observed, bool quiesced)
{
    const unsigned row = switch_emc_row(khz, count, observed);
    if (row < count && !quiesced)
        return row;
    const unsigned target = topRow();
    memoryDirty = true;
    __atomic_store_n(&memoryDirtyPublished, true, __ATOMIC_RELEASE);
    if (!programMemory(quiesced ? khz[target] : observed, khz[target], true))
        uncoveredDisplayMemory(observed, "the move to the top rate");
    unsigned restored = observed;
    const int refused = row != target ? tegra_bpmp_emc_set(khz[target], &restored) : 0;
    const unsigned now = switch_emc_row(khz, count, restored);
    if (refused || now >= count) {
        const uint32_t running = refused ? observed : restored;
        if (!programMemory(running, running, true))
            uncoveredDisplayMemory(running, "the BPMP did not restore a rate in the table");
        programGpuMc(running);
        return row < count ? row : cur;
    }
    if (!programMemory(restored, restored, true))
        uncoveredDisplayMemory(restored, "the restored rate");
    programGpuMc(restored);
    return now;
}

SwitchEMCMove SwitchEMC::moveTo(unsigned asked, switch_emc_reason reason)
{
    if (asleep) {
        os_log_error(OS_LOG_DEFAULT, "SwitchEMC: a move to %u kHz asked while paused for sleep; staying at %u kHz",
                     asked < count ? khz[asked] : 0, khz[cur]);
        return {SwitchEMCMove::kAsleep};
    }
    if (reason != SWITCH_EMC_REASON_DISPLAY_MEMORY)
        drainPendingMemory();
    unsigned index = asked;
    const unsigned floor = switch_display::row(khz, count, __atomic_load_n(&gDisplayBytes, __ATOMIC_ACQUIRE));
    if (floor >= count)
        index = count - 1;
    else if (index < floor)
        index = floor;
    index = memoryFloor(index);
    if (index >= count || !programMemory(khz[cur], khz[index])) {
#if SWITCH_STATS_POWER
        refusals++;
#endif
        if (!planRefusalLogged) {
            os_log_error(OS_LOG_DEFAULT,
                         "SwitchEMC: the display memory plan carries no move to %u kHz; staying at %u kHz",
                         index < count ? khz[index] : 0, khz[cur]);
        }
        planRefusalLogged = true;
        return {SwitchEMCMove::kNotReached};
    }
    if (index == cur)
        return {SwitchEMCMove::kMoved};
    unsigned now = 0;
#if SWITCH_STATS_POWER
    const bool watch = !bpmpChangeLogged && __atomic_load_n(&memoryQualified, __ATOMIC_ACQUIRE);
    const uint32_t laBefore = watch ? uint32_t(mcRegs[kMcLatencyAllowanceDc / 4]) : 0;
    const uint32_t ptsaBefore = watch ? uint32_t(mcRegs[kMcDisPtsaRate / 4]) : 0;
#endif
    const int err = tegra_bpmp_emc_set(khz[index], &now);
    if (err) {
#if SWITCH_STATS_POWER
        refusals++;
#endif
        if (!refusalLogged) {
            os_log_error(OS_LOG_DEFAULT, "SwitchEMC: the BPMP refused %u kHz (%d); staying at %u kHz", khz[index], err,
                         khz[cur]);
        }
        refusalLogged = true;
        (void)programMemory(khz[cur], khz[cur], true);
        return {SwitchEMCMove::kNotReached};
    }
#if SWITCH_STATS_POWER
    if (watch)
        bpmpChangeLogged = logBpmpChange(khz[index], now, laBefore, ptsaBefore);
#endif
    const unsigned actual = reconcileRate(now);
#if SWITCH_STATS_POWER
    account(mach_absolute_time());
    moves++;
    logMove(cur, actual, asked, reason);
#endif
    cur = actual;
    __atomic_store_n(&curPublished, cur, __ATOMIC_RELEASE);
    noteRate();
    if (!programMemory(khz[cur], khz[cur], true))
        uncoveredDisplayMemory(khz[cur], "the rate the BPMP set");
    programGpuMc(khz[cur]);
    return {cur >= index ? SwitchEMCMove::kMoved : SwitchEMCMove::kNotReached};
}

#if SWITCH_STATS_POWER
void SwitchEMC::logMove(unsigned from, unsigned to, unsigned asked, switch_emc_reason reason) const
{
    static const char *const kReasons[] = {"ACTMON",         "a hint or submit", "display bandwidth",
                                           "display memory", "governor start",   "the CPU tick's stop"};
    const unsigned floor = memoryFloor(0);
    os_log(OS_LOG_DEFAULT, "SwitchEMC: %u -> %u kHz, %s asked %u kHz; display floor %u kHz for %llu MB/s", khz[from],
           khz[to], kReasons[reason], asked < count ? khz[asked] : 0, floor < count ? khz[floor] : 0,
           static_cast<unsigned long long>(floorBytes() / 1000000));
}

// Whether the BPMP firmware's own rate change sets another rate than asked, or rewrites head A's latency allowance
// (TRM 18.11.1.266) or PTSA rate (18.11.1.224) that the display memory plan programmed just before it. The first change
// that does either is logged.
bool SwitchEMC::logBpmpChange(unsigned asked, unsigned set, uint32_t laBefore, uint32_t ptsaBefore)
{
    const uint32_t la = mcRegs[kMcLatencyAllowanceDc / 4], ptsa = mcRegs[kMcDisPtsaRate / 4];
    if (set == asked && la == laBefore && ptsa == ptsaBefore)
        return false;
    os_log(OS_LOG_DEFAULT,
           "SwitchEMC: the BPMP rate change asked %u kHz and set %u kHz; MC LATENCY_ALLOWANCE_DC_0 %#x -> %#x, "
           "DIS_PTSA_RATE %#x -> %#x",
           asked, set, laBefore, la, ptsaBefore, ptsa);
    return true;
}
#endif

IOReturn SwitchEMC::governAction(OSObject *owner, void *resume, void *, void *, void *)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    if (resume) {
        self->asleep = false;
        if (__atomic_load_n(&self->memoryQualified, __ATOMIC_ACQUIRE))
            switch_mc::initClientMcPtsa(self->mcRegs);
    }
    self->drainPendingMemory();
    unsigned now = 0;
    if (self->fixed)
        return self->holdFixedRate();
    if (self->governing)
        return kIOReturnSuccess;
    if (tegra_bpmp_emc_get(&now)) {
        if (!resume)
            return kIOReturnError;
        now = 0;
    }
    self->cur = self->reconcileRate(now, resume != nullptr);
    __atomic_store_n(&self->curPublished, self->cur, __ATOMIC_RELEASE);
    self->noteRate();
#if SWITCH_STATS_POWER
    self->since = mach_absolute_time();
    self->busyMark = __atomic_load_n(&self->busyTotal, __ATOMIC_RELAXED);
#endif
    self->memoryDirty = true;
    __atomic_store_n(&self->memoryDirtyPublished, true, __ATOMIC_RELEASE);
    const unsigned target = self->cur > self->topRow() ? self->topRow() : self->cur;
    if (!self->moveTo(target, SWITCH_EMC_REASON_GOVERN))
        return kIOReturnError;
    self->programGpuMc(self->khz[self->cur]);
    self->governing = true;
    self->startActmon();
    return kIOReturnSuccess;
}

IOReturn SwitchEMC::pauseAction(OSObject *owner, void *, void *, void *, void *)
{
    auto *self = static_cast<SwitchEMC *>(owner);
    self->asleep = true;
    if (!self->governing)
        return kIOReturnSuccess;
    self->stopActmon();
#if SWITCH_STATS_POWER
    self->account(mach_absolute_time());
#endif
    self->governing = false;
    return kIOReturnSuccess;
}
