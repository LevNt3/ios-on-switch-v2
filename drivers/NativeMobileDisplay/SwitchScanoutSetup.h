// SPDX-License-Identifier: BSD-2-Clause-Patent

bool scanoutQualification = false;

void initializeScanout()
{
    if (primary && !captureDisplayMemory()) {
        IOLog("SwitchDisplay: the display timing cannot be read: no memory admission, overlays off\n");
    } else if (primary) {
        applyUiMemoryPlan();
    }
#if (defined(DEVELOPMENT) && DEVELOPMENT) || (defined(DEBUG) && DEBUG)
    scanoutQualification = switch_boot_flag("switch-display-qualification");
    if (scanoutQualification)
        return;
#endif
    probeRan = planeProbeRan = true;
    if (primary && dc) {
        SwitchDisplayPriority::initialize(dc);
        // Hekate leaves MEMFETCH_RESET clear (TRM 24.11.27); enable it before window A leaves pitch scan.
        landscapeMemfetchReset();
        if (!__atomic_load_n(&tapeAttached, __ATOMIC_ACQUIRE)) {
            dc[kDcStateControl] = kGeneralUpdate | kWinAUpdate;
            dc[kDcStateControl] = kGeneralActReq | kWinAActReq;
        }
    }
    if (!primary || !doubleBuffer || !probeTables.memory || !SWITCH_PORTRAIT_NATIVE)
        return;
    if (otherWindowEnabled()) {
#if SWITCH_FRAME_TIMELINE
        IOLog("SwitchDisplay: firmware left window B or C on: turned off, the scanout domain attaches once both read "
              "off\n");
#endif
        scanoutAttachWaits = true;
        stopFirmwareWindows();
        return;
    }
    attachScanoutDomain();
}

void attachScanoutDomain()
{
    lockDomain();
    bool ready = probeDomain.init(probeTables.va, probeTables.pa, kProbeTables);
    for (unsigned i = 0; ready && i < ring.buffers; ++i) {
        const uint64_t bytes =
            i > 0 && scanBuffers[i].size >= kNativeBlockBytes ? scanBuffers[i].size : kNativeBlockBytes;
        ready = probeDomain.identity(surfaceAddress(static_cast<int>(i)), bytes, false);
    }
    if (ready && tapeAttached)
        ready = probeDomain.identity(tapeAddress, kTapeBytes, false);
    ready =
        ready && probeDomain.reserve(kProbeSlot, kSlots * kSlotSpan) && probeDomain.reserve(kPlaneSlot0, kPlaneSpace);
    if (!ready) {
        unlockDomain();
        IOLog("SwitchDisplay: scanout domain refused: insufficient page tables\n");
        return;
    }
    cleanDomain();
    unlockDomain();
    char why[160];
    if (tegra_smmu_attach(TEGRA_SMMU_ASID_DISPLAY, probeDomain.ptb(), TEGRA_SMMU_DC_ASID,
                          TEGRA_SMMU_TRANSLATION_ENABLE_0,
                          kDisplay0aTranslation | kDisplay0bTranslation | kDisplay0cTranslation, why, sizeof(why))) {
        IOLog("SwitchDisplay: scanout domain refused: %s\n", why);
        return;
    }
    for (unsigned i = 0; i < 3; ++i) {
        planeBlendSaved[i] = dc[kWinABase + native_planes::kBlendLayer + i];
        gPanicRestore.blend[i] = planeBlendSaved[i];
    }
    planeStartRegisters();
    chainPanicHook();
    gPanicRestore.planes = true;
    directAttached = planesAttached = latchRetire = true;
    directOn = gpuCopy && gpuDoneSource;
    __atomic_store_n(&planesOn, true, __ATOMIC_RELEASE);
}
