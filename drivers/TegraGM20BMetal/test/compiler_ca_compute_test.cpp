// SPDX-License-Identifier: MIT
// QuartzCore 24B119's compute kernels (testdata/ca_compute_24B119.corpus: its blur chain's, its variable blur pyramid's
// and its backdrop capture's, each at the threadgroup and imageblock size its caller sets on this device) through the
// system shader compiler's engine, the translator alone: which of them this device makes, and what refuses the rest. A
// kernel's explicit imageblock is compiled for the encoder's size (setImageblockWidth:height:, compute_key.h's ib
// field), which the translator places in the threadgroup's shared memory. And HW Test's probe of those level stores,
// whose kernel is the app's own.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "TegraGM20BCompilerABI.h"
#include "compiler_requests.h"
#include "../compiler/compiler_engine.h"
#include "../compute_facts_entry.h"
#include "../compute_key.h"
#include "../compute_record.h"
#include "../gm20b_cache.h"
#include "../level_view.h"
#include "../pack.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

namespace {

// HW Test's default library as a request names it; SWITCH_HWTEST is its functions compiled from source
constexpr char kHWTest[] = "/Applications/SwitchHWTest.app/default.metallib";

struct View {
    uint16_t offset;
    int level;
    bool writes;
    uint32_t window;
};

// The record's views of texture slot `slot`, in the set's order
std::vector<View> views(const gm20b::ComputeRecord &record, uint32_t slot)
{
    std::vector<View> out;
    for (uint32_t i = 0; i < record.kernel.entries; i++) {
        const gm20b::PackKernelEntry &e = record.kernel.entry[i];
        if (gm20b::kernelEntryKind(e) == gm20b::KernelTexture && gm20b::kernelTextureSlot(e) == slot)
            out.push_back(
                {e.offset, gm20b::kernelTextureLevel(e), gm20b::kernelEntryWrites(record.kernel, i), e.window});
    }
    std::sort(out.begin(), out.end(), [](const View &a, const View &b) {
        return a.offset < b.offset;
    });
    return out;
}

struct CACompute : testing::Test {
    std::string root = compiler_test::systemRoot(getenv("SWITCH_QUARTZCORE"));
    compiler_test::Requests made{root, {{kHWTest, getenv("SWITCH_HWTEST")}}};
    switch_compiler::Engine engine;
    switch_compiler::SystemLibraries system{root};

    void SetUp() override
    {
        std::string why;
        ASSERT_TRUE(engine.open(0, {compiler_test::emptyPack(getenv("TEST_TMPDIR")), root, {}}, why)) << why;
    }

    int32_t queryFacts(const gm20b::CompileRequest &base, gm20b::PackComputeFacts &facts, std::string &why)
    {
        gm20b::CompileRequest factsReq = base;
        factsReq.kind = gm20b::RequestKind::Facts;
        factsReq.kernel.textures.clear();
        factsReq.kernel.samplers.clear();
        const size_t prefix = strlen("kernel | ");
        const size_t tg = factsReq.key.find(" | tg=");
        if (factsReq.key.rfind("kernel | ", 0) != 0 || tg == std::string::npos)
            return why = "unexpected kernel key: " + factsReq.key, TegraGM20BCompileFailed;
        factsReq.key = gm20b::factsCacheKey(0, factsReq.key.substr(prefix, tg - prefix)).key;

        switch_compiler::Prepared preparedFacts;
        if (!switch_compiler::prepare(gm20b::encodeRequest(factsReq), 0, system, preparedFacts, why))
            return TegraGM20BCompileFailed;
        std::string entry;
        const int32_t result = engine.compile(preparedFacts, entry, why);
        if (result == TegraGM20BCompileMade &&
            gm20b::decodeFactsEntry(entry, preparedFacts.content, facts, why) != gm20b::RecordCache::Found::Record)
            return TegraGM20BCompileFailed;
        return result;
    }

