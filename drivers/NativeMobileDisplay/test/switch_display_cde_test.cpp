// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>

#include "bazel/testing/source_text.h"
#include "../NativePlanes.h"
#include "../SwitchDisplayCde.h"
#include "../SwitchDisplayComposition.h"
#include "../SwitchLandscapeWindows.h"

namespace {

using namespace native_planes;
using namespace switch_display_cde;

constexpr uint32_t kW = 720;
constexpr uint32_t kH = 1280;

Layer makeBgraLayer(int32_t x, int32_t y, int32_t w, int32_t h)
{
    Layer l;
    l.kind = kKindBgra;
    l.surface.width = uint32_t(w);
    l.surface.height = uint32_t(h);
    l.surface.format = fourcc('B', 'G', 'R', 'A');
    l.surface.stride[0] = uint32_t(w) * 4u;
    l.surface.allocation = uint64_t(l.surface.stride[0]) * uint32_t(h);
    l.surface.descriptorBytes = l.surface.allocation;
    l.src = {0, 0, w, h};
    l.dst = {x, y, w, h};
    return l;
}

Layer makeNv12Layer()
{
    Layer l;
    l.kind = kKindNv12Video;
    l.surface.width = 640;
    l.surface.height = 360;
    l.surface.planes = 2;
    l.surface.stride[0] = 640;
    l.surface.stride[1] = 640;
    l.surface.planeHeight[0] = 360;
    l.surface.planeHeight[1] = 180;
    l.surface.offset[1] = 640ull * 360ull;
    l.surface.allocation = 640ull * 540ull;
    l.surface.descriptorBytes = l.surface.allocation;
    l.src = {0, 0, 640, 360};
    l.dst = {0, 0, 720, 405};
    return l;
}

TEST(SwitchDisplayCde, TrmVerifiedWinbufRegisterOffsets)
{
    // DP-07225-001_v1.3p Section 24.12 WINBUF_{AD,BD,CD} CDE register word & byte addresses.
    EXPECT_EQ(wordAddress(kWinbufABase, kRegControl), 0xbefu);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegComptagBaseLo), 0xbf0u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegComptagBaseHi), 0xbf2u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegZbcColor), 0xbf4u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegSurfaceOffset), 0xbf5u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegCtbEntry), 0xbf6u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegCgSwOvr), 0xbf7u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegPmControl), 0xbf8u);
    EXPECT_EQ(wordAddress(kWinbufABase, kRegPmCounter), 0xbf9u);

    EXPECT_EQ(byteAddress(kWinbufABase, kRegControl), 0x2fbcu);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegComptagBaseLo), 0x2fc0u);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegComptagBaseHi), 0x2fc8u);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegZbcColor), 0x2fd0u);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegSurfaceOffset), 0x2fd4u);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegCtbEntry), 0x2fd8u);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegCgSwOvr), 0x2fdcu);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegPmControl), 0x2fe0u);
    EXPECT_EQ(byteAddress(kWinbufABase, kRegPmCounter), 0x2fe4u);

    EXPECT_EQ(wordAddress(kWinbufBBase, kRegControl), 0xdefu);
    EXPECT_EQ(wordAddress(kWinbufBBase, kRegComptagBaseLo), 0xdf0u);
    EXPECT_EQ(wordAddress(kWinbufBBase, kRegComptagBaseHi), 0xdf2u);
    EXPECT_EQ(wordAddress(kWinbufBBase, kRegZbcColor), 0xdf4u);
    EXPECT_EQ(byteAddress(kWinbufBBase, kRegControl), 0x37bcu);

    EXPECT_EQ(wordAddress(kWinbufCBase, kRegControl), 0xfefu);
    EXPECT_EQ(wordAddress(kWinbufCBase, kRegComptagBaseLo), 0xff0u);
    EXPECT_EQ(wordAddress(kWinbufCBase, kRegComptagBaseHi), 0xff2u);
    EXPECT_EQ(wordAddress(kWinbufCBase, kRegZbcColor), 0xff4u);
    EXPECT_EQ(byteAddress(kWinbufCBase, kRegControl), 0x3fbcu);
}

