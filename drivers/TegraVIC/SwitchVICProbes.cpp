// SPDX-License-Identifier: BSD-2-Clause-Patent
// Debug-only TegraVIC probes run via IOSurfaceAcceleratorClient selector 6 (SwitchVICKernelTest.h).
#include "SwitchVICComposeProbe.h"
#include "SwitchVICFractionProbe.h"
#include "SwitchVICKernelTest.h"
#include "SwitchVICLargeProbe.h"
#include "SwitchVICLayoutProbe.h"
#include "SwitchVICOddProbe.h"
#include "SwitchVICPackedProbe.h"
#include "SwitchVICPitchProbe.h"
#include "SwitchVICTransposeProbe.h"

#if TEGRA_VIC_PROBES
#include <IOKit/IOLib.h>

extern "C" int switch_display_composite_probe(uint32_t arm, uint32_t *composited) __attribute__((weak));

namespace {
int composite(void *out, uint32_t arm)
{
    auto *reply = static_cast<uint32_t *>(out);
    reply[0] = arm ? SWITCH_VIC_COMPOSITE_ARM_MAGIC : SWITCH_VIC_COMPOSITE_REPORT_MAGIC;
    reply[1] = arm;
    const int error = switch_display_composite_probe ? switch_display_composite_probe(arm, &reply[2]) : -19;
    reply[3] = uint32_t(error);
    return 0;
}

TegraVICImage pitchBgra(uint64_t address, uint32_t pixels, uint32_t pitch)
{
    TegraVICImage image = {};
    image.format = tegra_vic_format(TEGRA_VIC_FOURCC('B', 'G', 'R', 'A'));
    image.width = pixels;
    image.height = switch_vic_pitch_probe::kRows;
    image.pitch[0] = pitch;
    image.rows[0] = switch_vic_pitch_probe::kRows;
    image.base[0] = address;
    image.span[0] = switch_vic_pitch_probe::kBufferBytes;
    return image;
}
}  // namespace

int switch_vic_composite_arm_run(void *out)
{
    return composite(out, 1);
}

int switch_vic_composite_report_run(void *out)
{
    return composite(out, 0);
}