    // `levels`: the level count of each texture slot the line binds, where it is not the line's own (the runtime asks
    // with the bound texture's); `usage`: every texture's MTLTextureUsage, where it is not the pack's stand-in's
    // (kernel_shapes.h textures: read and written by shaders)
    int32_t compile(const std::string &line, std::string &why, std::string *key = nullptr,
                    const std::map<uint32_t, uint32_t> &levels = {}, gm20b::ComputeRecord *record = nullptr,
                    uint64_t usage = 0)
    {
        const std::vector<gm20b::CompileRequest> asked = made.of({line});
        if (asked.empty())
            return why = "the line makes 0 requests", TegraGM20BCompileFailed;
        gm20b::CompileRequest r = asked[0];
        if (asked.size() > 1) {
            gm20b::PackComputeFacts facts = {};
            if (r.kernel.regionMode != gm20b::kComputeRegionSplit ||
                queryFacts(r, facts, why) != TegraGM20BCompileMade || (facts.flags & gm20b::kComputeFactsMaskGrid) == 0)
                return why = "the line makes " + std::to_string(asked.size()) + " requests", TegraGM20BCompileFailed;
            r.kernel.regionMode = gm20b::kComputeRegionMasked;
            const std::string split = " | region=1";
            if (r.key.size() > split.size() && !r.key.compare(r.key.size() - split.size(), split.size(), split))
                r.key.erase(r.key.size() - split.size());
            r.key += " | region=2";
        }
        for (NmbDirectBoundTexture &t : r.kernel.textures) {
            if (usage)
                t.usage = usage;
            const auto deeper = levels.find(t.slot);
            if (deeper == levels.end())
                continue;
            char was[64], now[64];
            snprintf(was, sizeof was, "%u:%llu:%llu:1:", t.slot, (unsigned long long)t.pixelFormat,
                     (unsigned long long)t.textureType);
            snprintf(now, sizeof now, "%u:%llu:%llu:%u:", t.slot, (unsigned long long)t.pixelFormat,
                     (unsigned long long)t.textureType, deeper->second);
            const size_t at = r.key.find(was);
            if (at == std::string::npos)
                return why = "no texture " + std::to_string(t.slot) + " in the key", TegraGM20BCompileFailed;
            r.key.replace(at, strlen(was), now);
            t.levels = deeper->second;
        }
        if (key)
            *key = r.key;
        switch_compiler::Prepared p;
        if (!switch_compiler::prepare(gm20b::encodeRequest(r), 0, system, p, why))
            return TegraGM20BCompileFailed;
        std::string entry;
        const int32_t result = engine.compile(p, entry, why);
        if (record && result == TegraGM20BCompileMade &&
            gm20b::decodeKernelEntry(entry, p.content, *record, why) != gm20b::RecordCache::Found::Record)
            return TegraGM20BCompileFailed;
        return result;
    }

