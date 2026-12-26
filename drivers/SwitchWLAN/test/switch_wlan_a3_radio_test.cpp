/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "switch_wlan_a3_radio_stubs.h"
#include "../SwitchWLANA3Radio.h"
#include "../SwitchWLANA3Wire.h"
#include "../SwitchWLANA3State.h"
#include "../firmware/a3/awdl_fullmac_wire.h"
#include "../awdl/awdl.h"
#include "../awdl/awdl_radio.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <functional>
#include <utility>
#include <vector>
#include "bazel/testing/fresh_process.h"

bool switch_tx_expiry_pending();

namespace {
struct Firmware {
    uint32_t epoch = 1, applied = 0, state = SWITCH_A3_STOPPED, credits = 16;
    uint32_t revision = 0, state_generation = 0;
    uint32_t features = SWITCH_A3_FEATURE_REQUIRED;
    uint16_t legal_social_channels = 7;
    int fault = 0;
    int failure = 0, bind_failure = 0, receive_failure = 0, stop_failure = 0, dma_refusals = 0;
    int dma_direct_fail_after_fill = 0;
    unsigned dma_batch_calls = 0, dma_batch_limit = 0;
    unsigned radio_lock_depth = 0, radio_run_calls = 0;
    int transport_idle = 1, schedule_busy = 0, schedule_failure = 0, clock_failure = 0;
    uint32_t bound_generation = 0;
    uint64_t delay_ns = 100000, tsf_offset = 1000000;
    unsigned clock_calls = 0, received = 0, transport_idle_calls = 0;
    unsigned diagnostic_calls = 0;
    size_t diagnostic_bytes = sizeof(struct switch_a3_diagnostic);
    std::function<void(struct switch_a3_diagnostic &)> diagnostic_modify;
    std::vector<uint8_t> received_frame;
    swlan_rx_meta received_meta = {};
    bool signal_dma_inside = false;
    bool bad_snapshot = false;
    unsigned deadline_reads = 0;
    switch_a3_deadline_snapshot snapshot = {};
    std::function<void(const switch_a3_control &)> during_control;
    std::function<void(const switch_a3_control &)> after_reply;
    std::function<void()> during_dma;
    std::vector<switch_a3_control> controls;
    std::vector<switch_a3_ring_binding> bindings;
    std::vector<switch_a3_schedule> schedules;
    std::vector<std::vector<uint8_t>> dma;
    std::vector<swlan_awdl_event> events;
} switch_firmware;

switch_a3_caps switch_caps()
{
    switch_a3_caps caps = {};
    caps.magic = SWITCH_A3_CAPS_MAGIC;
    caps.version = SWITCH_A3_CAPS_VERSION;
    caps.size = sizeof caps;
    caps.status = SWITCH_A3_ATTACHED;
    caps.features = switch_firmware.features;
    return caps;
}

void switch_attach(unsigned ring_count = 4)
{
    const auto caps = switch_caps();
    const uint8_t address[6] = {2, 3, 4, 5, 6, 7};
    switch_wlan_a3_radio_attach(&caps, address, 1, 3, ring_count);
}

void switch_drain()
{
    unsigned turns = 0;
    while (switch_test_run_one())
        ASSERT_LT(++turns, 100u);
}

swlan_awdl_state switch_state()
{
    swlan_awdl_state state = {};
    EXPECT_EQ(switch_wlan_a3_radio_state(&state), 0);
    return state;
}

int switch_wlan_a3_radio_station_prepare(void)
{
    struct PrepareWait {
        bool done = false;
        int error = 0;
    } wait;

    switch_wlan_a3_radio_station_prepare_async(
        [](int error, void *ctx) {
            auto *w = static_cast<PrepareWait *>(ctx);
            w->error = error;
            w->done = true;
        },
        &wait);
    unsigned turns = 0;
    while (!wait.done) {
        EXPECT_LT(++turns, 200u);
        if (switch_test_sleep_action) {
            auto action = std::move(switch_test_sleep_action);
            switch_test_sleep_action = {};
            action();
            if (wait.done)
                break;
        }
        if (switch_test_run_one())
            continue;
        uint64_t next = UINT64_MAX;
        for (const auto *call : switch_test_calls)
            if (call->pending && call->deadline < next)
                next = call->deadline;
        if (next == UINT64_MAX)
            break;
        if (next > switch_test_now_ns)
            switch_test_now_ns = next;
        switch_test_run_one();
    }
    return wait.error;
}

int switch_wlan_a3_calibrate(SwitchWLANA3Job job, const swlan_awdl_clock_sample &previous,
                             swlan_awdl_clock_sample &sample, switch_a3_reply &reply,
                             bool (*current)(uint32_t, uint32_t, uint32_t))
{
    struct CalWait {
        swlan_awdl_clock_sample *sample;
        switch_a3_reply *reply;
        int error = 0;
        bool done = false;
    } wait{&sample, &reply};

    switch_wlan_a3_calibrate_async(
        job, previous, current,
        [](int error, const swlan_awdl_clock_sample &s, const switch_a3_reply &r, void *ctx) {
            auto *w = static_cast<CalWait *>(ctx);
            w->error = error;
            *w->sample = s;
            *w->reply = r;
            w->done = true;
        },
        &wait);
    EXPECT_TRUE(wait.done);
    return wait.error;
}

int switch_filter()
{
    const uint8_t address[6] = {2, 10, 11, 12, 13, 14};
    return switch_wlan_a3_radio_filter(address, awdl_bssid, 0);
}

int switch_refilter()
{
    const uint8_t address[6] = {2, 10, 11, 12, 13, 15};
    return switch_wlan_a3_radio_filter(address, awdl_bssid, 0);
}

int switch_schedule(bool empty = false, uint64_t anchor = 1000000)
{
    swlan_chan_slot slots[AWDL_SEQ_SLOTS];
    for (auto &slot : slots)
        slot = {static_cast<uint16_t>(empty ? 0 : 2437), 65536};
    const swlan_chan_seq seq = {anchor, 1048576, AWDL_SEQ_SLOTS, 2437, slots};
    return switch_wlan_a3_radio_schedule(&seq);
}

void switch_ready()
{
    switch_attach();
    switch_drain();
    const bool was_ready = switch_state().ready;
    switch_test_core_lock = true;
    EXPECT_EQ(switch_filter(), 0);
    EXPECT_EQ(switch_schedule(), 0);
    EXPECT_EQ(switch_state().ready != 0, was_ready);
    switch_test_core_lock = false;
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

int switch_send(bool ack = false)
{
    uint8_t frame[64] = {0x08, 0};
    frame[4] = ack ? 2 : 1;
    memcpy(frame + 16, awdl_bssid, 6);
    const auto state = switch_state();
    swlan_tx_req request = {};
    request.frame = frame;
    request.len = sizeof frame;
    request.freq_mhz = 2437;
    request.rate_mcs = 0xff;
    request.flags = ack ? 0 : SWLAN_TX_NO_ACK;
    request.deadline_tsf = state.clock.tsf_us + 65536;
    request.generation = state.generation;
    request.clock_epoch = state.clock.epoch;
    return switch_wlan_a3_radio_tx(&request);
}

void switch_complete(const std::vector<uint8_t> &packet, uint32_t flags = 0, int32_t outcome = SWITCH_A3_TX_SENT)
{
    switch_a3_tx_header tx;
    memcpy(&tx, packet.data() + 14, sizeof tx);
    switch_a3_tx_status status = {};
    status.magic = SWITCH_A3_TX_STATUS_MAGIC;
    status.version = SWITCH_A3_WIRE_VERSION;
    status.header_bytes = sizeof status;
    status.total_bytes = sizeof status;
    status.session = tx.session;
    status.clock_epoch = tx.clock_epoch;
    status.schedule_generation = tx.schedule_generation;
    status.request_id = tx.request_id;
    status.status = outcome;
    status.flags = flags;
    EXPECT_TRUE(switch_wlan_a3_radio_frame(reinterpret_cast<const uint8_t *>(&status), sizeof status));
}

void switch_receive(void *, const uint8_t *frame, size_t length, const swlan_rx_meta *meta)
{
    EXPECT_EQ(switch_test_adapter_locks, 0u);
    ++switch_firmware.received;
    switch_firmware.received_frame.assign(frame, frame + length);
    switch_firmware.received_meta = *meta;
}

void switch_state_notice(int status = 0, uint32_t session = 0, uint32_t epoch = 0, uint32_t applied = 0,
                         uint32_t revision = 0)
{
    switch_a3_reply reply = {};
    reply.magic = SWITCH_A3_STATE_MAGIC;
    reply.version = SWITCH_A3_WIRE_VERSION;
    reply.header_bytes = sizeof reply;
    reply.total_bytes = sizeof reply;
    reply.session = session ? session : switch_state().generation;
    reply.clock_epoch = epoch ? epoch : switch_firmware.epoch;
    reply.applied_generation = applied ? applied : switch_firmware.applied;
    reply.state_generation = reply.applied_generation ? reply.applied_generation : switch_firmware.state_generation;
    reply.state_revision = revision ? revision : ++switch_firmware.revision;
    reply.state = switch_firmware.state;
    reply.fault_status = status;
    reply.features = switch_firmware.features;
    reply.tx_credits = switch_firmware.credits;
    reply.firmware_generation = 1;
    reply.legal_social_channels = switch_firmware.legal_social_channels;
    EXPECT_TRUE(switch_wlan_a3_radio_frame(reinterpret_cast<const uint8_t *>(&reply), sizeof reply));
}

class SwitchA3Radio : public ::testing::Test {
    void SetUp() override
    {
        switch_firmware.during_control = {};
        switch_firmware.after_reply = {};
        switch_firmware.during_dma = {};
        switch_test_sleep_action = {};
        switch_wlan_a3_radio_close();
        switch_drain();
        switch_wlan_a3_radio_lost();
        switch_drain();
        switch_firmware = {};
        switch_test_sleep_action = {};
        switch_test_now_ns += 1000000000ULL;
        switch_test_core_lock = false;
    }
};

TEST_F(SwitchA3Radio, ClockPrecedesConfigureAndCoreCallsNeverEnterDriverGate)
{
    switch_attach();
    switch_test_core_lock = true;
    EXPECT_EQ(switch_filter(), 0);
    EXPECT_EQ(switch_wlan_a3_radio_clock(), 0);
    EXPECT_EQ(switch_schedule(true), 0);
    switch_test_core_lock = false;
    switch_drain();
    unsigned clocks = 0;
    for (const auto &control : switch_firmware.controls) {
        clocks += control.operation == SWITCH_A3_GET_CLOCK;
        if (control.operation == SWITCH_A3_CONFIGURE)
            EXPECT_EQ(clocks, 3u);
    }
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().clock.epoch, 1u);
}

TEST_F(SwitchA3Radio, OldControlReplyCannotMutateReattachedState)
{
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    const auto old = switch_state().generation;
    bool replaced = false;
    switch_firmware.during_control = [&](const switch_a3_control &) {
        if (replaced)
            return;
        replaced = true;
        switch_wlan_a3_radio_lost();
        switch_attach();
        EXPECT_EQ(switch_wlan_a3_radio_clock(), 0);
    };
    switch_drain();
    const auto state = switch_state();
    EXPECT_NE(state.generation, old);
    EXPECT_FALSE(state.error);
    EXPECT_EQ(state.clock.epoch, 1u);
    for (const auto &event : switch_firmware.events)
        if (event.type == SWLAN_AWDL_CLOCK_CHANGED)
            EXPECT_EQ(event.generation, state.generation);
}

TEST_F(SwitchA3Radio, FailedConfigureCannotStartAndFailureSurvivesClockQueries)
{
    switch_attach();
    switch_drain();
    switch_firmware.failure = -2;
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_state().error, -EINVAL);
    for (const auto &control : switch_firmware.controls)
        EXPECT_NE(control.operation, SWITCH_A3_START);
    switch_firmware.failure = 0;
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_state().error, -EINVAL);
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, ScheduleBindingAndStartAreAtomicAtQueueLimit)
{
    switch_attach();
    switch_drain();
    for (unsigned i = 0; i < 20; ++i) {
        ASSERT_EQ(switch_filter(), 0);
        ASSERT_EQ(switch_schedule(i % 2), 0);
    }
    switch_drain();
    ASSERT_EQ(switch_firmware.schedules.size(), 1u);
    EXPECT_EQ(switch_firmware.schedules[0].slots[0].chanspec, 0u);
    EXPECT_TRUE(switch_state().ready);
    ASSERT_EQ(switch_firmware.bindings.size(), 1u);
    const auto &commands = switch_firmware.controls;
    EXPECT_EQ(commands[commands.size() - 3].operation, SWITCH_A3_INSTALL_SCHEDULE);
    EXPECT_EQ(commands[commands.size() - 2].operation, SWITCH_A3_BIND_RINGS);
    EXPECT_EQ(commands.back().operation, SWITCH_A3_START);
}

