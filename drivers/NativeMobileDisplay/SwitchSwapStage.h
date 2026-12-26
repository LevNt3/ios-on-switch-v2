// SPDX-License-Identifier: BSD-2-Clause-Patent
// The swap submit's stages as frame-timeline tracepoints: START and END around the whole submit (our swap_submit
// filter) and around each of our parts inside it (validateSwap, the kick, a direct present's offer and the completion
// flip it arms), on the submitting thread. tools/perf nests them by thread and time to
// split a submit into ours and the family's. Recorder and stats_frame kernels only, as every timeline tracepoint.
#pragma once
#include <stdint.h>

#include "../TegraDisplayFlip/SwitchFrameTimeline.h"

namespace switch_swap_stage {

enum Stage : uint32_t {
    kSubmit = 1,
    kValidate,
    kKick,
    kOfferDirect,
    kCompletionFlip,
};

}  // namespace switch_swap_stage

#if SWITCH_FRAME_TIMELINE
#include <sys/kdebug.h>

struct SwitchSwapStage {
    explicit SwitchSwapStage(uint32_t stage) : stage(stage)
    {
        KDBG(SWITCH_KDBG_CODE(SWITCH_KDBG_SWAP_STAGE) | DBG_FUNC_START, stage);
    }

    ~SwitchSwapStage()
    {
        KDBG(SWITCH_KDBG_CODE(SWITCH_KDBG_SWAP_STAGE) | DBG_FUNC_END, stage);
    }

    SwitchSwapStage(const SwitchSwapStage &) = delete;
    SwitchSwapStage &operator=(const SwitchSwapStage &) = delete;
    uint32_t stage;
};
#else
struct SwitchSwapStage {
    explicit SwitchSwapStage(uint32_t)
    {}
};
#endif