int switch_vic_compose_probe_run(void *out)
{
    using namespace switch_vic_compose_probe;
    auto *reply = static_cast<SwitchVICComposeProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICComposeProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_COMPOSE_PROBE_MAGIC, SWITCH_VIC_COMPOSE_PROBE_CASES,
        [](uint32_t i, SwitchVICComposeResult *r) {
            r->slots = kCases[i].slots;
        },
        [](uint32_t, uint8_t *bytes) {
            fillSource(bytes);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            return build(kCases[i], src, dst, tegra_vic_config_address(), tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICComposeResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    IOLog("TegraVIC: compose probe: %u cases, control %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_fraction_probe_run(void *out)
{
    using namespace switch_vic_fraction_probe;
    auto *reply = static_cast<SwitchVICFractionProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICFractionProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_FRACTION_PROBE_MAGIC, SWITCH_VIC_FRACTION_PROBE_CASES,
        [](uint32_t i, SwitchVICFractionResult *r) {
            r->fractionX = kCases[i].fractionX;
            r->fractionY = kCases[i].fractionY;
            r->mode = kCases[i].mode;
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i]);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            const TegraVICImage in = image(src, false), outImg = image(dst, true);
            const TegraVICOp op = operation(kCases[i]);
            return tegra_vic_build(&in, &outImg, &op, tegra_vic_traits(), tegra_vic_config_address(),
                                   tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICFractionResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    IOLog("TegraVIC: fraction probe: %u cases, controls %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_large_probe_run(void *out)
{
    using namespace switch_vic_large_probe;
    auto *reply = static_cast<SwitchVICLargeProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICLargeProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_LARGE_PROBE_MAGIC, SWITCH_VIC_LARGE_PROBE_CASES,
        [](uint32_t i, SwitchVICLargeResult *r) {
            r->sourceWidth = kCases[i].sourceWidth;
            r->sourceHeight = kCases[i].sourceHeight;
            r->destination = kCases[i].destination;
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i]);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            return build(kCases[i], src, dst, tegra_vic_config_address(), tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICLargeResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    IOLog("TegraVIC: large-source probe: %u cases, control %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_layout_probe_run(void *out)
{
    using namespace switch_vic_layout_probe;
    auto *reply = static_cast<SwitchVICLayoutProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICLayoutProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_LAYOUT_PROBE_MAGIC, SWITCH_VIC_LAYOUT_PROBE_CASES,
        [](uint32_t i, SwitchVICLayoutResult *r) {
            r->fourcc = kCases[i].fourcc;
            r->blockHeightLog2 = kCases[i].blockHeightLog2;
            r->sourceBlockHeightLog2 = kCases[i].sourceBlockHeightLog2;
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i]);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            const Case &c = kCases[i];
            const TegraVICImage in = image(c, false, src), outImg = image(c, true, dst);
            TegraVICOp op = {};
            op.srcW = uint64_t(c.width) << 16;
            op.srcH = uint64_t(c.height) << 16;
            op.dstW = c.width;
            op.dstH = c.height;
            op.nearest = 1;
            return tegra_vic_build(&in, &outImg, &op, tegra_vic_traits(), tegra_vic_config_address(),
                                   tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICLayoutResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    IOLog("TegraVIC: block-linear probe: %u cases, controls %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_odd_probe_run(void *out)
{
    using namespace switch_vic_odd_probe;
    auto *reply = static_cast<SwitchVICOddProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICOddProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_ODD_PROBE_MAGIC, SWITCH_VIC_ODD_PROBE_CASES,
        [](uint32_t i, SwitchVICOddResult *r) {
            r->fourcc = kCases[i].fourcc;
            r->width = kCases[i].width;
            r->height = kCases[i].height;
            r->transform = kCases[i].transform;
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i]);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            return build(kCases[i], src, dst, tegra_vic_config_address(), tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICOddResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    IOLog("TegraVIC: odd-size probe: %u cases, controls %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_packed_probe_run(void *out)
{
    using namespace switch_vic_packed_probe;
    auto *reply = static_cast<SwitchVICPackedProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICPackedProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_PACKED_PROBE_MAGIC, SWITCH_VIC_PACKED_PROBE_CASES,
        [](uint32_t i, SwitchVICPackedResult *r) {
            r->source = kCases[i].source;
            r->destination = kCases[i].destination;
            r->elementBytes = kCases[i].elementBytes;
            r->roleMap = kNoRoles;
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i]);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            return build(kCases[i], src, dst, tegra_vic_config_address(), tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICPackedResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    IOLog("TegraVIC: packed 4:2:2 probe: %u cases, control %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_pitch_probe_run(void *out)
{
    using namespace switch_vic_pitch_probe;
    auto *reply = static_cast<SwitchVICPitchProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICPitchProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_PITCH_PROBE_MAGIC, SWITCH_VIC_PITCH_PROBE_CASES,
        [](uint32_t i, SwitchVICPitchResult *r) {
            r->sourcePitch = kCases[i].sourcePitch;
            r->destinationPitch = kCases[i].destinationPitch;
            r->width = width(kCases[i]);
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i].sourcePitch, width(kCases[i]));
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            const Case &c = kCases[i];
            const uint32_t pixels = width(c);
            TegraVICTraits traits = *tegra_vic_traits();
            traits.sourcePitchAlign = 64;
            const TegraVICImage in = pitchBgra(src, pixels, c.sourcePitch);
            const TegraVICImage outImg = pitchBgra(dst, pixels, c.destinationPitch);
            TegraVICOp op = {};
            op.srcW = uint64_t(pixels) << 16;
            op.srcH = uint64_t(kRows) << 16;
            op.dstW = pixels;
            op.dstH = kRows;
            op.nearest = 1;
            return tegra_vic_build(&in, &outImg, &op, &traits, tegra_vic_config_address(), tegra_vic_filter_address(),
                                   job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICPitchResult *r) {
            compare(bytes, kCases[i].destinationPitch, width(kCases[i]), r);
        },
        summarise);
    IOLog("TegraVIC: pitch probe: %u cases, controls %s, clean cases %#x, error %d\n", reply->count,
          reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, error);
    return error;
}

int switch_vic_transpose_probe_run(void *out)
{
    using namespace switch_vic_transpose_probe;
    auto *reply = static_cast<SwitchVICTransposeProbeReply *>(out);
    const int error = switch_vic_probe_run_cases<SwitchVICTransposeProbeReply>(
        out, kBufferBytes, kPoison, SWITCH_VIC_TRANSPOSE_PROBE_MAGIC, SWITCH_VIC_TRANSPOSE_PROBE_CASES,
        [](uint32_t i, SwitchVICTransposeResult *r) {
            r->variant = kCases[i].variant;
            r->offsetHalves = kMixed;
        },
        [](uint32_t i, uint8_t *bytes) {
            fillSource(bytes, kCases[i]);
        },
        [](uint32_t i, uint64_t src, uint64_t dst, TegraVICJob *job) {
            return build(kCases[i], src, dst, tegra_vic_config_address(), tegra_vic_filter_address(), job) != nullptr;
        },
        [](uint32_t i, uint8_t *bytes, SwitchVICTransposeResult *r) {
            compare(bytes, kCases[i], r);
        },
        summarise);
    const SwitchVICTransposeResult &shipped = reply->results[kShipped];
    IOLog("TegraVIC: transposed 4:2:2 probe: %u cases, controls %s, clean cases %#x, shipped offset %u of %u, "
          "error %d\n",
          reply->count, reply->controlsClean ? "clean" : "NOT clean", reply->cleanCases, shipped.offsetHalves,
          shipped.expectedHalves, error);
    return error;
}
#endif