TEST_F(SwitchA3Radio, BindingUsesActualRingRangeBeforeStart)
{
    switch_ready();
    ASSERT_EQ(switch_firmware.bindings.size(), 1u);
    const auto &binding = switch_firmware.bindings[0];
    EXPECT_EQ(binding.first_ring, 3u);
    EXPECT_EQ(binding.ring_count, 4u);
    EXPECT_EQ(binding.max_frame, 1800u);
    EXPECT_EQ(binding.credits, 16u);
    EXPECT_EQ(binding.reserved, 0u);
    EXPECT_EQ(binding.reserved2, 0u);
    const auto &requests = switch_firmware.controls;
    ASSERT_GE(requests.size(), 3u);
    const auto &install = requests[requests.size() - 3];
    const auto &bind = requests[requests.size() - 2];
    const auto &start = requests.back();
    EXPECT_EQ(install.operation, SWITCH_A3_INSTALL_SCHEDULE);
    EXPECT_EQ(bind.operation, SWITCH_A3_BIND_RINGS);
    EXPECT_EQ(start.operation, SWITCH_A3_START);
    EXPECT_EQ(install.config_generation, bind.config_generation);
    EXPECT_EQ(bind.config_generation, start.config_generation);
    EXPECT_EQ(bind.session, start.session);
}

TEST_F(SwitchA3Radio, BindingFailureBlocksStartAndOperationalReadiness)
{
    switch_ready();
    switch_firmware.controls.clear();
    switch_firmware.bindings.clear();
    switch_firmware.bind_failure = -2;
    switch_firmware.during_control = [&](const switch_a3_control &request) {
        if (request.operation == SWITCH_A3_BIND_RINGS)
            EXPECT_FALSE(switch_state().ready);
    };
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.bindings.size(), 1u);
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_state().error, -EINVAL);
    for (const auto &request : switch_firmware.controls)
        EXPECT_NE(request.operation, SWITCH_A3_START);
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_state().error, -EINVAL);
}

TEST_F(SwitchA3Radio, NoAllocatedRingsRefusesScheduleWithoutFirmwareCommands)
{
    switch_attach(0);
    switch_drain();
    ASSERT_EQ(switch_filter(), 0);
    switch_drain();
    const auto commands = switch_firmware.controls.size();
    EXPECT_EQ(switch_schedule(), -EOPNOTSUPP);
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size(), commands);
    EXPECT_TRUE(switch_firmware.bindings.empty());
    EXPECT_FALSE(switch_state().ready);
}

TEST_F(SwitchA3Radio, DmaBackpressureAndDuplicateCompletionsPreserveCredits)
{
    switch_firmware.credits = 1;
    switch_ready();
    switch_firmware.dma_refusals = 1;
    switch_test_core_lock = true;
    const int id = switch_send();
    ASSERT_GT(id, 0);
    EXPECT_EQ(switch_send(), -ENOBUFS);
    EXPECT_TRUE(switch_firmware.dma.empty());
    switch_test_core_lock = false;
    switch_drain();
    EXPECT_TRUE(switch_firmware.dma.empty());
    EXPECT_EQ(switch_state().tx_credits, 0u);
    switch_wlan_a3_radio_dma_ready();
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 1u);
    const auto packet = switch_firmware.dma[0];
    switch_complete(packet);
    EXPECT_EQ(switch_state().tx_credits, 1u);
    const auto events = switch_firmware.events.size();
    switch_complete(packet);
    EXPECT_EQ(switch_firmware.events.size(), events);
    EXPECT_EQ(switch_state().tx_credits, 1u);
}

TEST_F(SwitchA3Radio, NativeRateAndFiniteDeadlineMatchFirmwareSubmissionContract)
{
    switch_ready();
    uint8_t frame[64] = {0x08};
    frame[4] = 1;
    const auto state = switch_state();
    swlan_tx_req request = {};
    request.frame = frame;
    request.len = sizeof frame;
    request.freq_mhz = 2437;
    request.rate_mcs = 0xff;
    request.flags = SWLAN_TX_NO_ACK;
    request.generation = state.generation;
    request.clock_epoch = state.clock.epoch;
    ASSERT_GT(switch_wlan_a3_radio_tx(&request), 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 1u);
    switch_a3_tx_header header = {};
    ASSERT_TRUE(switch_a3_tx_decode(switch_firmware.dma[0].data(), switch_firmware.dma[0].size(), state.generation,
                                    state.clock.epoch, &header));
    EXPECT_EQ(header.rate, 12u);
    EXPECT_TRUE(header.flags & SWITCH_A3_TX_ON_CHANNEL_ONLY);
    EXPECT_GT(header.expiry_tsf, state.clock.tsf_us);
    request.rate_mcs = 0;
    EXPECT_EQ(switch_wlan_a3_radio_tx(&request), -EOPNOTSUPP);
    request.rate_mcs = 0xff;
    frame[4] = 2;
    EXPECT_EQ(switch_wlan_a3_radio_tx(&request), -EOPNOTSUPP);
}

TEST_F(SwitchA3Radio, DmaReadyDuringRefusalIsNotLost)
{
    switch_ready();
    switch_firmware.dma_refusals = 1;
    switch_firmware.signal_dma_inside = true;
    ASSERT_GT(switch_send(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.dma.size(), 1u);
}

TEST_F(SwitchA3Radio, MissingTxStatusExpiresOnceAndReplaysAfterProvenRetirement)
{
    switch_firmware.credits = 1;
    switch_ready();
    const int id = switch_send();
    ASSERT_GT(id, 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 1u);
    EXPECT_EQ(switch_state().tx_credits, 0u);
    switch_test_now_ns += 100000000;
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    switch_test_now_ns += 1100000000;
    switch_drain();
    EXPECT_EQ(switch_state().tx_credits, 1u);
    EXPECT_TRUE(switch_state().ready);
    unsigned expired = 0;
    for (const auto &event : switch_firmware.events) {
        EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
        expired += event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(id) && event.status == ETIME;
    }
    EXPECT_EQ(expired, 1u);
    const auto events = switch_firmware.events.size();
    switch_complete(switch_firmware.dma[0]);
    switch_test_now_ns += 2000000000;
    switch_drain();
    EXPECT_EQ(switch_firmware.events.size(), events);
    EXPECT_EQ(switch_firmware.dma.size(), 1u);
}

TEST_F(SwitchA3Radio, QueuedDmaCannotTransmitAfterItsDeadline)
{
    switch_ready();
    switch_firmware.dma_refusals = 100;
    const int id = switch_send();
    ASSERT_GT(id, 0);
    switch_drain();
    EXPECT_TRUE(switch_firmware.dma.empty());
    switch_test_now_ns += 100000000;
    switch_drain();
    switch_firmware.dma_refusals = 0;
    switch_wlan_a3_radio_dma_ready();
    switch_drain();
    EXPECT_TRUE(switch_firmware.dma.empty());
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    unsigned expired = 0;
    for (const auto &event : switch_firmware.events)
        expired +=
            event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(id) && event.status == ETIMEDOUT;
    EXPECT_EQ(expired, 1u);
}

TEST_F(SwitchA3Radio, FailedTimeoutCleanupRequiresFreshFirmwareInsteadOfReopenLoop)
{
    switch_ready();
    ASSERT_GT(switch_send(), 0);
    switch_drain();
    switch_firmware.stop_failure = -2;
    switch_test_now_ns += 1200000000;
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_state().tx_credits, 0u);
    EXPECT_EQ(switch_wlan_a3_radio_clock(), -ENXIO);
    EXPECT_EQ(switch_filter(), -ENXIO);
    unsigned recovery = 0;
    for (const auto &event : switch_firmware.events)
        recovery += event.type == SWLAN_AWDL_RECOVERY_REQUIRED;
    EXPECT_EQ(recovery, 1u);
    const auto events = switch_firmware.events.size();
    switch_test_now_ns += 2000000000;
    switch_drain();
    EXPECT_EQ(switch_firmware.events.size(), events);
    switch_firmware.stop_failure = 0;
    switch_wlan_a3_radio_lost();
    switch_ready();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, UnicastCompletionRequiresActualAcknowledgement)
{
    switch_ready();
    ASSERT_GT(switch_send(true), 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 1u);
    switch_complete(switch_firmware.dma[0]);
    ASSERT_GE(switch_firmware.events.size(), 1u);
    EXPECT_EQ(switch_firmware.events.back().type, SWLAN_AWDL_TXDONE);
    EXPECT_EQ(switch_firmware.events.back().status, EIO);
    ASSERT_GT(switch_send(true), 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 2u);
    switch_complete(switch_firmware.dma[1], SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
    EXPECT_EQ(switch_firmware.events.back().type, SWLAN_AWDL_TXDONE);
    EXPECT_EQ(switch_firmware.events.back().status, 0u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.tx_records, 2u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.tx_sent, 2u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.tx_ack_missing, 1u);
    switch_complete(switch_firmware.dma[1]);
    EXPECT_EQ(switch_a3_host::gDiagnostics.tx_rejected, 1u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.tx_sent, 2u);
}

TEST_F(SwitchA3Radio, StopIsAcceptedEvenWhenControlQueueIsFull)
{
    switch_ready();
    for (unsigned i = 0; i < 16; ++i)
        ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_wlan_a3_radio_close(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_STOP);
    EXPECT_FALSE(switch_state().ready);
}

TEST_F(SwitchA3Radio, FailedOrdinaryStopRequiresRecoveryAndCannotReopen)
{
    switch_ready();
    switch_firmware.stop_failure = -2;
    EXPECT_EQ(switch_wlan_a3_radio_close(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    unsigned recovery = 0;
    for (const auto &event : switch_firmware.events)
        recovery += event.type == SWLAN_AWDL_RECOVERY_REQUIRED;
    EXPECT_EQ(recovery, 1u);
    const size_t controls = switch_firmware.controls.size();
    switch_test_now_ns += 2000000000;
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size(), controls);
    EXPECT_LT(switch_filter(), 0);
}

TEST_F(SwitchA3Radio, StopAndAddressChangeCancelQueuedRequestsOnce)
{
    switch_ready();
    const int first = switch_send();
    ASSERT_GT(first, 0);
    ASSERT_EQ(switch_wlan_a3_radio_close(), 0);
    switch_drain();
    EXPECT_TRUE(switch_firmware.dma.empty());
    unsigned cancelled = 0;
    for (const auto &event : switch_firmware.events)
        cancelled +=
            event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(first) && event.status == ECANCELED;
    EXPECT_EQ(cancelled, 1u);
    EXPECT_FALSE(switch_state().ready);
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    const int second = switch_send();
    ASSERT_GT(second, 0);
    const uint8_t changed[6] = {2, 20, 21, 22, 23, 24};
    ASSERT_EQ(switch_wlan_a3_radio_filter(changed, awdl_bssid, 0), 0);
    switch_drain();
    cancelled = 0;
    for (const auto &event : switch_firmware.events)
        cancelled +=
            event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(second) && event.status == ECANCELED;
    EXPECT_EQ(cancelled, 1u);
    EXPECT_TRUE(switch_firmware.dma.empty());
}

TEST_F(SwitchA3Radio, CancelReportsTransferredRequestsAsPossiblySent)
{
    switch_ready();
    const int transferred = switch_send();
    ASSERT_GT(transferred, 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 1u);
    const int queued = switch_send();
    ASSERT_GT(queued, 0);
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.dma.size(), 1u);
    std::vector<std::pair<int, uint16_t>> reports;
    for (const auto &event : switch_firmware.events)
        if (event.type == SWLAN_AWDL_TXDONE)
            reports.emplace_back(static_cast<int>(event.id), event.status);
    std::sort(reports.begin(), reports.end());
    const std::vector<std::pair<int, uint16_t>> expected = {{transferred, ETIME}, {queued, ECANCELED}};
    EXPECT_EQ(reports, expected);
}

TEST_F(SwitchA3Radio, ClockEpochChangesDiscardEarlierBurstAndInvalidateConfiguration)
{
    switch_ready();
    unsigned samples = 0;
    switch_firmware.during_control = [&](const switch_a3_control &request) {
        if (request.operation == SWITCH_A3_GET_CLOCK && ++samples == 2) {
            switch_firmware.epoch = 2;
            switch_firmware.delay_ns = 200000;
        }
    };
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_state().clock.epoch, 2u);
    EXPECT_TRUE(switch_state().ready);
    switch_firmware.during_control = {};
    switch_firmware.tsf_offset += 10000;
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_state().clock.epoch, 3u);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, CalibrationKeepsNewerFaultEvenWhenTheEarliestSampleWasBest)
{
    switch_ready();
    unsigned samples = 0;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (control.operation == SWITCH_A3_GET_CLOCK && ++samples == 2) {
            switch_firmware.delay_ns += 100000;
            switch_firmware.state = SWITCH_A3_FAULTED;
            switch_firmware.applied = 0;
            switch_firmware.fault = -1;
        }
    };
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(samples, 3u);
    EXPECT_EQ(switch_state().error, -EIO);
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_STOP);
}

