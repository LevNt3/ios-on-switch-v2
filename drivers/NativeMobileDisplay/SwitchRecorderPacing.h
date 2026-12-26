// SPDX-License-Identifier: BSD-2-Clause-Patent
// The flight recorder's pacing triggers (--//kernel:recorder), judged at each present while a touch's motion runs
// (`touched`): nothing a finger moves is meant to run below the panel's rate, and without a touch 30 Hz video, 24 Hz
// film and slower content have the same cadence as a slow scene.
//  - Late: a present kLatePeriods or more after the one before it while the compositor kept asking for vsync, however
//    long: the screen froze under the finger.
//  - Slow: a whole second's presents mostly came two periods or more apart while the screen kept changing. A steady
//    30 Hz compositor never misses by six periods and never holds a main thread for 250 ms, so only this one sees it.
//    It fires once per slow stretch and arms again after a second paced well.
// A screen that went still (`idle`: no vsync client since the last present) is neither, and ends the second being
// judged.
#pragma once
#include <stdint.h>

class SwitchRecorderPacing {
public:
    static constexpr uint32_t kLatePeriods = 6;
    static constexpr uint64_t kWindowUs = 1000000;
    static constexpr uint32_t kMinPresents = 12;  // the screen kept changing: a fifth of 60 Hz or more
    static constexpr uint32_t kSlowQuarters = 3;  // slow: three in four presents two periods or more apart
    static constexpr uint32_t kGoodQuarters = 1;  // paced well: under one in four

    enum Kind : uint8_t {
        kNone,
        kLate,  // value: the interval in microseconds
        kSlow,  // value: the window's presents << 32 | those two periods or more apart
    };

    struct Verdict {
        Kind kind;
        uint64_t value;
    };

    Verdict present(uint64_t nowUs, uint64_t periodUs, bool idle, bool touched)
    {
        const bool had = lastUs != 0 && nowUs > lastUs && periodUs != 0;
        const uint64_t us = had ? nowUs - lastUs : 0;
        lastUs = nowUs;
        if (!had || idle || !touched) {
            restart(nowUs);
            return {kNone, 0};
        }
        const uint64_t periods = (us + periodUs / 2) / periodUs;
        if (periods >= kLatePeriods) {
            restart(nowUs);
            return {kLate, us};
        }
        ++presents;
        slow += periods >= 2 ? 1 : 0;
        if (nowUs - windowUs < kWindowUs)
            return {kNone, 0};
        const Verdict judged = judge();
        restart(nowUs);
        return judged;
    }

private:
    Verdict judge()
    {
        if (presents < kMinPresents)
            return {kNone, 0};
        if (slow * 4 < presents * kGoodQuarters) {
            armed = true;
            return {kNone, 0};
        }
        if (!armed || slow * 4 < presents * kSlowQuarters)
            return {kNone, 0};
        armed = false;
        return {kSlow, static_cast<uint64_t>(presents) << 32 | slow};
    }

    void restart(uint64_t nowUs)
    {
        windowUs = nowUs;
        presents = 0;
        slow = 0;
    }

    uint64_t lastUs = 0;
    uint64_t windowUs = 0;
    uint32_t presents = 0;
    uint32_t slow = 0;
    bool armed = true;
};
