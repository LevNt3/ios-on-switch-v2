// SPDX-License-Identifier: BSD-2-Clause-Patent
// SwitchAudio's RT5639 (SwitchRT5639.h). Sources: CTCaer switch-l4t-kernel-4.9 sound/soc/codecs/rt5640.c and rt5640.h,
// switchroot switch-alsa-ucm2/HiFi.conf; the board facts are in SwitchAudio.cpp's header.
#include "SwitchRT5639.h"
#include <IOKit/IOLib.h>
#include "SwitchAudioFormat.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../TegraI2C/TegraI2C.h"

using namespace rt5639;

namespace {
constexpr unsigned kBus = 1;
constexpr uint8_t kAddr = 0x1c;
constexpr unsigned kLdo1Enable = TEGRA_GPIO(Z, 4);
bool gLost;

void markLost(const char *what, uint16_t reg, int error)
{
    IOLog("SwitchAudio: codec off: RT5639 %s %#x failed: %d\n", what, reg, error);
    __atomic_store_n(&gLost, true, __ATOMIC_RELEASE);
}

enum : unsigned {
    // PWR_DIG1, PWR_DIG2
    P_I2S1 = 1u << 15,
    P_DAC_L1 = 1u << 12,
    P_DAC_R1 = 1u << 11,
    P_ADC_L = 1u << 2,
    P_CLS_D = 1u,
    P_ADC_SF = 1u << 15,
    // PWR_ANLG1, PWR_ANLG2
    P_VREF1 = 1u << 15,
    P_FV1 = 1u << 14,
    P_MB = 1u << 13,
    P_BG = 1u << 11,
    P_HP_L = 1u << 7,
    P_HP_R = 1u << 6,
    P_HA = 1u << 5,
    P_VREF2 = 1u << 4,
    P_FV2 = 1u << 3,
    P_LDO2 = 1u << 2,
    P_BST1 = 1u << 15,
    P_MB1 = 1u << 11,
    // PWR_MIXER, PWR_VOL
    P_OM_L = 1u << 15,
    P_OM_R = 1u << 14,
    P_SM_L = 1u << 13,
    P_SM_R = 1u << 12,
    P_RM_L = 1u << 11,
    P_SV_L = 1u << 15,
    P_SV_R = 1u << 14,
    P_HV_L = 1u << 11,
    P_HV_R = 1u << 10,
    // DEPOP_M1, DEPOP_M2, CHARGE_PUMP
    D_SMT_TRIG = 1u << 15,
    D_HP_L_SMT = 1u << 9,
    D_HP_R_SMT = 1u << 8,
    D_HP_CD_PD = 1u << 7,
    D_RSTN = 1u << 6,
    D_RSTP = 1u << 5,
    D_HP_CO = 1u << 4,
    D_HP_CP = 1u << 3,
    D_HP_SG = 1u << 2,
    D_HP_CB = 1u,
    D_DEPOP_MAN = 1u << 13,
    CP_OSW_L = 1u << 11,
    CP_OSW_R = 1u << 10,
    CP_PM_HP_HV = 2u << 8,
    // SPK_VOL / HP_VOL: left mute 15, left volume 13:8 (0 = +12 dB, 1.5 dB steps), right 7 / 5:0
    V_MUTE = (1u << 15) | (1u << 7),
    // SV_ZCD1, SV_ZCD2: analog soft volume + zero-cross detection for pop-free 1.5 dB headphone PGA steps.
    // Enabled only on the headphone route so speaker PGA updates stay immediate and bypass ZCD gating.
    SV_EN = 1u << 15,
    SV_HP = 1u << 12,
    ZCD_DIG = 1u << 11,
    ZCD_EN = 1u << 10,
    SV_DELAY = 0x09u,
    ZCD_HP = 1u << 15,
};

constexpr uint16_t kSvZcd1Default = 0x0809u;
constexpr uint16_t kSvZcd1Hp = static_cast<uint16_t>(SV_EN | SV_HP | ZCD_DIG | ZCD_EN | SV_DELAY);
static_assert(kSvZcd1Hp == 0x9c09u, "SV_ZCD1: SV + HP soft volume + ZCD, delay 0x09 (SV_SPO off)");

// Speaker -1.5 dB (nvaudio_conf.xml reg 9), headphone unity 0.0 dB (ALSA 31 -> reg 8).
// DAC ceilings follow rt5640.c: CUSTOM_DAC_SPK_MAX_VAL_FRIG 150 (-9.375 dB) and CUSTOM_DAC_HP_MAX_VAL 170 (-1.875 dB).
constexpr uint8_t kHpAnalogMin = 8;
constexpr uint8_t kHpAnalogMax = 39;
constexpr uint16_t kSpkVol = (9u << 8u) | 9u;
constexpr uint16_t kHpVol = static_cast<uint16_t>((static_cast<unsigned>(kHpAnalogMin) << 8u) | kHpAnalogMin);
constexpr uint16_t kDacSpeaker = 0x9696;
constexpr uint16_t kDacHeadphone = 0xaaaa;
constexpr uint16_t kMicBoost = 5u << 12u;    // IN1 boost +40 dB (Switchroot UCM2 value 5)
constexpr uint16_t kAdcDigVolMono = 0x2f80;  // L = 0.0 dB unmuted (47), R = muted

constexpr uint16_t hpVolWord(uint8_t regVal, bool muted)
{
    return static_cast<uint16_t>((muted ? V_MUTE : 0u) | (static_cast<unsigned>(regVal) << 8u) |
                                 static_cast<unsigned>(regVal));
}

// rt5640.c init_list (applied at probe).
constexpr RegValue kInitList[] = {
    {0x11d, 0x0347}, {0x13d, 0x3600}, {0x112, 0x0aa8}, {0x114, 0x8aaa},
    {0x120, 0x6110}, {0x121, 0xe0e0}, {0x123, 0x1804},
};
// eq_microphone_list_nx (rt5640_hp_event POST_PMU: with headphones the EQ block filters the ADC instead).
constexpr RegValue kMicEq[] = {
    {0x0d3, 0x2a20}, {0x1b0, 0x1f68}, {0x1b1, 0x0094}, {0x1b2, 0x1f69},
    {0x1b3, 0x0800}, {0x1b4, 0x0800}, {0x0b1, 0x0040}, {0x0b0, 0xe040},
};
// eq_normal_list_nx: disables RT5639 DAC EQ and DRC (Tegra APE OPE1 owns speaker EQ/MBDRC).
constexpr RegValue kEqOff[] = {{0x0b1, 0x0000}, {0x0b0, 0x6000}, {0x0b4, 0x2206}};
}  // namespace

