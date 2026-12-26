// SPDX-License-Identifier: MIT
// A render encoder's vertex amplification and bind strides (render_encoder.h). A state of vertex amplification is
// m2v's variant of one draw per amplification (bind/graphics.rs amplification_draws): each draw is drawn once per
// amplification, in order, its id in the state's AmplificationId push word, as Metal renders every primitive of one
// amplification before the next's. The GPU repeats it: one call of an amplify macro (mme.h) per Metal draw, which
// writes each amplification's words from the scratch words the encoder keeps (the count where it changes, the state's
// words where the bound state's differ) and draws, a pixel barrier between two amplifications of a state that fetches its
// own colour through the texture unit. That state's draw of more than one primitive is drawn a run of primitives at a
// time with barriers between: it is drawn once per amplification. Its view mappings are the state's words too: the
// direct compile makes an amplifying state as for a layered pass with viewport offsets, so its vertex program writes
// Layer and ViewportIndex from the amplification's AmplificationLayerOffset and AmplificationViewportOffset words below
// the pass's length and the encoder's count (PackPipeline::amplificationLayerWord, amplificationViewportWord), as Metal
// adds a mapping's offsets. A state of a dynamic stride reads its bind's stride: its vertex stream's at each draw, a
// pulled layout's from its VertexBufferStride word. A bind stride past the stream's field draws the state's stride twin,
// which pulls those layouts in the shader.
#include <algorithm>
#include "gpu.h"

