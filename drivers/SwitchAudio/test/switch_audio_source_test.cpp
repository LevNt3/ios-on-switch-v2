// SwitchAudio's driver and plug-in invariants: clean integer/even PLLA clock tree across all 10 SFC rates,
// SwitchAudioFormat.h single-source register words, ASoC unmute ordering, PZ4 power sequencing, S32 ABI v9,
// hybrid headphone staging, and isolated capture path.
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <iterator>
#include <regex>
#include <string>
#include <type_traits>

#include "../SwitchAudioAbi.h"
#include "../SwitchAudioFormat.h"
#include "bazel/testing/source_text.h"
#include "switch_audio_format_harness.h"
#include "switch_audio_words.h"

namespace {

using switch_audio_linux::Fraction;
using switch_ios::test::Between;
using switch_ios::test::SourceText;
using testing::HasSubstr;
using testing::Not;

std::string Driver()
{
    std::string text;
    for (const char *file :
         {"../SwitchAudioRegisters.h", "../SwitchAudioDriver.h", "../SwitchAudioAhub.h", "../SwitchAudio.cpp",
          "../SwitchAudioClocks.cpp", "../SwitchAudioStream.cpp", "../SwitchAudioCodec.cpp", "../SwitchAudioSfc.cpp",
          "../SwitchAudioMixer.cpp", "../SwitchAudioMvc.cpp", "../SwitchAudioOpe.cpp"})
        text += SourceText(file);
    return text;
}

static_assert(SWITCH_AUDIO_VERSION == 9u);
static_assert(SWITCH_AUDIO_MAX_RATES == 10u);
static_assert(std::is_same_v<switch_audio_sample_t, int32_t>);
static_assert(SWITCH_AUDIO_RING_FRAMES * switch_audio_linux::kChannels * sizeof(switch_audio_sample_t) == 512 * 1024);
static_assert(SWITCH_AUDIO_IN_RING_FRAMES * sizeof(switch_audio_sample_t) == 64 * 1024);

struct ClockFamily {
    uint32_t index;
    Fraction plla;
    uint32_t i2sDivider, extern1Divider;
    double hz;
};

// Both link families from the 38.4 MHz oscillator: PLLA_OUT0 = PLLA / 7.5 = 1024 fs (49.152 / 45.1584 MHz), MCLK =
// PLLA_OUT0 / 4 (even 50% duty), BCLK = PLLA_OUT0 / 16 (even 50% duty), < 1 ppm frequency error, and exact Q32 ticks.
TEST(SwitchAudioSource, ClockFamiliesDivideToTheirRates)
{
    for (const ClockFamily &family : {ClockFamily{0, Fraction(2949121875, 8), 30, 6, 48000.031},
                                      ClockFamily{1, Fraction(1354753125, 4), 30, 6, 44100.037}}) {
        uint32_t f[7];
        neon_h_clock(family.index, f);
        const uint32_t rate = f[0], m = f[1], p = f[3], out0x2 = f[5], perFs = f[6];
        const uint64_t nEff = neon_h_clock_n_eff(family.index);
        const Fraction plla(38400000 * (__int128)nEff, 8192 * (__int128)m * p);
        EXPECT_TRUE(plla == family.plla) << rate;
        const Fraction pllaOut0 = plla * Fraction(2) / Fraction(out0x2);
        const uint32_t i2s = neon_h_i2s_divider(perFs), extern1 = neon_h_extern1_divider(perFs);
        EXPECT_EQ(i2s, family.i2sDivider) << rate;
        EXPECT_EQ(extern1, family.extern1Divider) << rate;
        const Fraction bclk = pllaOut0 / (Fraction(i2s, 2) + Fraction(1));
        const Fraction mclk = pllaOut0 / (Fraction(extern1, 2) + Fraction(1));
        const Fraction fs = bclk / Fraction(neon_h_bclk_fs());
        EXPECT_TRUE(mclk == fs * Fraction(256)) << rate;
        EXPECT_TRUE(pllaOut0 == fs * Fraction(perFs)) << rate;
        EXPECT_EQ(std::round((fs.value() - family.hz) * 1000), 0.0) << fs.value();
        EXPECT_LT(std::fabs(fs.value() - rate) / rate, 1e-6) << rate;
        EXPECT_EQ(neon_h_clock_millihz(38400000, family.index), (uint64_t)(fs * Fraction(1000)).floor());
        for (uint64_t hostHz : {19200000ull, 24000000ull}) {
            const uint64_t q32 = neon_h_clock_ticks_per_frame_q32(hostHz, 38400000, family.index);
            EXPECT_EQ(q32, (uint64_t)(Fraction((__int128)hostHz) / fs * Fraction((__int128)1 << 32)).floor()) << hostHz;
        }
    }

    constexpr uint32_t kRates[] = {48000u, 44100u, 96000u, 88200u, 32000u, 24000u, 22050u, 16000u, 11025u, 8000u};
    for (uint32_t clientRate : kRates) {
        const uint32_t idx = neon_h_is_44k_family(clientRate) ? 1u : 0u;
        uint32_t f[7];
        neon_h_clock(idx, f);
        const Fraction plla(38400000 * (__int128)neon_h_clock_n_eff(idx), 8192 * (__int128)f[1] * f[3]);
        const Fraction linkFs = plla * Fraction(2) / Fraction(f[5]) / Fraction(f[6]);
        const Fraction clientFs = linkFs * Fraction(clientRate, f[0]);
        for (uint64_t hostHz : {19200000ull, 24000000ull}) {
            const uint64_t got = neon_h_client_ticks_per_frame_q32(hostHz, 38400000, idx, clientRate);
            const uint64_t expect =
                (uint64_t)(Fraction((__int128)hostHz) / clientFs * Fraction((__int128)1 << 32)).floor();
            EXPECT_EQ(got, expect) << "rate=" << clientRate << " hostHz=" << hostHz;
        }
    }
}

TEST(SwitchAudioSource, DriverRunsTheClockTableThroughSwitchCar)
{
    const std::string driver = Driver();
    for (const char *line : {
             "constexpr switch_audio_clock kClocks[2] = {SWITCH_AUDIO_CLOCK_48000, SWITCH_AUDIO_CLOCK_44100};",
             "switch_car_write(CLK_SOURCE_I2S0, switch_audio_i2s_divider(clock->out0_per_fs));",
             "switch_car_write(CLK_SOURCE_EXTERN1, switch_audio_extern1_divider(clock->out0_per_fs));",
             "const uint32_t out0Div = clock->out0_x2 - 2;",
             "return switch_audio_client_ticks_per_frame_q32(hz, refHz, *clock, clientRate);",
             "tegra_mc_hot_reset(kMcHotResetCtrl1, kMcHotResetApe,",
         })
        EXPECT_THAT(driver, HasSubstr(line));
    for (const char *gone : {"kPllaM", "kPllaN =", "kPllaSdm", "kI2sDiv", "kExtern1Div", "kWatchdogMS"})
        EXPECT_THAT(driver, Not(HasSubstr(gone)));
    const std::string setRate = Between(driver, "IOReturn SwitchAudio::setRate(uint32_t rate)", "\n}\n");
    const size_t idle = setRate.find("codecStep(kCodecIdleNow)"), change = setRate.find("&SwitchAudio::rateGated");
    ASSERT_NE(idle, std::string::npos);
    ASSERT_NE(change, std::string::npos);
    EXPECT_LT(idle, change);
    EXPECT_THAT(Between(driver, "IOReturn SwitchAudio::rateGated(", "\n}\n"), HasSubstr("if (self->control->state) {"));
}

TEST(SwitchAudioSource, DriverProgramsTheHeaderWords)
{
    const std::string d = Driver();
    for (const char *line : {
             "switch_mmio_write32(ahub, ADMAIF_TX_CIF, switch_audio_admaif_cif(SWITCH_AUDIO_OUT_CHANNELS));",
             "switch_mmio_write32(ahub, ADMAIF_RX_CIF, switch_audio_admaif_cif(SWITCH_AUDIO_IN_CHANNELS));",
             "switch_mmio_write32(ahub, I2S_RX_CIF, switch_audio_i2s_rx_cif());",
             "switch_mmio_write32(ahub, I2S_TX_CIF, switch_audio_i2s_tx_cif());",
             "switch_mmio_write32(ahub, I2S_CTRL, kI2sCtrl);",
             "switch_mmio_write32(ahub, I2S_TIMING, kI2sTiming);",
         })
        EXPECT_THAT(d, HasSubstr(line));
    const std::string codec = SourceText("../SwitchRT5639.cpp");
    for (const char *line : {
             "update(I2S1_SDP, SWITCH_AUDIO_RT5640_SDP_MASK, SWITCH_AUDIO_RT5640_SDP);",
             "update(ADDA_CLK1, SWITCH_AUDIO_RT5640_ADDA_MASK, SWITCH_AUDIO_RT5640_ADDA);",
         })
        EXPECT_THAT(codec, HasSubstr(line));
    EXPECT_THAT(d, HasSubstr("kI2sCtrl = switch_audio_i2s_ctrl(), kI2sTiming = switch_audio_i2s_timing()"));
    for (const char *gone : {"kPack16", "constexpr uint32_t cif(", "sizeof(int16_t)", "int16_t *"})
        EXPECT_THAT(d, Not(HasSubstr(gone)));
    const std::regex writes(R"(switch_mmio_write32\(ahub, (?:ADMAIF|I2S)_[RT]X_CIF,)");
    EXPECT_EQ(std::distance(std::sregex_iterator(d.begin(), d.end(), writes), std::sregex_iterator()), 4);
}

TEST(SwitchAudioSource, CodecUnmutedOnlyWhileTheI2sClocks)
{
    const std::string d = Driver();
    const std::string request = Between(d, "IOReturn SwitchAudio::request(uint32_t selector)", "\n}\n");
    const size_t powerUp = request.find("codecStep(kCodecPowerUp)"), pause = request.find("codecStep(kCodecPause)");
    const size_t hardware = request.find("const IOReturn result = gate->runAction(&SwitchAudio::requestGated");
    const size_t unmute = request.find("codecStep(kCodecUnmute)");
    ASSERT_NE(hardware, std::string::npos);
    EXPECT_LT(powerUp, hardware);
    EXPECT_LT(pause, hardware);
    EXPECT_NE(unmute, std::string::npos);
    EXPECT_GT(unmute, hardware);
    EXPECT_THAT(Between(d, "void SwitchAudio::codecPowerUp()", "\n}\n"), Not(HasSubstr("mute(false)")));
    const std::string suspend = Between(d, "void SwitchAudio::systemSuspend()", "\n}\n");
    EXPECT_LT(suspend.find("codecStep(kCodecMute)"), suspend.find("&SwitchAudio::sleepGated"));
}

TEST(SwitchAudioSource, CodecPowerPadDrivenBeforeItsFirstRead)
{
    const std::string gpio = SourceText("../../TegraGPIO/TegraGPIO.cpp");
    EXPECT_THAT(Between(gpio, "constexpr OutputMux kOutputMux[] = {", "};"),
                HasSubstr("{TEGRA_GPIO(Z, 4), 0x28c, PULL_DOWN | 1}"));
    const std::string rt5639 = SourceText("../SwitchRT5639.cpp");
    const std::string enable = Between(rt5639, "void SwitchRT5639::enablePower()", "\n}\n");
    EXPECT_THAT(enable, HasSubstr("tegra_i2c_init(kBus)"));
    EXPECT_THAT(enable, HasSubstr("tegra_gpio_output(kLdo1Enable, 1)"));
    EXPECT_THAT(rt5639, HasSubstr("tegra_i2c_submit_async(kBus, &i2cReq)"));
    const std::string start = Between(Driver(), "bool SwitchAudio::start(IOService *provider)", "\n}\n");
    const size_t power = start.find("SwitchRT5639::enablePower()");
    const size_t init = start.find("tegraInit()");
    const size_t codec = start.find("codecStart()");
    ASSERT_NE(power, std::string::npos);
    ASSERT_NE(init, std::string::npos);
    ASSERT_NE(codec, std::string::npos);
    EXPECT_LT(power, init);
    EXPECT_LT(init, codec);
}

TEST(SwitchAudioSource, AbiIsS32)
{
    const std::string driver = Driver();
    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    EXPECT_THAT(driver, HasSubstr("sizeof(switch_audio_sample_t)"));
    EXPECT_THAT(plugin, Not(HasSubstr("int16_t")));
    EXPECT_THAT(plugin,
                HasSubstr("switch_audio_ring_mix(gOut, SWITCH_AUDIO_RING_FRAMES, 2, first, src, count, mixGain)"));
    EXPECT_THAT(plugin, HasSubstr("switch_audio_ring_read_s32(main, gIn, SWITCH_AUDIO_IN_RING_FRAMES,"));
}

TEST(SwitchAudioSource, JackIsTheCodecDevice)
{
    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    EXPECT_THAT(plugin, HasSubstr("#define kCodecUID   \"Codec\""));
    EXPECT_THAT(plugin, HasSubstr("kJackIsConnected = 'jack'"));
    EXPECT_THAT(
        plugin,
        HasSubstr(
            "REPLY(UInt32, (jackState() & (scopeIn ? SwitchAudioJackMicrophone : SwitchAudioJackHeadphones)) != 0);"));
    EXPECT_THAT(plugin, HasSubstr("gHost->PropertiesChanged(gHost, kCodec, n, changed);"));
    EXPECT_THAT(plugin,
                HasSubstr("IOServiceAddInterestNotification(gJackPort, service, kIOGeneralInterest, jackChanged"));
    EXPECT_THAT(
        plugin,
        HasSubstr("REPLY(AudioObjectPropertyElement, o == kCodecVolume ? 1 : kAudioObjectPropertyElementMain);"));
    EXPECT_THAT(plugin, HasSubstr("IOConnectCallScalarMethod(gConnect, SwitchAudioSetHeadphoneLevel, &attenuation, 1"));
    EXPECT_THAT(plugin, Not(HasSubstr("SwitchAudioMic")));
    EXPECT_THAT(plugin, Not(HasSubstr("kAudioDevicePropertyDataSources")));

    const std::string driver = Driver();
    EXPECT_THAT(driver, HasSubstr("__atomic_store_n(&tegraCapture, tegra, __ATOMIC_RELEASE);"));
    EXPECT_THAT(Between(driver, "void SwitchAudio::publishJack()", "\n}\n"),
                HasSubstr("messageClients(kIOMessageServicePropertyChange);"));
    const std::string capture = Between(driver, "void SwitchAudio::captureOff()", "\n}\n");
    EXPECT_THAT(capture, Not(HasSubstr("panic(")));
    EXPECT_THAT(capture, HasSubstr("__atomic_store_n(&tegraCapture, false, __ATOMIC_RELEASE);"));
    EXPECT_THAT(driver, HasSubstr("if (!captureProven && played > 2 * static_cast<uint64_t>(kOutPeriodFrames)) {"));

    const std::string codec = SourceText("../SwitchRT5639.cpp");
    EXPECT_THAT(codec, HasSubstr("void SwitchRT5639::setHeadphoneAnalog(uint8_t regVal, bool muted)"));
    EXPECT_THAT(codec, HasSubstr("write(DAC1_DIG_VOL, kDacHeadphone);"));
    EXPECT_THAT(codec, Not(HasSubstr("0x0101")));
}

TEST(SwitchAudioSource, LongPlaybackShortCapturePeriods)
{
    const std::string d = Driver();
    EXPECT_THAT(d, HasSubstr("constexpr unsigned kOutPeriods = 4, kInPeriods = 8;"));
    EXPECT_THAT(d, HasSubstr("((kOutPeriods - 1) << 28) | (5u << 20) | 1u"));
    EXPECT_THAT(d, HasSubstr("control->period_frames = kInPeriodFrames;"));
    EXPECT_THAT(d, Not(HasSubstr("kPeriodFrames ")));
    constexpr uint32_t kOutPeriod = SWITCH_AUDIO_RING_FRAMES / 4, kLead = SWITCH_AUDIO_LEAD_FRAMES;
    constexpr uint32_t kLargestIoBuffer = 16384;
    static_assert(kLead + kLargestIoBuffer < SWITCH_AUDIO_RING_FRAMES - kOutPeriod);
}

TEST(SwitchAudioSource, CapturePathFollowsInput)
{
    constexpr uint32_t out = SwitchAudioOutputRunning, in = SwitchAudioInputRunning;
    EXPECT_EQ(neon_h_transition(0, out), (uint32_t)SWITCH_AUDIO_HW_START);
    EXPECT_EQ(neon_h_transition(0, in), (uint32_t)(SWITCH_AUDIO_HW_START | SWITCH_AUDIO_CAPTURE_START));
    EXPECT_EQ(neon_h_transition(out, out | in), (uint32_t)SWITCH_AUDIO_CAPTURE_START);
    EXPECT_EQ(neon_h_transition(out | in, out), (uint32_t)SWITCH_AUDIO_CAPTURE_STOP);
    EXPECT_EQ(neon_h_transition(out | in, in), 0u);
    EXPECT_EQ(neon_h_transition(in, 0), (uint32_t)(SWITCH_AUDIO_CAPTURE_STOP | SWITCH_AUDIO_HW_STOP));
    EXPECT_EQ(neon_h_transition(out, 0), (uint32_t)SWITCH_AUDIO_HW_STOP);
    EXPECT_EQ(neon_h_transition(out, out), 0u);

    constexpr uint64_t kNone = SWITCH_AUDIO_NO_CAPTURE;
    EXPECT_EQ(neon_h_capture_frame(1000, kNone, 5000, SWITCH_AUDIO_IN_RING_FRAMES), -1);
    EXPECT_EQ(neon_h_capture_frame(999, 1000, 5000, SWITCH_AUDIO_IN_RING_FRAMES), -1);
    EXPECT_EQ(neon_h_capture_frame(1000, 1000, 5000, SWITCH_AUDIO_IN_RING_FRAMES), 0);
    EXPECT_EQ(neon_h_capture_frame(4999, 1000, 5000, SWITCH_AUDIO_IN_RING_FRAMES), 3999);
    EXPECT_EQ(neon_h_capture_frame(5000, 1000, 5000, SWITCH_AUDIO_IN_RING_FRAMES), -1);
    EXPECT_EQ(neon_h_capture_frame(1000 + SWITCH_AUDIO_IN_RING_FRAMES + 7, 1000, 1000 + 2 * SWITCH_AUDIO_IN_RING_FRAMES,
                                   SWITCH_AUDIO_IN_RING_FRAMES),
              7);

    const std::string d = Driver();
    const std::string start = Between(d, "void SwitchAudio::tegraStart()", "\n}\n");
    for (const char *capture : {"ADMAIF_RX_ENABLE", "I2S_TX_ENABLE", "programChannel(kChIn)"})
        EXPECT_THAT(start, Not(HasSubstr(capture))) << "playback start powers no capture: " << capture;
    EXPECT_THAT(Between(d, "void SwitchAudio::codecPowerUp()", "\n}\n"), Not(HasSubstr("powerCapture")));
    EXPECT_THAT(Between(d, "void SwitchAudio::captureStart()", "\n}\n"), HasSubstr("programChannel(kChIn);"));
    EXPECT_THAT(Between(d, "void SwitchAudio::tegraStop()", "\n}\n"), HasSubstr("captureStop();"));
    const std::string request = Between(d, "IOReturn SwitchAudio::request(uint32_t selector)", "\n}\n");
    EXPECT_THAT(request, HasSubstr("codecStep(kCodecCaptureOn)"));
    EXPECT_THAT(request, HasSubstr("codecStep(kCodecCaptureOff)"));
    EXPECT_THAT(d, HasSubstr("const uint32_t actions = switch_audio_transition(was, c->state);"));
    EXPECT_THAT(Between(d, "void SwitchAudio::noteJack()", "\n}\n"), HasSubstr("if (!captureCodecOn || !headset)"));

    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    EXPECT_THAT(plugin, HasSubstr("const Boolean want = gCodecUsers > 0 && gCodecInActive && gControl;"));
    EXPECT_THAT(Between(plugin, "static OSStatus StartIO(", "\n}\n"), Not(HasSubstr("SwitchAudioStartInput")));
    EXPECT_THAT(plugin, HasSubstr("switch_audio_ring_read_s32(main, gIn, SWITCH_AUDIO_IN_RING_FRAMES,"));
}

TEST(SwitchAudioSource, HdaReturnsDmaOwnershipBeforeReusingMemoryOrResetting)
{
    const std::string source = SourceText("../SwitchHDA.cpp");
    const auto ordered = [](const std::string &body, const char *first, const char *second) {
        const size_t before = body.find(first), after = body.find(second);
        ASSERT_NE(before, std::string::npos) << first;
        ASSERT_NE(after, std::string::npos) << second;
        EXPECT_LT(before, after) << first << " before " << second;
    };
    const auto body = [&](const char *signature) {
        return Between(source, signature, "\n}\n");
    };
    EXPECT_THAT(source, Not(HasSubstr("panic(")));
    const std::string stop = body("bool SwitchHDA::stop()");
    EXPECT_THAT(stop, HasSubstr("kBar + stream, kRun, 0, 40"));
    ordered(stop, "coreWrite(stream,", "switch_mmio_wait32");
    ordered(stop, "switch_mmio_wait32", "control->state = 0;");
    const std::string commands = body("bool SwitchHDA::stopCommands()");
    EXPECT_THAT(commands, HasSubstr("waitCoreBit(CORBCTL, kRun, 0, 1000, gen)"));
    EXPECT_THAT(commands, HasSubstr("waitCoreBit(RIRBCTL, kRun, 0, 1000, gen)"));
    ordered(commands, "field(RIRBCTL,", "waitCoreBit(RIRBCTL, kRun, 0, 1000, gen)");
    ordered(body("bool SwitchHDA::reset()"), "if (!stop() || !stopCommands())", "coreWrite(GCTL, 0);");
    const std::string start = body("IOReturn SwitchHDA::start()");
    EXPECT_THAT(start, Not(HasSubstr("verb(")));
    EXPECT_THAT(start, Not(HasSubstr("programFormat(")));
    ordered(start, "if (!stop())", "bzero(");
    ordered(start, "if (!stop())", "coreWrite(stream, kStreamReset);");
    ordered(body("void SwitchHDA::disconnect()"), "stop();", "stopCommands();");
    ordered(body("void SwitchHDA::sleep(bool entering)"), "disconnect();", "power(false);");
    const std::string releaseHw = body("void SwitchHDA::releaseHardware()");
    ordered(releaseHw, "disconnect();", "power(false);");
    ordered(releaseHw, "power(false);", "tegra_smmu_detach");
    const std::string release = body("void SwitchHDA::release()");
    ordered(release, "releaseHardware();", "gate = nullptr;");
}

TEST(SwitchAudioSource, SleepWaitsForTheExternalPresenceTransactionBeforeReturning)
{
    const std::string source = SourceText("../SwitchDisplayAudio.cpp");
    const std::string sleep = Between(source, "IOReturn SwitchAudio::displaySleepGated(", "\n}\n");
    EXPECT_THAT(sleep, HasSubstr("clock_interval_to_deadline("));
    EXPECT_THAT(sleep, HasSubstr("while (self->displayPresencePending)"));
    EXPECT_THAT(sleep, HasSubstr("commandSleep(&self->displayPresencePending, deadline, THREAD_UNINT)"));
    EXPECT_THAT(sleep, HasSubstr("THREAD_TIMED_OUT"));
    EXPECT_THAT(sleep, HasSubstr("displayAudio.sleep(true)"));
    EXPECT_LT(sleep.find("commandSleep("), sleep.find("displayAudio.sleep(true)"));
    const std::string complete = Between(source, "IOReturn SwitchAudio::displayConnectGated(", "\n}\n");
    EXPECT_THAT(complete, HasSubstr("displayPresencePending = false"));
    EXPECT_THAT(complete, HasSubstr("displayAudio.sleep(true)"));
    EXPECT_THAT(complete, HasSubstr("commandWakeup(&self->displayPresencePending, false)"));
    EXPECT_LT(complete.find("displayPresencePending = false"), complete.find("commandWakeup("));
    EXPECT_LT(complete.find("displayAudio.sleep(true)"), complete.find("commandWakeup("));
}

}  // namespace

