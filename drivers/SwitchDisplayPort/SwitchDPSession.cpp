// SPDX-License-Identifier: GPL-2.0-only
// A hot-plugged sink, from its DPCD capabilities to a trained link scanning out (SwitchDisplayPortService.h): every
// step is the completion of an AUX transaction, async I2C transfer or hardware timer. Order: Linux
// drivers/gpu/drm/tegra/sor.c tegra_sor_dp_enable and dp.c drm_dp_link_probe/_choose/_train; the display controller is
// running before SOR1 starts (the CRTC is enabled before the encoder in DRM's commit).
#include <IOKit/IOLib.h>

#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "SwitchDisplayPortService.h"

extern "C" void switch_displayport_audio_sink(const uint8_t *, unsigned, bool);

namespace {
constexpr uint8_t kDpcdD0 = 1;
constexpr unsigned kMaxEdidBlocks = 4;
constexpr uint32_t kAuxDeassertMs = 2;
constexpr uint32_t kAuxFinishMs = 1;
constexpr uint32_t kSorPowerFinishMs = 1;
constexpr uint32_t kDcbFlushPollMs = 1;
}  // namespace

void SwitchDisplayPort::startAuxPowerUp()
{
    char why[128] = "";
    setOffState(false);
    if (!aux.powerUpBegin(why, sizeof(why))) {
        setOffState(true);
        fail("DPAUX1", why);
        return;
    }
    auxPowered = true;
    stage = Stage::PoweringAux;
    auxPowerStep = AuxPowerStep::WaitDeassert;
    stepTimer->setTimeoutMS(kAuxDeassertMs);
}

void SwitchDisplayPort::advanceAuxPowerUp()
{
    if (stage != Stage::PoweringAux)
        return;
    if (auxPowerStep == AuxPowerStep::WaitDeassert) {
        aux.powerUpDeassert();
        auxPowerStep = AuxPowerStep::WaitFinish;
        stepTimer->setTimeoutMS(kAuxFinishMs);
        return;
    }
    if (auxPowerStep != AuxPowerStep::WaitFinish)
        return;
    aux.powerUpFinish();
    auxPowerStep = AuxPowerStep::Idle;
    auxSource->enable();
    stage = Stage::Waiting;
    IOLog("SwitchDisplayPort: DisplayPort on %u lanes (pin assignment %c, plug %s), HPD %s\n", altLanes,
          altLanes == 2 ? 'D' : 'C', flipped ? "flipped" : "straight", aux.hpdHigh() ? "high" : "low");
    cecReset();
    if (nintendoDock)
        switch_dp_cec_start(&cec);
    if (aux.hpdHigh())
        plugged();
    scheduleAux();
}