void SwitchRT5639::enablePower()
{
    if (tegra_i2c_init(kBus) != TEGRA_I2C_OK)
        panic("SwitchAudio: I2C1 did not start");
    if (tegra_gpio_output(kLdo1Enable, 1))
        panic("SwitchAudio: cannot drive PZ4 (RT5639 LDO1_EN)");
}

void SwitchRT5639::disablePower()
{
    if (tegra_gpio_output(kLdo1Enable, 0))
        IOLog("SwitchAudio: cannot drive PZ4 (RT5639 LDO1_EN) low; the codec loses power with the PMIC\n");
}

bool SwitchRT5639::answering()
{
    return !__atomic_load_n(&gLost, __ATOMIC_ACQUIRE);
}

#if DEVELOPMENT || DEBUG
uint16_t SwitchRT5639::read(uint8_t reg)
{
    uint8_t bytes[2] = {};
    if (__atomic_load_n(&gLost, __ATOMIC_ACQUIRE))
        return 0;
    int error = tegra_i2c_read(kBus, kAddr, reg, bytes, sizeof(bytes));
    if (error)
        error = tegra_i2c_read(kBus, kAddr, reg, bytes, sizeof(bytes));
    if (error) {
        markLost("read", reg, error);
        return 0;
    }
    return static_cast<uint16_t>(static_cast<unsigned>(bytes[0]) << 8u | bytes[1]);
}
#endif

bool SwitchRT5639::AsyncHost::submitRead(uint8_t reg) const
{
    return codec->submitI2cRead(reg);
}

bool SwitchRT5639::AsyncHost::submitWrite(uint8_t reg, uint16_t value) const
{
    return codec->submitI2cWrite(reg, value);
}

void SwitchRT5639::AsyncHost::driveLdo(bool on) const
{
    if (on) {
        if (tegra_gpio_output(kLdo1Enable, 1))
            panic("SwitchAudio: cannot drive PZ4 (RT5639 LDO1_EN)");
    } else {
        (void)tegra_gpio_output(kLdo1Enable, 0);
    }
}