    // `line` with its two textures of formats `source` and `destination`
    static std::string over(std::string line, unsigned source, unsigned destination, bool sourceTwoPlanes = false,
                            bool destinationTwoPlanes = false)
    {
        const std::string was = "tex=0:115:2:1:1:02030405,1:115:2:1:1:02030405";
        const size_t at = line.find(was);
        if (at == std::string::npos)
            return {};
        return line.replace(at, was.size(),
                            "tex=0:" + std::to_string(source) + ":2:1:1:02030405" + (sourceTwoPlanes ? ":xr2p" : "") +
                                ",1:" + std::to_string(destination) + ":2:1:1:02030405" +
                                (destinationTwoPlanes ? ":xr2p" : ""));
    }
};

// HW Test's probe of a store through a level's own view (gpu.gm20b.level_view_stores: HWTest.metal store_level, eight
// by eight threads over a chain of seven levels, LevelViewStoresTest.swift), over each chain it stores, written by
// shaders and as Core Animation's pyramid is. The translator makes each with a view of every level in the word a
// storable chain has its headers in, so the probe's first run on a device is the GPU's answer, not a refused kernel's.
TEST_F(CACompute, TheProbeOfALevelsOwnViewIsMadeOverEachChainItStores)
{
    constexpr uint32_t kLevels = 7;
    for (const unsigned format : {80u, 81u, 115u})
        for (const uint64_t usage :
             {uint64_t(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite), uint64_t(0x10005)}) {
            SCOPED_TRACE("format " + std::to_string(format) + ", usage " + std::to_string(usage));
            const std::string line = "D ok=1 tg=8,8,1 edge=0,0,0 threads=0 tex=0:" + std::to_string(format) +
                                     ":2:" + std::to_string(kLevels) +
                                     ":1:02030405 os=21H461,24B119 | form=f opt=0 | k store_level lib=" + kHWTest +
                                     "  | ";
            std::string why;
            gm20b::ComputeRecord record;
            ASSERT_EQ(compile(line, why, nullptr, {}, &record, usage), TegraGM20BCompileMade) << why;
            const std::vector<View> stored = views(record, 0);
            ASSERT_EQ(stored.size(), kLevels);
            for (uint32_t level = 0; level < kLevels; level++) {
                EXPECT_EQ(stored[level].level, int(level));
                EXPECT_TRUE(stored[level].writes) << level;
                EXPECT_EQ(stored[level].window, gm20b::storeViewWord0(format)) << level;
            }
        }
}

#if SWITCH_CA_COMPUTE_KERNELS

std::string functionOf(const std::string &line)
{
    const size_t at = line.find(" | k ") + 5;
    return line.substr(at, line.find(' ', at) - at);
}

// What refuses a kernel, by a part of the engine's reason; a kernel not named is made. The backdrop capture's kernel is
// one function specialized by a layer state's function constants, as a fragment state is (QuartzCore names each
// "Kbd..._<fragment spec>", get_compute_pipeline_descriptor 0x18449e208): the list names none of those states, which
// are SWITCH_CA_CAPTURE's.
const std::map<std::string, std::string> kRefused = {
    {"backdrop_capture_compute_tile_lph", "NeedsInput(FunctionConstant"},
};

TEST_F(CACompute, EachKernelIsMadeAtItsCallersImageblockSizeOrRefusedForItsNamedReason)
{
    const std::vector<std::string> lines = compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"));
    ASSERT_EQ(lines.size(), 24u);
    for (const std::string &line : lines) {
        const std::string function = functionOf(line);
        std::string why;
        const int32_t result = compile(line, why);
        fprintf(stderr, "ca-compute: %s %s %s\n", function.c_str(),
                result == TegraGM20BCompileMade      ? "made"
                : result == TegraGM20BCompileRefused ? "refused"
                                                     : "failed",
                why.c_str());
        const auto refused = kRefused.find(function);
        if (refused == kRefused.end()) {
            EXPECT_EQ(result, TegraGM20BCompileMade) << function << ": " << why;
        } else {
            EXPECT_EQ(result, TegraGM20BCompileRefused) << function << ": " << why;
            EXPECT_NE(why.find(refused->second), std::string::npos) << function << ": " << why;
        }
    }
}

TEST_F(CACompute, AKernelsKeyNamesItsImageblockSizeAndTheKernelIsNotMadeWithoutOne)
{
    const std::vector<std::string> lines = compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"));
    ASSERT_FALSE(lines.empty());
    const std::string sized = lines[0];
    ASSERT_EQ(functionOf(sized), "blur_copy_compute");
    std::string why, key;
    EXPECT_EQ(compile(sized, why, &key), TegraGM20BCompileMade) << why;
    EXPECT_NE(key.find(" | smp= | ib=32,32"), std::string::npos) << key;

    std::string unsized = sized;
    const size_t at = unsized.find(" ib=32,32");
    ASSERT_NE(at, std::string::npos);
    unsized.erase(at, strlen(" ib=32,32"));
    EXPECT_EQ(compile(unsized, why, &key), TegraGM20BCompileRefused) << why;
    EXPECT_EQ(key.find(" | ib="), std::string::npos) << key;
}

// The variable blur's pyramid is one texture of several levels: its copy writes level 0 of it and its downsample reads
// a level and writes the next, both through texture 1. The runtime asks for each kernel with the pyramid's level count
// (compute_key.h computeTextures), and the engine makes it at any
TEST_F(CACompute, TheVariableBlursKernelsAreMadeOverAPyramidOfLevels)
{
    size_t made = 0;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"))) {
        const std::string function = functionOf(line);
        const bool copy = function == "variable_blur_copy_base_mip_compute";
        if (!copy && function != "variable_blur_downsample_compute_agx2")
            continue;
        for (uint32_t levels : {2u, 4u, 7u}) {
            std::string why, key;
            const std::map<uint32_t, uint32_t> pyramid = copy ? std::map<uint32_t, uint32_t>{{1, levels}}
                                                              : std::map<uint32_t, uint32_t>{{0, levels}, {1, levels}};
            EXPECT_EQ(compile(line, why, &key, pyramid), TegraGM20BCompileMade)
                << function << " at " << levels << " levels: " << why;
            EXPECT_NE(key.find("1:115:2:" + std::to_string(levels) + ":1:"), std::string::npos) << key;
            ++made;
        }
    }
    EXPECT_EQ(made, 6u);
}