TEST_F(SwitchA3Radio, CalibrationCannotPublishAnEpochOlderThanAnInterleavedNotice)
{
    switch_ready();
    const auto before = switch_state();
    unsigned samples = 0;
    switch_firmware.after_reply = [&](const switch_a3_control &control) {
        if (control.operation == SWITCH_A3_GET_CLOCK && ++samples == 3) {
            ++switch_firmware.epoch;
            switch_firmware.state = SWITCH_A3_STOPPED;
            switch_firmware.applied = 0;
            switch_state_notice(-25);
        }
    };
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    unsigned stale = 0;
    for (const auto &event : switch_firmware.events)
        stale += event.type == SWLAN_AWDL_CLOCK_CHANGED && event.status == ESTALE;
    EXPECT_EQ(stale, 1u);
    EXPECT_EQ(switch_state().clock.epoch, before.clock.epoch + 1);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, RefreshAdoptsExternalConfigurationWithoutClaimingReady)
{
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    switch_firmware.applied = 5;
    switch_firmware.features = 0;
    ASSERT_EQ(switch_wlan_a3_radio_refresh(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    ASSERT_EQ(switch_filter(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.back().config_generation, 6u);
}

TEST_F(SwitchA3Radio, OrdinaryPowerCycleKeepsSessionAndRejectsOldWork)
{
    switch_ready();
    const auto before = switch_state();
    bool power_cycled = false;
    switch_firmware.during_control = [&](const switch_a3_control &) {
        if (power_cycled)
            return;
        power_cycled = true;
        switch_wlan_a3_radio_power(false);
        EXPECT_FALSE(switch_state().ready);
        EXPECT_EQ(switch_send(), -EAGAIN);
        ++switch_firmware.epoch;
        switch_firmware.applied = 0;
        switch_firmware.state = SWITCH_A3_STOPPED;
        switch_wlan_a3_radio_power(true);
    };
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    const auto after = switch_state();
    EXPECT_EQ(before.generation, after.generation);
    EXPECT_EQ(after.clock.epoch, before.clock.epoch + 1);
    EXPECT_TRUE(after.ready);
    EXPECT_FALSE(after.error);
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    unsigned down = 0, up = 0;
    for (const auto &event : switch_firmware.events) {
        down += event.type == SWLAN_AWDL_RADIO_DOWN;
        up += event.type == SWLAN_AWDL_RADIO_UP;
    }
    EXPECT_EQ(down, 1u);
    EXPECT_EQ(up, 1u);
}

TEST_F(SwitchA3Radio, ReconfigurationWaitsForRealRfAndDmaRetirement)
{
    switch_ready();
    const int id = switch_send();
    ASSERT_GT(id, 0);
    switch_drain();
    const auto packet = switch_firmware.dma[0];
    const auto configurations = switch_firmware.schedules.size();
    switch_firmware.stop_failure = -16;
    switch_firmware.transport_idle = 0;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_firmware.schedules.size(), configurations);
    switch_complete(packet);
    switch_drain();
    EXPECT_EQ(switch_firmware.schedules.size(), configurations);
    switch_firmware.stop_failure = 0;
    switch_firmware.fault = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    switch_state_notice();
    switch_drain();
    EXPECT_EQ(switch_firmware.schedules.size(), configurations);
    switch_firmware.transport_idle = 1;
    switch_wlan_a3_radio_dma_ready();
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_firmware.schedules.size(), configurations + 1);
    unsigned completed = 0;
    for (const auto &event : switch_firmware.events)
        completed += event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(id);
    EXPECT_EQ(completed, 1u);
    const auto events = switch_firmware.events.size();
    switch_complete(packet);
    EXPECT_EQ(switch_firmware.events.size(), events);
}

TEST_F(SwitchA3Radio, MissingCanceledStatusDoesNotBlockProvenRfAndDmaRetirement)
{
    switch_ready();
    const int id = switch_send();
    ASSERT_GT(id, 0);
    switch_drain();
    ASSERT_EQ(switch_firmware.dma.size(), 1u);
    const auto packet = switch_firmware.dma[0];
    switch_firmware.stop_failure = -16;
    switch_firmware.transport_idle = 0;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();

    switch_firmware.stop_failure = switch_firmware.fault = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    switch_state_notice();
    switch_drain();
    EXPECT_EQ(switch_firmware.transport_idle_calls, 1u);
    EXPECT_EQ(switch_send(), -EAGAIN);
    EXPECT_EQ(switch_firmware.schedules.size(), 1u);
    EXPECT_EQ(switch_firmware.dma.size(), 1u);

    switch_firmware.transport_idle = 1;
    switch_wlan_a3_radio_dma_ready();
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    EXPECT_EQ(switch_firmware.schedules.size(), 2u);
    unsigned canceled = 0;
    for (const auto &event : switch_firmware.events)
        canceled += event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(id) && event.status == ETIME;
    EXPECT_EQ(canceled, 1u);
    const auto events = switch_firmware.events.size();
    switch_complete(packet);
    EXPECT_EQ(switch_firmware.events.size(), events);
}

TEST_F(SwitchA3Radio, StateNoticesRejectForeignEpochAndNeverInventReadiness)
{
    switch_firmware.epoch = 2;
    switch_ready();
    const auto before = switch_state();
    switch_firmware.state = SWITCH_A3_FAULTED;
    switch_state_notice(-1, before.generation + 1);
    EXPECT_TRUE(switch_state().ready);
    switch_state_notice(-1, before.generation, before.clock.epoch - 1);
    EXPECT_TRUE(switch_state().ready);
    switch_firmware.fault = -1;
    switch_state_notice(-1, before.generation, before.clock.epoch);
    EXPECT_FALSE(switch_state().ready);
    switch_drain();
    EXPECT_EQ(switch_state().error, -EIO);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_STOP);
    unsigned recovery = 0, fault = 0;
    for (const auto &event : switch_firmware.events) {
        recovery += event.type == SWLAN_AWDL_RECOVERY_REQUIRED;
        fault += event.type == SWLAN_AWDL_CONFIG_CHANGED && event.status == EIO;
    }
    EXPECT_EQ(recovery, 0u);
    EXPECT_EQ(fault, 1u);
    switch_firmware.state = SWITCH_A3_RUNNING;
    switch_state_notice();
    EXPECT_FALSE(switch_state().ready);
}

TEST_F(SwitchA3Radio, SupersededRunningNoticeDoesNotWithdrawCurrentReadiness)
{
    switch_ready();
    const uint32_t previous = switch_firmware.applied;
    ASSERT_EQ(switch_schedule(true), 0);
    switch_drain();
    ASSERT_TRUE(switch_state().ready);
    ASSERT_GT(switch_firmware.applied, previous);
    switch_state_notice(0, 0, 0, previous);
    EXPECT_TRUE(switch_state().ready);
    EXPECT_GT(switch_state().tx_credits, 0u);
}

TEST_F(SwitchA3Radio, LateFaultNoticeCannotReplaceAppliedConfiguration)
{
    switch_ready();
    const auto previous = switch_firmware.revision;
    ASSERT_EQ(switch_schedule(true), 0);
    switch_drain();
    const auto before = switch_state();
    ASSERT_TRUE(before.ready);
    switch_state_notice(-1, before.generation, before.clock.epoch, 0, previous);
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().applied_generation, before.applied_generation);
}

TEST_F(SwitchA3Radio, NoLegalSocialChannelsPreventsStart)
{
    switch_firmware.legal_social_channels = 0;
    switch_attach();
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_TRUE(switch_state().social_channels_valid);
    EXPECT_EQ(switch_state().social_channels, 0u);
    EXPECT_FALSE(switch_state().ready);
    for (const auto &control : switch_firmware.controls)
        EXPECT_NE(control.operation, SWITCH_A3_START);
}

TEST_F(SwitchA3Radio, ParkedRegulatorySnapshotRefreshesOnceOnStationResume)
{
    switch_firmware.legal_social_channels = 0;
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    ASSERT_TRUE(switch_state().social_channels_valid);
    ASSERT_EQ(switch_state().social_channels, 0u);
    const auto commands = switch_firmware.controls.size();
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    switch_firmware.legal_social_channels = SWITCH_A3_SOCIAL_6;
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    ASSERT_EQ(switch_firmware.controls.size(), commands + 1);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_GET_STATE);
    EXPECT_EQ(switch_state().social_channels, SWITCH_A3_SOCIAL_6);
    EXPECT_FALSE(switch_state().ready);
}

TEST_F(SwitchA3Radio, CachedClockExpiryRefusesTxUntilANewBoundedSample)
{
    switch_ready();
    switch_test_now_ns += 2000000000ULL;
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_send(), -EAGAIN);
    EXPECT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    EXPECT_GT(switch_send(), 0);
}

TEST_F(SwitchA3Radio, FailedEarlyRenewalPreservesCurrentAppliedRadioUntilExpiry)
{
    switch_ready();
    const auto before = switch_state();
    const auto commands = switch_firmware.controls.size();
    switch_firmware.delay_ns = 3000000;
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    const auto retained = switch_state();
    EXPECT_TRUE(retained.ready);
    EXPECT_EQ(retained.error, 0);
    EXPECT_EQ(retained.applied_generation, before.applied_generation);
    EXPECT_EQ(retained.clock.host_ns, before.clock.host_ns);
    EXPECT_EQ(retained.clock.epoch, before.clock.epoch);
    ASSERT_EQ(switch_firmware.controls.size(), commands + 3);
    for (size_t index = commands; index < switch_firmware.controls.size(); ++index)
        EXPECT_EQ(switch_firmware.controls[index].operation, SWITCH_A3_GET_CLOCK);
    ASSERT_FALSE(switch_firmware.events.empty());
    EXPECT_EQ(switch_firmware.events.back().type, SWLAN_AWDL_CLOCK_CHANGED);
    EXPECT_EQ(switch_firmware.events.back().status, EAGAIN);
    switch_test_now_ns = before.clock.host_ns + 2000000000ULL;
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_send(), -EAGAIN);
    switch_firmware.delay_ns = 100000;
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    const auto renewed = switch_state();
    EXPECT_TRUE(renewed.ready);
    EXPECT_EQ(renewed.applied_generation, before.applied_generation);
    EXPECT_EQ(renewed.clock.epoch, before.clock.epoch);
    EXPECT_GT(renewed.clock.host_ns, before.clock.host_ns);
    ASSERT_EQ(switch_firmware.controls.size(), commands + 6);
    for (size_t index = commands + 3; index < switch_firmware.controls.size(); ++index)
        EXPECT_EQ(switch_firmware.controls[index].operation, SWITCH_A3_GET_CLOCK);
}

