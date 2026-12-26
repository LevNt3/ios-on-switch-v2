// SPDX-License-Identifier: MIT
#pragma once
#include "direct_abi.h"
#include "dynamic_push.h"

namespace gm20b {

inline bool validDynamicPush(const NmbDirectState &state)
{
    for (const NmbDirectDraw &d : state.draws) {
        const DynamicField fields[] = {
            {d.halfBlendColorWord, 4}, {d.depthTestWord, 4}, {d.stencilTestWord, 4}, {d.shadowStencilWord, 2}};
        if (!dynamicFieldsPlaced(fields, d.pushMask, d.spillWords[1]) ||
            d.halfBlendColorWord != state.draws[0].halfBlendColorWord ||
            d.depthTestWord != state.draws[0].depthTestWord || d.stencilTestWord != state.draws[0].stencilTestWord ||
            d.shadowStencilWord != state.draws[0].shadowStencilWord ||
            bool(d.depthTestWord) != bool(state.storage.depthFormat) ||
            bool(d.stencilTestWord) != bool(state.storage.stencilFormat) ||
            (state.storage.shadowFormat && !d.shadowStencilWord) || (d.shadowStencilWord && d.stencilTestWord))
            return false;
    }
    return true;
}

// The push words a draw's addresses fill (heap_tables.h): each stage's root-table and ExecutionStatus address, two words
// each
inline uint32_t addressPushWords(const NmbDirectDraw &d)
{
    uint32_t mask = 0;
    for (uint32_t k = 0; k < 2; k++)
        mask |= pushFieldMask(d.rootTableWord[k], 2) | pushFieldMask(d.statusWord[k], 2);
    return mask;
}

// The push words each draw writes a buffer slot's Metal address to (RenderEncoder::guestBaseWords), two words each: the
// probe's addresses there are no constant, and the record's push words leave them out
inline uint32_t guestBasePushWords(const NmbDirectDraw &d)
{
    uint32_t mask = 0;
    for (const uint8_t word : d.guestBaseWord)
        mask |= pushFieldMask(word, 2);
    return mask;
}

// The words of a tessellation state's control stage (m2v control::PUSH_FIELDS), which every patch draw writes
constexpr uint32_t kControlWords = 6;

inline uint32_t controlPushMask(const NmbDirectState &state)
{
    return pushFieldMask(state.tess.controlWord, kControlWords);
}

// The words a raw draw writes itself: each amplification's id and offsets, the draw's amplification count, the pass's
// layer count, the encoder's viewport count and each dynamic pulled layout's stride
inline uint32_t drawnPushMask(const NmbDirectDraw &d)
{
    const uint32_t mapWords = d.amplificationInstanced ? 2u : 1u;
    uint32_t mask = pushFieldMask(d.amplificationIdWord, 1) | pushFieldMask(d.amplificationCountWord, 1) |
                    pushFieldMask(d.amplificationLayerWord, mapWords) |
                    pushFieldMask(d.amplificationViewportWord, mapWords) | pushFieldMask(d.arrayLengthWord, 1) |
                    pushFieldMask(d.viewportCountWord, 1);
    for (const auto &pulled : d.pulledStrides)
        mask |= pushFieldMask(pulled[1], 1);
    return mask;
}

// The bind-offset draw changes every buffer residual; only words shared by all probe draws can be folded. An address hole is
// 0 in every probe draw and the draw's address in a real one.
inline uint32_t constantPushWords(const NmbDirectState &state)
{
    uint32_t mask = state.draws[0].pushMask & ~controlPushMask(state) & ~drawnPushMask(state.draws[0]);
    for (const NmbDirectDraw &d : state.draws) {
        mask &= ~(pushFieldMask(d.halfBlendColorWord, 4) | pushFieldMask(d.depthTestWord, 4) |
                  pushFieldMask(d.stencilTestWord, 4) | pushFieldMask(d.shadowStencilWord, 2) | addressPushWords(d) |
                  guestBasePushWords(d));
        for (uint32_t i = 0; i < 32; i++)
            if (!(d.pushMask >> i & 1) || d.push[i] != state.draws[0].push[i])
                mask &= ~(1u << i);
    }
    return mask;
}

}  // namespace gm20b
