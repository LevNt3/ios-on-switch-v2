// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraNVJPG.cpp on the host against a model of the engine: a partition, its clamps, NVJPG's clock and reset, a
// falcon that answers only once started on a powered, clocked, released engine, and host1x channel 3 whose OP_DONE
// increments the model's syncpoint when the falcon answers. The idle gate's thread call is fired by hand, and so is a
// job's end (deliver(): the falcon's error line, or the job fence's callback). One test binary includes it once.
#pragma once
#include "switch_nvjpg_gate_stubs.h"
#include <algorithm>
#include <utility>
#include <map>
#define SWITCH_DCACHE_OP(op, address) ((void)(address))
#define SWITCH_DCACHE_BARRIER()       ((void)0)
#include "../TegraNVJPG.cpp"
#include "../TegraNVJPGFlight.cpp"
#include "../../../kits/SwitchFalcon/SwitchFalconInterrupt.cpp"

// A falcon v1 image: magic, version 1, 0x200 bytes, the OS header at 0x100 naming 0x80 bytes of code and of data.
__asm__(".section __DATA,__const\n"
        ".p2align 4\n"
        ".globl _tegra_nvjpg_fw_start\n"
        "_tegra_nvjpg_fw_start:\n"
        ".long 0x10de, 1, 0x200, 0x100, 0, 0x200, 0, 0\n"
        ".space 0xe0\n"
        ".long 0, 0x80, 0x80, 0x80, 13\n"
        ".space 0xec\n"
        ".globl _tegra_nvjpg_fw_end\n"
        "_tegra_nvjpg_fw_end:\n"
        ".text\n");

namespace {
struct Engine {
    bool partitionOn = true, clamped = false, clockOn = false, inReset = true, falconRunning = false;
    bool flushed = false, nvdecPartitionOn = false;
    bool requestDropped = false;             // another writer clears NVJPG's request bit after it is set
    bool clampStatusStale = false;           // CLAMP_STATUS keeps reading set (a legacy register, TRM 12.6.12)
    bool clampStuck = false;                 // REMOVE_CLAMPING_CMD never clears
    bool removeSticksWhenUnclamped = false;  // a command to a partition with no clamp leaves its bit set
    bool removePending = false;
    bool falconErrorInDecode = false;      // the falcon raises MSDECOS_ERROR_APPLICATION and parks during a decode
    std::string decodeEndedBy;             // "falcon": the error line took the job's fence back; "fence": its callback
    switch_host1x_fence *armed = nullptr;  // the job's fence, until deliver() or the line takes it
    int armError = 0;                      // what the next fence's arming answers
    int releaseError = 0;                  // what a cancelled job's fence release answers
    std::vector<uint32_t> released;        // the thresholds cancelled jobs' fences were released to
    std::vector<std::string> events;
    bool stallDecodes = false, deadAfterReset = false;
    bool scrubNeverEnds = false;  // the falcon's IMEM/DMEM scrubbing never ends: no image loads, no proof is sent
    bool powerLockInFalconLoad = false, powerLockInWait = false, powerLockInClockDisable = true;
    int boots = 0, partitionPowerOns = 0, teardowns = 0, restarts = 0;
    uint32_t syncpt = 369427729, lastBoundUs = 0;
    uint32_t fenceBoundUs = 0;  // the last job fence's bound
    uint32_t lastAppId = 0;
    uint64_t lastBitstreamIova = 0;
    nvjpg_enc_drv_pic_setup_s lastEncSetup = {};
    bool autoDeliver = false;
    void (*onEncode)(uint64_t bitstreamIova, const nvjpg_enc_drv_pic_setup_s &setup,
                     nvjpg_enc_status *status) = nullptr;
    std::vector<std::vector<uint32_t>> streams;
    std::map<unsigned, bool> clocks, resets;

    bool reachable() const
    {
        return partitionOn && !clamped && clockOn && !inReset && !flushed;
    }