void SwitchRT5639::AsyncHost::armProbeTimer(uint32_t ms) const
{
    if (codec->callbacks.armProbeTimer)
        codec->callbacks.armProbeTimer(codec->callbacks.ctx, ms);
}

void SwitchRT5639::AsyncHost::cancelProbeTimer() const
{
    if (codec->callbacks.cancelProbeTimer)
        codec->callbacks.cancelProbeTimer(codec->callbacks.ctx);
}

void SwitchRT5639::AsyncHost::enqueueProbeRegs(bool capture) const
{
    codec->enqueueProbeRegs(capture);
}

void SwitchRT5639::AsyncHost::onReadComplete(uint16_t tag, uint16_t value, bool ok) const
{
    if (codec->callbacks.onReadDone)
        codec->callbacks.onReadDone(codec->callbacks.ctx, tag, value, ok);
}

void SwitchRT5639::AsyncHost::onBarrier(uint16_t, bool) const
{}

void SwitchRT5639::AsyncHost::onProbeComplete(bool ok) const
{
    if (codec->callbacks.onProbeDone)
        codec->callbacks.onProbeDone(codec->callbacks.ctx, ok);
}

void SwitchRT5639::AsyncHost::onProbeFailed(uint16_t vendorId, int error) const
{
    IOLog("SwitchAudio: codec off: no RT5639 on I2C1 0x1c (VENDOR_ID2 %04x, error %d)\n", vendorId, error);
    __atomic_store_n(&gLost, true, __ATOMIC_RELEASE);
}

void SwitchRT5639::AsyncHost::onLost(const char *what, uint8_t reg, int error) const
{
    markLost(what, reg, error);
}

void SwitchRT5639::AsyncHost::onQueueDrained() const
{
    if (codec->callbacks.onQueueDrained)
        codec->callbacks.onQueueDrained(codec->callbacks.ctx);
}

void SwitchRT5639::i2cComplete(void *ctx, int status)
{
    auto *const self = static_cast<SwitchRT5639 *>(ctx);
    IOLockLock(self->i2cLock);
    self->i2cStatus = status;
    self->i2cPending = true;
    if (self->i2cDoneEvent)
        self->i2cDoneEvent->interruptOccurred(nullptr, nullptr, 0);
    self->i2cInFlight = false;
    IOLockWakeup(self->i2cLock, &self->i2cInFlight, false);
    IOLockUnlock(self->i2cLock);
}

void SwitchRT5639::initAsync(const SwitchRT5639Callbacks &cb, IOInterruptEventSource *doneEvent)
{
    callbacks = cb;
    i2cLock = IOLockAlloc();
    if (!i2cLock)
        panic("SwitchAudio: cannot allocate RT5639 I2C lock");
    i2cDoneEvent = doneEvent;
    i2cInFlight = false;
    i2cPending = false;
    i2cStatus = 0;
    queue.init(AsyncHost{this});
}

void SwitchRT5639::teardownAsync()
{
    cancelPending();
    if (!i2cLock)
        return;
    // Wait for any in-flight TegraI2C callback to exit before freeing the owner and i2cReq.
    IOLockLock(i2cLock);
    i2cDoneEvent = nullptr;
    while (i2cInFlight)
        IOLockSleep(i2cLock, &i2cInFlight, THREAD_UNINT);
    i2cPending = false;
    IOLockUnlock(i2cLock);
    IOLockFree(i2cLock);
    i2cLock = nullptr;
    callbacks = {};
}

bool SwitchRT5639::submitI2cTransfer(size_t txlen, void *rx, size_t rxlen)
{
    if (!i2cLock)
        return false;
    i2cReq.addr = kAddr;
    i2cReq.tx = i2cReq.reg_buf;
    i2cReq.txlen = txlen;
    i2cReq.rx = rx;
    i2cReq.rxlen = rxlen;
    i2cReq.complete = &SwitchRT5639::i2cComplete;
    i2cReq.ctx = this;
    IOLockLock(i2cLock);
    i2cInFlight = true;
    i2cPending = false;
    IOLockUnlock(i2cLock);
    if (tegra_i2c_submit_async(kBus, &i2cReq) != TEGRA_I2C_OK) {
        IOLockLock(i2cLock);
        i2cInFlight = false;
        IOLockWakeup(i2cLock, &i2cInFlight, false);
        IOLockUnlock(i2cLock);
        return false;
    }
    return true;
}

