// SPDX-License-Identifier: MIT
// Pass fusion with one pass of lookahead: a render encoder that only continues the one before it (same targets, the first
// stores what the next loads, no resolve, nothing between) is drawn as the same pass, with no barrier and no new targets.
#pragma once
#include "plan_recording.h"

namespace gm20b::plan {

struct BackdropPassSummary {
    uint32_t target = kNone;
    uint32_t sources[2] = {kNone, kNone};
    uint8_t sourceCount = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

bool fusible(const Recording &r, const Encoder &first, const Encoder &next);
bool backdropPassCandidate(const Recording &r, const Encoder &e, BackdropPassSummary &out);

}  // namespace gm20b::plan