// The variable blur's two kernels store into the level of the pyramid each dispatch names, which the translator gives
// them as an array of views, one a level (m2v lower/texture/slot.rs level_views). The record names each view's level,
// in the set's order (pack.h kernelTextureLevel), so the encoder binds each level's own header (level_view.h); where
// every view named the slot's texture alone, a store into any level landed in level 0. What a kernel reads at slot 0
// (the copy's source, the downsample's pyramid) is the texture's own header, every level.
TEST_F(CACompute, TheVariableBlursLevelViewsEachNameTheirLevel)
{
    size_t made = 0;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"))) {
        const std::string function = functionOf(line);
        const bool copy = function == "variable_blur_copy_base_mip_compute";
        if (!copy && function != "variable_blur_downsample_compute_agx2")
            continue;
        for (unsigned format : {80u, 81u, 115u})
            for (uint32_t levels : {2u, 4u, 7u}) {
                SCOPED_TRACE(function + " over format " + std::to_string(format) + ", " + std::to_string(levels) +
                             " levels");
                std::string why;
                gm20b::ComputeRecord record;
                const std::map<uint32_t, uint32_t> pyramid =
                    copy ? std::map<uint32_t, uint32_t>{{1, levels}}
                         : std::map<uint32_t, uint32_t>{{0, levels}, {1, levels}};
                ASSERT_EQ(compile(over(line, format, format), why, nullptr, pyramid, &record), TegraGM20BCompileMade)
                    << why;
                const std::vector<View> stored = views(record, 1);
                ASSERT_EQ(stored.size(), levels) << "a view for each of the pyramid's levels";
                for (uint32_t level = 0; level < levels; level++) {
                    EXPECT_EQ(stored[level].level, int(level));
                    EXPECT_TRUE(stored[level].writes) << level;
                    // the header a storable chain has from its creation (level_view.h): no dispatch makes one
                    EXPECT_EQ(stored[level].window, gm20b::storeViewWord0(format)) << level;
                }
                for (const View &sampled : views(record, 0)) {
                    EXPECT_EQ(sampled.level, -1);
                    EXPECT_FALSE(sampled.writes);
                }
                // the pyramid as this device's Core Animation makes it: rendered, sampled and written through
                // imageblock slices, with no ShaderWrite. Its kernel's key states no usage, so the record a pack
                // line makes is the one its dispatch takes.
                gm20b::ComputeRecord devices;
                ASSERT_EQ(compile(over(line, format, format), why, nullptr, pyramid, &devices, 0x10005),
                          TegraGM20BCompileMade)
                    << why;
                EXPECT_EQ(devices.code, record.code);
                EXPECT_EQ(0, memcmp(&devices.kernel, &record.kernel, sizeof record.kernel));
                ++made;
            }
    }
    EXPECT_EQ(made, 18u);
}

// Core Animation never makes the variable blur's pyramid in an extended-range format: a surface whose flags have 0x200
// or 0x40, as both pyramid routes' do, turns a format of 550 to 555 into RGBA16Float (24B119
// CA::OGL::MetalContext::create_surface_with_properties 0x1843e9f74 to 0x1843e9f9c). What the base copy reads is
// another matter: its source is the surface being blurred, whose format nothing here pins, so the copy is made from
// every format a Core Animation surface has into each format a pyramid has, an extended-range source read by its codes.
TEST_F(CACompute, TheBaseCopyIsMadeFromEverySurfaceFormatIntoEveryPyramidFormat)
{
    size_t made = 0;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"))) {
        if (functionOf(line) != "variable_blur_copy_base_mip_compute")
            continue;
        for (unsigned pyramid : {80u, 81u, 115u})
            for (unsigned source : {80u, 81u, 115u, 550u, 551u, 552u, 553u, 554u, 555u})
                for (uint32_t levels : {1u, 4u, 7u}) {
                    SCOPED_TRACE("from format " + std::to_string(source) + " into " + std::to_string(pyramid) + ", " +
                                 std::to_string(levels) + " levels");
                    std::string why;
                    gm20b::ComputeRecord record;
                    ASSERT_EQ(compile(over(line, source, pyramid), why, nullptr, {{1, levels}}, &record),
                              TegraGM20BCompileMade)
                        << why;
                    const std::vector<View> stored = views(record, 1);
                    ASSERT_EQ(stored.size(), levels);
                    for (uint32_t level = 0; level < levels; level++) {
                        EXPECT_EQ(stored[level].level, int(level));
                        EXPECT_TRUE(stored[level].writes) << level;
                        EXPECT_EQ(stored[level].window, gm20b::storeViewWord0(pyramid)) << level;
                    }
                    ++made;
                }
    }
    EXPECT_EQ(made, 81u);
}