// APE's ADMA reaches its rings through the SMMU: the rings held and APE attached before the ADMA is reset and started.
TEST(SwitchAudioSource, ApeIsConfinedToItsRingsBeforeTheAdmaRuns)
{
    const std::string source = SourceText("../SwitchAudioClocks.cpp");
    const std::string init = Between(source, "void SwitchAudio::tegraInit()", "\n}\n");
    const size_t rings = init.find("ringPA[type] = static_cast<uint32_t>(pa);"),
                 confine = init.find("confineApe(ringPA);"), dma = init.find("tegraAhubAndDma();");
    ASSERT_NE(confine, std::string::npos);
    EXPECT_LT(rings, confine);
    EXPECT_LT(confine, dma);
    const std::string hook = Between(source, "void confineApe(const uint32_t *ringPA)", "\n}\n");
    EXPECT_THAT(hook, HasSubstr("gApeView.hold(ringPA[SwitchAudioMemoryOutput], kOutBytes)"));
    EXPECT_THAT(hook, HasSubstr("gApeView.hold(ringPA[SwitchAudioMemoryInput], kInBytes)"));
    EXPECT_THAT(hook, HasSubstr("attachNarrow(TEGRA_SMMU_APE_ASID, TEGRA_SMMU_TRANSLATION_ENABLE_3, kApeClients"));
}

