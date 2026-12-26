// SPDX-License-Identifier: GPL-2.0-only
// SOR1 (0x54580000) as a DisplayPort source for display controller B, and the clocks behind it (PLL_D2 for the pixel
// clock, the SOR1 and DISP2 clock sources). Synchronous steps for SwitchDisplayPort's work loop, in Linux's order
// (drivers/gpu/drm/tegra/sor.c tegra_sor_dp_enable/_disable): powerUp, pixelClock, startLink, sink configuration,
// enableLink, drive (once per training step), attach, then display controller B enables the SOR, then wake. The
// sequencer handshakes have no interrupt and finish in microseconds; each wait is bounded (10 ms), and one that
// runs out is a hardware fault: one
// line, and DisplayPort off.
#ifndef TEGRA_SOR1_H
#define TEGRA_SOR1_H

#include <stddef.h>
#include <stdint.h>

#include "SwitchDPLink.h"
#include "SwitchDPModes.h"
#include "SwitchDPTraining.h"

class TegraSor1 {
public:
    enum class PollStatus : uint8_t {
        Done,
        Pending,
        Failed
    };

    static constexpr unsigned kPmicBus = 5;
    static constexpr uint8_t kPmicAddr = 0x3c;
    static constexpr uint8_t kLdo8Reg = 0x33;
    static constexpr uint8_t kLdo8On = (3u << 6) | 4u;
    static constexpr uint8_t kLdo8Off = 4u;
    static constexpr uint32_t kPollIntervalMs = 2;

    // vdd-hdmi-dp (MAX77620 LDO8, 1.0 V), the SOR power partition, SOR1's clock on the safe source and out of reset.
    bool powerUp(char *why, size_t size);
    // Async power-up after caller enables LDO8 via I2C5: powerUpHardwareBegin -> 1 ms -> powerUpHardwareFinish.
    bool powerUpHardwareBegin(char *why, size_t size);
    void powerUpHardwareFinish();
    // PLL_D2 at `pixel_khz`; pll_d2_out0 clocks DISP2 and SOR1's pixel side.
    static uint32_t referenceClockKhz();
    bool pixelClock(uint32_t pixel_khz, char *why, size_t size);
    // SOR1's PLL, termination calibration, protocol and lane power, still on the safe clock.
    bool startLink(const struct switch_dp_link &link, bool enhanced, char *why, size_t size);
    bool startLinkSetup(const struct switch_dp_link &link, bool enhanced, char *why, size_t size);
    PollStatus startLinkStep(char *why, size_t size);
    // After sink link configuration completes: TU, port, crossbar, feedback clock and precharge, before TPS1.
    void enableLink(const struct switch_dp_tu &tu);
    void drive(const struct switch_dp_train &train, const struct switch_dp_train_out &out);
#if DEVELOPMENT || DEBUG
    void logTrainingState();
#endif
    // After training: blanking symbols, the head's timing, power, attach to display controller B.
    bool attach(const struct switch_dp_mode &mode, const struct switch_dp_tu &tu, char *why, size_t size);
    void attachBegin(const struct switch_dp_mode &mode, const struct switch_dp_tu &tu);
    PollStatus attachStep(char *why, size_t size);
    // After display controller B has SOR1 enabled: the head awake.
    bool wake(char *why, size_t size);
    void wakeBegin();
    PollStatus wakeStep(char *why, size_t size);
    // Teardown, around display controller B dropping SOR1: detachHead, then B lets go, then powerDown.
    void detachHead();
    PollStatus detachHeadBegin();
    PollStatus detachHeadStep();
    void powerDown();
    void powerDownHardware();
    void disableLdo8();
    PollStatus powerDownHardwareBegin();
    PollStatus powerDownHardwareStep();
    bool audioFormat(uint32_t rate, uint32_t channels, uint32_t bits);
    void audioEnable(bool enable);
    void audioPresence(const uint8_t *eld, uint32_t bytes, bool present);

private:
    enum class LaneStep : uint8_t {
        Idle,
        WaitBusy,
        WaitTrigger
    };

    enum class AttachStep : uint8_t {
        Idle,
        WaitPwr,
        WaitAttached
    };

    enum class DetachStep : uint8_t {
        Idle,
        WaitSafe,
        WaitSleep,
        WaitDetach
    };

    enum class DownStep : uint8_t {
        Idle,
        WaitLanes,
        WaitPwr
    };

    volatile uint8_t *base = nullptr;
    uint8_t lanes = 0;
    uint8_t laneTargetCount = 0;
    bool laneTargetUp = false;
    bool headAttached = false;
    LaneStep laneStep = LaneStep::Idle;
    AttachStep attachState = AttachStep::Idle;
    DetachStep detachState = DetachStep::Idle;
    DownStep downState = DownStep::Idle;
    uint64_t waitDeadline = 0;
    unsigned waitPolls = 0;

    uint32_t read(uint32_t word) const;
    void write(uint32_t word, uint32_t value);
    void rmw(uint32_t word, uint32_t clear, uint32_t set);
    void startDeadline();
    PollStatus pollBits(uint32_t word, uint32_t mask, uint32_t value);
    void superUpdate();
    void update();
    void lanesPowerBegin(uint8_t count, bool up);
    PollStatus lanesPowerStep();
    bool terminationCalibrate(char *why, size_t size);
    void finishPowerDownHardware();
#if DEVELOPMENT || DEBUG
    void logAudioState(const char *when);
#endif
};

#endif