void SwitchDisplayPort::dispatch()
{
    switch (next) {
    case Next::Caps:
        if (switch_dp_caps_update(caps, request.data, request.address == SWITCH_DPCD_EXT_CAP_BASE)) {
            auxNative(SWITCH_DP_AUX_NATIVE_READ, SWITCH_DPCD_EXT_CAP_BASE, nullptr, sizeof(caps), Next::Caps);
            break;
        }
        aux.setDownspread((caps[SWITCH_DPCD_MAX_DOWNSPREAD] & 1u) != 0);
        auxNative(SWITCH_DP_AUX_NATIVE_WRITE, SWITCH_DPCD_SET_POWER, &kDpcdD0, 1, Next::Powered);
        break;
    case Next::Powered:
        edidBlock = 0;
        edidBlocks = 1;
        validEdidBlocks = 0;
        edidStep = 0;
        edidSteps = switch_dp_edid_requests(0, edidPlan);
        edidRead = 0;
        edidNext();
        break;
    case Next::Edid: {
        const struct switch_dp_aux_request &step = edidPlan[edidStep];
        if (step.op == SWITCH_DP_AUX_I2C_MOT_READ) {
            for (unsigned i = 0; i < 16; ++i)
                edid[edidBlock * 128 + edidRead * 16 + i] = request.data[i];
            ++edidRead;
        }
        ++edidStep;
        edidNext();
        break;
    }
    case Next::LinkSet: {
        const uint8_t coding[2] = {static_cast<uint8_t>((caps[SWITCH_DPCD_MAX_DOWNSPREAD] & 1u) << 4), 0x01};
        auxNative(SWITCH_DP_AUX_NATIVE_WRITE, SWITCH_DPCD_DOWNSPREAD_CTRL, coding, 2, Next::Coding);
        break;
    }
    case Next::Coding:
        sor.enableLink(tu);
        trainOut = switch_dp_train_start(&train, link.lanes,
                                         link.rate == SWITCH_DP_RATE_HBR2 && (caps[2] & SWITCH_DPCD_TPS3) != 0,
                                         caps[SWITCH_DPCD_REV], caps[SWITCH_DPCD_TRAINING_AUX_RD_INTERVAL]);
        applyTraining();
        break;
    case Next::TrainingSet:
        if (train.tps3) {
            uint8_t levels[2] = {};
            switch_dp_train_set2(&train, levels);
            auxNative(SWITCH_DP_AUX_NATIVE_WRITE, SWITCH_DPCD_TRAINING_LANE0_1_SET2, levels, (train.lanes + 1) / 2,
                      Next::PostcursorSet);
            break;
        }
        [[fallthrough]];
    case Next::PostcursorSet:
        stepTimer->setTimeoutUS(trainOut.wait_us);
        break;
    case Next::TrainingStatus:
        trainOut = switch_dp_train_status(&train, request.data);
        applyTraining();
        break;
    case Next::TrainingStopped:
        beginTeardown(AfterTeardown::TrainNext);
        break;
    case Next::Trained:
        trained();
        break;
    case Next::Cec:
        cecComplete(true);
        break;
    case Next::LinkStatus:
        if ((request.data[1] & 0x40u) && cec.enabled)
            cec.irq = true;
        if (stage == Stage::Running && !switch_dp_link_holds(request.data + 2, link.lanes)) {
            IOLog("SwitchDisplayPort: IRQ_HPD: the link lost lock (lanes %#x %#x align %#x); training again\n",
                  request.data[2], request.data[3], request.data[4]);
            beginTeardown(AfterTeardown::Retrain);
        }
        break;
    }
}

void SwitchDisplayPort::edidNext()
{
    if (edidStep < edidSteps) {
        auxStart(edidPlan[edidStep], Next::Edid);
        return;
    }
    if (switch_dp_edid_block_modes(edid + edidBlock * 128u, edidBlock == 0, &modes))
        validEdidBlocks |= 1u << edidBlock;
    if (edidBlock == 0 && validEdidBlocks) {
        edidBlocks = 1u + edid[126];
        edidBlocks = edidBlocks > kMaxEdidBlocks ? kMaxEdidBlocks : edidBlocks;
    }
    if (++edidBlock < edidBlocks) {
        edidStep = 0;
        edidRead = 0;
        edidSteps = switch_dp_edid_requests(edidBlock, edidPlan);
        edidNext();
        return;
    }
    edidDone();
}