TEST_F(SwitchA3Radio, TwentyEarlyRenewalsKeepTheSameAppliedRadioReady)
{
    switch_ready();
    const auto initial = switch_state();
    const auto commands = switch_firmware.controls.size();
    constexpr unsigned renewals = 20;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        EXPECT_EQ(control.operation, SWITCH_A3_GET_CLOCK);
        EXPECT_TRUE(switch_state().ready);
        EXPECT_EQ(switch_state().applied_generation, initial.applied_generation);
    };
    for (unsigned remaining = renewals; remaining; --remaining) {
        const auto before = switch_state();
        struct switch_awdl_radio_clock clock = {};
        ASSERT_EQ(switch_awdl_radio_clock_update(&clock, before.clock.tsf_us, before.clock.host_ns,
                                                 before.clock.uncertainty_ns, before.clock.epoch, switch_test_now_ns),
                  1);
        const uint64_t deadline = switch_awdl_radio_clock_deadline(&clock);
        ASSERT_GT(deadline, switch_test_now_ns);
        switch_test_now_ns = deadline;
        ASSERT_TRUE(switch_awdl_radio_clock_try_renew(&clock, switch_test_now_ns));
        ASSERT_TRUE(switch_state().ready);
        ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
        switch_drain();
        const auto after = switch_state();
        ASSERT_TRUE(after.ready);
        ASSERT_EQ(after.applied_generation, initial.applied_generation);
        ASSERT_EQ(after.clock.epoch, initial.clock.epoch);
        ASSERT_GT(after.clock.host_ns, before.clock.host_ns);
    }
    EXPECT_EQ(switch_firmware.controls.size(), commands + renewals * 3);
}

TEST_F(SwitchA3Radio, FailedRenewalStillRetiresAConfirmedFirmwareFault)
{
    switch_ready();
    switch_firmware.delay_ns = 3000000;
    switch_firmware.state = SWITCH_A3_FAULTED;
    switch_firmware.applied = 0;
    switch_firmware.fault = -1;
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_state().error, -EIO);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_STOP);
}

TEST_F(SwitchA3Radio, StateRefreshCannotOverwriteHostReservationsWithCredits)
{
    switch_ready();
    for (unsigned i = 0; i < 16; ++i)
        ASSERT_GT(switch_send(), 0);
    ASSERT_EQ(switch_wlan_a3_radio_refresh(), 0);
    switch_drain();
    EXPECT_EQ(switch_state().tx_credits, 0u);
    EXPECT_EQ(switch_send(), -ENOBUFS);
    ASSERT_EQ(switch_firmware.dma.size(), 16u);
    switch_complete(switch_firmware.dma[0]);
    EXPECT_EQ(switch_state().tx_credits, 1u);
}

TEST_F(SwitchA3Radio, StationMutationParksAndResumesDesiredSchedule)
{
    switch_ready();
    const auto schedules = switch_firmware.schedules.size();
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_INSTALL_SCHEDULE);
    EXPECT_EQ(switch_firmware.schedules.size(), schedules + 1);
    switch_drain();
    EXPECT_EQ(switch_firmware.schedules.size(), schedules + 1);
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_firmware.schedules.size(), schedules + 2);
}

TEST_F(SwitchA3Radio, DormantAttachStationScanAndPowerCycleDoNotSendControls)
{
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    switch_wlan_a3_radio_station_resume();
    switch_wlan_a3_radio_power(false);
    switch_wlan_a3_radio_power(true);
    switch_drain();
    EXPECT_TRUE(switch_firmware.controls.empty());
    EXPECT_EQ(switch_firmware.transport_idle_calls, 0u);
    EXPECT_FALSE(switch_state().error);
}

TEST_F(SwitchA3Radio, StationScanDefersQueuedConfigurationWithoutStop)
{
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    switch_firmware.controls.clear();
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    switch_drain();
    EXPECT_TRUE(switch_firmware.controls.empty());
    EXPECT_EQ(switch_firmware.transport_idle_calls, 0u);
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    ASSERT_EQ(switch_firmware.controls.size(), 4u);
    EXPECT_EQ(switch_firmware.controls.front().operation, SWITCH_A3_CONFIGURE);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, ReadOnlyControlInFlightDoesNotBlockStationPause)
{
    switch_attach();
    bool paused = false;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (!paused && control.operation == SWITCH_A3_GET_CLOCK) {
            ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
            paused = true;
        }
    };
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_TRUE(paused);
    ASSERT_EQ(switch_firmware.controls.size(), 3u);
    for (const auto &control : switch_firmware.controls)
        EXPECT_EQ(control.operation, SWITCH_A3_GET_CLOCK);
    EXPECT_EQ(switch_firmware.transport_idle_calls, 0u);
    switch_wlan_a3_radio_station_resume();
}

TEST_F(SwitchA3Radio, SupersededFirstConfigureStillRequiresStopAndDmaRetirement)
{
    switch_attach();
    bool superseded = false;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (!superseded && control.operation == SWITCH_A3_CONFIGURE) {
            superseded = true;
            ASSERT_EQ(switch_schedule(true), 0);
        }
    };
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    ASSERT_TRUE(superseded);
    ASSERT_EQ(switch_firmware.controls.size(), 9u);
    EXPECT_EQ(switch_firmware.controls[3].operation, SWITCH_A3_CONFIGURE);
    EXPECT_EQ(switch_firmware.controls[4].operation, SWITCH_A3_STOP);
    EXPECT_EQ(switch_firmware.controls[5].operation, SWITCH_A3_CONFIGURE);
    EXPECT_EQ(switch_firmware.transport_idle_calls, 1u);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, FailedFirstConfigureStillBlocksStationUntilStop)
{
    switch_attach();
    switch_firmware.failure = -2;
    ASSERT_EQ(switch_filter(), 0);
    switch_drain();
    ASSERT_EQ(switch_state().error, -EINVAL);
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_STOP);
    EXPECT_EQ(switch_firmware.transport_idle_calls, 1u);
    switch_firmware.failure = 0;
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_CONFIGURE);
}

TEST_F(SwitchA3Radio, FirstConfigureInFlightKeepsStationPausedUntilFirmwareLoss)
{
    switch_attach();
    bool waited = false;
    const uint32_t old = switch_state().generation;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (control.operation != SWITCH_A3_CONFIGURE || control.session != old)
            return;
        switch_test_sleep_action = [&] {
            waited = true;
            switch_wlan_a3_radio_lost();
            switch_attach();
        };
        EXPECT_EQ(switch_wlan_a3_radio_station_prepare(), -ENXIO);
    };
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_TRUE(waited);
    EXPECT_NE(switch_state().generation, old);
    for (const auto &control : switch_firmware.controls)
        EXPECT_NE(control.operation, SWITCH_A3_STOP);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, PendingControlCanCompleteAfterTheFormerPauseDeadline)
{
    switch_ready();
    switch_firmware.during_control = [](const switch_a3_control &control) {
        if (control.operation != SWITCH_A3_STOP)
            return;
        switch_test_now_ns += 1600000000ULL;
        while (switch_test_run_one()) {
        }
        for (const auto &event : switch_firmware.events)
            EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
    };
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    EXPECT_FALSE(switch_state().error);
    switch_firmware.during_control = {};
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, CalibrationAfterStationParkDoesNotSpendAnOwnershipDeadline)
{
    switch_ready();
    ASSERT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    bool advanced = false;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (control.operation != SWITCH_A3_GET_CLOCK || advanced)
            return;
        advanced = true;
        switch_test_now_ns += 1600000000ULL;
        while (switch_test_run_one()) {
        }
        for (const auto &event : switch_firmware.events)
            EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
    };
    switch_test_now_ns += 2000000000ULL;
    switch_wlan_a3_radio_station_resume();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_TRUE(advanced);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, StationMutationWaitsForNativeBusyRetirementNotice)
{
    switch_ready();
    ASSERT_GT(switch_send(), 0);
    switch_drain();
    const auto packet = switch_firmware.dma[0];
    switch_firmware.schedule_busy = 1;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (control.operation == SWITCH_A3_INSTALL_SCHEDULE && switch_firmware.schedule_busy) {
            switch_test_sleep_action = [&] {
                switch_complete(packet);
                switch_state_notice();
            };
        }
    };
    EXPECT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    EXPECT_TRUE(switch_state().ready);
    switch_firmware.during_control = {};
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, StationMutationFailsClosedOnUnretiredOwnership)
{
    switch_ready();
    ASSERT_GT(switch_send(), 0);
    switch_drain();
    switch_firmware.schedule_busy = 1;
    switch_firmware.stop_failure = -16;
    EXPECT_EQ(switch_wlan_a3_radio_station_prepare(), -ETIMEDOUT);
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_filter(), -ENXIO);
}

TEST_F(SwitchA3Radio, StationPrepareTimesOutAndRequiresRecoveryWhenFirmwareStallsWithoutTx)
{
    switch_ready();
    switch_firmware.schedule_busy = 1;
    EXPECT_EQ(switch_wlan_a3_radio_station_prepare(), -ETIMEDOUT);
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_state().error, -ETIMEDOUT);
    EXPECT_EQ(switch_filter(), -ENXIO);
    unsigned recovery = 0;
    for (const auto &event : switch_firmware.events)
        recovery += event.type == SWLAN_AWDL_RECOVERY_REQUIRED;
    EXPECT_EQ(recovery, 1u);
}

TEST_F(SwitchA3Radio, StationPauseHandlesBusyWithInFlightNoticeAndDoesNotChurnWhilePaused)
{
    switch_ready();
    switch_firmware.schedule_busy = 1;
    switch_firmware.during_control = [&](const switch_a3_control &control) {
        if (control.operation == SWITCH_A3_INSTALL_SCHEDULE && switch_firmware.schedule_busy)
            switch_state_notice();
    };
    EXPECT_EQ(switch_wlan_a3_radio_station_prepare(), 0);
    switch_firmware.during_control = {};
    const size_t controlsWhilePaused = switch_firmware.controls.size();
    switch_state_notice();
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size(), controlsWhilePaused);
    switch_wlan_a3_radio_station_resume();
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, UnicastDataUsesAdaptiveOfdmRatesAndActionStaysAt6Mbps)
{
    switch_ready();
    auto sendFrame = [&](uint8_t fc0, uint8_t dst0, uint32_t flags, size_t len = 300) -> uint32_t {
        std::vector<uint8_t> frame(len, 0);
        frame[0] = fc0;
        frame[4] = dst0;
        memcpy(frame.data() + 16, awdl_bssid, 6);
        const auto state = switch_state();
        swlan_tx_req req = {};
        req.frame = frame.data();
        req.len = frame.size();
        req.freq_mhz = 2437;
        req.rate_mcs = 0xff;
        req.flags = flags;
        req.deadline_tsf = state.clock.tsf_us + 65536;
        req.generation = state.generation;
        req.clock_epoch = state.clock.epoch;
        const size_t before = switch_firmware.dma.size();
        EXPECT_GT(switch_wlan_a3_radio_tx(&req), 0);
        switch_drain();
        EXPECT_EQ(switch_firmware.dma.size(), before + 1);
        switch_a3_tx_header hdr = {};
        EXPECT_TRUE(switch_a3_tx_decode(switch_firmware.dma.back().data(), switch_firmware.dma.back().size(),
                                        state.generation, state.clock.epoch, &hdr));
        return hdr.rate;
    };

    EXPECT_EQ(sendFrame(0xd0, 1, SWLAN_TX_NO_ACK, 64), 12u);
    switch_complete(switch_firmware.dma.back());
    EXPECT_EQ(sendFrame(0x08, 1, SWLAN_TX_NO_ACK, 64), 12u);
    switch_complete(switch_firmware.dma.back());

    /* Small ACKed unicast frames (e.g. QUIC ACKs) also advance rate so RX-heavy AirDrop does not pin at 6 Mbps. */
    for (unsigned i = 0; i < switch_a3_host::kDataRateStepUpAcks; ++i) {
        EXPECT_EQ(sendFrame(0x08, 2, 0, 64), 0x01010006u);
        switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
    }
    EXPECT_EQ(sendFrame(0x08, 2, 0, 64), 0x01010007u);
    switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID);
    /* Fewer than kDataRateStepDownMisses unacked frames must not drop rate. */
    for (unsigned i = 1; i < switch_a3_host::kDataRateStepDownMisses; ++i) {
        EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010007u);
        switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID);
    }

    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010006u);
    std::vector<std::vector<uint8_t>> mcs6;
    for (unsigned i = 0; i < switch_a3_host::kDataRateStepDownMisses; ++i) {
        if (i)
            EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010006u);
        mcs6.push_back(switch_firmware.dma.back());
    }
    for (const auto &pkt : mcs6)
        switch_complete(pkt, SWITCH_A3_TX_ACK_VALID);

    /* Non-air failures (expired, cancelled, TX_FAILED) must not penalize the PHY rate. */
    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010005u);
    switch_complete(switch_firmware.dma.back(), 0, SWITCH_A3_TX_EXPIRED);
    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010005u);
    switch_complete(switch_firmware.dma.back(), 0, SWITCH_A3_TX_CANCELLED);
    for (unsigned i = 0; i < switch_a3_host::kDataRateStepDownMisses + 1; ++i) {
        EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010005u);
        switch_complete(switch_firmware.dma.back(), 0, SWITCH_A3_TX_FAILED);
    }

    for (unsigned i = 0; i < switch_a3_host::kDataRateStepUpAcks; ++i) {
        EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010005u);
        switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
    }
    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010006u);
    switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);

    switch_wlan_a3_radio_power(false);
    switch_wlan_a3_radio_power(true);
    switch_drain();
    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010006u);
    switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
    for (unsigned i = 1; i < switch_a3_host::kDataRateStepUpAcks; ++i) {
        EXPECT_EQ(sendFrame(0x08, 2, 0), 0x01010006u);
        switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
    }
    for (const uint32_t rate : {0x01010007u, 0x0101000bu, 0x0101000cu, 0x0101000du, 0x0101000eu, 0x0101000fu}) {
        for (unsigned i = 0; i < switch_a3_host::kDataRateStepUpAcks; ++i) {
            EXPECT_EQ(sendFrame(0x08, 2, 0), rate);
            switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
        }
    }
    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x0181000fu);
    switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
    for (unsigned i = 0; i < switch_a3_host::kDataRateStepDownMisses; ++i) {
        EXPECT_EQ(sendFrame(0x08, 2, 0), 0x0181000fu);
        switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID);
    }
    EXPECT_EQ(sendFrame(0x08, 2, 0), 0x0101000fu);
    switch_complete(switch_firmware.dma.back(), SWITCH_A3_TX_ACK_VALID | SWITCH_A3_TX_ACKED);
}