TEST(SwitchDisplayCde, UncompressedSurfaceProgramsZeroCdeControl)
{
    const CdeSurfaceMetadata meta = {};
    const uint32_t blockKind = kSurfaceKindBlock | (4u << kSurfaceKindBlockHeightShift);
    const CdeDecision d = buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &meta);
    ASSERT_TRUE(d.admitted);
    EXPECT_EQ(d.fallback, CdeFallback::Uncompressed);
    EXPECT_FALSE(d.state.enabled());
    EXPECT_EQ(d.state.control, 0u);

    uint32_t regs[0x40] = {};
    regs[kRegControl] = 0x1u;
    writeWindowCde(regs, d.state);
    EXPECT_EQ(regs[kRegControl], 0u);
    EXPECT_EQ(regs[kRegCgSwOvr], kCgEnable);
    EXPECT_TRUE(windowCdeMatches(regs, d.state));
}

TEST(SwitchDisplayCde, CompressedFourBppBlockLinearAdmittedAndProgrammed)
{
    const uint32_t blockKind = kSurfaceKindBlock | (4u << kSurfaceKindBlockHeightShift);
    CdeSurfaceMetadata meta = {};
    meta.compressed = true;
    meta.comptagIova = 0x000000ab'cdef1200ull;  // 40-bit, 256-byte aligned
    meta.zbcColor = 0xff112233u;
    meta.offsetX = 64;
    meta.offsetY = 128;
    meta.ctbEntryPairs = 0;  // defaults to hardware reset value (2 pairs = 4 entries)
    meta.compressionKind = kKindC32_2Cra;

    for (const uint32_t depth : {kDepthB8G8R8A8, kDepthR8G8B8A8}) {
        const CdeDecision d = buildWindowCdeForScanout(depth, blockKind, kW, kH, &meta);
        ASSERT_TRUE(d.admitted);
        EXPECT_EQ(d.fallback, CdeFallback::None);
        EXPECT_TRUE(d.state.enabled());
        EXPECT_EQ(d.state.control, kEnableSurface0);
        EXPECT_EQ(d.state.comptagBaseLo, 0xcdef1200u);
        EXPECT_EQ(d.state.comptagBaseHi, 0xabu);
        EXPECT_EQ(d.state.zbcColor, 0xff112233u);
        EXPECT_EQ(d.state.surfaceOffset, (128u << 16) | 64u);
        EXPECT_EQ(d.state.ctbEntry, kDefaultCtbPairs);

        uint32_t regs[0x40] = {};
        writeWindowCde(regs, d.state);
        EXPECT_TRUE(windowCdeMatches(regs, d.state));
        EXPECT_EQ(regs[kRegControl], kEnableSurface0);
        EXPECT_EQ(regs[kRegComptagBaseLo], 0xcdef1200u);
        EXPECT_EQ(regs[kRegComptagBaseHi], 0xabu);
        EXPECT_EQ(regs[kRegZbcColor], 0xff112233u);
        EXPECT_EQ(regs[kRegSurfaceOffset], (128u << 16) | 64u);
        EXPECT_EQ(regs[kRegCtbEntry], kDefaultCtbPairs);
        EXPECT_EQ(regs[kRegCgSwOvr], kCgEnable);

        // Any single register mismatch must fail windowCdeMatches.
        regs[kRegZbcColor] ^= 1u;
        EXPECT_FALSE(windowCdeMatches(regs, d.state));
    }

    // Custom CTB entry count preserved.
    meta.ctbEntryPairs = 8;
    const CdeDecision custom = buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &meta);
    ASSERT_TRUE(custom.admitted);
    EXPECT_EQ(custom.state.ctbEntry, 8u);
}