void SwitchDisplayPort::edidDone()
{
    maxRate = switch_dp_rate_cap(caps[1]);
    const uint8_t sinkLanes = caps[2] & 0x1fu;
    maxLanes = sinkLanes < altLanes ? sinkLanes : static_cast<uint8_t>(altLanes);
    const bool enhanced = (caps[2] & SWITCH_DPCD_ENHANCED_FRAME) != 0;
    const bool spread = (caps[SWITCH_DPCD_MAX_DOWNSPREAD] & 1u) != 0;
    const auto refKhz = TegraSor1::referenceClockKhz();
    const bool b01 = switch_car_soc_t210b01();
    unsigned admitted = 0;
    for (unsigned i = 0; i < modes.count; ++i) {
        const auto &candidate = modes.modes[i];
        switch_dp_plld2 pll = {};
        switch_dp_tu transport = {};
        switch_dp_link choice = {};
        unsigned cursor = 0;
        if (switch_dp_mode_allowed(&candidate, switch_dp_payload_kbps(maxRate, maxLanes)) &&
            switch_dp_plld2_for(candidate.pixel_khz, refKhz, b01, &pll) &&
            switch_dp_next_link(candidate.pixel_khz, candidate.hactive, switch_dp_mode_htotal(&candidate), maxRate,
                                maxLanes, enhanced, spread, &cursor, &choice, &transport))
            modes.modes[admitted++] = candidate;
    }
    modes.count = admitted;
    IOLog("SwitchDisplayPort: sink DPCD %u.%u, %u lanes at up to %u.%02u Gb/s, EDID %u block%s, %u modes\n",
          caps[0] >> 4, caps[0] & 0xfu, sinkLanes, switch_dp_rate_khz(maxRate) / 100000,
          (switch_dp_rate_khz(maxRate) / 1000) % 100, edidBlocks, edidBlocks == 1 ? "" : "s", modes.count);
    stage = Stage::Ready;
    cecEdid();
    if (!screen->publish(modes, edid, edidBlocks * 128u))
        fail("the external display", "could not publish identity and timings");
}

void SwitchDisplayPort::chooseAndTrain(bool nextChoice)
{
    if (!nextChoice)
        linkCursor = 0;
    if (wantedMode < 0 || static_cast<unsigned>(wantedMode) >= modes.count) {
        fail("the mode", "the requested timing is unavailable");
        return;
    }
    modeIndex = static_cast<unsigned>(wantedMode);
    mode = modes.modes[modeIndex];
    linkEnhanced = (caps[2] & SWITCH_DPCD_ENHANCED_FRAME) != 0;
    const bool spread = (caps[SWITCH_DPCD_MAX_DOWNSPREAD] & 1u) != 0;
    if (!switch_dp_next_link(mode.pixel_khz, mode.hactive, switch_dp_mode_htotal(&mode), maxRate, maxLanes,
                             linkEnhanced, spread, &linkCursor, &link, &tu)) {
        fail("the link", "the available rate and lane combinations were exhausted");
        return;
    }
    stage = Stage::StartingLink;
    if (!sorUp) {
        if (!ldo8On) {
            linkStartStep = LinkStartStep::WaitLdo8;
            if (!startLdo8Write(TegraSor1::kLdo8On))
                fail("SOR1", "could not queue vdd-hdmi-dp (LDO8) on I2C5");
            return;
        }
        char why[128] = "";
        if (!sor.powerUpHardwareBegin(why, sizeof(why))) {
            fail("SOR1", why);
            return;
        }
        sorUp = true;
        linkStartStep = LinkStartStep::WaitSorPower;
        stepTimer->setTimeoutMS(kSorPowerFinishMs);
        return;
    }
    continueLinkStart();
}

void SwitchDisplayPort::continueLinkStart()
{
    char why[128] = "";
    if (!sor.pixelClock(mode.pixel_khz, why, sizeof(why))) {
        fail("the pixel clock", why);
        return;
    }
    if (!dcbUp) {
        if (!dcb.powerUp(why, sizeof(why))) {
            fail("display controller B", why);
            return;
        }
        setDcbClocked(true);
        __atomic_store_n(&dcbUp, true, __ATOMIC_RELEASE);
        dcSource->enable();
    }
    dcb.setMode(mode);
    if (!sor.startLinkSetup(link, linkEnhanced, why, sizeof(why))) {
        fail("SOR1", why);
        return;
    }
    linkStartStep = LinkStartStep::WaitStartLink;
    advanceStartLink();
}