TEST_F(SwitchA3Radio, BusyControlBacksOffBeforeReplaying)
{
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    switch_firmware.schedule_busy = 1;
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    const size_t controlsAtBusy = switch_firmware.controls.size();

    /* Before 25 ms backoff elapses, no retry control may fire. */
    switch_test_now_ns += 10000000ULL;
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size(), controlsAtBusy);
    EXPECT_FALSE(switch_state().ready);

    /* After 25 ms backoff elapses, the replay succeeds cleanly. */
    switch_test_now_ns += 20000000ULL;
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, FullmacEventDispatchesWithoutLock)
{
    switch_ready();
    unsigned received = 0;
    uint8_t seenType = 0;
    auto cb = [](void *ctx, const void *raw, size_t len) {
        EXPECT_EQ(switch_test_adapter_locks, 0u);
        ASSERT_EQ(len, sizeof(switch_a3_awdl_event));
        auto *out = static_cast<std::pair<unsigned *, uint8_t *> *>(ctx);
        switch_a3_awdl_event ev = {};
        memcpy(&ev, raw, sizeof ev);
        ++(*out->first);
        *out->second = ev.type;
    };
    std::pair<unsigned *, uint8_t *> ctx{&received, &seenType};
    ASSERT_EQ(switch_wlan_a3_radio_fullmac_events(cb, &ctx), 0);

    switch_a3_awdl_event ev = {};
    ev.magic = SWITCH_A3_AWDL_EVENT_MAGIC;
    ev.version = SWITCH_A3_AWDL_EVENT_VERSION;
    ev.size = sizeof ev;
    ev.type = SWITCH_A3_AWDL_EVT_PEER_UP;
    EXPECT_TRUE(switch_wlan_a3_radio_frame(reinterpret_cast<const uint8_t *>(&ev), sizeof ev));
    EXPECT_EQ(received, 1u);
    EXPECT_EQ(seenType, SWITCH_A3_AWDL_EVT_PEER_UP);
    ASSERT_EQ(switch_wlan_a3_radio_fullmac_events(nullptr, nullptr), 0);
}

TEST_F(SwitchA3Radio, DesiredSessionIsRestoredAutomaticallyAfterFirmwareRecovery)
{
    switch_ready();
    const auto old = switch_state();
    switch_wlan_a3_radio_lost();
    switch_firmware.applied = switch_firmware.bound_generation = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    switch_attach();
    switch_drain();
    EXPECT_NE(switch_state().generation, old.generation);
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, OrdinaryFirmwareDownNoticeDoesNotLatchChipRecovery)
{
    switch_ready();
    const auto before = switch_state();
    switch_wlan_a3_radio_power(false);
    ++switch_firmware.epoch;
    switch_firmware.applied = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    switch_state_notice(-25);
    switch_wlan_a3_radio_power(true);
    switch_drain();
    EXPECT_EQ(switch_state().generation, before.generation);
    EXPECT_EQ(switch_state().clock.epoch, before.clock.epoch + 1);
    EXPECT_TRUE(switch_state().ready);
    for (const auto &event : switch_firmware.events)
        EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
}

TEST_F(SwitchA3Radio, MissingNativeStopRetirementHasOneBoundedRecoveryDeadline)
{
    switch_ready();
    switch_firmware.stop_failure = -16;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    const auto commands = switch_firmware.controls.size();
    switch_test_now_ns += 1000000000ULL;
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size(), commands);
    switch_test_now_ns += 600000000ULL;
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    unsigned recovery = 0;
    for (const auto &event : switch_firmware.events)
        recovery += event.type == SWLAN_AWDL_RECOVERY_REQUIRED;
    EXPECT_EQ(recovery, 1u);
    switch_test_now_ns += 2000000000ULL;
    switch_drain();
    ASSERT_EQ(switch_firmware.controls.size(), commands + 1);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_GET_STATE);
}

TEST_F(SwitchA3Radio, DroppedStoppedNoticeReconcilesAtDeadlineWithoutReset)
{
    switch_ready();
    switch_firmware.stop_failure = -16;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    const auto commands = switch_firmware.controls.size();
    switch_firmware.stop_failure = switch_firmware.fault = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    switch_test_now_ns += 1600000000ULL;
    switch_drain();
    ASSERT_GT(switch_firmware.controls.size(), commands);
    EXPECT_EQ(switch_firmware.controls[commands].operation, SWITCH_A3_GET_STATE);
    unsigned checks = 0;
    for (const auto &control : switch_firmware.controls)
        checks += control.operation == SWITCH_A3_GET_STATE;
    EXPECT_EQ(checks, 1u);
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_firmware.schedules.size(), 2u);
    for (const auto &event : switch_firmware.events)
        EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
}

TEST_F(SwitchA3Radio, StoppedSnapshotFromOlderOwnerCannotReleaseCurrentFirmware)
{
    switch_ready();
    switch_firmware.stop_failure = -16;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    const auto commands = switch_firmware.controls.size();
    switch_firmware.stop_failure = switch_firmware.fault = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    ASSERT_GT(switch_firmware.state_generation, 1u);
    --switch_firmware.state_generation;
    switch_test_now_ns += 1600000000ULL;
    switch_drain();
    EXPECT_EQ(switch_state().error, -ETIMEDOUT);
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_firmware.transport_idle_calls, 0u);
    ASSERT_EQ(switch_firmware.controls.size(), commands + 1);
    EXPECT_EQ(switch_firmware.controls.back().operation, SWITCH_A3_GET_STATE);
    EXPECT_EQ(switch_firmware.schedules.size(), 1u);
}

TEST_F(SwitchA3Radio, NewDesiredScheduleWaitsForTheOwnerBeingChecked)
{
    switch_ready();
    switch_firmware.stop_failure = -16;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    switch_firmware.stop_failure = switch_firmware.fault = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    unsigned checks = 0;
    switch_firmware.during_control = [&](const switch_a3_control &request) {
        if (request.operation == SWITCH_A3_GET_STATE) {
            ++checks;
            EXPECT_EQ(switch_firmware.transport_idle_calls, 0u);
            EXPECT_EQ(switch_schedule(), 0);
        } else if (request.operation == SWITCH_A3_CONFIGURE || request.operation == SWITCH_A3_START) {
            EXPECT_EQ(switch_firmware.transport_idle_calls, 1u);
        }
    };
    switch_test_now_ns += 1600000000ULL;
    switch_drain();
    EXPECT_EQ(checks, 1u);
    EXPECT_EQ(switch_firmware.transport_idle_calls, 1u);
    EXPECT_TRUE(switch_state().ready);
    ASSERT_EQ(switch_firmware.schedules.size(), 2u);
    EXPECT_NE(switch_firmware.schedules.back().slots[0].chanspec, 0u);
    for (const auto &event : switch_firmware.events)
        EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
}

TEST_F(SwitchA3Radio, NewerStoppedNoticeDuringFinalCheckRetiresCurrentOwner)
{
    switch_ready();
    switch_firmware.stop_failure = -16;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    switch_firmware.stop_failure = switch_firmware.fault = 0;
    switch_firmware.state = SWITCH_A3_STOPPED;
    unsigned checks = 0;
    switch_firmware.after_reply = [&](const switch_a3_control &request) {
        if (request.operation == SWITCH_A3_GET_STATE) {
            ++checks;
            switch_state_notice();
        }
    };
    switch_test_now_ns += 1600000000ULL;
    switch_drain();
    EXPECT_EQ(checks, 1u);
    EXPECT_EQ(switch_firmware.transport_idle_calls, 1u);
    EXPECT_TRUE(switch_state().ready);
    for (const auto &event : switch_firmware.events)
        EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
}

TEST_F(SwitchA3Radio, StopRetirementNoticeCanPrecedeItsBusyReply)
{
    switch_ready();
    switch_firmware.stop_failure = -16;
    bool notified = false;
    switch_firmware.after_reply = [&](const switch_a3_control &control) {
        if (!notified && control.operation == SWITCH_A3_STOP) {
            notified = true;
            switch_firmware.stop_failure = 0;
            switch_firmware.state = SWITCH_A3_STOPPED;
            switch_firmware.fault = -1;
            switch_state_notice(-1);
        }
    };
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    EXPECT_TRUE(notified);
    EXPECT_TRUE(switch_state().ready);
    for (const auto &event : switch_firmware.events)
        EXPECT_NE(event.type, SWLAN_AWDL_RECOVERY_REQUIRED);
}

TEST_F(SwitchA3Radio, RawRxRequiresAppliedGenerationAndStripsRetainedFcs)
{
    switch_ready();
    ASSERT_EQ(switch_wlan_a3_radio_rx(switch_receive, nullptr), 0);
    switch_a3_raw_rx rx = {};
    rx.magic = SWITCH_A3_RAW_RX_MAGIC;
    rx.version = SWITCH_A3_RAW_RX_VERSION;
    rx.header_bytes = sizeof rx;
    rx.frame_bytes = 28;
    rx.flags = SWITCH_A3_RX_FCS_PRESENT;
    rx.session = switch_state().generation;
    rx.clock_epoch = switch_state().clock.epoch;
    rx.config_generation = switch_firmware.applied;
    rx.chanspec = switch_firmware.schedules.back().slots[0].chanspec;
    rx.tsf = switch_state().clock.tsf_us;
    std::vector<uint8_t> packet(sizeof rx + rx.frame_bytes, 0xab);
    memcpy(packet.data(), &rx, sizeof rx);
    switch_test_now_ns += 30000000000ULL;
    ASSERT_TRUE(switch_state().ready);
    ASSERT_EQ(switch_state().tx_credits, 0u);
    ASSERT_EQ(switch_send(), -EAGAIN);
    EXPECT_TRUE(switch_wlan_a3_radio_frame(packet.data(), packet.size()));
    ASSERT_EQ(switch_firmware.received, 1u);
    EXPECT_EQ(switch_firmware.received_frame.size(), 24u);
    EXPECT_EQ(switch_firmware.received_meta.tsf, rx.tsf);
    EXPECT_EQ(switch_firmware.received_meta.generation, rx.session);
    EXPECT_EQ(switch_firmware.received_meta.clock_epoch, rx.clock_epoch);
    EXPECT_EQ(switch_firmware.received_meta.applied_generation, rx.config_generation);
    EXPECT_EQ(switch_firmware.received_meta.freq_mhz, 2437u);
    ++rx.config_generation;
    memcpy(packet.data(), &rx, sizeof rx);
    EXPECT_TRUE(switch_wlan_a3_radio_frame(packet.data(), packet.size()));
    EXPECT_EQ(switch_firmware.received, 1u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.rx_stale, 1u);
    --rx.config_generation;
    rx.reserved = 1;
    memcpy(packet.data(), &rx, sizeof rx);
    EXPECT_TRUE(switch_wlan_a3_radio_frame(packet.data(), packet.size()));
    EXPECT_EQ(switch_a3_host::gDiagnostics.rx_invalid, 1u);
    rx.reserved = 0;
    memcpy(packet.data(), &rx, sizeof rx);
    ASSERT_EQ(switch_wlan_a3_radio_close(), 0);
    EXPECT_TRUE(switch_wlan_a3_radio_frame(packet.data(), packet.size()));
    EXPECT_EQ(switch_firmware.received, 1u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.rx_records, 4u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.rx_delivered, 1u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.rx_unready, 1u);
}