TEST(SwitchDisplayCde, HardwareConstraintsTriggerCleanFallback)
{
    const uint32_t blockKind = kSurfaceKindBlock | (4u << kSurfaceKindBlockHeightShift);
    CdeSurfaceMetadata good = {};
    good.compressed = true;
    good.comptagIova = 0x80001000ull;
    good.compressionKind = kKindC32_2Cra;

    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, nullptr).fallback,
              CdeFallback::MissingMetadata);
    EXPECT_EQ(buildWindowCdeForScanout(kDepthYCbCr420SP, blockKind, kW, kH, &good).fallback,
              CdeFallback::UnsupportedFormat);
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, 0u, kW, kH, &good).fallback, CdeFallback::NotBlockLinear);
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, kSurfaceKindBlock | (6u << kSurfaceKindBlockHeightShift), kW, kH,
                                       &good)
                  .fallback,
              CdeFallback::NotBlockLinear);
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, 4097, kH, &good).fallback,
              CdeFallback::ExceedsMaxDimensions);
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, 0, kH, &good).fallback,
              CdeFallback::ExceedsMaxDimensions);

    CdeSurfaceMetadata bad = good;
    bad.compressionKind = 0xdau;
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &bad).fallback,
              CdeFallback::UnsupportedCompressionKind);

    bad = good;
    bad.hasMultiZbc = true;
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &bad).fallback,
              CdeFallback::MultiZbcUnsupported);

    bad = good;
    bad.comptagIova = 0;
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &bad).fallback,
              CdeFallback::InvalidComptagBase);

    bad = good;
    bad.comptagIova = 0x80001080ull;  // misaligned (< 256B)
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &bad).fallback,
              CdeFallback::InvalidComptagBase);

    bad = good;
    bad.comptagIova = 1ull << 40;  // exceeds 40-bit Tegra X1 IOVA space
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &bad).fallback,
              CdeFallback::InvalidComptagBase);

    bad = good;
    bad.offsetX = 4096;
    EXPECT_EQ(buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &bad).fallback, CdeFallback::InvalidOffset);

    // YUV Image rejected through buildWindowCde.
    Image yuvImg;
    yuvImg.yuv = true;
    yuvImg.colorDepth = kDepthYCbCr420SP;
    yuvImg.surfaceKind = uint8_t(blockKind);
    EXPECT_EQ(buildWindowCde(yuvImg, kW, kH, &good).fallback, CdeFallback::UnsupportedFormat);

    EXPECT_STRNE(cdeFallbackName(CdeFallback::MultiZbcUnsupported), "unknown");
}

TEST(SwitchDisplayCde, TripleBufferedComptagBaseVsDoubleBufferedGeometry)
{
    const uint32_t blockKind = kSurfaceKindBlock | (4u << kSurfaceKindBlockHeightShift);
    CdeSurfaceMetadata m0 = {};
    m0.compressed = true;
    m0.comptagIova = 0x1'00001000ull;
    m0.zbcColor = 0xff000000u;
    CdeSurfaceMetadata m1 = m0;
    m1.comptagIova = 0x2'00004000ull;  // triple-buffered base changes

    const CdeState s0 = buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &m0).state;
    const CdeState s1 = buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &m1).state;
    EXPECT_TRUE(sameCdeGeometry(s0, s1));
    EXPECT_FALSE(sameCdeState(s0, s1));

    // Double-buffered ZBC color change must break geometry equality.
    CdeSurfaceMetadata m2 = m0;
    m2.zbcColor = 0xffffffffu;
    const CdeState s2 = buildWindowCdeForScanout(kDepthB8G8R8A8, blockKind, kW, kH, &m2).state;
    EXPECT_FALSE(sameCdeGeometry(s0, s2));

    // SwitchDisplayComposition::sameGeometry mirrors this exact rule.
    switch_display::Overlay o0, o1, o2;
    o0.on = o1.on = o2.on = true;
    o0.image.cde = s0;
    o1.image.cde = s1;
    o2.image.cde = s2;
    EXPECT_TRUE(switch_display::sameGeometry(o0, o1));
    EXPECT_FALSE(switch_display::sameGeometry(o0, o2));
}