void SwitchDisplayPort::advanceStartLink()
{
    if (stage != Stage::StartingLink)
        return;
    if (linkStartStep == LinkStartStep::WaitSorPower) {
        sor.powerUpHardwareFinish();
        linkStartStep = LinkStartStep::Idle;
        continueLinkStart();
        return;
    }
    if (linkStartStep != LinkStartStep::WaitStartLink)
        return;
    char why[128] = "";
    const TegraSor1::PollStatus status = sor.startLinkStep(why, sizeof(why));
    if (status == TegraSor1::PollStatus::Pending) {
        stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
        return;
    }
    linkStartStep = LinkStartStep::Idle;
    if (status == TegraSor1::PollStatus::Failed) {
        fail("SOR1", why);
        return;
    }
    stage = Stage::Training;
    const uint8_t linkSet[2] = {link.rate,
                                static_cast<uint8_t>(link.lanes | (linkEnhanced ? SWITCH_DPCD_ENHANCED_FRAME : 0u))};
    auxNative(SWITCH_DP_AUX_NATIVE_WRITE, SWITCH_DPCD_LINK_BW_SET, linkSet, 2, Next::LinkSet);
}

void SwitchDisplayPort::applyTraining()
{
    switch (trainOut.act) {
    case SWITCH_DP_TRAIN_DRIVE:
        sor.drive(train, trainOut);
        auxNative(SWITCH_DP_AUX_NATIVE_WRITE, trainOut.dpcd_addr, trainOut.dpcd, trainOut.dpcd_len, Next::TrainingSet);
        break;
    case SWITCH_DP_TRAIN_DONE:
        sor.drive(train, trainOut);
        auxNative(SWITCH_DP_AUX_NATIVE_WRITE, SWITCH_DPCD_TRAINING_PATTERN_SET, trainOut.dpcd, 1, Next::Trained);
        break;
    case SWITCH_DP_TRAIN_FAIL: {
#if DEVELOPMENT || DEBUG
        sor.logTrainingState();
        IOLog("SwitchDisplayPort: training DPCD interval %#x, status %02x %02x %02x %02x, adjust %02x %02x\n",
              caps[SWITCH_DPCD_TRAINING_AUX_RD_INTERVAL], request.data[0], request.data[1], request.data[2],
              request.data[3], request.data[4], request.data[5]);
        IOLog("SwitchDisplayPort: training at %u Mb/s x%u: %s\n", switch_dp_rate_khz(link.rate) / 100, link.lanes,
              train.why != nullptr ? train.why : "failed");
#endif
        sor.drive(train, trainOut);
        auxNative(SWITCH_DP_AUX_NATIVE_WRITE, SWITCH_DPCD_TRAINING_PATTERN_SET, trainOut.dpcd, 1,
                  Next::TrainingStopped);
        break;
    }
    }
}

void SwitchDisplayPort::trained()
{
    stage = Stage::Attaching;
    attachPhase = AttachPhase::WaitAttach;
    sor.attachBegin(mode, tu);
    advanceAttach();
}

void SwitchDisplayPort::advanceAttach()
{
    if (stage != Stage::Attaching)
        return;
    char why[128] = "";
    if (attachPhase == AttachPhase::WaitAttach) {
        const TegraSor1::PollStatus status = sor.attachStep(why, sizeof(why));
        if (status == TegraSor1::PollStatus::Pending) {
            stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
            return;
        }
        if (status == TegraSor1::PollStatus::Failed) {
            attachPhase = AttachPhase::Idle;
            fail("SOR1", why);
            return;
        }
        dcb.enableSor(true);
        attachPhase = AttachPhase::WaitWake;
        sor.wakeBegin();
    }
    if (attachPhase == AttachPhase::WaitWake) {
        const TegraSor1::PollStatus status = sor.wakeStep(why, sizeof(why));
        if (status == TegraSor1::PollStatus::Pending) {
            stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
            return;
        }
        attachPhase = AttachPhase::Idle;
        if (status == TegraSor1::PollStatus::Failed) {
            fail("SOR1", why);
            return;
        }
        stage = Stage::Running;
        IOLog("SwitchDisplayPort: link up at %u Mb/s x%u (TU %u, watermark %u)\n", switch_dp_rate_khz(link.rate) / 100,
              link.lanes, tu.tu_size, tu.watermark);
        screen->linkUp(mode, &dcb);
        wakeModeWaiters(false);
        switch_displayport_audio_sink(edid, validEdidBlocks, true);
        scheduleAux();
    }
}