bool SwitchRT5639::submitI2cRead(uint8_t reg)
{
    i2cRxBuf[0] = 0;
    i2cRxBuf[1] = 0;
    i2cReq.reg_buf[0] = reg;
    return submitI2cTransfer(1, i2cRxBuf, sizeof(i2cRxBuf));
}

bool SwitchRT5639::submitI2cWrite(uint8_t reg, uint16_t value)
{
    i2cReq.reg_buf[0] = reg;
    i2cReq.reg_buf[1] = static_cast<uint8_t>(value >> 8);
    i2cReq.reg_buf[2] = static_cast<uint8_t>(value);
    return submitI2cTransfer(3, nullptr, 0);
}

void SwitchRT5639::handleI2cEvent()
{
    if (!i2cLock)
        return;
    bool ready = false;
    int status = 0;
    uint16_t readValue = 0;
    IOLockLock(i2cLock);
    if (i2cPending) {
        ready = true;
        status = i2cStatus;
        readValue = static_cast<uint16_t>(static_cast<unsigned>(i2cRxBuf[0]) << 8u | i2cRxBuf[1]);
        i2cPending = false;
    }
    IOLockUnlock(i2cLock);
    if (ready)
        queue.onI2cComplete(status, readValue);
}

void SwitchRT5639::probeBegin(bool ldoOn, bool capture)
{
    if (__atomic_load_n(&gLost, __ATOMIC_ACQUIRE)) {
        if (callbacks.onProbeDone)
            callbacks.onProbeDone(callbacks.ctx, false);
        return;
    }
    if (tegra_i2c_init(kBus) != TEGRA_I2C_OK)
        panic("SwitchAudio: I2C1 did not start");
    queue.beginProbe(ldoOn, capture);
}

void SwitchRT5639::probeTimerFired()
{
    queue.probeTimerFired();
}

bool SwitchRT5639::readAsync(uint8_t reg, uint16_t tag)
{
    if (__atomic_load_n(&gLost, __ATOMIC_ACQUIRE))
        return false;
    return queue.enqueueRead(reg, tag);
}

void SwitchRT5639::cancelPending()
{
    queue.cancelPending();
}

bool SwitchRT5639::busy() const
{
    return queue.busy();
}

bool SwitchRT5639::isProbing() const
{
    return queue.isProbing();
}

bool SwitchRT5639::probeTimerPending() const
{
    return queue.probeTimerPending();
}

void SwitchRT5639::write(uint16_t reg, uint16_t value)
{
    if (__atomic_load_n(&gLost, __ATOMIC_ACQUIRE))
        return;
    if (!queue.enqueueWrite(reg, value))
        markLost("write", reg, TEGRA_I2C_ENOMEM);
}

void SwitchRT5639::update(uint8_t reg, uint16_t mask, uint16_t value)
{
    if (__atomic_load_n(&gLost, __ATOMIC_ACQUIRE))
        return;
    if (!queue.enqueueUpdate(reg, mask, value))
        markLost("update", reg, TEGRA_I2C_ENOMEM);
}