    // The steps since `from` that name one of `of`, in order.
    std::vector<std::string> steps(size_t from, std::initializer_list<const char *> of) const
    {
        std::vector<std::string> out;
        for (size_t i = from; i < events.size(); i++)
            for (const char *e : of)
                if (events[i] == e)
                    out.push_back(events[i]);
        return out;
    }
};

Engine gEngine;
std::vector<uint8_t> gNvjpgRegisters(0x40000), gMcRegisters(0x1000);
uint64_t gNextPa = 0x80000000;
IOLock gNvdecPower;

struct SmmuRangeFlush {
    uint32_t asid;
    uint64_t tablesPa, tableBytes, iova, iovaBytes;
};

std::vector<SmmuRangeFlush> gSmmuRangeFlushes;
unsigned gSmmuFlushAlls;

constexpr unsigned kJpgClock = 195;  // NVDEC's is the driver's kNvdecClock (194)
constexpr uint32_t kSyncpt = 163;
}  // namespace

extern "C" {
uintptr_t ml_io_map(uintptr_t pa, uintptr_t)
{
    if (pa == 0x70000000) {
        static std::vector<uint8_t> apb(0x1000);
        apb[0x805] = 0x21;  // HIDREV: chip 0x21, major 2: T210B01
        apb[0x804] = 0x20;
        return reinterpret_cast<uintptr_t>(apb.data());
    }
    return reinterpret_cast<uintptr_t>(pa == 0x70019000 ? gMcRegisters.data() : gNvjpgRegisters.data());
}

int tegra_nvdec_await(uint32_t)
{
    return 0;
}

IOLock *tegra_nvdec_power_lock(void)
{
    return &gNvdecPower;
}

int tegra_nvjpg_publish(void)
{
    return 0;
}

int tegra_host1x_start(void)
{
    return 0;
}

int tegra_host1x_syncpt_alloc_named(uint32_t *id, const char *)
{
    *id = kSyncpt;
    return 0;
}

void tegra_host1x_syncpt_free(uint32_t)
{}

uint32_t tegra_host1x_syncpt_read(uint32_t)
{
    return gEngine.syncpt;
}

int tegra_host1x_syncpt_wait(uint32_t, uint32_t threshold, uint32_t boundUs)
{
    gEngine.lastBoundUs = boundUs;
    if (gNvdecPower.locked)
        gEngine.powerLockInWait = true;
    return static_cast<int32_t>(gEngine.syncpt - threshold) >= 0 ? 0 : TEGRA_HOST1X_ETIMEDOUT;
}

void switch_host1x_fence_init(switch_host1x_fence *fence, uint32_t syncpt, uint32_t threshold,
                              void (*signaled)(switch_host1x_fence *, int))
{
    *fence = {};
    fence->syncpt = syncpt;
    fence->threshold = threshold;
    fence->signaled = signaled;
}

int switch_host1x_fence_add(switch_host1x_fence *fence, uint32_t boundUs)
{
    gEngine.lastBoundUs = gEngine.fenceBoundUs = boundUs;
    if (const int error = std::exchange(gEngine.armError, 0))
        return error;
    EXPECT_EQ(gEngine.armed, nullptr) << "one job on the engine at a time";
    gEngine.armed = fence;
    fence->state = SWITCH_HOST1X_FENCE_QUEUED;
    if (gEngine.autoDeliver) {
        switch_host1x_fence *ready = std::exchange(gEngine.armed, nullptr);
        gEngine.decodeEndedBy = "fence";
        ready->state = SWITCH_HOST1X_FENCE_IDLE;
        ready->signaled(ready,
                        static_cast<int32_t>(gEngine.syncpt - ready->threshold) >= 0 ? 0 : TEGRA_HOST1X_ETIMEDOUT);
    }
    return TEGRA_HOST1X_OK;
}

bool switch_host1x_fence_remove(switch_host1x_fence *fence)
{
    if (gEngine.armed != fence)
        return false;
    gEngine.armed = nullptr;
    fence->state = SWITCH_HOST1X_FENCE_IDLE;
    gEngine.decodeEndedBy = "falcon";
    return true;
}

// A cancelled job's fence, released by the CPU: only once channel 3 is torn down and the falcon stopped, so the
// engine can no longer reach it after another engine went on.
int tegra_host1x_syncpt_release_failed(uint32_t, uint32_t threshold, uint32_t increments)
{
    EXPECT_EQ(gEngine.teardowns, gEngine.restarts + 1) << "released with channel 3 running";
    EXPECT_FALSE(gEngine.falconRunning) << "released while the falcon could still reach the fence";
    gEngine.events.push_back("fence released");
    gEngine.released.push_back(threshold);
    if (gEngine.releaseError)
        return gEngine.releaseError;
    EXPECT_EQ(threshold - gEngine.syncpt, increments);
    gEngine.syncpt = threshold;
    return 0;
}

void tegra_host1x_set_strict(void)
{}

void tegra_host1x_set_sleep_client(enum tegra_host1x_sleep_engine, void (*)(), void (*)())
{}

inline uint32_t gNvjpgPartitionOwners = 0;

void tegra_nvjpg_partition_acquire(uint32_t owner)
{
    __atomic_fetch_or(&gNvjpgPartitionOwners, owner, __ATOMIC_ACQ_REL);
}

bool tegra_nvjpg_partition_release(uint32_t owner)
{
    return __atomic_and_fetch(&gNvjpgPartitionOwners, ~owner, __ATOMIC_ACQ_REL) == 0;
}

int tegra_host1x_submit_on(uint32_t channel, const uint32_t *words, uint32_t count)
{
    EXPECT_EQ(channel, uint32_t(TEGRA_HOST1X_CHANNEL_NVJPG));
    gEngine.streams.emplace_back(words, words + count);
    const bool job = count > 3;
    uint32_t appId = 0;
    uint64_t bitstreamIova = 0;
    if (job) {
        for (uint32_t i = 0; i + 2 < count; ++i) {
            if (words[i] == tegra_host1x_op_incr(kThiMethod0 / 4, 2)) {
                if (words[i + 1] == NVE7D0_SET_APPLICATION_ID / 4)
                    appId = words[i + 2];
                else if (words[i + 1] == NVE7D0_SET_BITSTREAM / 4)
                    bitstreamIova = static_cast<uint64_t>(words[i + 2]) << 8;
            }
        }
        gEngine.lastAppId = appId;
        gEngine.lastBitstreamIova = bitstreamIova;
        if (appId == NVE7D0_SET_APPLICATION_ID_ID_NVJPG_ENCODER && gSetup.va)
            memcpy(&gEngine.lastEncSetup, gSetup.va, sizeof(gEngine.lastEncSetup));
    }
    for (uint32_t i = 0; i < count; i++) {
        if (words[i] == tegra_host1x_op_incr_syncpt(TEGRA_HOST1X_COND_IMMEDIATE, kSyncpt) && gEngine.reachable())
            gEngine.syncpt++;
        if (words[i] == tegra_host1x_op_incr_syncpt(TEGRA_HOST1X_COND_OP_DONE, kSyncpt) && gEngine.reachable() &&
            gEngine.falconRunning && !(job && gEngine.stallDecodes)) {
            if (job && appId == NVE7D0_SET_APPLICATION_ID_ID_NVJPG_ENCODER && gEngine.onEncode && gStatus.va)
                gEngine.onEncode(bitstreamIova, gEngine.lastEncSetup, reinterpret_cast<nvjpg_enc_status *>(gStatus.va));
            gEngine.syncpt++;
        }
    }
    return 0;
}

int switch_host1x_job_begin(uint32_t channel, uint32_t capacity, uint32_t **words)
{
    static std::vector<uint32_t> arena;
    EXPECT_EQ(channel, uint32_t(TEGRA_HOST1X_CHANNEL_NVJPG));
    arena.assign(capacity, 0);
    *words = arena.data();
    return 0;
}

int switch_host1x_job_submit(uint32_t channel, const uint32_t *first, uint32_t count, uint32_t, uint32_t)
{
    return tegra_host1x_submit_on(channel, first, count);
}

void switch_host1x_job_cancel(uint32_t)
{}

int switch_host1x_job_copy(uint32_t channel, const uint32_t *words, uint32_t count, uint32_t, uint32_t)
{
    return tegra_host1x_submit_on(channel, words, count);
}

void tegra_host1x_describe_channel(uint32_t channel, char *buffer, size_t size)
{
    snprintf(buffer, size, "ch%u model", channel);
}

void tegra_host1x_channel_teardown(uint32_t)
{
    gEngine.teardowns++;
}

void tegra_host1x_channel_restart(uint32_t)
{
    gEngine.restarts++;
}

void tegra_host1x_module_teardown(uint32_t module)
{
    gEngine.events.push_back("module teardown " + std::to_string(module));
}

void tegra_mc_hot_reset(uint32_t ctrl, uint32_t bit, bool on)
{
    EXPECT_EQ(ctrl, 0x970u);
    EXPECT_EQ(bit, 1u << 8);
    gEngine.flushed = on && !gEngine.requestDropped;
    gEngine.events.push_back(on ? "flush" : "release");
}

// The client drains at once, and STATUS reads done whenever no flush is requested (TRM 18.11.1.114).
uint32_t tegra_mc_error_latest(uint32_t *intstatus, uint32_t *status, uint32_t *address)
{
    *intstatus = *status = *address = 0;
    return 0;
}

uint32_t tegra_smmu_read(uint32_t offset)
{
    if (offset == 0x970)
        return gEngine.flushed ? 1u << 8 : 0;
    return offset == 0x974 ? 1u << 8 : 0;
}

int tegra_smmu_attach(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, char *, size_t)
{
    return 0;
}

void tegra_smmu_detach(uint32_t, uint32_t)
{}

void tegra_smmu_flush(uint32_t)
{
    ++gSmmuFlushAlls;
}

void switch_smmu_flush_range(uint32_t asid, uint64_t tablesPa, uint64_t tableBytes, uint64_t iova, uint64_t iovaBytes)
{
    gSmmuRangeFlushes.push_back({asid, tablesPa, tableBytes, iova, iovaBytes});
}

void switch_car_clock_enable(unsigned id)
{
    gEngine.clocks[id] = true;
    if (id == kJpgClock) {
        gEngine.clockOn = true;
        gEngine.events.push_back("clock on");
    }
    if (id == kNvdecClock)
        gEngine.events.push_back("nvdec clock on");
}

void switch_car_clock_disable(unsigned id)
{
    gEngine.clocks[id] = false;
    if (id == kJpgClock) {
        if (!gNvdecPower.locked)
            gEngine.powerLockInClockDisable = false;
        gEngine.clockOn = false;
        gEngine.events.push_back("clock off");
    }
    if (id == kNvdecClock)
        gEngine.events.push_back("nvdec clock off");
}

bool switch_car_clock_enabled(unsigned id)
{
    return gEngine.clocks[id];
}

void switch_car_reset_assert(unsigned id)
{
    gEngine.resets[id] = true;
    if (id == kJpgClock) {
        for (uint32_t offset : {uint32_t(SWITCH_FALCON_THI_INT_STATUS), uint32_t(SWITCH_FALCON_ERR_IRQSTAT)})
            *reinterpret_cast<uint32_t *>(gNvjpgRegisters.data() + offset) = 0;
        gEngine.inReset = true;
        gEngine.falconRunning = false;
        gEngine.events.push_back("reset");
    }
}

void switch_car_reset_deassert(unsigned id)
{
    gEngine.resets[id] = false;
    if (id == kJpgClock) {
        gEngine.inReset = false;
        gEngine.events.push_back("unreset");
    }
}

bool switch_car_reset_asserted(unsigned id)
{
    return gEngine.resets[id];
}

uint32_t switch_car_read(uint32_t)
{
    return 0;
}

void switch_car_write(uint32_t, uint32_t)
{}

void switch_car_rmw(uint32_t offset, uint32_t, uint32_t)
{
    if (offset == 0x554)
        gEngine.events.push_back("lvl2");
}

uint32_t switch_engine_clock_source(unsigned, uint32_t *khz)
{
    *khz = 408000;
    return 4u << 29;
}

bool switch_pmc_partition_is_on(unsigned partition)
{
    return partition == 25 ? gEngine.nvdecPartitionOn : gEngine.partitionOn;
}

bool switch_pmc_partition_on(unsigned partition)
{
    EXPECT_EQ(partition, 26u);
    gEngine.partitionOn = true;
    gEngine.clamped = true;
    gEngine.partitionPowerOns++;
    gEngine.events.push_back("partition on");
    return true;
}

bool switch_pmc_partition_off(unsigned partition)
{
    EXPECT_EQ(partition, 26u);
    EXPECT_FALSE(gEngine.nvdecPartitionOn) << "NVDEC's partition needs NVJPG's on";
    gEngine.partitionOn = false;
    gEngine.events.push_back("partition off");
    return true;
}

bool switch_car_soc_t210b01(void)
{
    return true;
}

void switch_pmc_remove_clamping(unsigned)
{
    gEngine.removePending = gEngine.removeSticksWhenUnclamped && !gEngine.clamped;
    gEngine.clamped = gEngine.clampStuck;
    gEngine.events.push_back("unclamp");
}

bool switch_pmc_unclamp(unsigned partition)
{
    switch_pmc_remove_clamping(partition);
    return (switch_pmc_read(0x34) & (1u << partition)) == 0;
}

uint32_t switch_pmc_read(uint32_t offset)
{
    if (offset == 0x34)
        return gEngine.clamped || gEngine.removePending ? 1u << 26 : 0;
    return offset == 0x2c && (gEngine.clamped || gEngine.clampStatusStale) ? 1u << 26 : 0;
}

switch_falcon_result switch_falcon_load(volatile uint8_t *, uint64_t, const switch_falcon_image *)
{
    if (gNvdecPower.locked)
        gEngine.powerLockInFalconLoad = true;
    return gEngine.reachable() && !gEngine.scrubNeverEnds ? SWITCH_FALCON_OK : SWITCH_FALCON_SCRUBBING;
}

void switch_falcon_start(volatile uint8_t *)
{
    EXPECT_FALSE(switch_falcon_error_pending(gNvjpgRegisters.data())) << "a falcon booted with its error pending";
    gEngine.events.push_back("falcon start");
    gEngine.boots++;
    gEngine.falconRunning = gEngine.reachable() && !gEngine.deadAfterReset;
}

const char *switch_falcon_state(const volatile uint8_t *, char *text, size_t size)
{
    snprintf(text, size, "falcon model");
    return text;
}

const char *switch_falcon_stall(volatile uint8_t *, char *text, size_t size)
{
    snprintf(text, size, "falcon model stalled");
    return text;
}
}