TEST(SwitchAudioSource, NoRuntimeBlockingSleepsOrLongSpinsOnWorkLoops)
{
    EXPECT_THAT(SourceText("../SwitchAudioCodec.cpp"), Not(HasSubstr("IOSleep")));
    EXPECT_THAT(SourceText("../SwitchAudioCodec.cpp"), Not(HasSubstr("codecWaitGateMS")));
    EXPECT_THAT(SourceText("../SwitchAudioStream.cpp"), Not(HasSubstr("IOSleep")));
    EXPECT_THAT(SourceText("../SwitchHDA.cpp"), Not(HasSubstr("IOSleep")));
    EXPECT_THAT(SourceText("../SwitchRT5639.cpp"), Not(HasSubstr("IOSleep")));

    const std::string clocks = SourceText("../SwitchAudioClocks.cpp");
    EXPECT_THAT(clocks, Not(HasSubstr("i < 1000")));
    EXPECT_THAT(clocks, Not(HasSubstr("delay_for_interval(")));
    EXPECT_THAT(clocks, Not(HasSubstr("commandSleep(")));

    const std::string display = SourceText("../SwitchDisplayAudio.cpp");
    EXPECT_THAT(display, HasSubstr("displayLoop = IOWorkLoop::workLoop()"));
    EXPECT_THAT(display, HasSubstr("displayGate->runAction("));
    EXPECT_THAT(display, Not(HasSubstr("self->gate->")));
}