void SwitchRT5639::enqueueProbeRegs(bool capture)
{
    currentRoute = kRouteNone;
    outputMuted = true;
    write(RESET, 0);
    update(GEN_CTRL1, (1u << 11) | 1u, (1u << 11) | 1u);  // MCLK detect, I2S clock
    writeList(kInitList);
    write(kPrivate + 0x77, 0x9f00);         // HP DCC
    update(CLS_D_OUT, 1u << 11, 1u << 11);  // class-D stereo
    update(CLS_D_OVCD, 1u << 8, 1u << 8);   // power down on over-current
    update(SPO_CLSD_RATIO, 7, 4);
    write(kPrivate + 0x90, 0x2000);  // HP amp detection bounds
    write(kPrivate + 0x91, 0x1000);
    biasOff();
    update(GEN_CTRL1, 0x0301, 0x0301);
    // Jack detect: source the codec's GPIO2, GPIO1 as the IRQ output, JD1 only, over-current 600 uA x 0.75 scale.
    update(JD_CTRL, 7u << 13, 4u << 13);
    update(GPIO_CTRL1, (1u << 15) | (1u << 10), (1u << 15) | (1u << 10));
    update(GPIO_CTRL3, 1u << 2, 1u << 2);
    write(GEN_CTRL1, 0x3e01);
    write(GEN_CTRL2, 0x0000);
    write(kPrivate + 0x15, 0xa800 | (2u << 8));
    update(MICBIAS, (3u << 9) | (1u << 11), 1u << 11);
    update(IRQ_CTRL2, 1u << 11, 0);  // external microphone: no sticky over-current
    write(IRQ_CTRL1, 1u << 15);      // IRQ_JD_NOR
    // Slave, normal BCLK, 24-bit, I2S; sysclk = MCLK; BCLK 64 fs, pre-divider 1, 64x DAC / 128x ADC OSR.
    update(I2S1_SDP, SWITCH_AUDIO_RT5640_SDP_MASK, SWITCH_AUDIO_RT5640_SDP);
    update(GLB_CLK, 3u << 14, 0);
    update(ADDA_CLK1, SWITCH_AUDIO_RT5640_ADDA_MASK, SWITCH_AUDIO_RT5640_ADDA);
    writeList(kEqOff);
    // Mixer switches (a cleared bit routes): stereo DAC mixers <- DAC1, speaker mixers <- DAC1, output mixers <- DAC1,
    // HPO mixer <- HPVOL. Keep SPO mixers muted (bit 12 set) until routeUp(kRouteSpeaker) powers Class-D cleanly.
    update(STO_DAC_MIXER, (1u << 14) | (1u << 6), 0);
    update(SPK_L_MIXER, 1u << 3, 0);
    update(SPK_R_MIXER, 1u << 3, 0);
    update(SPO_L_MIXER, 1u << 12, 1u << 12);
    update(SPO_R_MIXER, 1u << 12, 1u << 12);
    update(OUT_L3_MIXER, 1u, 0);
    update(OUT_R3_MIXER, 1u, 0);
    update(HPO_MIXER, 1u << 13, 0);
    write(SPK_VOL, V_MUTE | kSpkVol);
    write(HP_VOL, V_MUTE | kHpVol);
    if (capture) {
        // IN1P -> BST1 -> REC_L2 -> ADC_L -> STO_ADC_L -> IF1 (left copied to right via IF1_ADC_SEL_L2R).
        update(REC_L2_MIXER, 1u << 1, 0);
        update(STO_ADC_MIXER, 1u << 14, 0);
        update(IN1_IN2, 0xfu << 12, kMicBoost);
        write(ADC_DIG_VOL, kAdcDigVolMono);
        update(DIG_INF_DATA, 3u << 12, 2u << 12);
    }
}

// VREF1/VREF2 charge in fast mode (FV clear), then run in normal mode after kCodecBiasStandbyMS.
void SwitchRT5639::biasStandbyBegin()
{
    if (biasOn)
        return;
    update(PWR_ANLG1, P_VREF1 | P_MB | P_BG | P_VREF2, P_VREF1 | P_MB | P_BG | P_VREF2);
}

void SwitchRT5639::biasStandbyFinish()
{
    update(PWR_ANLG1, P_FV1 | P_FV2, P_FV1 | P_FV2);
    update(GEN_CTRL1, 0x0301, 0x0201);
    biasOn = true;
}

void SwitchRT5639::biasOff()
{
    update(DEPOP_M1, D_HP_CB | D_HP_CP | D_HP_CO | D_HP_CD_PD, D_HP_CD_PD);
    write(DEPOP_M2, 0x1100);
    for (uint8_t reg = PWR_DIG1; reg <= PWR_VOL; ++reg)
        write(reg, 0);
    update(GEN_CTRL1, 1u, 1u);  // the I2S clock stays: jack detect with an external microphone needs it
    biasOn = false;
    currentRoute = kRouteNone;
}

void SwitchRT5639::powerOff()
{
    if (biasOn || currentRoute != kRouteNone)
        biasOff();
    write(RESET, 0);
}

void SwitchRT5639::powerDac()
{
    update(PWR_DIG1, P_I2S1 | P_DAC_L1 | P_DAC_R1, P_I2S1 | P_DAC_L1 | P_DAC_R1);
}

void SwitchRT5639::powerCapture()
{
    update(PWR_ANLG2, P_BST1, P_BST1);
    update(PWR_MIXER, P_RM_L, P_RM_L);
    update(PWR_DIG1, P_ADC_L, P_ADC_L);
    update(PWR_DIG2, P_ADC_SF, P_ADC_SF);
}

