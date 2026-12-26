// SPDX-License-Identifier: GPL-2.0-only
// The SwitchDisplayPort service: one work loop owns DPAUX1, SOR1, display controller B and the external screen.
// SwitchDisplayPort.cpp has the service, its interrupts and the AUX executor; SwitchDPSession.cpp walks a hot-plugged
// sink from its capabilities to a trained, scanning link.
#ifndef SWITCH_DISPLAY_PORT_SERVICE_H
#define SWITCH_DISPLAY_PORT_SERVICE_H

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>

#include "../TegraI2C/TegraI2C.h"
#include "SwitchDPAux.h"
#include "SwitchDPCEC.h"
#include "SwitchDPLink.h"
#include "SwitchDPModes.h"
#include "SwitchDPTraining.h"
#include "SwitchExternalScreen.h"
#include "TegraDisplayB.h"
#include "TegraDpaux1.h"
#include "TegraSor1.h"

class SwitchDisplayPort : public IOService {
    OSDeclareDefaultStructors(SwitchDisplayPort);

public:
    bool begin();
    void stop(IOService *provider) override;
    void free() override;

    IOWorkLoop *getWorkLoop() const override
    {
        return loop;
    }

    void setAltLanes(unsigned lanes, bool flipped, bool dock, uint32_t attachment);
    IOReturn selectMode(int index, bool enable);
    bool beginSleep(bool entering);
    void waitForOff(uint32_t timeoutMs);
    void forcePowerOff();

    bool isSleeping() const
    {
        return sleeping;
    }

    bool gpuComplete(void *display, int status);
    bool audioPreparePresence();
    bool audioFormat(uint32_t rate, uint32_t channels, uint32_t bits);
    void audioEnable(bool enable);
    void audioPresence(const uint8_t *eld, uint32_t bytes, bool present);

private:
    enum class Stage : uint8_t {
        Off,
        PoweringAux,
        Waiting,
        Probing,
        Ready,
        StartingLink,
        Training,
        Attaching,
        Running,
        TearingDown,
        ReleasingCec
    };
    enum class Next : uint8_t {
        Caps,
        Powered,
        Edid,
        LinkSet,
        Coding,
        TrainingSet,
        PostcursorSet,
        TrainingStopped,
        TrainingStatus,
        Trained,
        LinkStatus,
        Cec
    };
    enum class AuxPowerStep : uint8_t {
        Idle,
        WaitDeassert,
        WaitFinish
    };
    enum class LinkStartStep : uint8_t {
        Idle,
        WaitLdo8,
        WaitSorPower,
        WaitStartLink
    };
    enum class AttachPhase : uint8_t {
        Idle,
        WaitAttach,
        WaitWake
    };
    enum class TeardownStep : uint8_t {
        Idle,
        WaitPendingLdo8,
        WaitDetachHead,
        WaitDcbDown,
        WaitSorDown,
        WaitLdo8Off
    };
    enum class AfterTeardown : uint8_t {
        None,
        PowerOff,
        Waiting,
        Ready,
        TrainNext,
        Retrain
    };

    struct PendingAlt {
        bool valid;
        unsigned lanes;
        bool flipped;
        bool dock;
        uint32_t attachment;
    };

    struct ModeWaitState {
        uint64_t generation;
        bool inProgress;
        bool succeeded;
        int wantedMode;
    };

    IOWorkLoop *loop = nullptr;
    IOInterruptEventSource *auxSource = nullptr, *hwKick = nullptr;
    IOFilterInterruptEventSource *dcSource = nullptr;
    IOTimerEventSource *auxTimer = nullptr, *stepTimer = nullptr, *cecTimer = nullptr;
    IOSimpleLock *dcLock = nullptr;
    IOLock *modeWaitLock = nullptr, *waitLock = nullptr, *callbackLock = nullptr;
    uint32_t dcFeTaken = 0, dcFeHandled = 0, dcFeSeq = 0;
    uint64_t dcFeTime = 0, dcFeContinuous = 0;
    bool dcbClocked = false;
    TegraDpaux1 aux;
    TegraSor1 sor;
    TegraDisplayB dcb;
    SwitchExternalScreen *screen = nullptr;