TEST(SwitchAudioSource, HalDropsGlobalLockAcrossBlockingIoctls)
{
    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    for (const char *fn : {"static void applyHeadphoneLevel(void)", "static void applySpeakerLevel(void)"})
        EXPECT_THAT(Between(plugin, fn, "\n}\n"), Not(HasSubstr("pthread_mutex_lock(&gLock)"))) << fn;

    const std::string perf = Between(plugin, "static OSStatus PerformDeviceConfigurationChange(", "\n}\n");
    EXPECT_LT(perf.find("IOConnectCallScalarMethod(gConnect, SwitchAudioSetRate"),
              perf.find("pthread_mutex_lock(&gLock)"));

    const std::string syncIn = Between(plugin, "static void syncCodecInput(void)", "\n}\n");
    EXPECT_LT(syncIn.find("pthread_mutex_unlock(&gLock);"), syncIn.find("call(want ?"));

    const std::string startIo = Between(plugin, "static OSStatus StartIO(", "\n}\n");
    EXPECT_LT(startIo.find("pthread_mutex_unlock(&gLock);"), startIo.find("call(SwitchAudioStartOutput)"));

    const std::string stopIo = Between(plugin, "static OSStatus StopIO(", "\n}\n");
    EXPECT_LT(stopIo.find("pthread_mutex_unlock(&gLock);"), stopIo.find("call(SwitchAudioStopOutput)"));

    const std::string disp = SourceText("../hal/SwitchDisplayAudio.c");
    const std::string dispStart = Between(disp, "OSStatus switch_audio_display_start(", "\n}\n");
    EXPECT_LT(dispStart.find("pthread_mutex_unlock(&gDisplayLock);"),
              dispStart.find("IOConnectCallScalarMethod(connection, SwitchAudioStartDisplayOutput"));
}