void SwitchRT5639::powerCaptureOff()
{
    update(PWR_DIG2, P_ADC_SF, 0);
    update(PWR_DIG1, P_ADC_L, 0);
    update(PWR_MIXER, P_RM_L, 0);
    update(PWR_ANLG2, P_BST1, 0);
}

// rt5640_pud_depop.
void SwitchRT5639::depop(bool up)
{
    if (up) {
        write(CHARGE_PUMP, CP_PM_HP_HV | CP_OSW_R | CP_OSW_L);
        update(DEPOP_M3, 0x777, (7u << 8) | (3u << 4) | 7u);  // 192 kHz, 12 kHz, 192 kHz
        write(kPrivate + 0x37, 0xfc00);
        update(DEPOP_M1, D_SMT_TRIG, D_SMT_TRIG);
        update(DEPOP_M1, D_RSTN, D_RSTN);
        update(DEPOP_M1, D_RSTN | D_HP_R_SMT | D_HP_L_SMT, D_HP_R_SMT | D_HP_L_SMT);
    } else {
        update(DEPOP_M3, 0x777, (6u << 8) | (4u << 4) | 6u);  // 96 kHz, 24 kHz, 96 kHz
        write(kPrivate + 0x37, 0xfc00);
        update(DEPOP_M1, D_HP_SG, D_HP_SG);
        update(DEPOP_M1, D_RSTP, D_RSTP);
        update(DEPOP_M1, D_RSTP | D_HP_R_SMT | D_HP_L_SMT, D_HP_R_SMT | D_HP_L_SMT);
    }
}

void SwitchRT5639::speakerRouteUpBegin()
{
    outputMuted = true;
    write(SPK_VOL, V_MUTE | kSpkVol);
    update(SPO_L_MIXER, 1u << 12, 1u << 12);
    update(SPO_R_MIXER, 1u << 12, 1u << 12);
    // Bias speaker mixers and PGAs while disconnected, then bring Class-D up muted to avoid pop transients.
    update(PWR_MIXER, P_SM_L | P_SM_R, P_SM_L | P_SM_R);
    update(PWR_VOL, P_SV_L | P_SV_R, P_SV_L | P_SV_R);
    write(DAC1_DIG_VOL, kDacSpeaker);
}

void SwitchRT5639::speakerRouteUpClassD()
{
    update(PWR_DIG1, P_CLS_D, P_CLS_D);
}

void SwitchRT5639::speakerRouteUpFinish()
{
    update(SPO_L_MIXER, 1u << 12, 0);
    update(SPO_R_MIXER, 1u << 12, 0);
    currentRoute = kRouteSpeaker;
}

void SwitchRT5639::speakerRouteDownEarly()
{
    update(PWR_VOL, P_SV_L | P_SV_R, 0);
    update(PWR_MIXER, P_SM_L | P_SM_R, 0);
    currentRoute = kRouteNone;
}

void SwitchRT5639::speakerRouteDownBegin()
{
    mute(true);
    // Shut down Class-D while mixers, PGAs, and VREF remain biased so their rail collapse cannot click the speaker.
    update(SPO_L_MIXER, 1u << 12, 1u << 12);
    update(SPO_R_MIXER, 1u << 12, 1u << 12);
    update(PWR_DIG1, P_CLS_D, 0);
}

void SwitchRT5639::speakerRouteDownFinish()
{
    update(PWR_VOL, P_SV_L | P_SV_R, 0);
    update(PWR_MIXER, P_SM_L | P_SM_R, 0);
    currentRoute = kRouteNone;
}

void SwitchRT5639::headphoneRouteUpBegin()
{
    outputMuted = true;
    write(SV_ZCD1, kSvZcd1Hp);
    update(SV_ZCD2, ZCD_HP, ZCD_HP);
    write(HP_VOL, hpVolWord(hpAnalogReg, true));
    update(PWR_ANLG1, P_HP_L | P_HP_R, P_HP_L | P_HP_R);
    // "Improve HP Amp Drv": hp_amp_power_on.
    update(DEPOP_M2, D_DEPOP_MAN, D_DEPOP_MAN);
    write(DEPOP_M1, D_HP_CP | D_HP_CB);
    update(PWR_ANLG1, P_FV1 | P_FV2, 0);
    update(PWR_ANLG1, P_HA, P_HA);
}

