// SPDX-License-Identifier: GPL-2.0-only
#include "SwitchDisplayPortService.h"

namespace {
constexpr uint32_t kCecReleaseTimeoutMs = 200;
}  // namespace

void SwitchDisplayPort::cecReset()
{
    if (cecTimer)
        cecTimer->cancelTimeout();
    cec = {};
    cecRestartPending = false;
    cecReleasePending = false;
}

void SwitchDisplayPort::beginCecRelease()
{
    if (stage == Stage::ReleasingCec)
        return;
    probePending = modePending = trainNextPending = irqPending = false;
    cecRestartPending = false;
    cecReleasePending = true;
    stepTimer->cancelTimeout();
    if (auxPending && next != Next::Cec) {
        auxDiscard = true;
    } else if (auxRetrying && next != Next::Cec) {
        auxTimer->cancelTimeout();
        auxRetrying = false;
    }
    stage = Stage::ReleasingCec;
    wakeModeWaiters(true);
    cecTimer->setTimeoutMS(kCecReleaseTimeoutMs);
    scheduleAux();
}

void SwitchDisplayPort::finishCecRelease(bool timedOut)
{
    if (timedOut)
        IOLog("SwitchDisplayPort: timed out waiting for dock CEC release\n");
    cecReset();
    beginPowerOff();
}

void SwitchDisplayPort::cecEdid()
{
    if (!nintendoDock)
        return;
    const uint16_t physical = switch_dp_cec_physical(edid, validEdidBlocks);
    if (cec.phase == SWITCH_DP_CEC_OFF && cec.retry_on_hpd && physical != SWITCH_DP_CEC_INVALID_PHYSICAL)
        switch_dp_cec_reconnect(&cec);
    cec.physical = physical;
}

void SwitchDisplayPort::cecComplete(bool ok)
{
    if (!ok && cec.phase == SWITCH_DP_CEC_STOP)
        IOLog("SwitchDisplayPort: dock CEC disable was not acknowledged\n");
    switch_dp_cec_complete(&cec, request.data, ok);
    if (stage == Stage::ReleasingCec)
        return;
    if (cec.phase == SWITCH_DP_CEC_WAIT && cec.wait_pending) {
        const uint32_t wire = cec.length * 24u;
        cecTimer->setTimeoutMS((wire > 50u ? wire : 50u) + 1010u);
        cec.wait_pending = false;
    } else if (cec.phase != SWITCH_DP_CEC_WAIT && cec.phase != SWITCH_DP_CEC_STATUS) {
        cecTimer->cancelTimeout();
    }
}

void SwitchDisplayPort::cecTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchDisplayPort *>(owner);
    if (self->stage == Stage::ReleasingCec) {
        self->finishCecRelease(true);
        return;
    }
    if (self->cec.phase != SWITCH_DP_CEC_WAIT && self->cec.phase != SWITCH_DP_CEC_STATUS)
        return;
    self->cec.phase = SWITCH_DP_CEC_STATUS;
    self->cec.deadline = true;
    self->scheduleAux();
}

bool SwitchDisplayPort::serviceCecRelease()
{
    if (stage == Stage::ReleasingCec) {
        if (cec.phase != SWITCH_DP_CEC_STOP)
            switch_dp_cec_release(&cec);
        if (cec.phase == SWITCH_DP_CEC_OFF) {
            finishCecRelease(false);
            return true;
        }
        switch_dp_aux_request transaction = {};
        uint32_t wait = 0;
        if (switch_dp_cec_next(&cec, &transaction, &wait))
            auxStart(transaction, Next::Cec);
        else
            finishCecRelease(false);
        return true;
    }
    if (!cecReleasePending)
        return false;
    if (cec.phase != SWITCH_DP_CEC_STOP)
        switch_dp_cec_release(&cec);
    if (cec.phase == SWITCH_DP_CEC_OFF || stage == Stage::Off) {
        cecReleasePending = false;
        return false;
    }
    switch_dp_aux_request transaction = {};
    uint32_t wait = 0;
    if (switch_dp_cec_next(&cec, &transaction, &wait)) {
        auxStart(transaction, Next::Cec);
        return true;
    }
    cecReleasePending = false;
    return false;
}

void SwitchDisplayPort::scheduleAux()
{
    if (auxPending || auxRetrying)
        return;
    if (serviceCecRelease())
        return;
    if (sleeping || stopping || stage == Stage::Off || stage == Stage::PoweringAux || stage == Stage::TearingDown)
        return;
    if (cecRestartPending) {
        cecRestartPending = false;
        switch_dp_cec_reconnect(&cec);
    }
    if (probePending && stage == Stage::Waiting) {
        probePending = false;
        stage = Stage::Probing;
        auxNative(SWITCH_DP_AUX_NATIVE_READ, SWITCH_DPCD_REV, nullptr, sizeof(caps), Next::Caps);
        return;
    }
    if (stage == Stage::Probing || stage == Stage::StartingLink || stage == Stage::Training ||
        stage == Stage::Attaching)
        return;
    if (trainNextPending) {
        trainNextPending = false;
        chooseAndTrain(true);
        return;
    }
    if (modePending) {
        modePending = false;
        chooseAndTrain(false);
        return;
    }
    if (irqPending) {
        irqPending = false;
        if (stage == Stage::Running) {
            auxNative(SWITCH_DP_AUX_NATIVE_READ, SWITCH_DPCD_SINK_COUNT, nullptr, 6, Next::LinkStatus);
            return;
        }
        cec.service = true;
    }
    cec.active = stage == Stage::Running && screen->requested();
    switch_dp_aux_request transaction = {};
    uint32_t wait = 0;
    if (switch_dp_cec_next(&cec, &transaction, &wait))
        auxStart(transaction, Next::Cec);
    else if (wait)
        cecTimer->setTimeoutMS(wait);
}
