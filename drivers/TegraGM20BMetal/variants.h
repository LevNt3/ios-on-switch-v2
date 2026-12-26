// SPDX-License-Identifier: MIT
// What a draw's facts select among a stage's program variants (pack.h PackVariant, variants.cpp)
#pragma once
#include <cstdint>
#include "gm20b_util.h"
#include "pack.h"

namespace gm20b {

// Whether `rec` is one of `pack`'s own records. A record a process made (completed.cpp) is not, though Device::pipeline
// answers its key with it: its state's variants are made as it was, never looked up in the pack.
inline bool packHolds(const Pack &pack, const PackPipeline *rec)
{
    const PackPipeline *first = pack.section<PackPipeline>(PackPipelines);
    return rec >= first && rec < first + pack.header()->pipelines;
}

// The first of `count` variants whose assumptions `facts` hold, `count` (the generic program) where none do
inline uint32_t chooseVariant(const PackVariant *variants, uint32_t count, uint32_t facts)
{
    for (uint32_t i = 0; i < count; i++)
        if (!(variants[i].assume & ~facts))
            return i;
    return count;
}

}  // namespace gm20b