// The blur chain runs into extended-range surfaces on this device (precompile/ca-names/24B119.txt names its
// downsamples and narrow blurs into b3a8, RGB10A8_2P_XR10): a kernel's imageblock slice into one stores each texel's
// raw code, as a write stores it (m2v lower/texture/slice.rs), and reading one is made as before.
TEST_F(CACompute, ABlurKernelsWriteIntoAnExtendedRangeTextureIsMade)
{
    bool checkedBlur = false, checkedClear = false;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"))) {
        const std::string fn = functionOf(line);
        if (fn == "narrow_blur_11_compute") {
            for (unsigned destination : {550u, 551u, 552u, 553u, 554u, 555u}) {
                std::string why;
                EXPECT_EQ(compile(over(line, 115, destination), why), TegraGM20BCompileMade)
                    << destination << ": " << why;
            }
            for (unsigned source : {550u, 554u}) {
                std::string why;
                EXPECT_EQ(compile(over(line, source, 115), why), TegraGM20BCompileMade) << source << ": " << why;
            }
            for (const auto &[srcPlanes, dstPlanes] :
                 std::array<std::pair<bool, bool>, 3>{{{false, true}, {true, false}, {true, true}}}) {
                const unsigned src = srcPlanes ? 550u : 115u;
                const unsigned dst = dstPlanes ? 550u : 115u;
                std::string why;
                EXPECT_EQ(compile(over(line, src, dst, srcPlanes, dstPlanes), why), TegraGM20BCompileMade)
                    << src << ":" << srcPlanes << "->" << dst << ":" << dstPlanes << ": " << why;
                std::string masked = over(line, src, dst, srcPlanes, dstPlanes);
                const size_t edge = masked.find("edge=0,0,0 threads=0");
                ASSERT_NE(edge, std::string::npos);
                masked.replace(edge, strlen("edge=0,0,0 threads=0"), "edge=1,1,0 threads=1");
                std::string key;
                EXPECT_EQ(compile(masked, why, &key), TegraGM20BCompileMade) << masked << ": " << why;
                EXPECT_NE(key.find(" | region=2"), std::string::npos) << key;
            }
            checkedBlur = true;
        } else if (fn == "compute_clear") {
            const std::string was = "tex=0:115:2:1:1:02030405";
            const size_t at = line.find(was);
            ASSERT_NE(at, std::string::npos);
            for (const char *tex :
                 {"tex=0:550:2:1:1:02030405:xr2p", "tex=0:550:2:1:1:02030405", "tex=0:554:2:1:1:02030405"}) {
                std::string shaped = line;
                shaped.replace(at, was.size(), tex);
                std::string why;
                EXPECT_EQ(compile(shaped, why), TegraGM20BCompileMade) << tex << ": " << why;
            }
            checkedClear = true;
        }
    }
    EXPECT_TRUE(checkedBlur) << "the list has no narrow_blur_11_compute";
    EXPECT_TRUE(checkedClear) << "the list has no compute_clear";
}

