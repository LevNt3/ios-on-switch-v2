// SPDX-License-Identifier: BSD-2-Clause-Patent
// HW Test's display.x1.landscape_video, debug kernels only (SwitchLandscapeRunABI.h): included in the class body after
// SwitchLandscapeDisplay.h and DisplayWindowProbeDisplay.h. A SAMPLE records the next frame ends as they end: DC A's
// CRC (the CRC unit on for the sample, as the probes read it), whether the UI was on window B, a change of mode out,
// a composition latched; and over the sample the changes of mode, latches and underflows per window, VIC's jobs and
// recorded turns, and the CPU the display's kicks and frame ends and TegraVIC took. The frame ends are held routed
// while it runs. Its state is static: the instance is at the 16 KiB a kalloc_type class may have.

#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
struct LandscapeRunState {
    SwitchDisplayLandscapeReply reply;
    uint32_t want, savedCrc;
    bool holding, overlayLatched, charging, failNext, reevaluate;
    uint32_t portraitFrames;  // read in any context (landscapeReady)
    uint32_t copyFrames;      // read in any context (the kick's direct choice)
    SwitchVICTurnCounters vicAt;
    uint64_t displayTicks;
};

static LandscapeRunState landscapeRun;

static bool landscapeRunSampling()
{
    return landscapeRun.reply.state == SWITCH_DISPLAY_LANDSCAPE_SAMPLING;
}

// From TegraVIC's user-client thread.
IOReturn landscapeRunCall(const SwitchDisplayLandscapeRequest &request, SwitchDisplayLandscapeReply &reply)
{
    if (!getWorkLoop())
        return kIOReturnNotReady;
    if (request.op != SWITCH_DISPLAY_LANDSCAPE_SAMPLE && request.op != SWITCH_DISPLAY_LANDSCAPE_QUERY &&
        request.op != SWITCH_DISPLAY_LANDSCAPE_FAIL && request.op != SWITCH_DISPLAY_LANDSCAPE_PORTRAIT &&
        request.op != SWITCH_DISPLAY_LANDSCAPE_COPY)
        return kIOReturnBadArgument;
    windowProbeOnLoop([&] {
        if (request.op == SWITCH_DISPLAY_LANDSCAPE_FAIL)
            landscapeRun.failNext = request.value != 0;
        if (request.op == SWITCH_DISPLAY_LANDSCAPE_PORTRAIT) {
            const uint32_t frames = request.value < SWITCH_DISPLAY_LANDSCAPE_PORTRAIT_FRAMES
                                        ? request.value
                                        : SWITCH_DISPLAY_LANDSCAPE_PORTRAIT_FRAMES;
            __atomic_store_n(&landscapeRun.portraitFrames, frames, __ATOMIC_RELAXED);
        }
        if (request.op == SWITCH_DISPLAY_LANDSCAPE_COPY) {
            const uint32_t frames = request.value < SWITCH_DISPLAY_LANDSCAPE_PORTRAIT_FRAMES
                                        ? request.value
                                        : SWITCH_DISPLAY_LANDSCAPE_PORTRAIT_FRAMES;
            __atomic_store_n(&landscapeRun.copyFrames, frames, __ATOMIC_RELAXED);
        }
        const int error = request.op == SWITCH_DISPLAY_LANDSCAPE_SAMPLE ? landscapeRunStart(request.value) : 0;
        reply = landscapeRun.reply;
        reply.error = error ? error : reply.error;
        reply.failures = landscapeState.failures;
    });
    return kIOReturnSuccess;
}

// 0 once the sample runs; a sample running already is left alone.
int landscapeRunStart(uint32_t frames)
{
    LandscapeRunState &s = landscapeRun;
    if (landscapeRunSampling())
        return EBUSY;
    s.reply = {};
    s.reply.magic = SWITCH_DISPLAY_LANDSCAPE_RUN_MAGIC;
    if (!frames || frames > SWITCH_DISPLAY_LANDSCAPE_RUN_FRAMES)
        return s.reply.error = EINVAL;
    if (!rotationLatched || hwSuspended || scanoutStopped)
        return s.reply.error = EAGAIN;
    s.want = frames;
    s.displayTicks = 0;
    s.overlayLatched = false;
    switch_vic_turn_counters(&s.vicAt);
    s.savedCrc = dc[kDcCrcControl];
    dc[kDcCrcControl] = kCrcOn;
    dc[kDcStateControl] = kGeneralUpdate;
    dc[kDcStateControl] = kGeneralActReq;
    s.holding = true;
    native_legacy_frame_end_hold();
    s.reply.state = SWITCH_DISPLAY_LANDSCAPE_SAMPLING;
    s.reevaluate = (landscapeOn() && landscapeRunHoldsPortrait()) || (!landscapeOn() && !landscapeRunHoldsPortrait());
    if (s.reevaluate)
        landscapeRunReevaluate();
    IOLog("SwitchDisplay: landscape sample of %u frames after frame end %llu: landscape %d wanted %d switching %d, "
          "portrait hold %u\n",
          frames, frameEnds, landscapeOn() ? 1 : 0, landscapeState.wanted ? 1 : 0, landscapeState.switching ? 1 : 0,
          __atomic_load_n(&s.portraitFrames, __ATOMIC_RELAXED));
    return 0;
}

