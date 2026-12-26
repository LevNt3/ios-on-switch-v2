"""Shared header sets and macros for drivers/NativeMobileDisplay/test host tests."""

load("//bazel/testing:defs.bzl", "host_test")

def _pkg(names):
    return ["//drivers/NativeMobileDisplay:" + n for n in names]

def _unique(items):
    seen = {}
    out = []
    for item in items:
        if item not in seen:
            seen[item] = True
            out.append(item)
    return out

PLANES_HDRS = _pkg([
    "NativePlanes.h",
    "NativePlanesTurn.h",
    "SwitchDisplayCde.h",
    "SwitchWindowCaps.h",
    "SwitchWindowFormatImage.h",
]) + [
    "//drivers/TegraGM20B:TegraGM20BLayout.h",
    "//drivers/TegraVIC:SwitchSurfaceColor.h",
]

COMPOSITION_HDRS = PLANES_HDRS + _pkg([
    "SwitchDisplayComposition.h",
]) + [
    "//drivers/SwitchPower:SwitchDisplayBandwidth.h",
]

BANDWIDTH_HDRS = COMPOSITION_HDRS + [
    "display_dc_test_model.h",
    "display_filter_context.h",
    "display_overlay_test_base.h",
] + _pkg([
    "SwitchDisplayBandwidthDisplay.h",
    "SwitchDisplayMemoryEnvelope.h",
    "SwitchLandscapeWindows.h",
]) + [
    "//drivers/SwitchPower:SwitchDisplayMemory.h",
]

OVERLAY_HDRS = BANDWIDTH_HDRS + _pkg([
    "SwitchCompositionRegisters.h",
    "SwitchLandscapeState.h",
    "SwitchOverlayRecovery.h",
    "SwitchOverlayRegisters.h",
    "SwitchPlaneAdmissionDrop.h",
])

VIC_SCANOUT_HDRS = [
    "display_dc_test_model.h",
    "display_filter_context.h",
    "//drivers/TegraGM20B:SwitchGpuBacking.h",
    "//drivers/TegraVIC:SwitchNativeScanout.h",
    "//drivers/TegraVIC:SwitchNativeSurface.h",
    "//drivers/TegraVIC:SwitchSurfaceColor.h",
    "//drivers/TegraVIC:SwitchVICPicture.h",
    "//drivers/TegraVIC:TegraVICColor.h",
    "//drivers/TegraVIC:TegraVICConfig.h",
    "//drivers/TegraVIC:TegraVICFormats.h",
    "//drivers/TegraVIC:TegraVICRequest.h",
    "//drivers/TegraVIC:TegraVICSurface.h",
]

COLOR_HDRS = _pkg([
    "TegraDisplayColorMath.h",
    "TegraDisplayColorTables.h",
])

WINDOW_PROBE_HDRS = PLANES_HDRS + _pkg([
    "DisplayWindowFormatProbes.h",
    "DisplayWindowProbe.h",
    "DisplayWindowProbeABI.h",
    "DisplayWindowProbeExtras.h",
    "DisplayWindowProbeRun.h",
    "NativeColumnScan.h",
])

COMPLETION_FLIP_HDRS = PLANES_HDRS + [
    "display_dc_test_model.h",
    "display_filter_context.h",
    "display_window_a_base.h",
    "switch_completion_flip_harness.h",
    "//drivers/TegraDisplayFlip:SwitchFrameTimeline.h",
    "//drivers/TegraDisplayFlip:TegraScanoutCopy.h",
    "//drivers/TegraDisplayFlip:TegraScanoutRing.h",
    "//drivers/TegraGM20B:SwitchGpuBacking.h",
    "//drivers/TegraHost1x:SwitchHost1xFence.h",
] + _pkg([
    "SwitchCompletionFlip.h",
    "SwitchCompletionFlipDisplay.h",
    "SwitchCompletionFlipFilter.h",
    "SwitchFlipDeadlineDisplay.h",
    "SwitchFrameEndDisplay.h",
    "SwitchGpuDoneDisplay.h",
    "SwitchScanoutAddress.h",
    "SwitchScanoutStart.h",
    "SwitchSuspendRetire.h",
    "SwitchSwapStage.h",
    "SwitchTimedPresent.h",
])