void SwitchRT5639::headphoneRouteUpDepop()
{
    update(PWR_ANLG1, P_FV1 | P_FV2, P_FV1 | P_FV2);
    update(DEPOP_M1, D_HP_SG | D_HP_CO, D_HP_SG | D_HP_CO);
    update(PWR_MIXER, P_OM_L | P_OM_R, P_OM_L | P_OM_R);
    update(PWR_VOL, P_HV_L | P_HV_R, P_HV_L | P_HV_R);
    depop(true);  // "HP Amp" POST_PMU
    writeList(kMicEq);
    write(DAC1_DIG_VOL, kDacHeadphone);
}

void SwitchRT5639::headphoneRouteUpFinish()
{
    update(DEPOP_M1, D_HP_SG | D_HP_R_SMT | D_HP_L_SMT, 0);
    write(HP_VOL, hpVolWord(hpAnalogReg, true));
    currentRoute = kRouteHeadphones;
}

void SwitchRT5639::headphoneRouteDownEarly()
{
    update(PWR_ANLG1, P_FV1 | P_FV2, P_FV1 | P_FV2);
    update(PWR_ANLG1, P_HP_L | P_HP_R | P_HA, 0);
    update(DEPOP_M1, D_HP_CP | D_HP_CB, 0);
    write(DEPOP_M2, 0x1100);
    write(SV_ZCD1, kSvZcd1Default);
    update(SV_ZCD2, ZCD_HP, 0);
    currentRoute = kRouteNone;
}

void SwitchRT5639::headphoneRouteDownBegin()
{
    mute(true);
    depop(false);  // "HP Amp" PRE_PMD
}

void SwitchRT5639::headphoneRouteDownFinish()
{
    update(DEPOP_M1, D_SMT_TRIG | D_HP_R_SMT | D_HP_L_SMT, 0);
    write(CHARGE_PUMP, CP_OSW_R | CP_OSW_L);
    update(PWR_VOL, P_HV_L | P_HV_R, 0);
    update(PWR_MIXER, P_OM_L | P_OM_R, 0);
    update(PWR_ANLG1, P_HP_L | P_HP_R | P_HA, 0);
    update(DEPOP_M1, D_HP_CP | D_HP_CB | D_HP_CO | D_HP_SG, 0);
    write(DEPOP_M2, 0x1100);
    writeList(kEqOff);
    write(ADJ_HPF, 0x0000);
    write(SV_ZCD1, kSvZcd1Default);
    update(SV_ZCD2, ZCD_HP, 0);
    currentRoute = kRouteNone;
}

void SwitchRT5639::mute(bool muted)
{
    if (muted == outputMuted)
        return;
    const bool wasHpMuted = outputMuted || headphoneMuted;
    outputMuted = muted;
    if (currentRoute == kRouteSpeaker) {
        write(SPK_VOL, static_cast<uint16_t>((muted ? V_MUTE : 0u) | kSpkVol));
    } else if (currentRoute == kRouteHeadphones) {
        const bool nowHpMuted = outputMuted || headphoneMuted;
        if (nowHpMuted != wasHpMuted)
            write(HP_VOL, hpVolWord(hpAnalogReg, nowHpMuted));
    }
}

void SwitchRT5639::setHeadphoneAnalog(uint8_t regVal, bool muted)
{
    if (regVal < kHpAnalogMin)
        regVal = kHpAnalogMin;
    if (regVal > kHpAnalogMax)
        regVal = kHpAnalogMax;
    if (regVal == hpAnalogReg && muted == headphoneMuted)
        return;
    hpAnalogReg = regVal;
    headphoneMuted = muted;
    if (currentRoute == kRouteHeadphones)
        write(HP_VOL, hpVolWord(hpAnalogReg, outputMuted || headphoneMuted));
}

void SwitchRT5639::micBias(bool on)
{
    update(PWR_ANLG1, P_LDO2, on ? P_LDO2 : 0);
    update(PWR_ANLG2, P_MB1, on ? P_MB1 : 0);
}

void SwitchRT5639::detectHeadsetBegin()
{
    micBias(true);
    update(IRQ_CTRL2, 1u << 3, 0);
}

bool SwitchRT5639::detectHeadsetFinish(uint16_t irqCtrl2)
{
    const bool headset = ((irqCtrl2 & (1u << 3)) == 0u);
    if (!headset)
        micBias(false);
    return headset;
}
