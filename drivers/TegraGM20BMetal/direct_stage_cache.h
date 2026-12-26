// SPDX-License-Identifier: MIT
// Process-wide translation cache (m2v) and compiled stage memo (NIR/NAK) wired together for a gm20b::Direct.
#pragma once
#include <cstddef>
#include "TegraGM20BMetalDirect.h"
#include "compiler/compiler_stages.h"
#include "translate/NativeMetalTranslate.h"

namespace gm20b {

class DirectStageCache {
public:
    static constexpr size_t kHostBudget = 128u << 20;

    explicit DirectStageCache(size_t bytes = kHostBudget) : DirectStageCache(bytes, bytes)
    {}

    DirectStageCache(size_t translationBytes, size_t stageBytes) : stages_(stageBytes)
    {
        nmb_keep_translations(translationBytes);
    }

    DirectStageCache(const DirectStageCache &) = delete;
    DirectStageCache &operator=(const DirectStageCache &) = delete;

    ~DirectStageCache()
    {
        nmb_keep_translations(0);
    }

    void attach(Direct &direct)
    {
        direct.keepStages(&stages_);
    }

    switch_compiler::CompiledStages &stages()
    {
        return stages_;
    }

private:
    switch_compiler::CompiledStages stages_;
};

}  // namespace gm20b