TEST(SwitchAudioSource, ApeGateLockHierarchyAndRefcounting)
{
    const std::string clocks = SourceText("../SwitchAudioClocks.cpp");
    for (const char *fn :
         {"void SwitchAudio::startPlla(const switch_audio_clock *clock)", "void SwitchAudio::tegraAhubAndDma()",
          "bool SwitchAudio::apePartitionOn()", "bool SwitchAudio::apePartitionOff()",
          "int SwitchAudio::apeGateOn(void *engine)", "int SwitchAudio::apeGateOff(void *engine, bool drain)"}) {
        const std::string body = Between(clocks, fn, "\n}\n");
        EXPECT_THAT(body, Not(HasSubstr("gate->"))) << fn;
        EXPECT_THAT(body, Not(HasSubstr("loop->"))) << fn;
        EXPECT_THAT(body, Not(HasSubstr("commandSleep("))) << fn;
        EXPECT_THAT(body, Not(HasSubstr("delay_for_interval("))) << fn;
    }

    const std::string audio = SourceText("../SwitchAudio.cpp");
    const std::string sleepGated = Between(audio, "IOReturn SwitchAudio::sleepGated(", "\n}\n");
    for (const char *forbidden : {"acquireApe", "releaseApe", "apeGate.suspend", "apeGate.drainAndSuspend"})
        EXPECT_THAT(sleepGated, Not(HasSubstr(forbidden)));

    const std::string suspend = Between(audio, "void SwitchAudio::systemSuspend()", "\n}\n");
    EXPECT_THAT(suspend, HasSubstr("const LockGuard lock(requestLock);"));
    EXPECT_THAT(suspend, HasSubstr("apeGate.drainAndSuspend();"));
    EXPECT_LT(suspend.find("&SwitchAudio::sleepGated"), suspend.find("releaseApe();"));
    EXPECT_LT(suspend.find("releaseApe();"), suspend.rfind("apeGate.drainAndSuspend();"));

    const std::string resume = Between(audio, "void SwitchAudio::systemResume(bool darkWake)", "\n}\n");
    EXPECT_THAT(resume, HasSubstr("apeGate.resume();"));
    EXPECT_THAT(resume, HasSubstr("const LockGuard lock(requestLock);"));
    EXPECT_LT(resume.find("apeGate.resume();"), resume.find("const LockGuard lock(requestLock);"));

    EXPECT_THAT(Driver(), Not(HasSubstr("apeHeld")));
    const std::string acq = Between(clocks, "bool SwitchAudio::acquireApe()", "\n}\n");
    EXPECT_THAT(acq, HasSubstr("apeGate.use()"));
    EXPECT_THAT(acq, HasSubstr("__atomic_fetch_add(&apeRefs, 1u, __ATOMIC_ACQ_REL)"));
    const std::string rel = Between(clocks, "void SwitchAudio::releaseApe()", "\n}\n");
    EXPECT_THAT(rel, HasSubstr("__atomic_compare_exchange_n(&apeRefs"));
    EXPECT_THAT(rel, HasSubstr("apeGate.done();"));

    EXPECT_THAT(Between(clocks, "IOReturn SwitchAudio::setRate(uint32_t rate)", "\n}\n"),
                HasSubstr("const LockGuard lock(requestLock);"));
    const std::string stream = SourceText("../SwitchAudioStream.cpp");
    EXPECT_THAT(Between(stream, "IOReturn SwitchAudio::request(uint32_t selector)", "\n}\n"),
                HasSubstr("const LockGuard lock(requestLock);"));

    const std::string codec = SourceText("../SwitchAudioCodec.cpp");
    const std::string codecSleep = Between(codec, "IOReturn SwitchAudio::codecSleepGated(", "\n}\n");
    EXPECT_THAT(codecSleep, Not(HasSubstr("jackKnown = false")));
    EXPECT_THAT(codecSleep, Not(HasSubstr("jackIn = false")));
    EXPECT_THAT(codecSleep, Not(HasSubstr("requestedRoute =")));
    EXPECT_THAT(codecSleep, HasSubstr("self->codecQuiesce(true);"));
    EXPECT_THAT(codecSleep, HasSubstr("SwitchRT5639::disablePower();"));
    EXPECT_THAT(codecSleep, HasSubstr("self->syncHeadphoneAnalog();"));
    EXPECT_LT(codecSleep.find("self->syncHeadphoneAnalog();"), codecSleep.find("self->startCodecProbe(false);"));
    const std::string syncHp = Between(codec, "void SwitchAudio::syncHeadphoneAnalog()", "\n}\n");
    EXPECT_THAT(syncHp, HasSubstr("switch_audio_hp_stage_split("));
    EXPECT_THAT(syncHp, HasSubstr("codec.setHeadphoneAnalog(hpReg, muted);"));
    EXPECT_THAT(Between(codec, "void SwitchAudio::statsFired(", "\n}\n"),
                HasSubstr("self->gate->runAction(&SwitchAudio::captureStatsGated"));
}