// A record's texture entries as {offset, slot, kind and level}, in the set's order: what the pack's linker must keep
// of a record the engine made (its buffer windows and sampler slots it numbers anew)
std::vector<std::array<uint32_t, 3>> textureEntries(const gm20b::PackKernel &kernel)
{
    std::vector<std::array<uint32_t, 3>> out;
    for (uint32_t i = 0; i < kernel.entries; i++) {
        const gm20b::PackKernelEntry &e = kernel.entry[i];
        if (gm20b::kernelEntryKind(e) == gm20b::KernelTexture || gm20b::kernelEntryKind(e) == gm20b::KernelTexturePlane)
            out.push_back({e.offset, e.slot, e.kindLevel});
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The pack's lines (precompile/corpus.log) hold each kernel of the blur chain at the three formats the device has
// bound Core Animation's luma kernels over (which of them a blur surface has is the device's to show), the variable
// blur's two over pyramids of every level count Core Animation gives one (one to seven:
// CA::OGL::compute_variable_blur_parameters 0x184523554) in each, and its base copy from each extended-range format
// into a half-float pyramid, an extended-range context's. Every such line is made, so the pack's making of them refuses
// none, and the build's own pack (//gpu/seed:pack) holds the kernel each names with the texture entries the engine gave
// it, each level view's level among them. A copy from another format than its pyramid's is the device's compiler's at
// its first dispatch, and the harvest's after.
TEST_F(CACompute, ThePacksLinesOfTheseKernelsAreEachMade)
{
    static const std::string kKernel = "kernel | ";
    gm20b::Pack pack;
    std::string unread;
    ASSERT_TRUE(pack.load(getenv("SWITCH_PACK"), 0, unread)) << unread;
    std::set<std::string> listed, packed;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE")))
        if (!kRefused.count(functionOf(line)))
            listed.insert(functionOf(line));
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CORPUS"))) {
        if (line.rfind("D ", 0) != 0 || line.find(" ib=") == std::string::npos ||
            line.find(" os=24B119 ") == std::string::npos ||
            line.find("lib=/System/Library/Frameworks/QuartzCore.framework/default.metallib") == std::string::npos)
            continue;
        std::string why, key;
        gm20b::ComputeRecord made;
        EXPECT_EQ(compile(line, why, &key, {}, &made), TegraGM20BCompileMade) << line << ": " << why;
        ASSERT_EQ(key.rfind(kKernel, 0), 0u) << key;
        const gm20b::PackKernel *held = pack.findKernel(gm20b::computeKeyHash(key.substr(kKernel.size())));
        ASSERT_NE(held, nullptr) << "the build's pack holds no kernel of " << line;
        EXPECT_EQ(textureEntries(*held), textureEntries(made.kernel)) << line;
        packed.insert(functionOf(line));
    }
    EXPECT_EQ(packed, listed);
}

// The backdrop capture's kernel in every state a capture asks for under the layer states this device is known to draw
// (pack/ca/cacapture.py: each from a layer state's name as QuartzCore clears the context's spec for a capture, with
// every set of the capture's flags). A capture that downsamples (d) is made in every state. One that does not reaches
// fragment helpers (fwidth, and in 14 of the 55 states discard_fragment) under the distance-field, keyframe and mask
// texture functions and under the image functions that antialias an edge. Apple Metal itself rejects those exact same
// 55 non-downsampling states (measured on M4 Max against 24B119 QuartzCore's metallib: 37 air.fwidth.f32, 14
// air.fwidth.f32 + air.discard_fragment, 4 air.fwidth.v2f16) and forbids derivatives in compute kernels, so QuartzCore
// falls back to its render path for them and ComputeDerivativeGroupLinear stays off. CA_DISABLE_BACKDROP_COMPUTE stays
// on until a device boot verifies the capture states and surface formats QuartzCore actually asks for.
TEST_F(CACompute, TheCapturesKernelIsMadeInEachStateOrRefusedForItsDerivatives)
{
    static const std::string kLabel = "label=com.apple.coreanimation.Kbd";
    const std::vector<std::string> lines = compiler_test::corpusLines(getenv("SWITCH_CA_CAPTURE"));
    ASSERT_GT(lines.size(), 2000u);
    size_t made = 0, refused = 0;
    for (const std::string &line : lines) {
        const size_t at = line.find(kLabel);
        ASSERT_NE(at, std::string::npos) << line;
        const std::string state = line.substr(at + kLabel.size(), line.find(' ', at) - at - kLabel.size());
        const bool downsamples = state.substr(0, state.find('_')).find('d') != std::string::npos;
        std::string why;
        const int32_t result = compile(line, why);
        if (result == TegraGM20BCompileMade) {
            made++;
            continue;
        }
        refused++;
        EXPECT_EQ(result, TegraGM20BCompileRefused) << state << ": " << why;
        EXPECT_NE(why.find("feature: ComputeDerivatives"), std::string::npos) << state << ": " << why;
        EXPECT_FALSE(downsamples) << state << ": " << why;
    }
    fprintf(stderr, "ca-capture: %zu kernels made, %zu refused for derivatives\n", made, refused);
    EXPECT_GT(made, refused);
}

// The capture reads one surface and writes another, each of a format the context or the backdrop has: the kernel is
// made over every pair, an extended-range source it samples and an extended-range destination it stores among them
TEST_F(CACompute, TheCapturesKernelIsMadeOverEverySurfaceFormat)
{
    const std::vector<std::string> lines = compiler_test::corpusLines(getenv("SWITCH_CA_CAPTURE"));
    size_t states = 0;
    for (const char *state : {"Kbd_TimgA2Xh_Isrc", "Kbdd_Tm1aA2Xh_Icir_Icir", "Kbdsde_TimgA3Xhx_Ialp"}) {
        const std::string label = std::string("label=com.apple.coreanimation.") + state + " ";
        for (const std::string &line : lines) {
            if (line.find(label) == std::string::npos)
                continue;
            states++;
            for (unsigned source : {80u, 81u, 115u, 550u, 551u, 552u, 553u, 554u, 555u})
                for (unsigned destination : {80u, 81u, 115u, 550u, 552u, 554u}) {
                    std::string why;
                    EXPECT_EQ(compile(over(line, source, destination), why), TegraGM20BCompileMade)
                        << state << " from " << source << " into " << destination << ": " << why;
                }
        }
    }
    EXPECT_EQ(states, 3u);
}

TEST_F(CACompute, MaskedEdgeDispatchCompilesBlurAndBackdropCaptureKernelsOnce)
{
    auto verifyLine = [&](const std::string &line, const std::string &tag, bool expectMaskable) {
        const std::vector<gm20b::CompileRequest> asked = made.of({line});
        ASSERT_EQ(asked.size(), 1u) << tag;

        gm20b::CompileRequest factsReq = asked[0];
        factsReq.kind = gm20b::RequestKind::Facts;
        factsReq.kernel.textures.clear();
        factsReq.kernel.samplers.clear();
        const size_t prefix = strlen("kernel | ");
        const size_t tg = factsReq.key.find(" | tg=");
        ASSERT_NE(tg, std::string::npos) << tag;
        factsReq.key = gm20b::factsCacheKey(0, factsReq.key.substr(prefix, tg - prefix)).key;

        switch_compiler::Prepared preparedFacts;
        std::string why, entry;
        ASSERT_TRUE(switch_compiler::prepare(gm20b::encodeRequest(factsReq), 0, system, preparedFacts, why))
            << tag << ": " << why;
        ASSERT_EQ(engine.compile(preparedFacts, entry, why), TegraGM20BCompileMade) << tag << ": " << why;
        gm20b::PackComputeFacts facts = {};
        ASSERT_EQ(gm20b::decodeFactsEntry(entry, preparedFacts.content, facts, why), gm20b::RecordCache::Found::Record)
            << tag << ": " << why;
        EXPECT_EQ((facts.flags & gm20b::kComputeFactsMaskGrid) != 0u, expectMaskable) << tag;

        gm20b::CompileRequest maskedReq = asked[0];
        maskedReq.kernel.regionMode = gm20b::kComputeRegionMasked;
        const std::string split = " | region=1";
        if (maskedReq.key.size() > split.size() &&
            !maskedReq.key.compare(maskedReq.key.size() - split.size(), split.size(), split))
            maskedReq.key.erase(maskedReq.key.size() - split.size());
        maskedReq.key += " | region=2";

        switch_compiler::Prepared preparedKernel;
        entry.clear();
        ASSERT_TRUE(switch_compiler::prepare(gm20b::encodeRequest(maskedReq), 0, system, preparedKernel, why))
            << tag << ": " << why;
        const int32_t outcome = engine.compile(preparedKernel, entry, why);
        if (!expectMaskable) {
            EXPECT_EQ(outcome, TegraGM20BCompileRefused) << tag << ": " << why;
            return;
        }
        ASSERT_EQ(outcome, TegraGM20BCompileMade) << tag << ": " << why;
        gm20b::ComputeRecord record;
        ASSERT_EQ(gm20b::decodeKernelEntry(entry, preparedKernel.content, record, why),
                  gm20b::RecordCache::Found::Record)
            << tag << ": " << why;
        EXPECT_GE(record.kernel.regionWord, 0) << tag;
    };

    size_t blurChecked = 0, unmaskableChecked = 0;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_COMPUTE"))) {
        const std::string fn = functionOf(line);
        if (fn == "blur_copy_compute" || fn == "narrow_blur_11_compute") {
            verifyLine(line, fn, true);
            ++blurChecked;
        } else if (fn == "variable_blur_copy_base_mip_compute") {
            verifyLine(line, fn, false);
            ++unmaskableChecked;
        }
    }
    EXPECT_EQ(blurChecked, 2u);
    EXPECT_EQ(unmaskableChecked, 1u);

    size_t captureChecked = 0;
    for (const char *state : {"Kbd_TimgA2Xh_Isrc", "Kbdd_Tm1aA2Xh_Icir_Icir"}) {
        const std::string label = std::string("label=com.apple.coreanimation.") + state + " ";
        for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_CAPTURE"))) {
            if (line.find(label) == std::string::npos)
                continue;
            verifyLine(line, state, true);
            ++captureChecked;
        }
    }
    EXPECT_EQ(captureChecked, 2u);
}