bool switch_dma_alloc(switch_dma_buffer *out, size_t size, uint64_t, IOOptionBits)
{
    const size_t rounded = (size + 4095) & ~size_t(4095);
    out->va = static_cast<uint8_t *>(aligned_alloc(4096, rounded));
    memset(out->va, 0, rounded);
    out->pa = gNextPa;
    out->size = rounded;
    out->memory = nullptr;
    gNextPa += rounded;
    return true;
}

void switch_dma_free(switch_dma_buffer *buffer)
{
    free(buffer->va);
    buffer->va = nullptr;
}

namespace {
[[maybe_unused]] TegraNVJPGJob decodeJob()
{
    TegraNVJPGJob job = {};
    job.setup.frame_width = 64;
    job.setup.frame_height = 64;
    job.setup.bitstream_size = 4096;
    job.bitstream = 0x1000000;
    job.plane[0] = 0x2000000;
    job.plane[1] = 0x2100000;
    job.planes = 2;
    job.pixels = 64 * 64;
    job.selector = 7;
    return job;
}

// What ends the job on the engine, as NVJPG's line and host1x's work loop give it: a falcon that parks on an error
// raises THI's FALCON_INT, whose handler takes the job's fence back; otherwise the fence's callback, 0 once the
// syncpoint is at its threshold, TEGRA_HOST1X_ETIMEDOUT once past its bound.
[[maybe_unused]] void deliver()
{
    if (gEngine.falconErrorInDecode && gEngine.armed) {
        if (!gEngine.reachable())
            ADD_FAILURE() << "an error raised by an engine that is off";
        auto reg = [](uint32_t offset) -> uint32_t & {
            return *reinterpret_cast<uint32_t *>(gNvjpgRegisters.data() + offset);
        };
        reg(SWITCH_FALCON_THI_INT_STATUS) = 1;
        reg(SWITCH_FALCON_ERR_IRQSTAT) = 1u << 6;
        reg(SWITCH_FALCON_ERR_IRQDEST) = 0xfff0;
        reg(SWITCH_FALCON_ERR_MAILBOX0) = 8;
        reg(SWITCH_FALCON_ERR_MAILBOX1) = 0x77;
        gEngine.events.push_back("falcon error");
        EXPECT_TRUE(switch_interrupt_nub(kErrorIntid, false)->fire()) << "NVJPG's line must be on during a decode";
    }
    switch_host1x_fence *fence = std::exchange(gEngine.armed, nullptr);
    if (!fence)
        return;
    gEngine.decodeEndedBy = "fence";
    fence->state = SWITCH_HOST1X_FENCE_IDLE;
    fence->signaled(fence, static_cast<int32_t>(gEngine.syncpt - fence->threshold) >= 0 ? 0 : TEGRA_HOST1X_ETIMEDOUT);
}

// One decode as the engine thread runs it: started under the job lock, ended by deliver(), finished.
[[maybe_unused]] int runDecode(const TegraNVJPGJob *job, nvjpg_dec_status *status)
{
    int ends = 0;
    const TegraNVJPGSignal signal = {[](void *count) {
                                         ++*static_cast<int *>(count);
                                     },
                                     &ends};
    tegra_nvjpg_lock();
    int ret = tegra_nvjpg_start(job, &signal);
    if (!ret) {
        deliver();
        EXPECT_EQ(ends, 1) << "a started job's end is signalled once";
        ret = tegra_nvjpg_finish(job, status, nullptr);
    } else {
        EXPECT_EQ(ends, 0) << "a job that never started signals nothing";
    }
    tegra_nvjpg_unlock();
    return ret;
}

[[maybe_unused]] void idle()
{
    thread_call_t timer = switch_test_calls().back();
    timer->fire(timer->param, nullptr);
}

[[maybe_unused]] bool logged(const char *text)
{
    const auto &lines = switch_test_log();
    return std::any_of(lines.begin(), lines.end(), [&](const std::string &line) {
        return line.find(text) != std::string::npos;
    });
}

class NVJPGGate : public testing::Test {
protected:
    static void SetUpTestSuite()
    {
        ASSERT_EQ(tegra_nvjpg_probe(), 0);
        ASSERT_TRUE(tegra_nvjpg_ready());
    }

    void SetUp() override
    {
        gEngine.stallDecodes = false;
        gEngine.deadAfterReset = false;
        gEngine.scrubNeverEnds = false;
        gEngine.powerLockInFalconLoad = false;
        gEngine.powerLockInWait = false;
        gEngine.powerLockInClockDisable = true;
        gEngine.armError = gEngine.releaseError = 0;
        gEngine.lastAppId = 0;
        gEngine.lastBitstreamIova = 0;
        gEngine.lastEncSetup = {};
        gEngine.autoDeliver = false;
        gEngine.onEncode = nullptr;
        gEngine.released.clear();
        switch_test_log().clear();
    }
};
}  // namespace