TEST(SwitchDisplayCde, VicComptagOffsetWordEncoding)
{
    uint32_t word = 0;
    ASSERT_TRUE(vicCdeComptagOffsetWord(0x000000ff'12345600ull, word));
    EXPECT_EQ(word, 0xff123456u);
    EXPECT_FALSE(vicCdeComptagOffsetWord(0ull, word));
    EXPECT_EQ(word, 0u);
    EXPECT_FALSE(vicCdeComptagOffsetWord(0x100000080ull, word));
    EXPECT_FALSE(vicCdeComptagOffsetWord(1ull << 40, word));
}

TEST(DirectToDcAlpha, RolesAndDepthOrderingAboveAndBelowUi)
{
    // 1. Translucent BGRA overlay in layer 3 (top) over full-frame BGRA wallpaper in layer 0.
    {
        Layer layers[kLayers];
        layers[0] = makeBgraLayer(0, 0, int32_t(kW), int32_t(kH));
        layers[3] = makeBgraLayer(40, 100, 640, 320);
        const bool present[kLayers] = {true, false, false, true};
        const Roles r = rolesOf(present, layers, kW, kH);
        EXPECT_EQ(r.ui, 0);
        EXPECT_EQ(r.plane, 3);
        EXPECT_EQ(r.second, -1);
        EXPECT_EQ(r.planeDepth, 0u);  // in front of Window A
        EXPECT_EQ(r.uiDepth, 1u);
    }

    // 2. Floating translucent glass sheet (layer 3) above UI (layer 0) above NV12 video (layer 2).
    {
        Layer layers[kLayers];
        layers[0] = makeBgraLayer(0, 0, int32_t(kW), int32_t(kH));
        layers[2] = makeNv12Layer();
        layers[3] = makeBgraLayer(40, 100, 640, 320);
        const bool present[kLayers] = {true, false, true, true};
        const Roles r = rolesOf(present, layers, kW, kH);
        EXPECT_EQ(r.ui, 0);
        EXPECT_EQ(r.plane, 3);
        EXPECT_EQ(r.second, 2);
        EXPECT_EQ(r.planeDepth, 0u);
        EXPECT_EQ(r.uiDepth, 1u);
        EXPECT_EQ(r.secondDepth, 2u);
    }

    // 3. Two translucent overlays (layers 3 and 1) both above full-frame wallpaper (layer 2).
    {
        Layer layers[kLayers];
        layers[2] = makeBgraLayer(0, 0, int32_t(kW), int32_t(kH));
        layers[1] = makeBgraLayer(20, 60, 680, 400);
        layers[3] = makeBgraLayer(80, 200, 560, 160);
        const bool present[kLayers] = {false, true, true, true};
        const Roles r = rolesOf(present, layers, kW, kH);
        EXPECT_EQ(r.ui, 2);
        EXPECT_EQ(r.plane, 3);
        EXPECT_EQ(r.second, 1);
        EXPECT_EQ(r.planeDepth, 0u);
        EXPECT_EQ(r.secondDepth, 1u);
        EXPECT_EQ(r.uiDepth, 2u);
    }
}

TEST(DirectToDcAlpha, ThreeLayerGen2BlenderMatchesPremultipliedComposite)
{
    struct Pixel {
        double r, g, b, a;
    };

    struct Win {
        uint32_t layer, match;
        Pixel p;
    };

    auto blend = [](const Win *wins, unsigned count) {
        Pixel out = {0, 0, 0, 1};
        for (unsigned d = 256; d-- > 0;) {
            for (unsigned i = 0; i < count; ++i) {
                if ((wins[i].layer & 0xffu) != d)
                    continue;
                if (wins[i].layer & kBlendBypass) {
                    out = {wins[i].p.r, wins[i].p.g, wins[i].p.b, 1.0};
                    continue;
                }
                const double k1 = ((wins[i].layer >> 8) & 0xffu) / 255.0;
                const double s = ((wins[i].match & 0xfu) == 2u) ? k1 : 0.0;
                const double t = (((wins[i].match >> 4) & 0xfu) == 6u) ? (1.0 - k1 * wins[i].p.a) : 0.0;
                out = {wins[i].p.r * s + out.r * t, wins[i].p.g * s + out.g * t, wins[i].p.b * s + out.b * t, 1.0};
            }
        }
        return out;
    };

    const Pixel video = {0.2, 0.4, 0.7, 1.0};
    for (unsigned aUi = 0; aUi <= 255; aUi += 51) {
        for (unsigned aOv = 0; aOv <= 255; aOv += 51) {
            const double ua = aUi / 255.0;
            const double oa = aOv / 255.0;
            const Pixel ui = {0.3 * ua, 0.8 * ua, 0.2 * ua, ua};
            const Pixel overlay = {0.9 * oa, 0.5 * oa, 0.6 * oa, oa};

            const Win wins[3] = {
                {kBlendPremultiplied | 0u, kBlendOver, overlay},
                {kBlendPremultiplied | 1u, kBlendOver, ui},
                {kBlendBypass | 2u, 0u, video},
            };
            const Pixel got = blend(wins, 3);
            const Pixel mid = {ui.r + video.r * (1.0 - ui.a), ui.g + video.g * (1.0 - ui.a),
                               ui.b + video.b * (1.0 - ui.a), 1.0};
            const Pixel want = {overlay.r + mid.r * (1.0 - overlay.a), overlay.g + mid.g * (1.0 - overlay.a),
                                overlay.b + mid.b * (1.0 - overlay.a), 1.0};
            EXPECT_NEAR(got.r, want.r, 1e-6);
            EXPECT_NEAR(got.g, want.g, 1e-6);
            EXPECT_NEAR(got.b, want.b, 1e-6);
        }
    }
}

TEST(SwitchDisplayCde, PanicTeardownAndResumeKeepCgSwOvrEnabledAndDisableCde)
{
    using switch_ios::test::Block;
    using switch_ios::test::CodeText;
    using switch_ios::test::SourceText;

    const std::string display = SourceText("../NativeLegacyDisplay.cpp");
    const CodeText panicRestore = Block(display, "void restorePitchOnPanic(const char *message)");
    EXPECT_TRUE(panicRestore.has("dc[kWinbufCdeControl] = 0;"));
    EXPECT_TRUE(panicRestore.has("dc[kWinbufCdeCgSwOvr] = switch_display_cde::kCgEnable;"));
    EXPECT_TRUE(panicRestore.has("dc[kWinbufBBase + native_planes::kCdeControl] = 0;"));
    EXPECT_TRUE(panicRestore.has("dc[kWinbufCBase + native_planes::kCdeControl] = 0;"));

    const CodeText pitchRestore = Block(display, "void restorePitchWindow()");
    EXPECT_TRUE(pitchRestore.has("dc[kWinbufCdeControl] = 0;"));
    EXPECT_TRUE(pitchRestore.has("dc[kWinbufCdeCgSwOvr] = switch_display_cde::kCgEnable;"));

    const CodeText resume(SourceText("../SwitchDisplayResume.h"));
    EXPECT_TRUE(resume.has("if (kWindowAState[i] == kWinbufCdeControl) savedWindow[i] = 0;"));
    EXPECT_TRUE(resume.has("if (kWindowAState[i] == kWinbufCdeCgSwOvr) savedWindow[i] = switch_display_cde::kCgEnable;"));

    const CodeText landscape(SourceText("../SwitchLandscapeDisplay.h"));
    EXPECT_TRUE(landscape.has("native_planes::kCdeCgSwOvr, native_planes::kCdeControl"));

    const CodeText overlay(SourceText("../SwitchOverlayRegisters.h"));
    EXPECT_TRUE(overlay.has("buf[kCdeCgSwOvr] = switch_display_cde::kCgEnable;"));
    EXPECT_TRUE(overlay.has("switch_display_cde::writeWindowCde(buf, m.cde);"));
}

}  // namespace