TEST_F(CACompute, DerivativeBackdropStatesRefuseFactsAndTwoPlaneCaptureCompiles)
{
    size_t refusedFacts = 0, testedTwoPlane = 0;
    for (const std::string &line : compiler_test::corpusLines(getenv("SWITCH_CA_CAPTURE"))) {
        if (!refusedFacts && line.find("fc_backdrop_downsample:53:00") != std::string::npos &&
            line.find("label=com.apple.coreanimation.Kbd_Tcim") != std::string::npos) {
            const std::vector<gm20b::CompileRequest> asked = made.of({line});
            ASSERT_EQ(asked.size(), 1u);
            gm20b::PackComputeFacts facts = {};
            std::string why;
            const int32_t res = queryFacts(asked[0], facts, why);
            if (res == TegraGM20BCompileRefused) {
                EXPECT_NE(why.find("feature: ComputeDerivatives"), std::string::npos) << why;
                ++refusedFacts;
            }
        }
        if (line.find("label=com.apple.coreanimation.Kbd_TimgA2Xh_Isrc ") != std::string::npos ||
            line.find("label=com.apple.coreanimation.Kbdsde_TimgA2Xh_Isrc ") != std::string::npos) {
            for (const auto &[srcPlanes, dstPlanes] :
                 std::array<std::pair<bool, bool>, 3>{{{true, true}, {true, false}, {false, true}}}) {
                const unsigned src = srcPlanes ? 550u : 115u;
                const unsigned dst = dstPlanes ? 550u : 115u;
                std::string shaped = over(line, src, dst, srcPlanes, dstPlanes);
                std::string why;
                EXPECT_EQ(compile(shaped, why), TegraGM20BCompileMade) << shaped << ": " << why;
                const size_t edge = shaped.find("edge=0,0,0 threads=0");
                ASSERT_NE(edge, std::string::npos);
                shaped.replace(edge, strlen("edge=0,0,0 threads=0"), "edge=1,1,0 threads=1");
                std::string key;
                EXPECT_EQ(compile(shaped, why, &key), TegraGM20BCompileMade) << shaped << ": " << why;
                EXPECT_NE(key.find(" | region=2"), std::string::npos) << key;
                ++testedTwoPlane;
            }
            std::string withSampler = line;
            const size_t osAt = withSampler.find(" os=24B119");
            ASSERT_NE(osAt, std::string::npos);
            withSampler.insert(osAt, " smp=0:1:1:0:0:0:0:0:7f7fffff:1:0:0:1:0");
            std::string why;
            EXPECT_EQ(compile(withSampler, why), TegraGM20BCompileMade) << withSampler << ": " << why;
        }
    }
    EXPECT_GE(refusedFacts, 1u);
    EXPECT_EQ(testedTwoPlane, 6u);
}