// Re-evaluates the currently displayed planeLayers[] when PORTRAIT toggles on a paused video (so enter/leave land
// inside the active sample even when AVPlayer/Core Animation submits no fresh swap while paused).
void landscapeRunReevaluate()
{
    LandscapeRunState &s = landscapeRun;
    if (!s.reevaluate || !landscapeRunSampling())
        return;
    if (landscapeHoldsKicks() || planeRecovering || scanoutStopped || hwSuspended || planeFencePending || transferred ||
        asyncPresentBusy())
        return;
    uint32_t width = 0, height = 0;
    getDisplayDimensions(&width, &height);
    bool present[native_planes::kLayers] = {};
    native_planes::Layer layers[native_planes::kLayers];
    for (unsigned i = 0; i < native_planes::kLayers; ++i) {
        present[i] = planeLayers[i].surface != nullptr;
        layers[i] = planeLayers[i].layer;
    }
    const native_planes::Roles roles = native_planes::rolesOf(present, layers, width, height);
    if (roles.plane < 0 || roles.second >= 0 || !native_planes::isYuv(planeLayers[roles.plane].layer.kind)) {
        s.reevaluate = false;
        return;
    }
    PlaneDecision d = {};
    if (planeLandscapeDecide(roles, width, height, d)) {
        if (d.waitSlot)
            return;
        if (d.planeChange && d.set.landscape != landscapeOn()) {
            s.reevaluate = false;
            PlaneSet p = d.set;
            p.seq = 0;
            if (native_planes::planeRoute(planeFenced(p), false, false) == native_planes::PlaneRoute::kNow)
                planeOut(p);
            else if (planeFence(p))
                transferred = true;
            else
                planeNotShown(p);
            return;
        }
        s.reevaluate = false;
        return;
    }
    if (!landscapeOn()) {
        s.reevaluate = false;
        return;
    }
    PlaneSet want = {};
    switch_display::Overlay wanted[2] = {};
    const auto &layer = planeLayers[roles.plane];
    bool resolved = false;
    const int slot =
        planesOn ? planeNativeSlotFor(layer.surface, layer.layer, width, height, wanted[0].image, resolved) : -19;
    if (planeRetry(slot))
        return;
    if (slot < 0) {
        s.reevaluate = false;
        return;
    }
    wanted[0].on = true;
    wanted[0].slot = slot;
    wanted[0].depth = 1;
    const switch_display::WindowState windows[2] = {planeWindowState(switch_landscape::kB),
                                                    planeWindowState(switch_landscape::kC)};
    const auto assignment = switch_display::assign(wanted, windows);
    if (assignment.convert & 1u) {
        const int converted = planeConvertSlot(wanted[0].slot, layer.layer, width, height, wanted[0].image, nullptr);
        if (planeRetry(converted))
            return;
        if (converted < 0) {
            s.reevaluate = false;
            return;
        }
        wanted[0].slot = converted;
    }
    want.window[assignment.window[0]] = wanted[0];
    want.seq = 0;
    s.reevaluate = false;
    if (native_planes::planeRoute(planeFenced(want), false, false) == native_planes::PlaneRoute::kNow)
        planeOut(want);
    else if (planeFence(want))
        transferred = true;
    else
        planeNotShown(want);
}

void landscapeRunFinish(int error)
{
    LandscapeRunState &s = landscapeRun;
    dc[kDcCrcControl] = s.savedCrc;
    if (!hwSuspended) {
        dc[kDcStateControl] = kGeneralUpdate;
        dc[kDcStateControl] = kGeneralActReq;
    }
    SwitchVICTurnCounters vic = {};
    switch_vic_turn_counters(&vic);
    for (unsigned i = 0; i != 3; ++i) {
        s.reply.vicJobs[i] = vic.jobs[i] - s.vicAt.jobs[i];
        s.reply.vicTurns[i] = vic.turns[i] - s.vicAt.turns[i];
        s.reply.vicEventTurns[i] = vic.eventTurns[i] - s.vicAt.eventTurns[i];
    }
    s.reply.displayNs = switch_abs_to_ns(s.displayTicks);
    s.reply.vicNs = switch_abs_to_ns(vic.ticks - s.vicAt.ticks);
    s.reply.error = error;
    s.reply.failures = landscapeState.failures;
    s.reply.state = SWITCH_DISPLAY_LANDSCAPE_DONE;
    IOLog("SwitchDisplay: landscape sample done at frame end %llu (error %d): %u frames, %u changes of mode, %u video "
          "and %u UI latches, landscape %d wanted %d\n",
          frameEnds, error, s.reply.frames, s.reply.switches, s.reply.overlayLatches, s.reply.uiLatches,
          landscapeOn() ? 1 : 0, landscapeState.wanted ? 1 : 0);
    if (s.holding) {
        s.holding = false;
        native_legacy_frame_end_release();
    }
}

