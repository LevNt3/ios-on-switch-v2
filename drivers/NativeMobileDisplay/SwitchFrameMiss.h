// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which presents are missed frames for the CPU governor's FRAME_MISS hint (SwitchPower.h). A present two or more
// refresh periods after the one before it, while frames keep coming (a gap of gapUs or more is a screen that went
// still), is a miss in two cases:
//  - the one before it came a single period after its own: a full-rate animation broke cadence;
//  - a touch started the motion (`touched`): nothing a finger moves is meant to run below the panel's rate, so every
//    slow present counts, one hint per kRearmUs at most.
// Cadence alone cannot tell a scroll held at half rate from 30 Hz video, and content at 25, 24, 20 or 15 Hz and below
// is slow on every present by design: without a touch only a break from full rate is a miss.
#pragma once
#include <stdint.h>

class SwitchFrameMiss {
public:
    static constexpr uint64_t kRearmUs = 400000;
    // How long after a contact last went down, moved or lifted a motion still counts as the touch's: a fast fling's
    // deceleration.
    static constexpr uint64_t kCoastUs = 3000000;

    bool present(uint64_t nowUs, uint64_t periodUs, uint64_t gapUs, bool touched)
    {
        const bool hadLast = hasLast;
        const uint64_t last = lastUs;
        const uint64_t before = prevFrames;
        hasLast = true;
        lastUs = nowUs;
        prevFrames = 0;
        if (!hadLast || nowUs <= last || !periodUs)
            return false;
        const uint64_t us = nowUs - last;
        if (us >= gapUs)
            return false;
        const uint64_t frames = (us + periodUs / 2) / periodUs;
        prevFrames = frames;
        if (frames < 2)
            return false;
        const bool brokeFullRate = before == 1;
        const bool rearm = touched && (!hinted || nowUs - lastHintUs >= kRearmUs);
        if (!brokeFullRate && !rearm)
            return false;
        hinted = true;
        lastHintUs = nowUs;
        return true;
    }

private:
    uint64_t lastUs = 0;
    uint64_t lastHintUs = 0;
    uint64_t prevFrames = 0;
    bool hasLast = false;
    bool hinted = false;
};