TEST_F(SwitchA3Radio, DiagnosticClockSuffixRepeatsEveryThirtySecondsWithoutExtraControls)
{
    switch_ready();
    const size_t initial = switch_firmware.controls.size();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size() - initial, 3u);
    EXPECT_EQ(switch_firmware.diagnostic_calls, 1u);
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.diagnostic_calls, 1u);
    for (unsigned index = 0; index < 10; ++index) {
        switch_test_now_ns += 30000000000ULL;
        ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
        switch_drain();
        EXPECT_TRUE(switch_state().ready);
    }
    EXPECT_EQ(switch_firmware.diagnostic_calls, 11u);
    EXPECT_EQ(switch_a3_host::gDiagnostics.requests, 11u);
    SwitchWLANA3Diagnostics budget = {};
    budget.requests = 1;
    budget.requested_ns = switch_test_now_ns;
    EXPECT_FALSE(switch_a3_diagnostic_due(budget, switch_test_now_ns - 1));
    EXPECT_FALSE(switch_a3_diagnostic_due(budget, switch_test_now_ns + 29999999999ULL));
    EXPECT_TRUE(switch_a3_diagnostic_due(budget, switch_test_now_ns + 30000000000ULL));
}

TEST_F(SwitchA3Radio, DiagnosticStatusCountsDecodedOutcomes)
{
    switch_ready();
    const uint16_t reported[] = {0, ETIMEDOUT, ECANCELED, EPROTO};
    for (int32_t status = SWITCH_A3_TX_SENT; status <= SWITCH_A3_TX_FAILED; ++status) {
        const int id = switch_send();
        ASSERT_GT(id, 0);
        switch_drain();
        switch_complete(switch_firmware.dma.back(), 0, status);
        unsigned done = 0;
        for (const auto &event : switch_firmware.events)
            done += event.type == SWLAN_AWDL_TXDONE && event.id == static_cast<uint32_t>(id) &&
                    event.status == reported[status - SWITCH_A3_TX_SENT];
        EXPECT_EQ(done, 1u) << status;
    }
    const auto &diagnostic = switch_a3_host::gDiagnostics;
    EXPECT_EQ(diagnostic.tx_records, 4u);
    EXPECT_EQ(diagnostic.tx_rejected, 0u);
    EXPECT_EQ(diagnostic.tx_sent, 1u);
    EXPECT_EQ(diagnostic.tx_expired, 1u);
    EXPECT_EQ(diagnostic.tx_cancelled, 1u);
    EXPECT_EQ(diagnostic.tx_failed, 1u);
    EXPECT_EQ(diagnostic.tx_last_status, static_cast<uint32_t>(SWITCH_A3_TX_FAILED));
}

TEST_F(SwitchA3Radio, InvalidDiagnosticSuffixDoesNotInvalidateClock)
{
    switch_ready();
    for (unsigned fault = 0; fault < 7; ++fault) {
        SCOPED_TRACE(fault);
        switch_a3_host::gDiagnostics = {};
        switch_firmware.diagnostic_bytes = fault == 0 ? 0 : fault == 1 ? 5 : sizeof(struct switch_a3_diagnostic);
        switch_firmware.diagnostic_modify = [fault](struct switch_a3_diagnostic &snapshot) {
            if (fault == 2)
                ++snapshot.version;
            if (fault == 3)
                ++snapshot.session;
            if (fault == 4)
                ++snapshot.clock_epoch;
            if (fault == 5)
                ++snapshot.request_id;
            if (fault == 6)
                ++snapshot.state_revision;
        };
        switch_test_log.clear();
        ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
        switch_drain();
        EXPECT_TRUE(switch_state().ready);
        unsigned missing = 0, summaries = 0;
        for (const auto &line : switch_test_log) {
            missing += line.find("A3 diagnostic unavailable:") != std::string::npos;
            summaries += line.find("A3 diagnostic TX:") != std::string::npos;
        }
        EXPECT_EQ(missing, 1u);
        EXPECT_EQ(summaries, 0u);
        switch_test_now_ns += 30000000000ULL;
    }
}

TEST_F(SwitchA3Radio, FailedClockReplyStillExportsCausalDiagnostic)
{
    switch_ready();
    switch_firmware.clock_failure = -1;
    switch_firmware.diagnostic_modify = [](struct switch_a3_diagnostic &snapshot) {
        snapshot.first_fault.sequence = 1;
        snapshot.first_fault.reason = SWITCH_A3_FAULT_CLOCK_UNSTABLE;
        snapshot.first_fault.native_error = -1;
        snapshot.pm_status = 0x80;
        snapshot.pm_reason = SWITCH_A3_PM_STATUS_REJECTED;
    };
    switch_test_log.clear();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    unsigned causes = 0, pm = 0;
    for (const auto &line : switch_test_log) {
        causes += line.find("A3 diagnostic cause first:") != std::string::npos;
        pm += line.find("status 0x80 reason 3") != std::string::npos;
    }
    EXPECT_EQ(causes, 1u);
    EXPECT_EQ(pm, 1u);
}

TEST_F(SwitchA3Radio, StaleDiagnosticReplyDoesNotConsumeNewSessionBudget)
{
    switch_ready();
    bool replaced = false;
    switch_firmware.after_reply = [&](const switch_a3_control &request) {
        if (request.operation == SWITCH_A3_GET_CLOCK && !replaced) {
            replaced = true;
            switch_wlan_a3_radio_lost();
            switch_firmware.applied = switch_firmware.bound_generation = 0;
            switch_firmware.state = SWITCH_A3_STOPPED;
            switch_attach();
        }
    };
    switch_test_log.clear();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_TRUE(replaced);
    EXPECT_EQ(switch_a3_host::gDiagnostics.requests, 0u);
    for (const auto &line : switch_test_log)
        EXPECT_EQ(line.find("A3 diagnostic TX:"), std::string::npos);
    switch_firmware.after_reply = {};
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    ASSERT_TRUE(switch_state().ready);
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_a3_host::gDiagnostics.requests, 1u);
}

TEST_F(SwitchA3Radio, UnavailableClockCoalescesRequestsAndCanBeRetried)
{
    switch_firmware.delay_ns = 3000000;
    switch_attach();
    ASSERT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    const auto commands = switch_firmware.controls.size();
    EXPECT_EQ(switch_state().error, 0);
    EXPECT_FALSE(switch_state().ready);
    for (unsigned i = 0; i < 10; ++i)
        EXPECT_EQ(switch_wlan_a3_radio_clock(), 0);
    switch_drain();
    EXPECT_EQ(switch_firmware.controls.size(), commands + 3);
    switch_firmware.delay_ns = 100000;
    ASSERT_EQ(switch_filter(), 0);
    ASSERT_EQ(switch_schedule(), 0);
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
}

TEST_F(SwitchA3Radio, TerminalTransportResourceFailureRequestsRecovery)
{
    switch_ready();
    switch_firmware.transport_idle = -EIO;
    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    EXPECT_FALSE(switch_state().ready);
    EXPECT_EQ(switch_filter(), -ENXIO);
    unsigned recovery = 0;
    for (const auto &event : switch_firmware.events)
        recovery += event.type == SWLAN_AWDL_RECOVERY_REQUIRED;
    EXPECT_EQ(recovery, 1u);
}

TEST_F(SwitchA3Radio, FullmacDataCapsDisablesClockPollAndPreservesCreditsAfterStaleWindow)
{
    switch_firmware.features =
        SWITCH_A3_FEATURE_REQUIRED | SWITCH_A3_FEATURE_FULLMAC_AWDL | SWITCH_A3_FEATURE_FULLMAC_DATA;
    switch_ready();
    swlan_awdl_caps caps = {};
    ASSERT_TRUE(switch_wlan_a3_radio_caps(&caps));
    EXPECT_EQ(caps.has_fullmac_awdl, 1u);
    EXPECT_EQ(caps.has_fullmac_data, 1u);
    EXPECT_EQ(caps.has_tsf_clock, 0u);
    EXPECT_EQ(switch_state().tx_credits, 16u);

    switch_firmware.controls.clear();
    switch_test_now_ns += 5000000000ULL;
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().tx_credits, 16u);

    ASSERT_EQ(switch_refilter(), 0);
    switch_drain();
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    unsigned clocks = 0;
    for (const auto &control : switch_firmware.controls)
        clocks += control.operation == SWITCH_A3_GET_CLOCK;
    EXPECT_EQ(clocks, 0u);

    switch_firmware.controls.clear();
    bool injectedStale = false;
    switch_firmware.during_control = [&](const switch_a3_control &request) {
        if (!injectedStale && request.operation == SWITCH_A3_CONFIGURE) {
            injectedStale = true;
            ++switch_firmware.epoch;
            switch_firmware.failure = SWITCH_A3_CLOCK_STALE;
        } else if (request.operation == SWITCH_A3_GET_CLOCK) {
            switch_firmware.failure = 0;
        }
    };
    ASSERT_EQ(switch_filter(), 0);
    switch_drain();
    EXPECT_TRUE(injectedStale);
    EXPECT_TRUE(switch_state().ready);
    EXPECT_EQ(switch_state().clock.epoch, 2u);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    clocks = 0;
    for (const auto &control : switch_firmware.controls)
        clocks += control.operation == SWITCH_A3_GET_CLOCK;
    EXPECT_EQ(clocks, 3u);
    switch_firmware.during_control = {};
}