static bool landscapeRunHoldsPortrait()
{
    return __atomic_load_n(&landscapeRun.portraitFrames, __ATOMIC_RELAXED) != 0;
}

static bool landscapeRunHoldsCopy()
{
    return __atomic_load_n(&landscapeRun.copyFrames, __ATOMIC_RELAXED) != 0;
}

// Every DC A frame end, last.
void landscapeRunFrameEnd()
{
    LandscapeRunState &s = landscapeRun;
    if (const uint32_t portrait = __atomic_load_n(&s.portraitFrames, __ATOMIC_RELAXED)) {
        __atomic_store_n(&s.portraitFrames, portrait - 1, __ATOMIC_RELAXED);
        if (portrait == 1 && !landscapeOn())
            s.reevaluate = true;
    }
    if (const uint32_t copy = __atomic_load_n(&s.copyFrames, __ATOMIC_RELAXED))
        __atomic_store_n(&s.copyFrames, copy - 1, __ATOMIC_RELAXED);
    if (!landscapeRunSampling())
        return;
    if (s.reevaluate)
        landscapeRunReevaluate();
    SwitchDisplayLandscapeReply &r = s.reply;
    const uint32_t at = r.frames;
    r.crc[at] = dc[kDcCrcLatched];
    r.mode[at] =
        uint8_t((landscapeOn() ? SWITCH_DISPLAY_LANDSCAPE_FRAME_LANDSCAPE : 0) |
                (landscapeState.switching || landscapeState.wanted ? SWITCH_DISPLAY_LANDSCAPE_FRAME_SWITCHING : 0) |
                (s.overlayLatched ? SWITCH_DISPLAY_LANDSCAPE_FRAME_OVERLAY : 0));
    s.overlayLatched = false;
    const SwitchDisplayTraits traits = switch_display_traits();
    r.traits = (traits.overlayBlockYuv ? SWITCH_DISPLAY_TRAIT_OVERLAY_BLOCK_YUV : 0) |
               (traits.columnScanYuv ? SWITCH_DISPLAY_TRAIT_COLUMN_SCAN_YUV : 0) |
               (traits.offsetCrop ? SWITCH_DISPLAY_TRAIT_OFFSET_CROP : 0);
    if (++r.frames >= s.want)
        landscapeRunFinish(0);
}

// The display stops, sleeps or goes off mid-sample: what was recorded is the reply.
void landscapeRunAbort()
{
    if (landscapeRunSampling())
        landscapeRunFinish(ECANCELED);
}

void landscapeRunUnderflow(uint32_t status)
{
    if (!landscapeRunSampling())
        return;
    for (unsigned w = 0; w != 3; ++w)
        landscapeRun.reply.underflows[w] += (status & switch_landscape::underflow(Window(w))) ? 1 : 0;
}

void landscapeRunLatched(bool overlay, bool modeChanged)
{
    if (!landscapeRunSampling())
        return;
    if (overlay) {
        ++landscapeRun.reply.overlayLatches;
        landscapeRun.overlayLatched = true;
    } else {
        ++landscapeRun.reply.uiLatches;
    }
    landscapeRun.reply.switches += modeChanged ? 1 : 0;
}

// landscapeEnter's forced-failure arm: true once after a FAIL request.
bool landscapeRunFailsEnter()
{
    if (!landscapeRun.failNext)
        return false;
    landscapeRun.failNext = false;
    return true;
}

// The display's CPU over a sample: a kick made inside a frame end is that frame end's.
static uint64_t landscapeRunClock()
{
    if (!landscapeRunSampling() || landscapeRun.charging)
        return 0;
    landscapeRun.charging = true;
    return mach_absolute_time();
}

void landscapeRunCharge(uint64_t since)
{
    if (!since)
        return;
    landscapeRun.charging = false;
    if (landscapeRunSampling())
        landscapeRun.displayTicks += mach_absolute_time() - since;
}
#else
static bool landscapeRunSampling()
{
    return false;
}

static bool landscapeRunFailsEnter()
{
    return false;
}

static bool landscapeRunHoldsPortrait()
{
    return false;
}

static bool landscapeRunHoldsCopy()
{
    return false;
}

void landscapeRunFrameEnd()
{}

void landscapeRunAbort()
{}

void landscapeRunUnderflow(uint32_t)
{}

void landscapeRunLatched(bool, bool)
{}

static uint64_t landscapeRunClock()
{
    return 0;
}

void landscapeRunCharge(uint64_t)
{}
#endif