    Stage stage = Stage::Off;
    AuxPowerStep auxPowerStep = AuxPowerStep::Idle;
    LinkStartStep linkStartStep = LinkStartStep::Idle;
    AttachPhase attachPhase = AttachPhase::Idle;
    TeardownStep teardownStep = TeardownStep::Idle;
    AfterTeardown afterTeardown = AfterTeardown::None;
    PendingAlt pendingAlt = {};
    ModeWaitState modeWait = {};
    struct tegra_i2c_request ldo8Req = {};
    uint8_t ldo8Value = 0;
    int ldo8Status = 0;
    bool ldo8InFlight = false, ldo8Completed = false, ldo8On = false;

    unsigned altLanes = 0;
    uint32_t activeAttachment = 0;
    bool flipped = false, nintendoDock = false;
    bool auxPowered = false, dcbUp = false, sorUp = false, sleeping = false, stopping = false, hwKickActive = false;
    bool sleepOff = true;
    bool linkEnhanced = false, teardownWasDcbUp = false, teardownWasSorUp = false, teardownModeFailed = false;
    int wantedMode = -1;
    uint64_t modeGeneration = 0;
    uint8_t trainingEvent = 0, sleepWaitEvent = 0;

    struct switch_dp_aux_request request = {};
    Next next = Next::Caps;
    unsigned attempt = 0;
    bool auxPending = false, auxRetrying = false, auxDiscard = false;

    uint8_t caps[16] = {};
    uint8_t edid[512] = {};
    uint32_t validEdidBlocks = 0;
    unsigned edidBlock = 0, edidBlocks = 0, edidStep = 0, edidSteps = 0, edidRead = 0;
    struct switch_dp_aux_request edidPlan[SWITCH_DP_EDID_REQUESTS] = {};
    struct switch_dp_mode_list modes = {};
    struct switch_dp_mode mode = {};
    unsigned modeIndex = 0;
    struct switch_dp_link link = {};
    struct switch_dp_tu tu = {};
    uint8_t maxRate = 0, maxLanes = 0;
    unsigned linkCursor = 0;
    struct switch_dp_train train = {};
    struct switch_dp_train_out trainOut = {};
    struct switch_dp_cec cec = {};
    bool probePending = false, modePending = false, trainNextPending = false, irqPending = false;
    bool cecReleasePending = false, cecRestartPending = false;

    static void auxInterrupt(OSObject *owner, IOInterruptEventSource *, int);
    static bool dcFilter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void dcInterrupt(OSObject *owner, IOInterruptEventSource *, int);
    static void hwKickFired(OSObject *owner, IOInterruptEventSource *, int);
    static void auxTimerFired(OSObject *owner, IOTimerEventSource *);
    static void stepTimerFired(OSObject *owner, IOTimerEventSource *);
    static void cecTimerFired(OSObject *, IOTimerEventSource *);
    static void ldo8Complete(void *ctx, int status);

    void scheduleAux();
    bool serviceCecRelease();
    void cecReset();
    void beginCecRelease();
    void finishCecRelease(bool timedOut);
    void cecComplete(bool ok);
    void cecEdid();

    void auxStart(const struct switch_dp_aux_request &transaction, Next then);
    void auxIssue();
    void auxNative(enum switch_dp_aux_op op, uint32_t address, const uint8_t *bytes, uint8_t size, Next then);
    void auxDone();
    void fail(const char *what, const char *why);
    void activateAltLanes(unsigned lanes, bool plugFlipped, bool dock, uint32_t attachment);
    void startAuxPowerUp();
    void advanceAuxPowerUp();
    bool startLdo8Write(uint8_t value);
    void handleLdo8Done(int status);
    void setDcbClocked(bool clocked);
    void beginTeardown(AfterTeardown after);
    void startTeardownHardware();
    void continueTeardownFromDcb();
    void continueTeardownFromSor();
    void continueTeardownFromLdo8();
    void advanceTeardown();
    void finishTeardown();
    void beginPowerOff();
    void setOffState(bool off);
    void publishModeWait(uint64_t generation, bool inProgress, bool succeeded, int wanted);
    void wakeModeWaiters(bool abort);
    bool isLinkBusy() const;
    bool canSelectMode() const;
    void disableAndRemoveSources();
    void releaseResources();

    void plugged();
    void unplugged();
    void irqHpd();
    void dispatch();
    void edidNext();
    void edidDone();
    void chooseAndTrain(bool nextChoice = false);
    void continueLinkStart();
    void advanceStartLink();
    void applyTraining();
    void trained();
    void advanceAttach();
};

#endif
