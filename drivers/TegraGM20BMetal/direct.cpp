// SPDX-License-Identifier: MIT
// See direct.h. What the probe's capture reads of NVK's commands (record.cpp) is read here from what made them: m2v's plan
// of each probe draw and NVK's rules for the layout and the descriptors (direct_encode.h).
#include "gm20b_util.h"
#include "direct.h"
#include "direct_heap.h"
#include "direct_nvk.h"
#include "direct_push.h"
#include "chip_facts.h"
#include "direct_storage.h"
#include "direct_encode.h"
#include "nak_target.h"
#include "rotation.h"
#include "spill_table.h"
#include "split_metadata.h"
#include "stage_textures.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include "direct_abi.h"
#include "emit.h"
#include "record_parts.h"

namespace gm20b {
namespace {

// The chip facts device probes proved (chip_facts.h) hold for every draw (PackHeader::chipFacts), so every program a
// record holds is compiled under them: TEXS's F16 forms round fetches to half as the chip does.
constexpr bool kTexsF16Proven = (kProvenChipFacts & AssumeTexsF16) != 0;

// VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR: m2v's states are made of pipeline libraries
constexpr uint64_t kLibraryBit = 0x800;
constexpr uint32_t kFragmentBit = 0x10;  // VK_SHADER_STAGE_FRAGMENT_BIT
// pack/splits.py lay_out's limits: the constant buffers a split per-pixel program binds, and a QMD's
constexpr uint32_t kSplitProgramCbufs = sizeof(PackProgram::cbufType), kQmdCbufs = 8;
constexpr uint32_t kRootPush = 0x700;
constexpr int32_t kViewType3D = 2;       // VK_IMAGE_VIEW_TYPE_3D
constexpr int32_t kViewType2DArray = 5;  // VK_IMAGE_VIEW_TYPE_2D_ARRAY

std::string hex(uint64_t v)
{
    char b[24];
    snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

uint64_t fnv(const void *p, size_t n, uint64_t h = kFnvOffset)
{
    return fnv1a(p, n, h);
}

// A compiled stage as the capture names a program (nvdec's: the FNV-1a of its image, then its data)
CapturedProgram programOf(const NvkStage &s)
{
    CapturedProgram p;
    p.image.assign(s.header, s.header + sizeof s.header);
    const auto *code = static_cast<const uint8_t *>(s.code), *data = static_cast<const uint8_t *>(s.data);
    p.image.insert(p.image.end(), code, code + s.codeBytes);
    p.data.assign(data, data + s.dataBytes);
    capturedCbufs(s, p);
    p.gprs = uint8_t(s.numGprs);
    p.boundTextures = s.boundTextures;
    p.id = hex(fnv(p.data.data(), p.data.size(), fnv(p.image.data(), p.image.size())));
    return p;
}

// The written colour attachments by what the fragment program's outputs to them may leave to the target
struct OutputTargets {
    uint32_t half;   // a 16-bit float format: R16Float, RG16Float, RGBA16Float
    uint32_t unorm;  // a format that stores a half denormal (below 2^-14) as it stores zero
};

// The MTLPixelFormats whose every code step is above 2^-11, so that a half denormal stores the code zero does, each
// rendered as itself or through an 8-bit stand-in (format_standin.h): A8Unorm; R8 and RG8 unorm, sRGB and snorm; B5G6R5
// and BGR5A1; RGBA8 unorm, sRGB and snorm; BGRA8 unorm and sRGB; RGB10A2 and BGR10A2 unorm. A1BGR5 and ABGR4 draw into
// a float stand-in, where blends would add up denormals the store rounds once
constexpr unsigned kHalfDenormalsStoredAsZero[] = {1, 10, 11, 12, 30, 31, 32, 40, 43, 70, 71, 72, 80, 81, 90, 94};

bool storesHalfDenormalsAsZero(unsigned format)
{
    return std::find(std::begin(kHalfDenormalsStoredAsZero), std::end(kHalfDenormalsStoredAsZero), format) !=
           std::end(kHalfDenormalsStoredAsZero);
}

// The written colour attachments the key names ("c<j>=<MTLPixelFormat>:<writeMask>:") by format
OutputTargets outputTargets(const std::string &key)
{
    const std::string fields = key.substr(0, key.find(" | "));
    OutputTargets out = {};
    for (size_t at = fields.find(" c"); at != std::string::npos; at = fields.find(" c", at + 2)) {
        unsigned j, format, mask;
        if (sscanf(fields.c_str() + at, " c%u=%u:%u:", &j, &format, &mask) != 3 || j >= 8 || !mask)
            continue;
        if (format == 25 || format == 65 || format == 115)
            out.half |= 1u << j;
        if (storesHalfDenormalsAsZero(format))
            out.unorm |= 1u << j;
    }
    return out;
}

class Stages {
public:
    Stages(const StageCompile &compile, const NakLayoutData &layout, const XrPlaneBindings &xrPlaneBindings = {})
        : compile_(compile), layout_(layout), xrPlaneBindings_(xrPlaneBindings)
    {}

    ~Stages()
    {
        for (NvkStage &s : made_)
            if (s.owner)
                switch_compile_stage_finish(&s);
    }

    // Refused: a state the driver does not draw from a record; Failed: the stage compile could not compile a stage. `split`: the fragment
    // stage's split too (split()). `zeroPush`: root push words compiled as the constant 0 besides the state's constant ones.
    // `turned`: the fragment stage alone, as a turned plane's (NVK's nvk_switch_turn.h). A state of one stage has no
    // fragment function: its pixel stage is off (stage_switches.h)
    CompileOutcome compile(const NmbDirectState &state, OutputTargets targets, bool split, std::string &why,
                           uint32_t zeroPush = 0, bool texsF16 = false, bool turned = false)
    {
        const bool fragmentOnly = turned;
        if (state.stageCount != 2 && !(state.stageCount == 1 && !fragmentOnly) &&
            !(state.stageCount == 4 && state.tess.parameters && state.tess.controlWord)) {
            why = std::to_string(state.stageCount) + " stages";
            return CompileOutcome::Refused;
        }
        pixel_ = state.stageCount != 1;
        const uint32_t first = fragmentOnly ? 1 : 0, end = fragmentOnly ? 2 : state.stageCount;
        for (uint32_t k = first; k < end; k++) {
            const NmbDirectStage &s = state.stages[k];
            if (s.flags) {
                why = "a stage made with flags " + hex(s.flags);
                return CompileOutcome::Refused;
            }
            SubgroupSize subgroup;
            subgroup.size = s.subgroupSize;
            NvkStageInfo info = {
                s.spirv,
                s.spirvBytes,
                s.entry,
                s.stage,
                s.specialization,
                nullptr,
                kLibraryBit,
                nullptr,
                s.subgroupSize ? &subgroup : nullptr,
                state.sampleShading,
                split && s.stage == kFragmentBit,
                targets.half,
                constantPushWords(state),
                {},
                uint64_t(s.stage == kFragmentBit && state.storage.depthFormat && state.storage.samples > 1),
                nullptr,
                nullptr,
                nullptr};
            memcpy(info.constPushWords, state.draws[0].push, sizeof info.constPushWords);
            info.texsF16 = texsF16 && s.stage == kFragmentBit;
            info.turned = turned;
            info.unormTargets = s.stage == kFragmentBit ? targets.unorm : 0;
            info.xrPlaneBindings = s.stage == kFragmentBit ? xrPlaneBindings_ : XrPlaneBindings{};
            info.constPushMask |= zeroPush;
            for (uint32_t i = 0; i < 32; i++)
                if (zeroPush >> i & 1)
                    info.constPushWords[i] = 0;
            const int32_t result = compileStage(compile_, info, layout_.layout, made_[k], &held_[k]);
            if (result != 0) {
                why = "the stage compile refused stage " + std::to_string(k) + " (VkResult " + std::to_string(result) +
                      ")";
                return CompileOutcome::Failed;
            }
            programs_[k] = programOf(made_[k]);
        }
        return CompileOutcome::Made;
    }

    const CapturedProgram &program(int k) const
    {
        return programs_[k];
    }

    bool tessellates() const
    {
        return made_[3].owner != nullptr || held_[3];
    }

    bool pixel() const
    {
        return pixel_;
    }

    EmitProgram emit(int k) const
    {
        if (k == 1 && !pixel_)
            return {};
        return {made_[k].header, made_[k].numGprs, made_[k].earlyFragmentTests, made_[k].interlockControl,
                bool(made_[k].usesSampleShading)};
    }

    const void *split(int k) const
    {
        return made_[k].split;
    }

private:
    const StageCompile &compile_;
    const NakLayoutData &layout_;
    XrPlaneBindings xrPlaneBindings_;
    bool pixel_ = true;
    NvkStage made_[4] = {};
    std::shared_ptr<const void> held_[4];  // a memo's stages (StageCompile::memo), which own their code
    CapturedProgram programs_[4];
};

// The set-0 byte of `w` in the draw's layout
bool offsetOf(const Set0 &set0, const NmbDirectWrite &w, uint32_t &offset)
{
    SetSlot b;
    if (!set0.slot(w.binding, b))
        return false;
    offset = b.offset + w.element * b.stride;
    return true;
}

// record.cpp layout(): the entries of draw 0's set 0, read from m2v's writes where the probe reads NVK's words
bool layout(const NmbDirectDraw &d, std::vector<LayoutEntry> &out, std::string &why)
{
    const Set0 set0(d.set0Bindings, d.set0BindingCount);
    for (uint32_t i = 0; i < d.writeCount; i++) {
        const NmbDirectWrite &w = d.writes[i];
        if (w.set != 0)
            continue;
        LayoutEntry e;
        if (!offsetOf(set0, w, e.offset)) {
            why = "set 0 binding " + std::to_string(w.binding) + " not in its layout";
            return false;
        }
        if (w.source == NmbDirectTessFactors || w.source == NmbDirectPatchIndices ||
            w.source == NmbDirectControlPointIndices) {
            e.tessBuffer = int8_t(w.source == NmbDirectTessFactors    ? TessFactors
                                  : w.source == NmbDirectPatchIndices ? TessPatchIndices
                                                                      : TessControlPointIndices);
            out.push_back(e);
            continue;
        }
        if (w.type == StorageBuffer && w.source == NmbDirectColorTable) {
            e.colorTable = true;
            out.push_back(e);
            continue;
        }
        if (w.type == StorageBuffer && (w.source == NmbDirectTextureTable || w.source == NmbDirectSamplerTable)) {
            e.table = w.source == NmbDirectTextureTable ? EntryTextureTable : EntrySamplerTable;
            e.stage = uint8_t(w.stage);
            out.push_back(e);
            continue;
        }
        if (w.source == NmbDirectArgumentTable) {
            if (w.stage != 1 && w.stage != 2) {
                why = "an argument table of stage " + std::to_string(w.stage);
                return false;
            }
            e.table = EntrySpillTable;
            e.stage = uint8_t(w.stage);
            out.push_back(e);
            continue;
        }
        if (bufferType(w.type)) {
            if ((w.source != NmbDirectBuffer && w.source != NmbDirectBytes) || (w.stage != 1 && w.stage != 2)) {
                why = "a set-0 buffer m2v binds itself at " + std::to_string(e.offset) + " (source " +
                      std::to_string(w.source) + ")";
                return false;
            }
            e.buffer = true;
            e.stage = uint8_t(w.stage);
            e.slot = uint8_t(w.slot);
            out.push_back(e);
            continue;
        }
        // without the interlock m2v reads such an attachment as a storage image, which the probe saw as a fetch of the target;
        // a storage image's word names its texture's header as a sampled image's does, and so does a texel buffer view's
        // (the texture buffer's own header, as a kernel's: direct_compute.cpp)
        const bool attachment = w.source == NmbDirectAttachment || w.source == NmbDirectStorageAttachment;
        const bool testImage = w.source == NmbDirectDepthStandIn || w.source == NmbDirectStencilStandIn;
        const bool texelBuffer = w.type == UniformTexelBuffer || w.type == StorageTexelBuffer;
        if (w.type != Sampler && w.type != CombinedImageSampler && w.type != SampledImage &&
            w.type != InputAttachment && !(texelBuffer && w.source == NmbDirectTexture) &&
            !(w.type == StorageImage && (attachment || testImage || w.source == NmbDirectTexture))) {
            why = "a set-0 descriptor of type " + std::to_string(w.type) + " (source " + std::to_string(w.source) +
                  ", slot " + std::to_string(w.slot) + ")";
            return false;
        }
        e.stage = uint8_t(w.stage == 1 ? 1 : 2);
        if (w.type != Sampler) {
            if (testImage) {
                e.tex = w.source == NmbDirectDepthStandIn ? Tex::DepthTest : Tex::StencilTest;
            } else if (attachment) {
                e.tex = Tex::Fetch;
                e.texSlot = uint8_t(w.slot);
            } else if ((w.source == NmbDirectTexture || w.source == NmbDirectCombined) &&
                       (w.stage == 1 || w.stage == 2)) {
                if (w.slot >= kStageTextures) {
                    why = std::string(w.stage == 1 ? "a vertex" : "a fragment") + " texture at slot " +
                          std::to_string(w.slot) + ", past the " + std::to_string(kStageTextures) +
                          " a render stage binds on " + SWITCH_METAL_KIND;
                    return false;
                }
                // the direct compile binds a texture of each argument's declared type (NativeMetalDirectProbe.rs
                // declared_slots)
                e.tex = w.viewType == kViewType3D ? Tex::Texture3D : Tex::Slot;
                e.texSlot = uint8_t(w.slot);
                e.texArrayView = w.viewType == kViewType2DArray;
                e.texRawUnorm = w.rawUnorm != 0;
                if ((w.type == StorageImage || w.type == StorageTexelBuffer) && w.stage == 2) {
                    if (!w.format) {
                        why = "a storage texture at fragment slot " + std::to_string(w.slot) + " of no format";
                        return false;
                    }
                    e.writtenFormat = uint16_t(w.format);
                }
            } else {
                e.tex = Tex::Unknown;
            }
        }
        if (w.type == Sampler || w.type == CombinedImageSampler) {
            if (w.sampler == NMB_DIRECT_IMMUTABLE) {
                e.smp = Smp::Constexpr;
                e.headerKnown = immutableSamplerHeader(d.set0Bindings, d.set0BindingCount, w.binding, e.header.data());
            } else if (w.sampler < kStageSamplers) {
                e.smp = Smp::Slot;
                e.smpSlot = uint8_t(w.sampler);
                e.smpCompare = w.compare != 0;
            } else {
                why = "a neutral sampler at " + std::to_string(e.offset);
                return false;
            }
        }
        out.push_back(e);
    }
    std::sort(out.begin(), out.end(), [](const LayoutEntry &a, const LayoutEntry &b) {
        return a.offset < b.offset;
    });
    return true;
}

// record.cpp boundSizes: by set-0 byte, the size word NVK writes in a buffer descriptor of the draw
std::map<uint32_t, uint32_t> boundSizes(const NmbDirectDraw &d)
{
    const Set0 set0(d.set0Bindings, d.set0BindingCount);
    std::map<uint32_t, uint32_t> out;
    for (uint32_t i = 0; i < d.writeCount; i++) {
        const NmbDirectWrite &w = d.writes[i];
        uint32_t offset = 0;
        if (w.set == 0 && bufferType(w.type) && offsetOf(set0, w, offset))
            out[offset] = bufferDescriptorBytes(w.type, w.range);
    }
    return out;
}

// What the record takes of the draws' argument tables (m2v's push fields past each stage's window): draw 0's words, and
// each bind offset residual's word as the plan places it, in the push window or the table; null: why not
const char *spillTables(const NmbDirectState &state, RecordParts &parts)
{
    const NmbDirectDraw &draw = state.draws[0];
    for (uint32_t k = 0; k < 2; k++) {
        for (const NmbDirectDraw &d : state.draws)
            if (d.spillWords[k] != draw.spillWords[k])
                return "probe draws on variants of other argument tables";
        if (draw.spillWords[k] > kSpillWordsMax)
            return "an argument table past 255 words";
        parts.spill[k].assign(draw.spill[k], draw.spill[k] + draw.spillWords[k]);
        if (memcmp(draw.residualWord[k], state.draws[3].residualWord[k], sizeof draw.residualWord[k]))
            return "probe draws on variants of other push placements";
        for (uint32_t slot = 0; slot < 32; slot++)
            if (draw.residualWord[k][slot] > kRootPushWords + kSpillResidualWords)
                return "a bind offset residual placed past word 30 of its argument table, which no record word names";
        memcpy(parts.residualWord[k], draw.residualWord[k], sizeof parts.residualWord[k]);
    }
    for (const uint32_t word :
         {draw.halfBlendColorWord, draw.depthTestWord, draw.stencilTestWord, draw.shadowStencilWord})
        if (word > 0xFF)
            return "a dynamic field past word 222 of its argument table";
    return nullptr;
}

// The streams past stream 0 into the record (PackPipeline::vertexStreams). Stream 0 is the bridge's first vertex buffer
// (vertexSlot), which binds at the lowest Metal buffer index as emit numbers the streams
bool vertexStreams(const std::vector<EmitStream> &streams, RecordParts &parts, std::string &why)
{
    if (streams.size() > kPackVertexStreams) {
        why = "more vertex streams than a record's " + std::to_string(kPackVertexStreams);
        return false;
    }
    if (!streams.empty() && streams[0].buffer != parts.vertexSlot) {
        why = "the first vertex stream is not the translation's first vertex buffer";
        return false;
    }
    for (size_t k = 1; k < streams.size(); k++)
        parts.vertexStreams[k - 1] = uint8_t(streams[k].buffer + 1) | (streams[k].bindStride ? kStreamBindStride : 0);
    return true;
}

// emit's registers over the pack's baseline and context. One the hardware does not read keeps what pack states leave there
// unless the pack varies it, so it never costs an extra. Fixed-function input fetches the attributes the translation does not
// pull, at the locations m2v gives them (dense in attribute order).
bool emitted(const std::string &key, const Stages &stages, const std::vector<uint32_t> &attributes, uint32_t pulled,
             uint32_t blended, const PackRules &rules, std::map<uint32_t, uint32_t> &regs,
             std::vector<EmitStream> &streams, std::string &why)
{
    std::string fields = key.substr(0, key.find(" | "));
    while (!fields.empty() && fields.back() == ' ')
        fields.pop_back();
    std::vector<uint32_t> fetched;
    if (!stages.tessellates())
        std::copy_if(attributes.begin(), attributes.end(), std::back_inserter(fetched), [&](uint32_t index) {
            return index >= 32 || !(pulled >> index & 1);
        });
    std::vector<EmitRegister> made;
    if (!emitState(fields, stages.emit(0), stages.emit(1), made, why, &blended) ||
        !emitVertexInput(fields, fetched, made, streams, why))
        return false;
    regs = rules.context;
    for (const auto &[m, v] : rules.baseline)
        regs[m] = v;
    for (const EmitRegister &r : made)
        if (r.read || rules.varying.count(r.method))
            regs[r.method] = r.value;
    return true;
}

// The fragment program's split as a record holds it (NVK made none where it saves nothing)
void splitInto(const void *split, bool &hasSplit, PackSplit &splitRecord, CapturedProgram (&splitPrograms)[2])
{
    if (!split)
        return;
    NvkSplitParts parts;
    switch_compile_split_parts(split, &parts);
    const NvkSplitLayout &l = parts.layout;
    if (parts.fs.cbufCount > kSplitProgramCbufs || l.prologueCbufs > kQmdCbufs || l.uboCount > sizeof l.uboCbuf)
        return;
    PackSplit &r = splitRecord;
    r.thresholdPixels = parts.thresholdPixels;
    r.frontierBytes = uint16_t(l.frontierBytes);
    r.frontierCbuf = l.frontierCbuf;
    r.uboCount = l.uboCount;
    r.shaderDataCbuf = l.shaderDataCbuf;
    r.prologueCbufs = l.prologueCbufs;
    memcpy(r.uboCbuf, l.uboCbuf, l.uboCount);
    r.batchVersion = l.batchVersion;
    r.batchThreads = l.batchThreads;
    if (!splitQmd(parts.prologue, r.qmd))
        return;
    r.cost = parts.cost;
    if (!usableSplitMetadata(r))
        return;
    splitPrograms[0] = programOf(parts.fs);
    splitPrograms[1] = programOf(parts.prologue);
    hasSplit = true;
}

// Each stage's program variant (pack.h PackVariant): residual 0, compiled with the root push words that hold uniform
// bind residuals (residual.h) as the constant 0, so a uniform read is a constant-buffer operand at an immediate offset.
// A stage's variant is kept only where its code differs, nothing else a record says of it does, and its own uniform ranges
// hold the residual it assumes zero. The proven chip facts are every program's (kTexsF16Proven), the generic's too: a
// variant assuming them alone, or one beside its twin without them, would be a program no draw selects.
void programVariants(const NmbDirectState &state, const StageCompile &compile, const NakLayoutData &layout,
                     OutputTargets targets, const XrPlaneBindings &xrPlanes, const Stages &generic, bool splits,
                     RuntimeRecord &out)
{
    uint32_t residual[2] = {}, zeroPush = 0;
    const PackPipeline &p = out.pipeline;
    const SetEntries entries = entriesOf(out);
    for (uint32_t k = 0; k < kUniformRanges; k++) {
        if (p.uniform[k].entry >= entries.size())
            continue;
        const PackEntry &e = entries[p.uniform[k].entry];
        const int word = bufferResidualWord(e);
        if (word < 0 || word >= 32)
            continue;
        residual[e.stage == 1 ? 0 : 1] |= AssumeUniformAligned << k;
        zeroPush |= 1u << word;
    }
    if (!zeroPush)
        return;
    Stages stages(compile, layout, xrPlanes);
    std::string why;
    if (stages.compile(state, targets, splits && residual[1], why, zeroPush, kTexsF16Proven) != CompileOutcome::Made)
        return;
    for (uint32_t k = 0; k < 2; k++) {
        const EmitProgram a = generic.emit(int(k)), b = stages.emit(int(k));
        const CapturedProgram &program = stages.program(int(k));
        if (program.image == out.programs[k].image || program.cbufTypes != out.programs[k].cbufTypes ||
            program.farUbos != out.programs[k].farUbos || a.earlyFragmentTests != b.earlyFragmentTests ||
            a.interlockControl != b.interlockControl || a.usesSampleShading != b.usesSampleShading || !residual[k])
            continue;
        RuntimeRecord::Variant v{residual[k], program};
        if (k == 1 && splits)
            splitInto(stages.split(1), v.split, v.splitRecord, v.splitPrograms);
        out.pipeline.variantCount[k] = 1;
        out.variants.push_back(std::move(v));
    }
}

// The push words the probe draws agree a raw draw writes itself (direct_push.h drawnPushMask), into the record
bool drawnWords(const NmbDirectState &state, RecordParts &parts, std::string &why)
{
    const NmbDirectDraw &d = state.draws[0];
    for (const NmbDirectDraw &other : state.draws)
        if (other.amplificationIdWord != d.amplificationIdWord ||
            other.amplificationCountWord != d.amplificationCountWord || other.arrayLengthWord != d.arrayLengthWord ||
            other.viewportCountWord != d.viewportCountWord ||
            other.amplificationLayerWord != d.amplificationLayerWord ||
            other.amplificationViewportWord != d.amplificationViewportWord ||
            other.amplificationInstanced != d.amplificationInstanced ||
            memcmp(other.pulledStrides, d.pulledStrides, sizeof d.pulledStrides)) {
            why = "probe draws that place a drawn push word apart";
            return false;
        }
    if (d.amplificationMax > 0xFF) {
        why = "a vertex amplification count past 255";
        return false;
    }
    parts.amplificationMax = uint8_t(d.amplificationMax > 1 ? d.amplificationMax : 0);
    parts.amplificationIdWord = uint8_t(d.amplificationIdWord);
    parts.amplificationCountWord = uint8_t(d.amplificationCountWord);
    parts.amplificationInstanced = d.amplificationInstanced != 0;
    parts.arrayLengthWord = uint8_t(d.arrayLengthWord);
    parts.viewportCountWord = uint8_t(d.viewportCountWord);
    static_assert(sizeof d.pulledStrides / sizeof d.pulledStrides[0] == kPulledStrides, "NmbDirectDraw's strides");
    for (size_t k = 0; k < kPulledStrides; k++) {
        parts.pulledStride[k][0] = uint8_t(d.pulledStrides[k][0]);
        parts.pulledStride[k][1] = uint8_t(d.pulledStrides[k][1]);
    }
    return true;
}

// A tessellation state's registers its draws set and the draws after it set back: its domain, spacing and output primitives,
// patches of one control point, and the control and evaluation stages on at bind groups 1 and 2 (nvk_pipeline_bind_group)
void tessellationRegisters(const NmbDirectTess &tess, RuntimeRecord &out)
{
    constexpr uint32_t kTessellationParameters = 0x0320, kPatch = 0x0dcc;
    constexpr uint32_t kShader = 0x2000, kBinding = 0x2010, kStride = 0x40, kControl = 2, kEvaluation = 3;
    out.extras.insert(out.extras.end(), {{kTessellationParameters, tess.parameters},
                                         {kPatch, 1},
                                         {kShader + kStride * kControl, 1 | kControl << 4},
                                         {kBinding + kStride * kControl, 1},
                                         {kShader + kStride * kEvaluation, 1 | kEvaluation << 4},
                                         {kBinding + kStride * kEvaluation, 2}});
    out.restore.insert(out.restore.end(), {{kShader + kStride * kControl, kControl << 4},
                                           {kShader + kStride * kEvaluation, kEvaluation << 4}});
}

// The fragment program's turned variant (AssumeTurned), first of its stage's: compiled where the generic program's code may read
// a turned plane's axes (turnSensitive) and kept where its code differs, the turn then being the program's to undo. Where it
// would be needed and cannot be made, the record says so (PipelineTurnRefused).
void turnedVariant(const NmbDirectState &state, const StageCompile &compile, const NakLayoutData &layout,
                   OutputTargets targets, const XrPlaneBindings &xrPlanes, const Stages &generic, RuntimeRecord &out)
{
    const CapturedProgram &fs = generic.program(1);
    if (fs.image.size() <= 80)
        return;
    uint32_t sph[20];
    memcpy(sph, fs.image.data(), sizeof sph);
    std::vector<uint32_t> code((fs.image.size() - 80) / 4);
    memcpy(code.data(), fs.image.data() + 80, code.size() * 4);
    if (!turnSensitive(sph, code.data(), uint32_t(code.size()), false))
        return;
    Stages stages(compile, layout, xrPlanes);
    std::string why;
    const EmitProgram a = generic.emit(1);
    if (stages.compile(state, targets, false, why, 0, kTexsF16Proven, true) != CompileOutcome::Made) {
        out.pipeline.flags |= PipelineTurnRefused;
        return;
    }
    const CapturedProgram &program = stages.program(1);
    const EmitProgram b = stages.emit(1);
    if (program.image == fs.image)
        return;
    if (program.cbufTypes != out.programs[1].cbufTypes || program.farUbos != out.programs[1].farUbos ||
        a.earlyFragmentTests != b.earlyFragmentTests || a.interlockControl != b.interlockControl ||
        a.usesSampleShading != b.usesSampleShading) {
        out.pipeline.flags |= PipelineTurnRefused;
        return;
    }
    out.variants.insert(out.variants.begin() + out.pipeline.variantCount[0], {AssumeTurned, program});
    out.pipeline.variantCount[1]++;
}

}  // namespace

StageCompile StageCompile::linked(bool ranked)
{
    return {ranked, kNakTarget};
}

bool StageCompile::abiMatches()
{
    uint32_t sizes[3] = {};
    switch_compile_abi(sizes);
    return sizes[0] == sizeof(NvkStageInfo) && sizes[1] == sizeof(NvkStage) && sizes[2] == sizeof(NvkSplitParts);
}

bool splitsFragment(const NmbDirectState &state)
{
    return state.stageCount == 2;
}

CompileOutcome directRecord(const NmbDirectState &state, const StageCompile &compile, const PackRules &rules,
                            const std::string &key, const std::vector<uint32_t> &attributes, RuntimeRecord &out,
                            std::string &why, std::map<uint32_t, uint32_t> *registers, bool split, bool variants,
                            uint16_t xrSlots)
{
    out = {};
    const NmbDirectDraw &draw = state.draws[0];
    PackPipeline storage = {};
    const auto storageHeader = [](uint32_t format, uint32_t &word) {
        const uint32_t identity[4] = {};
        return viewWord0(format, identity, true, word);
    };
    if (const char *refused = qualifyStorage(state, storageHeader, storage)) {
        why = refused;
        return CompileOutcome::Refused;
    }
    RecordHeap heap;
    if (const char *refused = directHeap(state, heap)) {
        why = refused;
        return CompileOutcome::Refused;
    }
    if (!validDynamicPush(state)) {
        why = "inconsistent dynamic state push placement";
        return CompileOutcome::Refused;
    }
    const NakLayoutData nakLayout(state.layoutData);
    if (!nakLayout.valid) {
        why = "a descriptor type NVK lays out by another rule";
        return CompileOutcome::Refused;
    }
    const XrPlaneBindings xrPlanes = xrSlots ? xrPlaneBindings(draw, xrSlots) : XrPlaneBindings{};
    if (xrSlots && xrPlanes == XrPlaneBindings{}) {
        why = "a two-plane texture slot the state's fragment function does not sample";
        return CompileOutcome::Refused;
    }
    // a split prologue binds its own constant buffers, set 1 not among them
    const bool splits = split && !heap.arrays && !draw.spillWords[0] && !draw.spillWords[1] && splitsFragment(state);
    Stages stages(compile, nakLayout, xrPlanes);
    if (const CompileOutcome compiled = stages.compile(state, outputTargets(key), splits, why, 0, kTexsF16Proven);
        compiled != CompileOutcome::Made)
        return compiled;
    const uint32_t interlock = stages.emit(1).interlockControl;
    if (state.storageForm && !storage.shaderTests.flags &&
        !storageDepthQualified(key.c_str(), stages.emit(1).earlyFragmentTests, storage.storageTests)) {
        why = "storage form: depth/stencil requires a draw-qualified shader variant";
        return CompileOutcome::Refused;
    }
    if (storage.storageSamples > 1 && !stages.emit(1).usesSampleShading) {
        why = "storage form: multisampled fetch requires per-sample shader invocations";
        return CompileOutcome::Refused;
    }
    const bool ordered = storage.storageMask || storage.shaderTests.flags || draw.shadowStencilWord;
    if (!interlockMatchesStorage(interlock, ordered)) {
        why = "storage form: compiled shader does not match the ordered attachment contract";
        return CompileOutcome::Refused;
    }
    RecordParts parts;
    parts.rasterOrdered = interlock && !ordered;
    parts.storageMask = storage.storageMask;
    parts.storageWriteMask = storage.storageWriteMask;
    parts.storageSamples = storage.storageSamples;
    parts.storageTests = storage.storageTests;
    parts.storageBlendMask = storage.storageBlendMask;
    parts.storageBlendModel = storage.storageBlendModel;
    parts.shaderTests = storage.shaderTests;
    parts.shaderTests.depthWord = uint8_t(draw.depthTestWord);
    parts.shaderTests.stencilWord = uint8_t(draw.stencilTestWord);
    parts.shaderTests.reserved = uint8_t(draw.shadowStencilWord);
    memcpy(parts.storageTic, storage.storageTic, sizeof parts.storageTic);
    parts.pushMetadata = true;
    parts.halfBlendColorWord = uint8_t(draw.halfBlendColorWord);
    parts.programs[0] = &stages.program(0);
    parts.programs[1] = stages.pixel() ? &stages.program(1) : nullptr;
    parts.pixelStage = stages.pixel();
    parts.heap = heap;
    if (state.stageCount == 4) {
        parts.tessPrograms[0] = &stages.program(2);
        parts.tessPrograms[1] = &stages.program(3);
        parts.controlWord = uint8_t(state.tess.controlWord);
        parts.controlPoints = uint8_t(state.tess.controlPoints);
        parts.controlPointIndexBytes = uint8_t(state.tess.indexBytes);
    }
    if (!programsBindable(parts, why)) {
        why = stateName(key) + ": " + why;
        return CompileOutcome::Refused;
    }
    if (!layout(draw, parts.layout, why))
        return CompileOutcome::Refused;
    parts.sizes16 = boundSizes(state.draws[1]);
    parts.sizes4096 = boundSizes(state.draws[2]);
    parts.residualsPlanned = true;
    if (const char *refused = spillTables(state, parts)) {
        why = refused;
        return CompileOutcome::Refused;
    }
    if (draw.vertexSlot != UINT32_MAX) {
        if (!draw.vertexStrideDynamic && draw.vertexStride > kStreamStrideField) {
            why = "a fixed-function vertex stream of a stride past SET_VERTEX_STREAM_A_FORMAT's 12 bits";
            return CompileOutcome::Refused;
        }
        parts.vertexSlot = uint8_t(draw.vertexSlot);
        parts.vertexStride = uint16_t(draw.vertexStride);
        parts.vertexStrideDynamic = draw.vertexStrideDynamic != 0;
    }
    if (!drawnWords(state, parts, why))
        return CompileOutcome::Refused;
    std::vector<EmitStream> streams;
    if (!emitted(key, stages, attributes, draw.pulledAttributes, state.blended, rules, parts.regs, streams, why) ||
        !vertexStreams(streams, parts, why))
        return CompileOutcome::Refused;
    const uint32_t addresses = addressPushWords(draw);
    const uint32_t pushed = (draw.pushMask | addresses) & ~guestBasePushWords(draw);
    for (uint32_t i = 0; i < 32; i++)
        if (pushed >> i & 1)
            parts.push[kRootPush + 4 * i] = addresses >> i & 1 ? 0 : draw.push[i];
    parts.setBytes = uint16_t(Set0(draw.set0Bindings, draw.set0BindingCount).bytes());
    if (!assembleRecord(parts, key, rules, out, why))
        return CompileOutcome::Refused;
    out.pipeline.amplificationLayerWord = uint8_t(draw.amplificationLayerWord);
    out.pipeline.amplificationViewportWord = uint8_t(draw.amplificationViewportWord);
    if (!usableStorageMetadata(out.pipeline, out.blob.data(), uint32_t(out.blob.size()),
                               out.far.empty() ? nullptr : out.far.data())) {
        // a raster-ordered record refused as a storage form would be made again without the interlock, its groups unordered
        why = parts.rasterOrdered ? "raster order groups: the assembled record lost its interlock control"
                                  : "storage form: assembled record lost its attachment contract";
        return CompileOutcome::Refused;
    }
    if (state.stageCount == 4)
        tessellationRegisters(state.tess, out);
    if (registers)
        *registers = parts.regs;
    out.pipeline.xrSlots = xrSlots;
    out.splitTried = split && splitsFragment(state);
    if (splits)
        splitInto(stages.split(1), out.split, out.splitRecord, out.splitPrograms);
    if (variants && state.stageCount == 2)
        programVariants(state, compile, nakLayout, outputTargets(key), xrPlanes, stages, splits, out);
    turnedVariant(state, compile, nakLayout, outputTargets(key), xrPlanes, stages, out);
    return CompileOutcome::Made;
}

}  // namespace gm20b