TEST_F(SwitchA3Radio, DirectEthTxFillsOnceWithoutTimerOrRateMutationAndHandlesErrors)
{
    switch_firmware.features =
        SWITCH_A3_FEATURE_REQUIRED | SWITCH_A3_FEATURE_FULLMAC_AWDL | SWITCH_A3_FEATURE_FULLMAC_DATA;
    switch_ready();
    switch_firmware.events.clear();
    switch_firmware.dma.clear();
    const uint8_t initialRate = switch_a3_host::gDataRateIndex;
    EXPECT_FALSE(switch_tx_expiry_pending());

    std::vector<uint8_t> eth(128, 0);
    eth[0] = 0x3a;
    eth[1] = 0xd6;
    eth[12] = 0x86;
    eth[13] = 0xdd;
    for (size_t i = 14; i < eth.size(); ++i)
        eth[i] = static_cast<uint8_t>(i * 3 + 1);

    struct CopyCtx {
        const std::vector<uint8_t> *buf;
        unsigned calls = 0;
        bool fail = false;
    } copyCtx{&eth};

    const auto copyFn = [](void *raw, uint8_t *dst, size_t len) -> size_t {
        auto *c = static_cast<CopyCtx *>(raw);
        ++c->calls;
        if (c->fail || len != c->buf->size())
            return 0;
        memcpy(dst, c->buf->data(), len);
        return len;
    };

    ASSERT_EQ(switch_wlan_a3_radio_tx_eth(copyFn, &copyCtx, eth.size()), 0);
    EXPECT_EQ(copyCtx.calls, 1u);
    EXPECT_FALSE(switch_tx_expiry_pending());
    EXPECT_EQ(switch_state().tx_credits, 15u);
    ASSERT_EQ(switch_firmware.dma.size(), 1u);

    switch_a3_tx_header tx = {};
    ASSERT_TRUE(switch_a3_tx_decode(switch_firmware.dma[0].data(), switch_firmware.dma[0].size(),
                                    switch_state().generation, switch_state().clock.epoch, &tx));
    EXPECT_EQ(tx.flags,
              static_cast<uint32_t>(SWITCH_A3_TX_ETHERNET | SWITCH_A3_TX_RELATIVE_TTL | SWITCH_A3_TX_ON_CHANNEL_ONLY));
    EXPECT_EQ(tx.clock_epoch, 0u);
    EXPECT_EQ(tx.schedule_generation, 0u);
    EXPECT_EQ(tx.earliest_tsf, 0u);
    EXPECT_EQ(tx.expiry_tsf, 1000000u);
    EXPECT_EQ(tx.rate, 0u);
    EXPECT_EQ(tx.chanspec, 0u);
    EXPECT_EQ(tx.frame_bytes, eth.size());
    EXPECT_EQ(memcmp(switch_firmware.dma[0].data() + 14 + sizeof tx, eth.data(), eth.size()), 0);

    switch_complete(switch_firmware.dma[0], SWITCH_A3_TX_ACK_VALID, SWITCH_A3_TX_SENT);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    EXPECT_EQ(switch_a3_host::gDataRateIndex, initialRate);
    EXPECT_EQ(switch_a3_host::gDataMissStreak, 0u);
    EXPECT_TRUE(switch_firmware.events.empty());

    // Pre-validate firmware failures echo the active (epoch, schedule) identity rather than (0, 0).
    ASSERT_EQ(switch_wlan_a3_radio_tx_eth(copyFn, &copyCtx, eth.size()), 0);
    EXPECT_EQ(switch_state().tx_credits, 15u);
    switch_a3_tx_header tx2 = {};
    memcpy(&tx2, switch_firmware.dma.back().data() + 14, sizeof tx2);
    switch_a3_tx_status earlyFail = {};
    earlyFail.magic = SWITCH_A3_TX_STATUS_MAGIC;
    earlyFail.version = SWITCH_A3_WIRE_VERSION;
    earlyFail.header_bytes = earlyFail.total_bytes = sizeof earlyFail;
    earlyFail.session = tx2.session;
    earlyFail.clock_epoch = switch_firmware.epoch;
    earlyFail.schedule_generation = switch_firmware.applied;
    earlyFail.request_id = tx2.request_id;
    earlyFail.status = SWITCH_A3_TX_FAILED;
    EXPECT_TRUE(switch_wlan_a3_radio_frame(reinterpret_cast<const uint8_t *>(&earlyFail), sizeof earlyFail));
    EXPECT_EQ(switch_state().tx_credits, 16u);
    EXPECT_TRUE(switch_firmware.events.empty());

    copyCtx.fail = true;
    EXPECT_EQ(switch_wlan_a3_radio_tx_eth(copyFn, &copyCtx, eth.size()), -EIO);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    copyCtx.fail = false;

    const unsigned callsBefore = copyCtx.calls;
    switch_firmware.dma_refusals = 1;
    EXPECT_EQ(switch_wlan_a3_radio_tx_eth(copyFn, &copyCtx, eth.size()), -ENOBUFS);
    EXPECT_EQ(copyCtx.calls, callsBefore);
    EXPECT_EQ(switch_state().tx_credits, 16u);

    switch_firmware.dma_direct_fail_after_fill = 1;
    EXPECT_EQ(switch_wlan_a3_radio_tx_eth(copyFn, &copyCtx, eth.size()), -ENOBUFS);
    EXPECT_EQ(switch_state().tx_credits, 16u);

    ASSERT_EQ(switch_wlan_a3_radio_tx_eth(copyFn, &copyCtx, eth.size()), 0);
    ASSERT_EQ(switch_wlan_a3_radio_close(), 0);
    switch_drain();
    for (const auto &event : switch_firmware.events)
        EXPECT_NE(event.type, SWLAN_AWDL_TXDONE);
}

TEST_F(SwitchA3Radio, EthRxLoanDeliversZeroCopyAndFallsBackToCopyCallback)
{
    switch_firmware.features =
        SWITCH_A3_FEATURE_REQUIRED | SWITCH_A3_FEATURE_FULLMAC_AWDL | SWITCH_A3_FEATURE_FULLMAC_DATA;
    switch_ready();

    struct EthRxState {
        unsigned loanCalls = 0, copyCalls = 0;
        bool acceptLoan = true;
        uint8_t *loanBase = nullptr;
        uint32_t loanOffset = 0, loanId = 0;
        size_t loanLen = 0;
        std::vector<uint8_t> copied;
    } state;

    const auto copyCb = [](void *raw, const uint8_t *eth, size_t len) {
        EXPECT_EQ(switch_test_adapter_locks, 0u);
        auto *s = static_cast<EthRxState *>(raw);
        ++s->copyCalls;
        s->copied.assign(eth, eth + len);
    };
    const auto loanCb = [](void *raw, uint8_t *base, uint32_t offset, size_t len, size_t, uint32_t id,
                           swlan_rx_release_fn, void *) -> bool {
        EXPECT_EQ(switch_test_adapter_locks, 0u);
        auto *s = static_cast<EthRxState *>(raw);
        ++s->loanCalls;
        if (!s->acceptLoan)
            return false;
        s->loanBase = base;
        s->loanOffset = offset;
        s->loanLen = len;
        s->loanId = id;
        return true;
    };
    const auto releaseCb = [](void *, uint32_t) {};

    ASSERT_EQ(switch_wlan_a3_radio_eth_rx(copyCb, loanCb, &state), 0);

    std::vector<uint8_t> dmaBuf(2048, 0);
    constexpr uint32_t kOff = 16;
    std::vector<uint8_t> eth(64, 0x42);
    switch_a3_raw_rx rx = {};
    rx.magic = SWITCH_A3_RAW_RX_MAGIC;
    rx.version = SWITCH_A3_RAW_RX_VERSION;
    rx.header_bytes = sizeof rx;
    rx.frame_bytes = static_cast<uint16_t>(eth.size());
    rx.flags = SWITCH_A3_RX_ETHERNET;
    rx.session = switch_state().generation;
    rx.clock_epoch = switch_state().clock.epoch;
    rx.config_generation = switch_firmware.applied;
    rx.tsf = switch_state().clock.tsf_us + 100;
    memcpy(dmaBuf.data() + kOff, &rx, sizeof rx);
    memcpy(dmaBuf.data() + kOff + sizeof rx, eth.data(), eth.size());

    EXPECT_TRUE(switch_wlan_a3_radio_rx_eth_loan(dmaBuf.data(), kOff, sizeof rx + eth.size(), dmaBuf.size(), 9,
                                                 releaseCb, nullptr));
    EXPECT_EQ(state.loanCalls, 1u);
    EXPECT_EQ(state.copyCalls, 0u);
    EXPECT_EQ(state.loanBase, dmaBuf.data());
    EXPECT_EQ(state.loanOffset, kOff + sizeof rx);
    EXPECT_EQ(state.loanLen, eth.size());
    EXPECT_EQ(state.loanId, 9u);

    rx.flags = SWITCH_A3_RX_FCS_PRESENT;
    memcpy(dmaBuf.data() + kOff, &rx, sizeof rx);
    EXPECT_FALSE(switch_wlan_a3_radio_rx_eth_loan(dmaBuf.data(), kOff, sizeof rx + eth.size(), dmaBuf.size(), 10,
                                                  releaseCb, nullptr));
    EXPECT_EQ(state.loanCalls, 1u);

    rx.flags = SWITCH_A3_RX_ETHERNET;
    memcpy(dmaBuf.data() + kOff, &rx, sizeof rx);
    state.acceptLoan = false;
    EXPECT_FALSE(switch_wlan_a3_radio_rx_eth_loan(dmaBuf.data(), kOff, sizeof rx + eth.size(), dmaBuf.size(), 11,
                                                  releaseCb, nullptr));
    EXPECT_EQ(state.loanCalls, 2u);
    EXPECT_TRUE(switch_wlan_a3_radio_frame(dmaBuf.data() + kOff, sizeof rx + eth.size()));
    EXPECT_EQ(state.copyCalls, 1u);
    EXPECT_EQ(state.copied, eth);
    ASSERT_EQ(switch_wlan_a3_radio_eth_rx(nullptr, nullptr, nullptr), 0);
}

TEST_F(SwitchA3Radio, BatchEthTxStopsAtCreditsWithoutOverDequeueAndWakesOnReady)
{
    switch_firmware.features =
        SWITCH_A3_FEATURE_REQUIRED | SWITCH_A3_FEATURE_FULLMAC_AWDL | SWITCH_A3_FEATURE_FULLMAC_DATA;
    switch_ready();
    switch_firmware.events.clear();
    switch_firmware.dma.clear();
    switch_firmware.dma_batch_calls = 0;

    unsigned wakeCalls = 0;
    const auto wakeCb = [](void *raw) {
        EXPECT_EQ(switch_test_adapter_locks, 0u);
        ++*static_cast<unsigned *>(raw);
    };
    ASSERT_EQ(switch_wlan_a3_radio_tx_ready(wakeCb, &wakeCalls), 0);

    struct QueueCtx {
        std::vector<std::vector<uint8_t>> frames;
        size_t head = 0;
        unsigned calls = 0;
    } q;

    for (unsigned i = 0; i < 24; ++i) {
        std::vector<uint8_t> eth(96, 0);
        eth[0] = 0x3a;
        eth[1] = 0xd6;
        eth[12] = 0x86;
        eth[13] = 0xdd;
        eth[14] = static_cast<uint8_t>(i);
        q.frames.push_back(std::move(eth));
    }
    const auto nextFn = [](void *raw, uint8_t *dst, size_t room) -> size_t {
        auto *c = static_cast<QueueCtx *>(raw);
        ++c->calls;
        if (c->head >= c->frames.size())
            return 0;
        const auto &frame = c->frames[c->head];
        if (frame.size() > room)
            return 0;
        ++c->head;
        memcpy(dst, frame.data(), frame.size());
        return frame.size();
    };

    EXPECT_EQ(switch_wlan_a3_radio_tx_eth_batch(nextFn, &q, 32), 16u);
    EXPECT_EQ(switch_firmware.dma_batch_calls, 1u);
    EXPECT_EQ(q.calls, 16u);
    EXPECT_EQ(q.head, 16u);
    EXPECT_EQ(switch_state().tx_credits, 0u);
    EXPECT_FALSE(switch_tx_expiry_pending());
    ASSERT_EQ(switch_firmware.dma.size(), 16u);
    EXPECT_EQ(wakeCalls, 0u);

    switch_complete(switch_firmware.dma[0], SWITCH_A3_TX_ACK_VALID, SWITCH_A3_TX_SENT);
    EXPECT_EQ(switch_state().tx_credits, 1u);
    EXPECT_EQ(wakeCalls, 1u);

    switch_complete(switch_firmware.dma[1], SWITCH_A3_TX_ACK_VALID, SWITCH_A3_TX_SENT);
    EXPECT_EQ(switch_state().tx_credits, 2u);
    EXPECT_EQ(wakeCalls, 1u);

    for (unsigned i = 2; i < 16; ++i)
        switch_complete(switch_firmware.dma[i], SWITCH_A3_TX_ACK_VALID, SWITCH_A3_TX_SENT);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    EXPECT_EQ(wakeCalls, 1u);

    switch_firmware.dma.clear();
    switch_firmware.dma_batch_calls = 0;
    q.calls = 0;
    EXPECT_EQ(switch_wlan_a3_radio_tx_eth_batch(nextFn, &q, 32), 8u);
    EXPECT_EQ(switch_firmware.dma_batch_calls, 1u);
    EXPECT_EQ(q.calls, 9u);
    EXPECT_EQ(q.head, 24u);
    EXPECT_EQ(switch_state().tx_credits, 8u);
    ASSERT_EQ(switch_firmware.dma.size(), 8u);
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(switch_firmware.dma[i][14 + sizeof(switch_a3_tx_header) + 14], static_cast<uint8_t>(16 + i));

    for (unsigned i = 0; i < 8; ++i)
        switch_complete(switch_firmware.dma[i], SWITCH_A3_TX_ACK_VALID, SWITCH_A3_TX_SENT);
    EXPECT_EQ(switch_state().tx_credits, 16u);
    EXPECT_EQ(wakeCalls, 1u);

    switch_firmware.dma.clear();
    q.head = 0;
    q.calls = 0;
    switch_firmware.dma_batch_limit = 3;
    EXPECT_EQ(switch_wlan_a3_radio_tx_eth_batch(nextFn, &q, 32), 3u);
    switch_firmware.dma_batch_limit = 0;
    EXPECT_EQ(q.calls, 3u);
    EXPECT_EQ(q.head, 3u);
    EXPECT_EQ(switch_state().tx_credits, 13u);

    switch_wlan_a3_radio_tx_wake();
    EXPECT_EQ(wakeCalls, 2u);

    switch_firmware.dma_direct_fail_after_fill = 1;
    q.calls = 0;
    const unsigned radioRunsBefore = switch_firmware.radio_run_calls;
    EXPECT_EQ(switch_wlan_a3_radio_tx_eth_batch(nextFn, &q, 32), 0u);
    EXPECT_EQ(switch_firmware.radio_run_calls, radioRunsBefore + 1u);
    EXPECT_EQ(switch_firmware.radio_lock_depth, 0u);
    EXPECT_EQ(q.calls, 1u);
    EXPECT_EQ(switch_state().tx_credits, 13u);

    ASSERT_EQ(switch_wlan_a3_radio_tx_ready(nullptr, nullptr), 0);
}