MEDIA_COMPLETION_FLIP_HDRS = OVERLAY_HDRS + [
    "display_filter_context.h",
    "switch_media_completion_flip_harness.h",
    "//drivers/TegraGM20B:SwitchGpuBacking.h",
    "//drivers/TegraGM20B:SwitchGpuBridge.h",
    "//drivers/TegraHost1x:SwitchHost1xDisplay.h",
    "//drivers/TegraHost1x:SwitchHost1xFence.h",
] + _pkg([
    "SwitchCompletionFlip.h",
    "SwitchDisplayRetirement.h",
    "SwitchGpuPlaneStream.h",
    "SwitchHostMediaFlipDisplay.h",
    "SwitchMediaCompletionFlipDisplay.h",
    "SwitchPlaneSelection.h",
    "SwitchPlanesResume.h",
    "SwitchSuspendRetire.h",
])

MEDIA_COMPLETION_FLIP_DATA = _pkg([
    "DisplayWindowProbeDisplay.h",
    "NativeLegacyDisplay.cpp",
    "NativePlaneFenceDisplay.h",
    "NativePlanesDisplay.h",
    "SwitchCompletionFlipDisplay.h",
    "SwitchGpuPlaneStream.h",
    "SwitchLandscapeDisplay.h",
    "SwitchMediaCompletionFlipDisplay.h",
    "SwitchMediaPlaneFence.h",
    "SwitchOverlayRecovery.h",
    "SwitchOverlayRegisters.h",
])

NATIVE_SCANOUT_HARNESS_HDRS = COMPOSITION_HDRS + VIC_SCANOUT_HDRS + [
    "switch_native_scanout_harness.h",
    "//drivers/TegraDisplayFlip:TegraScanoutCopy.h",
    "//drivers/TegraSMMU:TegraSMMUSpace.h",
] + _pkg([
    "SwitchDisplayTraits.h",
    "SwitchNativePlane.h",
    "SwitchNativePlaneDisplay.h",
    "SwitchPlaneSlot.h",
    "SwitchPlaneSlots.h",
])

PLANE_CONVERSION_HDRS = PLANES_HDRS + VIC_SCANOUT_HDRS + [
    "switch_plane_conversion_harness.h",
    "//drivers/TegraDisplayFlip:TegraScanoutCopy.h",
    "//drivers/TegraVIC:SwitchNativeVICImage.h",
    "//drivers/TegraVIC:SwitchVICScanoutConvert.h",
] + _pkg([
    "SwitchPlaneConversionDisplay.h",
    "SwitchScanoutBuffer.h",
    "SwitchUnshownSource.h",
])

def display_hdrs(names):
    """Expand bare filenames in //drivers/NativeMobileDisplay to full labels."""
    return _pkg(names)

def display_test(
        name,
        src = None,
        srcs = [],
        hdrs = [],
        extra_srcs = [],
        data = [],
        local_data = [],
        copts = [],
        defines = [],
        linkopts = [],
        deps = [],
        tsan = False,
        **kwargs):
    """Declare a host_test (and optionally its _tsan_test sibling)."""
    test_src = [src] if src != None else [name + ".cpp"]
    all_srcs = _unique(test_src + list(srcs) + _pkg(hdrs) + list(extra_srcs))
    all_data = _unique(_pkg(local_data) + list(data))
    host_test(
        name = name,
        srcs = all_srcs,
        data = all_data,
        copts = copts,
        defines = defines,
        linkopts = linkopts,
        deps = deps,
        **kwargs
    )
    if tsan:
        tsan_name = name[:-5] + "_tsan_test" if name.endswith("_test") else name + "_tsan"
        host_test(
            name = tsan_name,
            srcs = all_srcs,
            data = all_data,
            copts = list(copts) + ["-fsanitize=thread"],
            defines = defines,
            linkopts = list(linkopts) + ["-fsanitize=thread"],
            deps = deps,
            sanitize = False,
            **kwargs
        )

def display_header_tests(specs):
    """Declare host_tests whose only extra inputs are package headers: {name: [hdrs]}."""
    for name, hdrs in specs.items():
        display_test(name = name, hdrs = hdrs)
