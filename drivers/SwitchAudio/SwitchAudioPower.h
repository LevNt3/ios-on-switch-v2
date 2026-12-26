// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

enum class SwitchAudioPowerState : uint8_t {
    kAwake = 0,
    kAsleep = 1,
    kDarkDeferred = 2,
    kShuttingDown = 3,
};

enum class SwitchAudioResumeAction : uint8_t {
    kNone = 0,
    kDeferDark = 1,
    kRealizeWake = 2,
};

enum class SwitchAudioRequestAction : uint8_t {
    kProceed = 0,
    kRealizeWakeThenProceed = 1,
    kRejectNotReady = 2,
};

constexpr bool switch_audio_can_acquire_ape(SwitchAudioPowerState state)
{
    return state == SwitchAudioPowerState::kAwake;
}

constexpr SwitchAudioResumeAction switch_audio_resume_action(SwitchAudioPowerState state, bool darkWake,
                                                             bool hasActiveStream)
{
    if (state == SwitchAudioPowerState::kShuttingDown || state == SwitchAudioPowerState::kAwake)
        return SwitchAudioResumeAction::kNone;
    if (darkWake && !hasActiveStream) {
        return state == SwitchAudioPowerState::kAsleep ? SwitchAudioResumeAction::kDeferDark
                                                       : SwitchAudioResumeAction::kNone;
    }
    return SwitchAudioResumeAction::kRealizeWake;
}

constexpr SwitchAudioRequestAction switch_audio_request_action(SwitchAudioPowerState state, bool run)
{
    if (!run)
        return SwitchAudioRequestAction::kProceed;
    if (state == SwitchAudioPowerState::kAwake)
        return SwitchAudioRequestAction::kProceed;
    if (state == SwitchAudioPowerState::kDarkDeferred)
        return SwitchAudioRequestAction::kRealizeWakeThenProceed;
    return SwitchAudioRequestAction::kRejectNotReady;
}