void SwitchDisplayPort::handleLdo8Done(int status)
{
    if (stage == Stage::TearingDown) {
        if (teardownStep == TeardownStep::WaitPendingLdo8) {
            if (ldo8Value == TegraSor1::kLdo8On && status == TEGRA_I2C_OK)
                ldo8On = true;
            startTeardownHardware();
            return;
        }
        if (teardownStep == TeardownStep::WaitLdo8Off) {
            finishTeardown();
            return;
        }
    }
    if (stage == Stage::StartingLink && linkStartStep == LinkStartStep::WaitLdo8) {
        if (status != TEGRA_I2C_OK) {
            char why[96] = "";
            snprintf(why, sizeof(why), "could not enable vdd-hdmi-dp (LDO8) on I2C5 (%d)", status);
            linkStartStep = LinkStartStep::Idle;
            fail("SOR1", why);
            return;
        }
        ldo8On = true;
        char why[128] = "";
        if (!sor.powerUpHardwareBegin(why, sizeof(why))) {
            linkStartStep = LinkStartStep::Idle;
            fail("SOR1", why);
            return;
        }
        sorUp = true;
        linkStartStep = LinkStartStep::WaitSorPower;
        stepTimer->setTimeoutMS(kSorPowerFinishMs);
        return;
    }
    if (stage == Stage::Off && !ldo8InFlight)
        setOffState(true);
}

void SwitchDisplayPort::beginTeardown(AfterTeardown after)
{
    if (stage == Stage::TearingDown) {
        if (after == AfterTeardown::PowerOff) {
            afterTeardown = AfterTeardown::PowerOff;
            cecReset();
            auxTimer->cancelTimeout();
            auxPending = auxRetrying = auxDiscard = false;
            probePending = modePending = trainNextPending = irqPending = false;
        } else if (afterTeardown != AfterTeardown::PowerOff) {
            if (after == AfterTeardown::Waiting || afterTeardown != AfterTeardown::Waiting)
                afterTeardown = after;
        }
        return;
    }
    if (after == AfterTeardown::PowerOff) {
        cecReset();
        auxTimer->cancelTimeout();
        auxPending = auxRetrying = auxDiscard = false;
        probePending = modePending = trainNextPending = irqPending = false;
    } else if (next != Next::Cec) {
        if (auxPending) {
            auxDiscard = true;
        } else {
            auxTimer->cancelTimeout();
            auxRetrying = false;
        }
    }
    stepTimer->cancelTimeout();
    auxPowerStep = AuxPowerStep::Idle;
    linkStartStep = LinkStartStep::Idle;
    attachPhase = AttachPhase::Idle;
    modePending = false;
    trainNextPending = false;
    afterTeardown = after;
    teardownWasDcbUp = dcbUp;
    teardownWasSorUp = sorUp;
    if (sorUp) {
        sor.audioEnable(false);
        sor.audioPresence(nullptr, 0, false);
        switch_displayport_audio_sink(nullptr, 0, false);
    }
    if (dcbUp) {
        dcSource->disable();
        dcb.maskInterrupts();
        setDcbClocked(false);
        __atomic_store_n(&dcbUp, false, __ATOMIC_RELEASE);
        dcb.windowsOff();
    }
    screen->linkDown();
    stage = Stage::TearingDown;
    if (ldo8InFlight) {
        teardownStep = TeardownStep::WaitPendingLdo8;
        return;
    }
    startTeardownHardware();
}

void SwitchDisplayPort::startTeardownHardware()
{
    if (teardownWasSorUp) {
        teardownStep = TeardownStep::WaitDetachHead;
        if (sor.detachHeadBegin() == TegraSor1::PollStatus::Pending) {
            stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
            return;
        }
    }
    continueTeardownFromDcb();
}