TEST(SwitchAudioSource, WaitMmioNeverDropsWorkLoopAndInterruptsGuardOnHwBusy)
{
    const std::string audio = SourceText("../SwitchAudio.cpp");
    EXPECT_THAT(Between(audio, "bool SwitchAudio::waitMmioActive(", "\n}\n"), Not(HasSubstr("commandSleep")));
    const std::string clocks = SourceText("../SwitchAudioClocks.cpp");
    EXPECT_THAT(Between(clocks, "bool SwitchAudio::waitMmio(", "\n}\n"), Not(HasSubstr("commandSleep")));

    const std::string stream = SourceText("../SwitchAudioStream.cpp");
    const std::string watchdog = Between(stream, "void SwitchAudio::watchdogFired(", "\n}\n");
    EXPECT_THAT(watchdog, HasSubstr("if (self->hwBusy)"));
    EXPECT_THAT(watchdog, HasSubstr("!self->streamApeHeld"));
    const std::string cascade = Between(stream, "void SwitchAudio::cascadeFired(", "\n}\n");
    EXPECT_THAT(cascade, HasSubstr("if (self->hwBusy"));
    EXPECT_THAT(cascade, HasSubstr("!self->streamApeHeld"));
    const std::string channel = Between(stream, "void SwitchAudio::channelInterrupt(", "\n}\n");
    EXPECT_THAT(channel, HasSubstr("if (hwBusy ||"));
}

TEST(SwitchAudioSource, UserClientLifecycleIsolationHostClockAndCopyMemorySafety)
{
    const std::string audio = SourceText("../SwitchAudio.cpp");
    const std::string ext = Between(audio, "IOReturn externalMethod(", "\n    }\n");
    EXPECT_THAT(ext, HasSubstr("if (isInactive())"));
    EXPECT_THAT(ext, HasSubstr("kIOReturnNotAttached"));
    EXPECT_THAT(ext, HasSubstr("if (!beginMethod())"));

    const std::string mem = Between(audio, "IOReturn clientMemoryForType(", "\n    }\n");
    EXPECT_THAT(mem, HasSubstr("if (isInactive())"));
    EXPECT_THAT(mem, HasSubstr("kIOReturnNotAttached"));
    EXPECT_THAT(mem, HasSubstr("if (!beginMethod())"));

    const std::string ucStart = Between(audio, "bool start(IOService *provider) override", "\n    }\n");
    EXPECT_THAT(ucStart, HasSubstr("audio->claimClient(this)"));
    const std::string close = Between(audio, "void closeAndRelease()", "\n    }\n");
    EXPECT_THAT(close, HasSubstr("closing = true;"));
    EXPECT_THAT(close, HasSubstr("while (inFlightMethods > 0)"));
    EXPECT_THAT(close, HasSubstr("streams & kClientOut"));
    EXPECT_THAT(close, HasSubstr("streams & kClientIn"));
    EXPECT_THAT(close, HasSubstr("streams & kClientDisplay"));
    EXPECT_THAT(close, HasSubstr("svc->releaseClient(this);"));

    const std::string hostClock = Between(audio, "IOReturn SwitchAudio::setHostClock(", "\n}\n");
    EXPECT_THAT(hostClock, HasSubstr("if (!task || task != current_task())"));
    EXPECT_THAT(hostClock, HasSubstr("get_task_pmap(task)"));

    const std::string copyMem = Between(audio, "IOMemoryDescriptor *SwitchAudio::copyMemory(", "\n}\n");
    EXPECT_THAT(copyMem, HasSubstr("IOLockLock(memoryLock);"));
    EXPECT_THAT(copyMem, HasSubstr("desc->retain();"));

    const std::string display = SourceText("../SwitchDisplayAudio.cpp");
    const std::string prep = Between(display, "IOReturn SwitchAudio::displayPrepareGated(", "\n}\n");
    EXPECT_THAT(prep, HasSubstr("IOLockLock(self->memoryLock);"));
    EXPECT_THAT(prep, HasSubstr("output->retain();"));
}

TEST(SwitchAudioSource, ServiceTeardownStopsGateUnregistersSysctlAndClearsGlobals)
{
    const std::string audio = SourceText("../SwitchAudio.cpp");
    EXPECT_THAT(Between(audio, "void SwitchAudio::stop(IOService *provider)", "\n}\n"), HasSubstr("teardown();"));
    EXPECT_THAT(Between(audio, "void SwitchAudio::free()", "\n}\n"), HasSubstr("teardown();"));
    const std::string td = Between(audio, "void SwitchAudio::teardown()", "\n}\n");
    EXPECT_THAT(td, HasSubstr("__atomic_compare_exchange_n(&gAudio"));
    EXPECT_THAT(td, HasSubstr("unregisterSysctl();"));
    EXPECT_THAT(td, HasSubstr("removeSources(loop,"));
    EXPECT_THAT(td, HasSubstr("removeSources(codecLoop,"));
    EXPECT_THAT(td, HasSubstr("codec.teardownAsync();"));
    EXPECT_THAT(td, HasSubstr("apeGate.stop();"));
    EXPECT_LT(td.find("removeSources(codecLoop,"), td.find("codec.teardownAsync();"));

    const std::string sysctl = SourceText("../SwitchAudioSysctl.cpp");
    const std::string unreg = Between(sysctl, "void SwitchAudio::unregisterSysctl()", "\n}\n");
    EXPECT_THAT(unreg, HasSubstr("__atomic_compare_exchange_n(&gSysctlAudio"));
    EXPECT_THAT(unreg, HasSubstr("sysctl_unregister_oid(&gAudioOid);"));
}