TEST_F(CACompute, PackHoldsArchiveBackdropCaptureStatesAndFacts)
{
    static const std::string kKernel = "kernel | ";
    gm20b::Pack pack;
    std::string unread;
    ASSERT_TRUE(pack.load(getenv("SWITCH_PACK"), 0, unread)) << unread;

    std::ifstream in(getenv("SWITCH_ARCHIVES"));
    ASSERT_TRUE(in.good());
    size_t states = 0;
    for (std::string row; std::getline(in, row);) {
        if (row.rfind("compute\t", 0) != 0 || row.find("\tdevice\t") == std::string::npos ||
            row.find(" | k backdrop_capture_compute_tile_lph ") == std::string::npos)
            continue;
        const size_t form = row.find(" form=");
        ASSERT_NE(form, std::string::npos) << row;
        const std::string state = row.substr(form + 1);
        const char *tex = state.find("fc_extended_range:53:01") != std::string::npos
                              ? "0:550:2:1:1:02030405:xr2p,1:550:2:1:1:02030405:xr2p"
                          : state.find("fc_unbounded_range:53:01") != std::string::npos
                              ? "0:115:2:1:1:02030405,1:115:2:1:1:02030405"
                              : "0:80:2:1:1:02030405,1:80:2:1:1:02030405";
        for (const char *region : {"edge=0,0,0 threads=0", "edge=1,1,0 threads=1"}) {
            const std::string line =
                std::string("D ok=1 tg=32,32,1 ") + region + " ib=32,32 tex=" + tex + " | " + state;
            const std::vector<gm20b::CompileRequest> asked = made.of({line});
            ASSERT_FALSE(asked.empty()) << line;
            std::string key = asked[0].key;
            ASSERT_EQ(key.rfind(kKernel, 0), 0u) << key;
            if (asked.size() > 1) {
                const std::string split = " | region=1";
                ASSERT_GT(key.size(), split.size());
                ASSERT_EQ(key.compare(key.size() - split.size(), split.size(), split), 0) << key;
                key.erase(key.size() - split.size());
                key += " | region=2";
            }
            const std::string body = key.substr(kKernel.size());
            const size_t tg = body.find(" | tg=");
            ASSERT_NE(tg, std::string::npos) << body;
            const gm20b::PackComputeFacts *facts = pack.computeFacts(gm20b::computeKeyHash(body.substr(0, tg)));
            ASSERT_NE(facts, nullptr) << "pack missing compute facts for " << line;
            EXPECT_NE(facts->flags & gm20b::kComputeFactsMaskGrid, 0u) << line;
            const gm20b::PackKernel *held = pack.findKernel(gm20b::computeKeyHash(body));
            ASSERT_NE(held, nullptr) << "pack missing kernel for " << line;
            if (asked.size() > 1)
                EXPECT_GE(held->regionWord, 0) << line;
        }
        ++states;
    }
    EXPECT_EQ(states, 25u);
}

#endif

}  // namespace