void SwitchDisplayPort::continueTeardownFromDcb()
{
    teardownStep = TeardownStep::WaitDcbDown;
    if (teardownWasDcbUp) {
        dcb.enableSor(false);
        if (dcb.powerDownBegin() == TegraDisplayB::PollStatus::Pending) {
            stepTimer->setTimeoutMS(kDcbFlushPollMs);
            return;
        }
        teardownWasDcbUp = false;
    }
    continueTeardownFromSor();
}

void SwitchDisplayPort::continueTeardownFromSor()
{
    // DCB's DISP2 clock is muxed to PLL_D2; power DCB down before SOR1 disables PLL_D2.
    teardownStep = TeardownStep::WaitSorDown;
    if (teardownWasSorUp) {
        if (sor.powerDownHardwareBegin() == TegraSor1::PollStatus::Pending) {
            stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
            return;
        }
        sorUp = false;
        teardownWasSorUp = false;
    }
    continueTeardownFromLdo8();
}

void SwitchDisplayPort::continueTeardownFromLdo8()
{
    if (ldo8On) {
        ldo8On = false;
        teardownStep = TeardownStep::WaitLdo8Off;
        if (startLdo8Write(TegraSor1::kLdo8Off))
            return;
    }
    finishTeardown();
}

void SwitchDisplayPort::advanceTeardown()
{
    if (stage != Stage::TearingDown)
        return;
    switch (teardownStep) {
    case TeardownStep::WaitDetachHead:
        if (sor.detachHeadStep() == TegraSor1::PollStatus::Pending) {
            stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
            return;
        }
        continueTeardownFromDcb();
        return;
    case TeardownStep::WaitDcbDown:
        if (teardownWasDcbUp && dcb.powerDownStep() == TegraDisplayB::PollStatus::Pending) {
            stepTimer->setTimeoutMS(kDcbFlushPollMs);
            return;
        }
        teardownWasDcbUp = false;
        continueTeardownFromSor();
        return;
    case TeardownStep::WaitSorDown:
        if (sor.powerDownHardwareStep() == TegraSor1::PollStatus::Pending) {
            stepTimer->setTimeoutMS(TegraSor1::kPollIntervalMs);
            return;
        }
        sorUp = false;
        teardownWasSorUp = false;
        continueTeardownFromLdo8();
        return;
    case TeardownStep::Idle:
    case TeardownStep::WaitPendingLdo8:
    case TeardownStep::WaitLdo8Off:
        return;
    }
}

void SwitchDisplayPort::finishTeardown()
{
    teardownStep = TeardownStep::Idle;
    const AfterTeardown action = afterTeardown;
    afterTeardown = AfterTeardown::None;
    switch (action) {
    case AfterTeardown::PowerOff:
        if (auxPowered) {
            auxSource->disable();
            aux.powerDown();
            auxPowered = false;
        }
        stage = Stage::Off;
        wakeModeWaiters(true);
        setOffState(!ldo8InFlight);
        if (pendingAlt.valid && !sleeping && !stopping) {
            const PendingAlt nextAlt = pendingAlt;
            pendingAlt = {};
            activateAltLanes(nextAlt.lanes, nextAlt.flipped, nextAlt.dock, nextAlt.attachment);
        }
        break;
    case AfterTeardown::Waiting:
        teardownModeFailed = false;
        stage = Stage::Waiting;
        wakeModeWaiters(true);
        scheduleAux();
        break;
    case AfterTeardown::Ready: {
        const bool notifyFailed = teardownModeFailed;
        teardownModeFailed = false;
        stage = Stage::Ready;
        wakeModeWaiters(true);
        if (notifyFailed)
            screen->modeFailed();
        scheduleAux();
        break;
    }
    case AfterTeardown::TrainNext:
        stage = Stage::Ready;
        trainNextPending = true;
        scheduleAux();
        break;
    case AfterTeardown::Retrain:
        stage = Stage::Ready;
        modePending = true;
        scheduleAux();
        break;
    case AfterTeardown::None:
        break;
    }
}