TEST(SwitchAudioSource, HdaPrepareFailurePreservesGateEnforces32BitDmaAndSyncsBeforeOutFrames)
{
    const std::string hda = SourceText("../SwitchHDA.cpp");
    const std::string prep = Between(hda, "bool SwitchHDA::prepare(IOBufferMemoryDescriptor *ring)", "\n}\n");
    EXPECT_THAT(prep, HasSubstr("releaseHardware();"));
    EXPECT_THAT(prep, Not(HasSubstr("release();")));
    const std::string relHw = Between(hda, "void SwitchHDA::releaseHardware()", "\n}\n");
    EXPECT_THAT(relHw, Not(HasSubstr("gate = nullptr")));
    EXPECT_THAT(relHw, Not(HasSubstr("workLoop = nullptr")));

    EXPECT_THAT(hda, HasSubstr("kIOMemoryMapperNone"));
    EXPECT_THAT(hda, HasSubstr("1ULL << 32"));
    EXPECT_THAT(Between(hda, "IOReturn SwitchHDA::setRate(uint32_t rate)", "\n}\n"),
                HasSubstr("const BusyGuard guard(this);"));
    EXPECT_THAT(Between(hda, "IOReturn SwitchHDA::start()", "\n}\n"), HasSubstr("const BusyGuard guard(this);"));
    EXPECT_THAT(Between(hda, "bool SwitchHDA::verb(", "\n}\n"),
                HasSubstr("while (attached && pending && stateGen == gen)"));

    const std::string irq = Between(hda, "void SwitchHDA::interrupt()", "\n}\n");
    const size_t syncPos = irq.find("switch_dcache_sync();");
    const size_t storePos = irq.find("__atomic_store_n(&control->out_frames, nextFrames, __ATOMIC_RELEASE);");
    ASSERT_NE(syncPos, std::string::npos);
    ASSERT_NE(storePos, std::string::npos);
    EXPECT_LT(syncPos, storePos);

    const std::string display = SourceText("../SwitchDisplayAudio.cpp");
    EXPECT_THAT(Between(display, "IOReturn SwitchAudio::displayRequestGated(", "\n}\n"),
                HasSubstr("const DisplayRequestGuard guard(self->displayGate, &self->displayRequestBusy);"));
    EXPECT_THAT(Between(display, "IOReturn SwitchAudio::displaySetRateGated(", "\n}\n"),
                HasSubstr("const DisplayRequestGuard guard(self->displayGate, &self->displayRequestBusy);"));
}

TEST(SwitchAudioSource, CodecProbeAndRuntimeI2cAreAsynchronous)
{
    EXPECT_THAT(SourceText("../SwitchRT5639Async.h"), HasSubstr("constexpr uint32_t kRt5639LdoSettleMS = 400;"));
    const std::string rt5639 = SourceText("../SwitchRT5639.cpp");
    EXPECT_THAT(rt5639, HasSubstr("tegra_i2c_submit_async(kBus, &i2cReq)"));
    EXPECT_THAT(rt5639, Not(HasSubstr("IOSleep")));
    EXPECT_THAT(Between(rt5639, "#if DEVELOPMENT || DEBUG", "#endif"), HasSubstr("SwitchRT5639::read(uint8_t reg)"));

    const std::string codec = SourceText("../SwitchAudioCodec.cpp");
    EXPECT_THAT(codec, HasSubstr("codec.probeBegin("));
    EXPECT_THAT(codec, HasSubstr("codec.readAsync("));
    EXPECT_THAT(codec, Not(HasSubstr("IOSleep")));
    EXPECT_THAT(codec, Not(HasSubstr("codecWaitGateMS")));
}

TEST(SwitchAudioSource, SharedRingIndicesUseAcquireReleaseAtomics)
{
    for (const char *file : {"../SwitchAudioDriver.h", "../SwitchAudioStream.cpp", "../SwitchHDA.cpp",
                             "../hal/SwitchDisplayAudio.c", "../hal/SwitchAudioPlugIn.c"}) {
        const std::string src = SourceText(file);
        for (const char *plain : {"->out_frames =", "->out_frames +=", "->in_frames =", "->out_written ="})
            EXPECT_THAT(src, Not(HasSubstr(plain))) << file << " has plain " << plain;
    }

    const std::string header = SourceText("../SwitchAudioDriver.h");
    EXPECT_THAT(header, HasSubstr("__atomic_store_n(&control->out_frames, now, __ATOMIC_RELEASE);"));
    EXPECT_THAT(header, HasSubstr("__atomic_store_n(&control->in_frames, now, __ATOMIC_RELEASE);"));

    const std::string stream = SourceText("../SwitchAudioStream.cpp");
    EXPECT_THAT(stream, HasSubstr("__atomic_load_n(&control->out_written, __ATOMIC_ACQUIRE)"));
    EXPECT_THAT(stream, HasSubstr("__atomic_store_n(&control->out_frames, done, __ATOMIC_RELEASE);"));

    const std::string disp = SourceText("../hal/SwitchDisplayAudio.c");
    EXPECT_THAT(disp, HasSubstr("__atomic_load_n(&gControl->out_written, __ATOMIC_ACQUIRE)"));
    EXPECT_THAT(disp, HasSubstr("__atomic_store_n(&gControl->out_written, end, __ATOMIC_RELEASE);"));

    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    EXPECT_THAT(plugin, HasSubstr("__atomic_load_n(&ctrl->out_written, __ATOMIC_ACQUIRE)"));
    EXPECT_THAT(plugin, HasSubstr("__atomic_store_n(&ctrl->out_written, t, __ATOMIC_RELEASE);"));
}

TEST(SwitchAudioSource, RatesAscendingLinkPrefillAndIdleSiblingNotifications)
{
    const std::string regs = SourceText("../SwitchAudioRegisters.h");
    const std::string rateInit = Between(regs, "kSupportedRates[SWITCH_AUDIO_MAX_RATES] = {", "};");
    ASSERT_FALSE(rateInit.empty());
    uint32_t prev = 0;
    size_t count = 0;
    const std::regex numRe(R"((\d+)u)");
    for (auto it = std::sregex_iterator(rateInit.begin(), rateInit.end(), numRe); it != std::sregex_iterator(); ++it) {
        const uint32_t rate = static_cast<uint32_t>(std::stoul((*it)[1].str()));
        EXPECT_GT(rate, prev) << "kSupportedRates must be strictly ascending";
        prev = rate;
        ++count;
    }
    EXPECT_EQ(count, static_cast<size_t>(SWITCH_AUDIO_MAX_RATES));

    const std::string stream = SourceText("../SwitchAudioStream.cpp");
    const std::string start = Between(stream, "void SwitchAudio::tegraStart()", "\n}\n");
    EXPECT_THAT(start, HasSubstr("switch_audio_clock_ticks_per_frame_q32(hz, 38400000, *clock)"));
    EXPECT_THAT(start, Not(HasSubstr("kAhubFifoPrefillFrames) * control->ticks_per_frame_q32")));

    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    const std::string perf = Between(plugin, "static OSStatus PerformDeviceConfigurationChange(", "\n}\n");
    EXPECT_THAT(perf, HasSubstr("if (usersOf(sibling) > 0)"));
    EXPECT_THAT(perf, HasSubstr("notifySiblingClockChange(sibling);"));

    const std::string startIo = Between(plugin, "static OSStatus StartIO(", "\n}\n");
    const size_t seedBump = startIo.find("atomic_store_explicit(&gZeroSeed");
    const size_t startCall = startIo.find("call(SwitchAudioStartOutput)");
    ASSERT_NE(seedBump, std::string::npos);
    ASSERT_NE(startCall, std::string::npos);
    EXPECT_LT(seedBump, startCall);
}