namespace gm20b {
namespace {

constexpr uint32_t kRootPushBytes = 0x700;  // the root table's push words, m2v's push ranges
constexpr uint32_t kAmplificationWords = mme::kAmplificationScratchWords + mme::kAmplifyCallWords;

}  // namespace

void RenderEncoder::setAmplification(uint32_t count, const uint32_t (&viewports)[kAmplificationMaps],
                                     const uint32_t (&layers)[kAmplificationMaps])
{
    const uint32_t clamped = std::max(1u, count);
    const uint32_t used = std::min(clamped, kAmplificationMaps);
    const bool same = clamped == amplifications_ && std::equal(viewports, viewports + used, amplificationViewports_) &&
                      std::equal(layers, layers + used, amplificationLayers_);
    if (same)
        return;
    amplificationScratchDirty_ = true;
    amplifications_ = clamped;
    coldDirty_ |= kColdAmp;
    std::copy(viewports, viewports + used, amplificationViewports_);
    std::copy(layers, layers + used, amplificationLayers_);
    amplificationDirty_ = true;
}

const char *RenderEncoder::drawnWordsRefusal(const PackPipeline &r, Refusal &refusal) const
{
    const uint32_t most = std::max<uint32_t>(1, r.amplificationMax);
    refusal = {};
    if (amplifications_ > most) {
        refusal = {RefAmplificationCount, amplifications_, most, 0};
        return "a vertex amplification count above the state's maxVertexAmplificationCount";
    }
    for (uint32_t k = 1; k < kPackVertexStreams && r.vertexStreams[k - 1]; k++)
        if (streamSlot(r.vertexStreams[k - 1]) >= 31) {
            refusal = {RefStreamSlot, streamSlot(r.vertexStreams[k - 1])};
            return "a vertex stream of no Metal buffer";
        }
    if (bindStridePastStream(r)) {
        refusal = {RefStrideTwin};
        return "a vertex buffer bind stride past the vertex stream's 12-bit stride, of a state with no stride twin";
    }
    return nullptr;
}

bool RenderEncoder::bindStridePastStream(const PackPipeline &r) const
{
    if (r.vertexStrideDynamic && vertexStride(r.vertexSlot) > kStreamStrideField)
        return true;
    for (uint32_t k = 1; k < kPackVertexStreams && r.vertexStreams[k - 1]; k++) {
        const uint8_t stream = r.vertexStreams[k - 1];
        if ((stream & kStreamBindStride) && vertexStride(streamSlot(stream)) > kStreamStrideField)
            return true;
    }
    return false;
}

void RenderEncoder::icbAmplification(uint32_t a)
{
    const Pipeline &pl = *prepared_;
    amplificationDirty_ = true;
    const uint32_t m = a < kAmplificationMaps ? a : 0;
    const std::pair<uint8_t, uint32_t> words[] = {{pl.rec->amplificationIdWord, a},
                                                  {pl.rec->amplificationLayerWord, amplificationLayers_[m]},
                                                  {pl.rec->amplificationViewportWord, amplificationViewports_[m]}};
    for (const auto &[word, value] : words) {
        if (!word || word > 32 || cb_->rootPush_[word - 1] == value)
            continue;
        if (p_.room() < 8)
            reserve();
        p_.m(NVB197_LOAD_CONSTANT_BUFFER_OFFSET, kRootPushBytes + 4 * (word - 1u));
        p_.nonInc(NVB197_LOAD_CONSTANT_BUFFER(0), &value, 1);
        cb_->rootPush_[word - 1] = value;
    }
}

bool RenderEncoder::runsPerAmplification(uint32_t primitive, uint32_t count, uint32_t instances, bool indexed)
{
    const Pipeline *pl = pipeline_ ? formFor(pipeline_, {primitive, count, instances, false, indexed}) : nullptr;
    return pl && !instancedAmplification(*pl) && fetchesOwnColor(pl->fetchBits, pl->writeBits, pl->storageBits) &&
           !singlePrimitive({primitive, count, instances, false, indexed});
}

void RenderEncoder::amplificationScratch(Push &p, const Pipeline &pl)
{
    if (amplificationScratchDirty_) {
        mme::amplification(p, amplifications_, amplificationLayers_, amplificationViewports_);
        amplificationScratchDirty_ = false;
    }
    const PackPipeline &r = *pl.rec;
    const auto byte = [](uint8_t word) {
        return word ? kRootPushBytes + 4 * (word - 1u) : 0;
    };
    mme::AmplificationWords words;
    if (instancedAmplification(pl)) {
        words.count = byte(r.amplificationCountWord);
        words.layer = SWITCH_GM20B_AMP_LAYER_FIRST;
        words.barrier = SWITCH_GM20B_AMP_MODE_INSTANCED;
    } else {
        words.id = byte(r.amplificationIdWord);
        words.count = byte(r.amplificationCountWord);
        words.viewport = byte(r.amplificationViewportWord);
        words.layer = r.amplificationLayerWord ? byte(r.amplificationLayerWord) : SWITCH_GM20B_AMP_LAYER_FIRST;
        words.barrier = fetchesOwnColor(pl.fetchBits, pl.writeBits, pl.storageBits);
    }
    if (!words.same(heldAmplification_)) {
        mme::amplificationWords(p, words);
        heldAmplification_ = words;
        coldDirty_ |= kColdAmp;
    }
}

void RenderEncoder::amplifyCall(const Pipeline &pl, bool indexed, uint32_t first, uint32_t count, uint32_t instances,
                                uint32_t root, uint32_t baseInstance)
{
    if (p_.room() < kAmplificationWords)
        reserve();
    amplificationScratch(p_, pl);
    mme::amplify(p_, params_, indexed, first, count, instances, root, baseInstance);
    heldAmplifyWords(pl);
}

void RenderEncoder::heldAmplifyWords(const Pipeline &pl)
{
    const PackPipeline &r = *pl.rec;
    if (instancedAmplification(pl)) {
        if (r.amplificationCountWord && r.amplificationCountWord <= 32)
            cb_->rootPush_[r.amplificationCountWord - 1] = amplifications_;
        return;
    }
    const uint32_t last = std::min(amplifications_, kAmplificationMaps) - 1;
    const uint32_t layer = mme::mappedOffset(amplificationLayers_[last]),
                   viewport = mme::mappedOffset(amplificationViewports_[last]);
    const std::pair<uint8_t, uint32_t> words[] = {{r.amplificationIdWord, amplifications_ - 1},
                                                  {r.amplificationCountWord, amplifications_},
                                                  {r.amplificationLayerWord, layer},
                                                  {r.amplificationViewportWord, viewport}};
    for (const auto &[word, value] : words)
        if (word && word <= 32)
            cb_->rootPush_[word - 1] = value;
}

void RenderEncoder::drawnWords(const Pipeline &pl, uint32_t (&want)[32])
{
    const PackPipeline &r = *pl.rec;
    if (r.flags & PipelineAmplificationInstanced) {
        if (r.amplificationLayerWord && r.amplificationLayerWord <= 31) {
            want[r.amplificationLayerWord - 1] = amplificationLayers_[0];
            want[r.amplificationLayerWord] = amplificationLayers_[1];
        }
        if (r.amplificationViewportWord && r.amplificationViewportWord <= 31) {
            want[r.amplificationViewportWord - 1] = amplificationViewports_[0];
            want[r.amplificationViewportWord] = amplificationViewports_[1];
        }
    } else {
        // an amplify call and an indirect command buffer's execute write each amplification's own words themselves
        const uint32_t m = amplification_ < kAmplificationMaps ? amplification_ : 0;
        const std::pair<uint8_t, uint32_t> amplified[] = {
            {r.amplificationIdWord, amplification_},
            {pl.rec->amplificationLayerWord, amplificationLayers_[m]},
            {pl.rec->amplificationViewportWord, amplificationViewports_[m]}};
        for (const auto &[word, value] : amplified)
            if (word && word <= 32)
                want[word - 1] = amplifies() ? cb_->rootPush_[word - 1] : value;
    }
    amplificationDirty_ = false;
    if (r.amplificationCountWord && r.amplificationCountWord <= 32)
        want[r.amplificationCountWord - 1] = amplifications_;
    for (const auto &pulled : r.pulledStride)
        if (pulled[1] && pulled[1] <= 32)
            want[pulled[1] - 1] = vertexStride(pulled[0]);
    if (r.arrayLengthWord && r.arrayLengthWord <= 32)
        want[r.arrayLengthWord - 1] = pass_.layers;
    if (r.viewportCountWord && r.viewportCountWord <= 32)
        want[r.viewportCountWord - 1] = views_.viewports;
}

}  // namespace gm20b
