// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC7 reset the MC: the dc swgroup is in bypass again. A domain that does not come back turns direct scanout and the
// overlays off and puts window A back on the identity-mapped scan buffers, the path that ran before either.
void reattachDirect()
{
    char why[160];
    if (!switch_smmu_restore(TEGRA_SMMU_ASID_DISPLAY, probeDomain.ptb(), TEGRA_SMMU_DC_ASID, why, sizeof(why)))
        return;
    IOLog("SwitchDisplay: SMMU domain not restored after SC7 (%s): direct scanout%s off, window A back on its scan "
          "buffers\n",
          why, planesAttached ? " and overlays" : "");
    stopPlanes();
    planesAttached = false;
    if (!directAttached)
        return;
    dropDirectSlots();
    directOn = directAttached = false;
    for (size_t i = 0; i < sizeof(kWindowAState) / sizeof(kWindowAState[0]); ++i) {
        if (kWindowAState[i] == kWinbufStartAddr)
            savedWindow[i] = surfaceAddress(0);
        if (kWindowAState[i] == kWinbufSurfaceKind)
            savedWindow[i] = kBlockSurfaceKind;
        if (kWindowAState[i] == kWinLineStride)
            savedWindow[i] = kBlockLineStride;
        if (kWindowAState[i] == kWinbufHOffset)
            savedWindow[i] = kBlockHOffset;
        if (kWindowAState[i] == kWinbufCdeControl)
            savedWindow[i] = 0;
        if (kWindowAState[i] == kWinbufCdeCgSwOvr)
            savedWindow[i] = switch_display_cde::kCgEnable;
    }
    ring.reset(ring.buffers);
    publishDirectSlotPins();
}

bool finishResume()
{
    if (!getWorkLoop()->inGate())
        panic("SwitchDisplay: SC7 restore outside the display gate");
    if (!hwSuspended)
        panic("SwitchDisplay: tegra_display_resume without tegra_display_suspend");
    if (!captureDisplayMemory(switch_display::TimingBank::Programmed))
        IOLog("SwitchDisplay: SC7 left no valid display timing: display memory admission off\n");
    if (directAttached || planesAttached)
        reattachDirect();
    dc[kDcStateAccess] = 0;
    dc[kDcWindowHeader] = kWindowASelect;
    dc[kWinOptions] = 0;
    for (size_t i = 0; i < sizeof(kWindowAState) / sizeof(kWindowAState[0]); ++i)
        dc[kWindowAState[i]] = savedWindow[i];
    dc[kWinbufMemfetchControl] = kWinbufMemfetchReset;
    dc[kDcDispWinOptions] = savedDispWinOptions;
    dc[kDcRegActControl] = savedActControl;
    dc[kDcScratchB] = savedScratchB;
    color->restoreAfterPowerUp();
#if SWITCH_IPSW_KIND_24B119
    configureEarlyRelbufPulse(false);
    lastRelbufSwap = 0;
#endif
    dc[kDcStateControl] = kGeneralUpdate | kWinAUpdate;
    dc[kDcStateControl] = kGeneralActReq | kWinAActReq;
#if SWITCH_IPSW_KIND_24B119
    dc[kDcIntStatus] = kVblankInt | kFrameEndInt | vpulse3Mask() | kWinAUnderflowInt;
    clearUnderflowCounts();
    dc[kDcIntEnable] = savedIntEnable | vpulse3Mask();
    dropFrameEndStatus(kVblankInt | kFrameEndInt | kVPulse3Int);
#else
    dc[kDcIntStatus] = kVblankInt | kFrameEndInt | kWinAUnderflowInt;
    clearUnderflowCounts();
    dc[kDcIntEnable] = savedIntEnable;
    dropFrameEndStatus(kVblankInt | kFrameEndInt);
#endif
    resumeAsyncAfterResume();
    planesResume();
    applyUiMemoryPlan();
    resumeIntMask(savedIntMask);
    vblankSource->enable();
    if (rotated) {
        rotationLatched = false;
        rotationRequested = frameEnds;
        underflowRun = 0;
        __asm__ volatile("dmb ish" ::: "memory");
        gPanicRestore.armed = true;
    }
    if (resumeLit)
        setScanout(true);
    if (presentDeferred) {
        presentDeferred = false;
        presentCopied();
    }  // an off-gate copy that finished during the suspend
    if (gpuPresentDeferred) {
        gpuPresentDeferred = false;
        presentGpuCopy();
    }  // likewise a GPU frame copy
    if (const int held = ring.flipHeld(); held != kNoBuffer) {
        publishDirectSlotPins();
        writeFlip(held);  // a frame held for the flip slot
    }
    if (kickDeferred) {
        kickDeferred = false;
        kickSwapQueue();
    }
    return resumeLit;
}