TEST(SwitchAudioSource, BuiltInInputMatchesSupportedRatesAndClockDomain)
{
    const std::string plugin = SourceText("../hal/SwitchAudioPlugIn.c");
    const std::string rates = Between(plugin, "static UInt32 ratesOf(", "\n}\n");
    EXPECT_THAT(rates, Not(HasSubstr("kMic")));
    EXPECT_THAT(plugin, HasSubstr("REPLY(UInt32, o == kMic ? kMicClockDomain : kClockDomain);"));
    EXPECT_THAT(plugin, Not(HasSubstr("o == kMic ? 0 : kClockDomain")));
    const std::string perf = Between(plugin, "static OSStatus PerformDeviceConfigurationChange(", "\n}\n");
    EXPECT_THAT(perf, HasSubstr("return performMicRateChange(a);"));
    const std::string zts = Between(plugin, "static OSStatus GetZeroTimeStamp(", "\n}\n");
    EXPECT_THAT(zts, HasSubstr("atomic_load_explicit(&gMicTicksPerFrame, memory_order_acquire)"));
    EXPECT_THAT(plugin, Not(HasSubstr("gHostTicksPerFrame")));
}

TEST(SwitchAudioSource, ShutdownLazyDarkWakePmcRollbackAndDisplayAudioHooks)
{
    const std::string pubHdr = SourceText("../SwitchAudio.h");
    for (const char *decl : {
             "void switch_audio_suspend(void);",
             "void switch_audio_resume(void);",
             "void switch_audio_resume_mode(bool darkWake);",
             "void switch_audio_shutdown(void);",
             "void switch_display_audio_suspend(void);",
             "void switch_display_audio_shutdown(void);",
         })
        EXPECT_THAT(pubHdr, HasSubstr(decl));

    const std::string audio = SourceText("../SwitchAudio.cpp");
    EXPECT_THAT(audio, HasSubstr("extern \"C\" void switch_audio_shutdown(void)"));
    EXPECT_THAT(audio, HasSubstr("extern \"C\" void switch_audio_resume_mode(bool darkWake)"));
    const std::string resumeCompat = Between(audio, "extern \"C\" void switch_audio_resume(void)", "\n}\n");
    EXPECT_THAT(resumeCompat, HasSubstr("switch_audio_resume_mode(false);"));

    const std::string shutdown = Between(audio, "void SwitchAudio::systemShutdown()", "\n}\n");
    EXPECT_THAT(shutdown, HasSubstr("SwitchAudioPowerState::kShuttingDown"));
    EXPECT_THAT(shutdown, HasSubstr("codecStep(kCodecMute);"));
    EXPECT_THAT(shutdown, HasSubstr("codecShutdownGated"));
    EXPECT_THAT(shutdown, HasSubstr("apeGate.drainAndSuspend();"));
    EXPECT_LT(shutdown.find("codecStep(kCodecMute);"), shutdown.find("codecShutdownGated"));
    EXPECT_LT(shutdown.find("codecShutdownGated"), shutdown.find("apeGate.drainAndSuspend();"));

    const std::string suspend = Between(audio, "void SwitchAudio::systemSuspend()", "\n}\n");
    EXPECT_THAT(suspend, HasSubstr("SwitchAudioPowerState::kDarkDeferred"));

    const std::string clocks = SourceText("../SwitchAudioClocks.cpp");
    const std::string acq = Between(clocks, "bool SwitchAudio::acquireApe()", "\n}\n");
    EXPECT_LT(acq.find("switch_audio_can_acquire_ape"), acq.find("apeGate.use()"));

    const std::string off = Between(clocks, "bool SwitchAudio::apePartitionOff()", "\n}\n");
    const size_t pmcOff = off.find("if (switch_pmc_partition_off(kPartitionAudId))");
    ASSERT_NE(pmcOff, std::string::npos);
    const std::string rollback = off.substr(pmcOff);
    EXPECT_THAT(rollback, HasSubstr("switch_car_clock_enable(id)"));
    EXPECT_THAT(rollback, HasSubstr("switch_car_reset_deassert(id)"));
    EXPECT_THAT(rollback, HasSubstr("tegra_mc_hot_reset(kMcHotResetCtrl1, kMcHotResetApe, false)"));
    EXPECT_LT(rollback.find("switch_car_clock_enable(id)"), rollback.find("switch_car_reset_deassert(id)"));
    EXPECT_LT(rollback.find("switch_car_reset_deassert(id)"),
              rollback.find("tegra_mc_hot_reset(kMcHotResetCtrl1, kMcHotResetApe, false)"));

    const std::string stream = SourceText("../SwitchAudioStream.cpp");
    const std::string req = Between(stream, "IOReturn SwitchAudio::request(uint32_t selector)", "\n}\n");
    EXPECT_LT(req.find("SwitchAudioRequestAction::kRejectNotReady"), req.find("hold.acquire()"));
    EXPECT_LT(req.find("realizeWakeLocked()"), req.find("hold.acquire()"));

    const std::string codec = SourceText("../SwitchAudioCodec.cpp");
    EXPECT_THAT(Between(codec, "void SwitchAudio::codecMute()", "\n}\n"), HasSubstr("drainCodecQueue(50)"));
    const std::string quiesce = Between(codec, "void SwitchAudio::codecQuiesce(bool powerOffCodec)", "\n}\n");
    EXPECT_THAT(quiesce, HasSubstr("speakerRouteDownBegin()"));
    EXPECT_THAT(quiesce, HasSubstr("speakerRouteDownFinish()"));
    EXPECT_THAT(quiesce, HasSubstr("headphoneRouteDownBegin()"));
    EXPECT_THAT(quiesce, HasSubstr("headphoneRouteDownFinish()"));
    EXPECT_THAT(quiesce, HasSubstr("kCodecBiasOffMS"));
    EXPECT_LT(quiesce.find("drainCodecQueue(50)"), quiesce.find("speakerRouteDownBegin()"));
    EXPECT_LT(quiesce.find("codec.powerOff()"), quiesce.rfind("codec.cancelPending()"));

    const std::string display = SourceText("../SwitchDisplayAudio.cpp");
    EXPECT_THAT(display, HasSubstr("extern \"C\" void switch_display_audio_suspend(void)"));
    EXPECT_THAT(display, HasSubstr("extern \"C\" void switch_display_audio_shutdown(void)"));
    const std::string dispSleep = Between(display, "IOReturn SwitchAudio::displaySleepGated(", "\n}\n");
    EXPECT_THAT(dispSleep, HasSubstr("displayShuttingDown = true"));
    EXPECT_THAT(dispSleep, HasSubstr("if (self->displayAsleep == entering)"));
}