#include "switch_wlan_a3_schedule_cases.h"
#include "switch_wlan_a3_clock_cases.h"
}

uint16_t swlan_awdl_infra_freq(void)
{
    return 2437;
}

int switch_wlan_a3_control(const void *data, size_t length, void *out, size_t capacity, size_t *returned)
{
    EXPECT_FALSE(switch_test_core_lock);
    EXPECT_EQ(switch_test_adapter_locks, 0u);
    switch_a3_control request;
    memcpy(&request, data, sizeof request);
    EXPECT_EQ(length, request.total_bytes);
    switch_firmware.controls.push_back(request);
    if (switch_firmware.during_control)
        switch_firmware.during_control(request);
    if (request.operation == SWITCH_A3_CONFIGURE && request.session != switch_state().generation)
        return -ENXIO;
    switch_a3_reply reply = {};
    reply.magic = SWITCH_A3_REPLY_MAGIC;
    reply.version = SWITCH_A3_WIRE_VERSION;
    reply.header_bytes = sizeof reply;
    reply.total_bytes = sizeof reply;
    reply.request_id = request.request_id;
    reply.session = request.session;
    if (request.operation == SWITCH_A3_GET_CLOCK && switch_firmware.clock_failure)
        reply.status = switch_firmware.clock_failure;
    else if (request.operation == SWITCH_A3_CONFIGURE && switch_firmware.failure)
        reply.status = switch_firmware.failure;
    else if (request.operation == SWITCH_A3_TEST_RECEIVE)
        reply.status = switch_firmware.receive_failure;
    else if (request.operation == SWITCH_A3_STOP && switch_firmware.stop_failure) {
        reply.status = switch_firmware.stop_failure;
        switch_firmware.applied = 0;
        switch_firmware.state = SWITCH_A3_FAULTED;
        switch_firmware.fault = switch_firmware.stop_failure;
    } else if (request.operation == SWITCH_A3_INSTALL_SCHEDULE && switch_firmware.schedule_failure) {
        reply.status = switch_firmware.schedule_failure;
    } else if (request.operation == SWITCH_A3_INSTALL_SCHEDULE && switch_firmware.schedule_busy) {
        --switch_firmware.schedule_busy;
        reply.status = -16;
    } else if (request.operation == SWITCH_A3_CONFIGURE || request.operation == SWITCH_A3_INSTALL_SCHEDULE) {
        switch_firmware.applied = request.config_generation;
        switch_firmware.state_generation = request.config_generation;
        switch_firmware.bound_generation = switch_firmware.state == SWITCH_A3_RUNNING ? request.config_generation : 0;
        switch_firmware.fault = 0;
        if (request.operation == SWITCH_A3_INSTALL_SCHEDULE) {
            switch_a3_schedule schedule = {};
            memcpy(&schedule, static_cast<const uint8_t *>(data) + sizeof request, sizeof schedule);
            switch_firmware.schedules.push_back(schedule);
        }
    } else if (request.operation == SWITCH_A3_BIND_RINGS) {
        switch_a3_ring_binding binding = {};
        if (length != sizeof request + sizeof binding)
            reply.status = -2;
        else {
            memcpy(&binding, static_cast<const uint8_t *>(data) + sizeof request, sizeof binding);
            switch_firmware.bindings.push_back(binding);
            reply.status = switch_firmware.bind_failure;
            if (!reply.status && binding.first_ring && binding.ring_count && binding.max_frame == 1800 &&
                binding.credits && !binding.reserved && !binding.reserved2 &&
                request.config_generation == switch_firmware.applied)
                switch_firmware.bound_generation = request.config_generation;
            else if (!reply.status)
                reply.status = -2;
        }
    } else if (request.operation == SWITCH_A3_START) {
        if (!switch_firmware.bound_generation || switch_firmware.bound_generation != request.config_generation)
            reply.status = -25;
        else
            switch_firmware.state = SWITCH_A3_RUNNING;
    } else if (request.operation == SWITCH_A3_STOP) {
        switch_firmware.state = SWITCH_A3_STOPPED;
        switch_firmware.applied = 0;
        switch_firmware.bound_generation = 0;
        switch_firmware.fault = 0;
    } else if (request.operation == SWITCH_A3_RESET_CLOCK) {
        ++switch_firmware.epoch;
        switch_firmware.applied = 0;
        switch_firmware.state = SWITCH_A3_STOPPED;
    }
    reply.clock_epoch = switch_firmware.epoch;
    reply.applied_generation = switch_firmware.applied;
    reply.state_generation = reply.applied_generation ? reply.applied_generation : switch_firmware.state_generation;
    reply.state_revision = ++switch_firmware.revision;
    reply.fault_status = switch_firmware.fault;
    reply.legal_social_channels = switch_firmware.legal_social_channels;
    reply.state = switch_firmware.state;
    reply.features = switch_firmware.features;
    reply.tx_credits = switch_firmware.credits;
    reply.firmware_generation = 1;
    if (request.operation == SWITCH_A3_TEST_DEADLINE) {
        memcpy(&switch_firmware.snapshot.requested_tsf, static_cast<const uint8_t *>(data) + sizeof request, 8);
        switch_firmware.snapshot.actual_tsf = switch_firmware.snapshot.requested_tsf + 5;
        switch_firmware.snapshot.session_generation = request.session;
        switch_firmware.snapshot.clock_generation = reply.clock_epoch;
        switch_firmware.snapshot.fired = 1;
    }
    switch_test_now_ns += switch_firmware.delay_ns / 2;
    reply.tsf = switch_test_now_ns / 1000 + switch_firmware.tsf_offset;
    switch_test_now_ns += switch_firmware.delay_ns / 2;
    EXPECT_GE(capacity, sizeof reply);
    memcpy(out, &reply, sizeof reply);
    *returned = sizeof reply;
    if ((request.operation == SWITCH_A3_GET_CLOCK || request.operation == SWITCH_A3_GET_STATE) &&
        capacity >= sizeof reply + sizeof(struct switch_a3_diagnostic)) {
        ++switch_firmware.diagnostic_calls;
        struct switch_a3_diagnostic snapshot = {};
        snapshot.magic = SWITCH_A3_DIAGNOSTIC_MAGIC;
        snapshot.version = SWITCH_A3_DIAGNOSTIC_VERSION;
        snapshot.bytes = sizeof snapshot;
        snapshot.session = reply.session;
        snapshot.clock_epoch = reply.clock_epoch;
        snapshot.request_id = reply.request_id;
        snapshot.state_revision = reply.state_revision;
        if (switch_firmware.diagnostic_modify)
            switch_firmware.diagnostic_modify(snapshot);
        const size_t bytes =
            switch_firmware.diagnostic_bytes < sizeof snapshot ? switch_firmware.diagnostic_bytes : sizeof snapshot;
        memcpy(static_cast<uint8_t *>(out) + sizeof reply, &snapshot, bytes);
        *returned += bytes;
    }
    if (switch_firmware.after_reply)
        switch_firmware.after_reply(request);
    return 0;
}

int switch_wlan_a3_dma_tx(const uint8_t *packet, size_t length)
{
    EXPECT_FALSE(switch_test_core_lock);
    EXPECT_EQ(switch_test_adapter_locks, 0u);
    if (switch_firmware.during_dma)
        switch_firmware.during_dma();
    const auto state = switch_state();
    switch_a3_tx_header tx = {};
    if (!state.ready || !switch_a3_tx_decode(packet, length, state.generation, state.clock.epoch, &tx) ||
        !switch_wlan_a3_radio_tx_allowed(packet, length))
        return -EAGAIN;
    if (switch_firmware.dma_refusals) {
        --switch_firmware.dma_refusals;
        if (switch_firmware.signal_dma_inside)
            switch_wlan_a3_radio_dma_ready();
        return -ENOBUFS;
    }
    switch_firmware.dma.emplace_back(packet, packet + length);
    return 0;
}

extern "C" void swlan_radio_run(swlan_radio_work_fn fn, void *ctx)
{
    ++switch_firmware.radio_run_calls;
    ++switch_firmware.radio_lock_depth;
    if (fn)
        fn(ctx);
    --switch_firmware.radio_lock_depth;
}

unsigned switch_wlan_a3_dma_tx_direct_batch(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx,
                                            unsigned max, int *lastError)
{
    EXPECT_FALSE(switch_test_core_lock);
    EXPECT_EQ(switch_test_adapter_locks, 0u);
    EXPECT_GT(switch_firmware.radio_lock_depth, 0u);
    ++switch_firmware.dma_batch_calls;
    if (switch_firmware.during_dma)
        switch_firmware.during_dma();
    if (switch_firmware.dma_refusals) {
        --switch_firmware.dma_refusals;
        if (lastError)
            *lastError = -ENOBUFS;
        return 0;
    }
    unsigned sent = 0;
    int err = 0;
    while (sent < max) {
        if (switch_firmware.dma_batch_limit && sent >= switch_firmware.dma_batch_limit) {
            err = -ENOBUFS;
            break;
        }
        std::vector<uint8_t> buf(2048, 0);
        const size_t n = fill(ctx, buf.data(), buf.size());
        if (!n) {
            if (!sent)
                err = -EAGAIN;
            break;
        }
        if (switch_firmware.dma_direct_fail_after_fill) {
            --switch_firmware.dma_direct_fail_after_fill;
            err = -ENOBUFS;
            break;
        }
        buf.resize(n);
        switch_firmware.dma.push_back(std::move(buf));
        ++sent;
    }
    if (lastError)
        *lastError = err;
    return sent;
}

int switch_wlan_a3_dma_tx_direct(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx)
{
    int err = 0;
    const unsigned sent = switch_wlan_a3_dma_tx_direct_batch(fill, ctx, 1, &err);
    return sent ? 0 : (err ? err : -EAGAIN);
}

int switch_wlan_a3_transport_idle(void)
{
    EXPECT_FALSE(switch_test_core_lock);
    EXPECT_EQ(switch_test_adapter_locks, 0u);
    ++switch_firmware.transport_idle_calls;
    return switch_firmware.transport_idle;
}

void switch_wlan_a3_notify(const swlan_awdl_event *event)
{
    EXPECT_FALSE(switch_test_core_lock);
    EXPECT_EQ(switch_test_adapter_locks, 0u);
    switch_firmware.events.push_back(*event);
}

namespace {
thread_call_t gTestWorkCall;
thread_call_t gTestTimerCall;

void testWorkThunk(void *, void *)
{
    switch_wlan_a3_radio_work();
}

void testTimerThunk(void *, void *)
{
    switch_wlan_a3_radio_expire_tx();
}
}  // namespace

void switch_wlan_a3_schedule_work(void)
{
    if (!gTestWorkCall)
        gTestWorkCall = thread_call_allocate(testWorkThunk, nullptr);
    thread_call_enter(gTestWorkCall);
}

void switch_wlan_a3_arm_timer(uint64_t deadline_ns)
{
    if (!gTestTimerCall)
        gTestTimerCall = thread_call_allocate(testTimerThunk, nullptr);
    thread_call_enter_delayed(gTestTimerCall, deadline_ns);
}

void switch_wlan_a3_cancel_timer(void)
{
    if (gTestTimerCall)
        thread_call_cancel(gTestTimerCall);
}

bool switch_tx_expiry_pending()
{
    return gTestTimerCall && gTestTimerCall->pending;
}

void switch_wlan_a3_control_async(const void *request, size_t length, size_t reply_capacity,
                                  switch_a3_control_done_fn done, void *ctx)
{
    std::vector<uint8_t> reply(reply_capacity, 0);
    size_t returned = 0;
    const uint64_t before = switch_test_now_ns;
    const int error = switch_wlan_a3_control(request, length, reply.data(), reply.size(), &returned);
    const uint64_t after = switch_test_now_ns;
    if (done)
        done(error, reply.data(), returned, before, after, ctx);
}
