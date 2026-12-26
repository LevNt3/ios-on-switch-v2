// en0's data path (drivers/SwitchWLAN/SwitchWLANNet.cpp) between a model of the radio's transmit buffers and a model of
// IONetworkingFamily's queues (switch_wlan_net_stubs.h): every frame crosses once, in order and intact, copied once
// each way; frames wait in the stack's queue while the radio has no buffer; held frames survive a lost buffer and die
// with a purge; the link goes to the controller as IOLinkStatus with the rate; bringing en0 up starts the family's
// output thread, without which no frame ever reaches outputStart.
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>
#include <gtest/gtest.h>
#include "../SwitchWLANAddrMonitor.h"
#include "../SwitchWLANNet.h"
#include "../SwitchWLANStation.h"
#include "switch_wlan_net_stubs.h"

namespace {

IOEthernetController gController;
IOEthernetInterface gInterface;
const swlan_events *gEvents;

// The radio: kBuffers transmit buffers, each written by the driver's fill and freed by a completion.
constexpr unsigned kBuffers = 32;
constexpr size_t kBufferBytes = 1600;
unsigned gFree = kBuffers;
int gStealOne;  // buffers another sender (a handshake frame, AWDL) takes between tx_room and tx_frames
std::vector<std::vector<uint8_t>> gSent;
unsigned gDoorbells;
std::vector<std::vector<uint8_t>> gGroups;
bool gAll;
std::vector<std::vector<uint8_t>> gSetMacCalls;
std::vector<std::vector<uint8_t>> gMacChangedEvents;
int gSetMacError;
ifnet_t gAddrMonitorIfp;
switch_wlan_ipv4_fn gAddrMonitorV4Cb;
switch_wlan_ipv6_fn gAddrMonitorV6Cb;
int gAddrMonitorStartError;
std::vector<std::vector<uint32_t>> gHostIpv4Calls;
std::vector<std::vector<std::array<uint8_t, 16>>> gHostIpv6Calls;
ifnet_t gKeepaliveIfp;
std::vector<uint8_t> gKeepaliveSrcMac;
unsigned gKeepaliveMaxOut;
unsigned gKeepaliveTcpMaxOut;
unsigned gKeepaliveCallCount;
std::vector<swlan_keepalive_frame> gKeepaliveFixture;
std::vector<swlan_tcp_keepalive> gTcpKeepaliveFixture;
ifnet_t gTcpTimeoutIfp;
std::vector<swlan_tcp_keepalive> gTcpTimeoutCalls;
int gTcpTimeoutReturn;
bool gDeferEn0Rx;
unsigned gEn0RxSignals;
bool gInDrainRx;
bool gRxSignalPending;
bool gDeferEn0Events;
unsigned gEn0EventSignals;
bool gInDrainEvents;
bool gEventSignalPending;

std::vector<uint8_t> frame(uint32_t serial, size_t length)
{
    std::vector<uint8_t> f(length);
    for (size_t i = 0; i < length; ++i)
        f[i] = static_cast<uint8_t>(serial * 7 + i);
    memcpy(f.data() + 14, &serial, sizeof(serial));
    return f;
}

mbuf_t packet(const std::vector<uint8_t> &bytes)
{
    mbuf_t m = nullptr;
    EXPECT_EQ(mbuf_allocpacket(MBUF_DONTWAIT, bytes.size(), nullptr, &m), 0);
    size_t done = 0;
    for (mbuf_t n = m; n; n = n->next) {
        const size_t take = bytes.size() - done < gMbufRoom ? bytes.size() - done : gMbufRoom;
        memcpy(n->room, bytes.data() + done, take);
        n->len = take;
        done += take;
    }
    m->pktlen = bytes.size();
    return m;
}

void complete(unsigned n)
{
    gFree += n;
    gEvents->tx_ready();
}

// IONetworkInterface::if_start: outputStart only once the driver has started the thread.
IOReturn familyStart(IOEthernetInterface &interface)
{
    return interface.outputHalted ? kIOReturnSuccess : swlan::net::output(&interface);
}

std::vector<uint8_t> received(mbuf_t m)
{
    std::vector<uint8_t> out;
    for (; m; m = m->next) {
        const auto *p = static_cast<const uint8_t *>(mbuf_data(m));
        out.insert(out.end(), p, p + m->len);
    }
    return out;
}

void reset()
{
    gFree = kBuffers;
    gStealOne = 0;
    gSent.clear();
    gDoorbells = 0;
    gMbufCopied = 0;
    gMbufRoom = 2048;
    gMbufExhausted = false;
    gSetMacCalls.clear();
    gMacChangedEvents.clear();
    gSetMacError = 0;
    gAddrMonitorIfp = nullptr;
    gAddrMonitorV4Cb = nullptr;
    gAddrMonitorV6Cb = nullptr;
    gAddrMonitorStartError = 0;
    gHostIpv4Calls.clear();
    gHostIpv6Calls.clear();
    gKeepaliveIfp = nullptr;
    gKeepaliveSrcMac.clear();
    gKeepaliveMaxOut = 0;
    gKeepaliveTcpMaxOut = 0;
    gKeepaliveCallCount = 0;
    gKeepaliveFixture.clear();
    gTcpKeepaliveFixture.clear();
    gTcpTimeoutIfp = nullptr;
    gTcpTimeoutCalls.clear();
    gTcpTimeoutReturn = 0;
    gDeferEn0Rx = false;
    gEn0RxSignals = 0;
    gInDrainRx = false;
    gRxSignalPending = false;
    gDeferEn0Events = false;
    gEn0EventSignals = 0;
    gInDrainEvents = false;
    gEventSignalPending = false;
    gInterface.attached = true;
    gInterface.outputHalted = true;
    gInterface.flushes = 0;
    gInterface.flushSizes.clear();
    gInterface.ifp = {};
    gController.onSetLinkStatus = {};
    for (mbuf_t m : gInterface.delivered)
        mbuf_freem(m);
    gInterface.delivered.clear();
    while (!gInterface.output.empty()) {
        mbuf_freem(gInterface.output.front());
        gInterface.output.pop_front();
    }
}

}  // namespace

extern "C" {
void switch_wlan_set_events(const struct swlan_events *events)
{
    gEvents = events;
}

unsigned switch_wlan_tx_room(void)
{
    return gFree;
}

unsigned switch_wlan_tx_frames(swlan_tx_fill_fn fill, void *context, unsigned max)
{
    if (gStealOne) {
        gFree -= gStealOne;
        gStealOne = 0;
    }
    unsigned taken = 0;
    while (taken < max && gFree) {
        std::vector<uint8_t> buffer(kBufferBytes);
        const size_t length = fill(context, buffer.data(), buffer.size());
        if (!length)
            break;
        buffer.resize(length);
        gSent.push_back(std::move(buffer));
        --gFree;
        ++taken;
    }
    if (taken)
        ++gDoorbells;
    return taken;
}

void switch_wlan_multicast(const uint8_t (*groups)[6], unsigned count, int all)
{
    gGroups.assign(count, std::vector<uint8_t>(6));
    for (unsigned i = 0; i < count; ++i)
        memcpy(gGroups[i].data(), groups[i], 6);
    gAll = all != 0;
}

int switch_wlan_set_mac(const uint8_t mac[6])
{
    if (gSetMacError)
        return gSetMacError;
    gSetMacCalls.emplace_back(mac, mac + 6);
    return 0;
}

int switch_wlan_addr_monitor_start(ifnet_t ifp, switch_wlan_ipv4_fn ipv4_cb, switch_wlan_ipv6_fn ipv6_cb,
                                   switch_wlan_addr_wake_fn)
{
    gAddrMonitorIfp = ifp;
    gAddrMonitorV4Cb = ipv4_cb;
    gAddrMonitorV6Cb = ipv6_cb;
    return gAddrMonitorStartError;
}

unsigned switch_wlan_collect_keepalives(ifnet_t ifp, const uint8_t src_mac[6], struct swlan_keepalive_frame *out,
                                        unsigned max_out, struct swlan_tcp_keepalive *tcp_out, unsigned tcp_max,
                                        unsigned *tcp_count)
{
    ++gKeepaliveCallCount;
    gKeepaliveIfp = ifp;
    if (src_mac)
        gKeepaliveSrcMac.assign(src_mac, src_mac + 6);
    else
        gKeepaliveSrcMac.clear();
    gKeepaliveMaxOut = max_out;
    gKeepaliveTcpMaxOut = tcp_max;
    unsigned count = 0;
    if (out && max_out) {
        for (const auto &frame : gKeepaliveFixture) {
            if (count >= max_out)
                break;
            out[count++] = frame;
        }
    }
    unsigned tcount = 0;
    if (tcp_out && tcp_max) {
        for (const auto &tcp : gTcpKeepaliveFixture) {
            if (tcount >= tcp_max)
                break;
            tcp_out[tcount++] = tcp;
        }
    }
    if (tcp_count)
        *tcp_count = tcount;
    return count;
}

int switch_wlan_notify_tcp_keepalive_timeout(ifnet_t ifp, const struct swlan_tcp_keepalive *ka)
{
    gTcpTimeoutIfp = ifp;
    if (ka)
        gTcpTimeoutCalls.push_back(*ka);
    return gTcpTimeoutReturn;
}

void switch_wlan_host_ipv4(const uint32_t *ips_be, unsigned count)
{
    std::vector<uint32_t> ips;
    if (ips_be && count)
        ips.assign(ips_be, ips_be + count);
    gHostIpv4Calls.push_back(std::move(ips));
}

void switch_wlan_host_ipv6(const uint8_t (*ips)[16], unsigned count)
{
    std::vector<std::array<uint8_t, 16>> out;
    if (ips && count) {
        out.resize(count);
        for (unsigned i = 0; i < count; ++i)
            memcpy(out[i].data(), ips[i], 16);
    }
    gHostIpv6Calls.push_back(std::move(out));
}
}

IOWorkLoop *swlan::net::ensure_net_loop()
{
    static IOWorkLoop loop;
    return &loop;
}

bool swlan::net::publish(IOService *, IOWorkLoop *, const uint8_t[6])
{
    attached(&gController, &gInterface);
    return true;
}

void swlan::net::scan_done()
{}

void swlan::net::associated()
{}

void swlan::net::roamed()
{}

void swlan::net::connect_done(int)
{}

void swlan::net::link_lost(int)
{}

void swlan::net::mac_changed(const uint8_t mac[6])
{
    if (set_mac(mac))
        gMacChangedEvents.emplace_back(mac, mac + 6);
}

bool swlan::net::signal_en0_events()
{
    ++gEn0EventSignals;
    if (gDeferEn0Events)
        return true;
    gEventSignalPending = true;
    if (gInDrainEvents)
        return true;
    gInDrainEvents = true;
    while (gEventSignalPending) {
        gEventSignalPending = false;
        swlan::net::drain_en0_events();
    }
    gInDrainEvents = false;
    return true;
}

bool swlan::net::signal_en0_rx()
{
    ++gEn0RxSignals;
    if (gDeferEn0Rx)
        return true;
    gRxSignalPending = true;
    if (gInDrainRx)
        return true;
    gInDrainRx = true;
    while (gRxSignalPending) {
        gRxSignalPending = false;
        swlan::net::drain_en0_rx();
    }
    gInDrainRx = false;
    return true;
}

void swlan::net::signal_addr_sync()
{}

class NetTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        const uint8_t mac[6] = {2, 0, 0, 0, 0, 1};
        switch_wlan_net_start(nullptr, nullptr, mac);
        ASSERT_NE(gEvents, nullptr);
    }

    void SetUp() override
    {
        reset();
    }
};

TEST_F(NetTest, UploadCrossesOnceInOrderWithTheRadioOutOfBuffers)
{
    constexpr uint32_t kFrames = 4000;
    size_t payload = 0;
    for (uint32_t i = 0; i < kFrames; ++i) {
        const auto f = frame(i, 60 + (i * 37) % 1455);
        payload += f.size();
        gInterface.output.push_back(packet(f));
    }
    // The start thread runs; whenever it says no resources, completions free a batch of buffers and tx_ready starts it
    // again (here: the family's output thread calls outputStart once per ifnet_start).
    unsigned startsSeen = 0;
    while (!gInterface.output.empty() || gSent.size() < kFrames) {
        const IOReturn r = swlan::net::output(&gInterface);
        ASSERT_TRUE(r == kIOReturnNoResources || r == kIOReturnNoFrames) << r;
        if (r == kIOReturnNoResources) {
            ASSERT_EQ(gFree, 0u);
            const unsigned before = gInterface.ifp.starts;
            complete(8);
            ASSERT_EQ(gInterface.ifp.starts, before + 1);  // tx_ready restarts the start thread
        }
        ASSERT_LT(++startsSeen, 10000u);
    }
    ASSERT_EQ(gSent.size(), kFrames);
    for (uint32_t i = 0; i < kFrames; ++i)
        ASSERT_EQ(gSent[i], frame(i, 60 + (i * 37) % 1455)) << "frame " << i;
    EXPECT_EQ(gMbufCopied, payload);  // each byte copied once, straight into its transmit buffer
    EXPECT_EQ(gMbufLive, 0u);         // every mbuf freed
    EXPECT_EQ(gInterface.ifp.errorsOut, 0u);
    EXPECT_LE(gDoorbells, kFrames / 8 + 4);  // one doorbell per batch, not per frame
}

TEST_F(NetTest, BringingEn0UpStartsTheFamilysHaltedOutputThread)
{
    gInterface.output.push_back(packet(frame(0, 342)));
    EXPECT_EQ(familyStart(gInterface), kIOReturnSuccess);
    EXPECT_TRUE(gSent.empty());
    gLog.clear();
    EXPECT_EQ(swlan::net::enable(&gInterface), kIOReturnSuccess);
    ASSERT_EQ(gLog.size(), 1u);
    EXPECT_NE(gLog[0].find("output thread started"), std::string::npos) << gLog[0];
    EXPECT_FALSE(gInterface.outputHalted);
    EXPECT_EQ(gInterface.ifp.starts, 1u);
    EXPECT_EQ(familyStart(gInterface), kIOReturnNoFrames);
    ASSERT_EQ(gSent.size(), 1u);
    EXPECT_EQ(gSent[0], frame(0, 342));
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, AnEn0NoLongerAttachedIsNotEnabledAndSaysSo)
{
    gInterface.attached = false;
    gLog.clear();
    EXPECT_EQ(swlan::net::enable(&gInterface), kIOReturnNotAttached);
    ASSERT_EQ(gLog.size(), 1u);
    EXPECT_NE(gLog[0].find("output thread did not start"), std::string::npos) << gLog[0];
}

TEST_F(NetTest, FramesDequeuedButNotTakenAreHeldAndGoFirst)
{
    for (uint32_t i = 0; i < 40; ++i)
        gInterface.output.push_back(packet(frame(i, 100)));
    gFree = 4;
    gStealOne = 4;  // the four free buffers go to another sender after outputStart saw them
    EXPECT_EQ(swlan::net::output(&gInterface), kIOReturnNoResources);
    EXPECT_TRUE(gSent.empty());
    gFree = 0;
    complete(kBuffers);
    for (unsigned runs = 0; gSent.size() < 40; ++runs) {
        ASSERT_LT(runs, 100u);
        if (swlan::net::output(&gInterface) == kIOReturnNoResources)
            complete(8);
    }
    for (uint32_t i = 0; i < 40; ++i)
        ASSERT_EQ(gSent[i], frame(i, 100)) << "frame " << i;
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, APurgeDropsTheHeldFramesAndTheQueue)
{
    for (uint32_t i = 0; i < 10; ++i)
        gInterface.output.push_back(packet(frame(i, 100)));
    gFree = 2;
    gStealOne = 2;
    EXPECT_EQ(swlan::net::output(&gInterface), kIOReturnNoResources);
    swlan::net::purge();
    EXPECT_EQ(gInterface.ifp.purges, 1u);
    while (!gInterface.output.empty()) {
        mbuf_freem(gInterface.output.front());
        gInterface.output.pop_front();
    }
    gFree = kBuffers;
    EXPECT_EQ(swlan::net::output(&gInterface), kIOReturnNoFrames);
    EXPECT_TRUE(gSent.empty());
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, AFrameLargerThanATransmitBufferIsAnErrorNotAStall)
{
    gInterface.output.push_back(packet(frame(0, 100)));
    gInterface.output.push_back(packet(frame(1, kBufferBytes + 1)));
    gInterface.output.push_back(packet(frame(2, 100)));
    EXPECT_EQ(swlan::net::output(&gInterface), kIOReturnNoFrames);
    ASSERT_EQ(gSent.size(), 2u);
    EXPECT_EQ(gSent[1], frame(2, 100));
    EXPECT_EQ(gInterface.ifp.errorsOut, 1u);
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, ReceivedFramesAreCopiedOnceAlignedAndFlushedPerInterrupt)
{
    gMbufRoom = 256;  // a frame needs a chain: each buffer gets what fits in it
    std::vector<std::vector<uint8_t>> sent;
    for (uint32_t interrupt = 0; interrupt < 50; ++interrupt) {
        for (uint32_t i = 0; i < 8; ++i) {
            sent.push_back(frame(interrupt * 8 + i, 60 + (interrupt * 8 + i) * 13 % 1455));
            gEvents->rx(sent.back().data(), sent.back().size());
        }
        gEvents->rx_flush();
    }
    EXPECT_EQ(gInterface.flushes, 50u);
    ASSERT_EQ(gInterface.delivered.size(), sent.size());
    for (size_t i = 0; i < sent.size(); ++i) {
        mbuf_t m = gInterface.delivered[i];
        EXPECT_EQ(mbuf_pkthdr_len(m), sent[i].size());
        EXPECT_EQ(m->lead % 4, 2u) << "the IP header 4-byte aligned";
        ASSERT_EQ(received(m), sent[i]) << "frame " << i;
    }
    swlan_net_counters c = {};
    switch_wlan_net_counters(&c);
    EXPECT_GE(c.rx_input, sent.size());
}

TEST_F(NetTest, NoMbufOrNoInterfaceDropsTheFrameAndCountsIt)
{
    swlan_net_counters before = {}, after = {};
    switch_wlan_net_counters(&before);
    const auto f = frame(0, 200);
    gMbufExhausted = true;
    gEvents->rx(f.data(), f.size());
    gMbufExhausted = false;
    gInterface.attached = false;
    gEvents->rx(f.data(), f.size());
    gEvents->rx_flush();
    switch_wlan_net_counters(&after);
    EXPECT_EQ(after.rx_no_mbuf - before.rx_no_mbuf, 1u);
    EXPECT_EQ(after.rx_input_errors - before.rx_input_errors, 1u);
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, TheLinkAndItsRateGoToTheController)
{
    gController.reports.clear();
    switch_wlan_net_rate(866700000);
    swlan::net::set_link(true);
    swlan::net::set_link(false);
    ASSERT_GE(gController.reports.size(), 2u);
    const auto up = gController.reports[gController.reports.size() - 2];
    const auto down = gController.reports.back();
    EXPECT_EQ(up.status, 0x3u);  // kIONetworkLinkValid | kIONetworkLinkActive
    EXPECT_EQ(up.speed, 866700000u);
    EXPECT_EQ(down.status, 0x1u);
    EXPECT_EQ(down.speed, 0u);
}

TEST_F(NetTest, SetLinkStatusRunsUnlockedAndConvergesOnConcurrentChange)
{
    gController.reports.clear();
    swlan::net::set_link(true);
    gController.reports.clear();
    bool nested = false;
    gController.onSetLinkStatus = [&] {
        EXPECT_EQ(gLocksHeld, 0);
        if (!nested) {
            nested = true;
            swlan::net::set_link(false);
        }
    };
    switch_wlan_net_rate(433300000);
    gController.onSetLinkStatus = {};
    EXPECT_TRUE(nested);
    ASSERT_GE(gController.reports.size(), 3u);
    EXPECT_EQ(gController.reports.back().status, 0x1u);
    EXPECT_EQ(gController.reports.back().speed, 0u);
    EXPECT_EQ(gLocksHeld, 0);
}

TEST_F(NetTest, MulticastAllAndTheGroupList)
{
    const uint8_t groups[2][6] = {{0x01, 0x00, 0x5e, 0, 0, 0xfb}, {0x33, 0x33, 0, 0, 0, 1}};
    swlan::net::multicast(groups, 2, false);
    ASSERT_EQ(gGroups.size(), 2u);
    EXPECT_FALSE(gAll);
    swlan::net::multicast_all(true);
    EXPECT_TRUE(gAll);
    swlan::net::multicast_all(false);
    EXPECT_FALSE(gAll);
    EXPECT_EQ(gGroups.size(), 2u);
}

TEST_F(NetTest, ZeroCopyLoanDeliversWithoutCopyAndReturnsBufferOnFree)
{
    ASSERT_NE(gEvents->rx_loan, nullptr);
    std::vector<uint8_t> dmaBuf(2048, 0);
    const auto payload = frame(42, 1500);
    constexpr uint32_t kOff = 18;
    memcpy(dmaBuf.data() + kOff, payload.data(), payload.size());
    std::vector<uint32_t> released;
    const auto release = [](void *ctx, uint32_t id) {
        static_cast<std::vector<uint32_t> *>(ctx)->push_back(id);
    };
    EXPECT_TRUE(gEvents->rx_loan(dmaBuf.data(), kOff, payload.size(), dmaBuf.size(), 7, release, &released));
    gEvents->rx_flush();
    ASSERT_EQ(gInterface.delivered.size(), 1u);
    mbuf_t m = gInterface.delivered[0];
    EXPECT_EQ(mbuf_data(m), dmaBuf.data() + kOff);
    EXPECT_EQ(mbuf_pkthdr_len(m), payload.size());
    EXPECT_EQ(received(m), payload);
    EXPECT_TRUE(released.empty());
    mbuf_freem(m);
    gInterface.delivered.clear();
    ASSERT_EQ(released.size(), 1u);
    EXPECT_EQ(released[0], 7u);
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, SetMacDeduplicatesAndUpdatesIfnet)
{
    const uint8_t privateMac[6] = {0xca, 0xa9, 0xfd, 0x0b, 0x59, 0x6b};
    const uint8_t hardwareMac[6] = {2, 0, 0, 0, 0, 1};

    EXPECT_FALSE(swlan::net::set_mac(hardwareMac));
    EXPECT_EQ(gInterface.ifp.lladdrSets, 0u);

    EXPECT_TRUE(swlan::net::set_mac(privateMac));
    EXPECT_EQ(gInterface.ifp.lladdrSets, 1u);
    EXPECT_EQ(memcmp(gInterface.ifp.lladdr, privateMac, 6), 0);

    EXPECT_FALSE(swlan::net::set_mac(privateMac));
    EXPECT_EQ(gInterface.ifp.lladdrSets, 1u);

    gEvents->mac_changed(hardwareMac);
    EXPECT_EQ(gInterface.ifp.lladdrSets, 2u);
    EXPECT_EQ(memcmp(gInterface.ifp.lladdr, hardwareMac, 6), 0);
    ASSERT_EQ(gMacChangedEvents.size(), 1u);
    EXPECT_EQ(memcmp(gMacChangedEvents[0].data(), hardwareMac, 6), 0);
}

TEST_F(NetTest, SetLladdrValidatesAndNotifiesRadio)
{
    struct ifreq ifr = {};
    ifr.ifr_addr.sa_len = 5;
    EXPECT_EQ(swlan::net::set_lladdr(&ifr), EINVAL);

    ifr.ifr_addr.sa_len = 6;
    EXPECT_EQ(swlan::net::set_lladdr(&ifr), EINVAL);  // all-zero

    const uint8_t multicast[6] = {0x03, 0x11, 0x22, 0x33, 0x44, 0x55};
    memcpy(ifr.ifr_addr.sa_data, multicast, 6);
    EXPECT_EQ(swlan::net::set_lladdr(&ifr), EINVAL);

    const uint8_t privateMac[6] = {0x6a, 0x5f, 0x06, 0x33, 0x8c, 0x7d};
    memcpy(ifr.ifr_addr.sa_data, privateMac, 6);
    EXPECT_EQ(swlan::net::set_lladdr(&ifr), 0);
    ASSERT_EQ(gSetMacCalls.size(), 1u);
    EXPECT_EQ(memcmp(gSetMacCalls[0].data(), privateMac, 6), 0);
    EXPECT_EQ(gInterface.ifp.lladdrSets, 1u);
    EXPECT_EQ(memcmp(gInterface.ifp.lladdr, privateMac, 6), 0);
    ASSERT_EQ(gMacChangedEvents.size(), 1u);

    // Repeating with the same address succeeds without a duplicate link-address event.
    EXPECT_EQ(swlan::net::set_lladdr(&ifr), 0);
    EXPECT_EQ(gInterface.ifp.lladdrSets, 1u);
    EXPECT_EQ(gMacChangedEvents.size(), 1u);

    // Restore initial MAC for test isolation.
    const uint8_t hardwareMac[6] = {2, 0, 0, 0, 0, 1};
    memcpy(ifr.ifr_addr.sa_data, hardwareMac, 6);
    EXPECT_EQ(swlan::net::set_lladdr(&ifr), 0);
}

TEST_F(NetTest, AttachedStartsAddrMonitorAndForwardsIpv4AndIpv6Addresses)
{
    swlan::net::attached(&gInterface.ifp);
    EXPECT_EQ(gInterface.ifp.enqueueMultiQlen, 16u);
    EXPECT_EQ(gInterface.ifp.enqueueMultiTimeoutUs, 400u);
    ASSERT_EQ(gAddrMonitorIfp, &gInterface.ifp);
    ASSERT_NE(gAddrMonitorV4Cb, nullptr);
    ASSERT_NE(gAddrMonitorV6Cb, nullptr);

    const uint32_t ips[2] = {0x0101A8C0u, 0x0A01A8C0u};
    gAddrMonitorV4Cb(ips, 2);
    ASSERT_EQ(gHostIpv4Calls.size(), 1u);
    ASSERT_EQ(gHostIpv4Calls[0].size(), 2u);
    EXPECT_EQ(gHostIpv4Calls[0][0], ips[0]);
    EXPECT_EQ(gHostIpv4Calls[0][1], ips[1]);

    gAddrMonitorV4Cb(nullptr, 0);
    ASSERT_EQ(gHostIpv4Calls.size(), 2u);
    EXPECT_TRUE(gHostIpv4Calls[1].empty());

    const uint8_t ips6[2][16] = {
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01},
    };
    gAddrMonitorV6Cb(ips6, 2);
    ASSERT_EQ(gHostIpv6Calls.size(), 1u);
    ASSERT_EQ(gHostIpv6Calls[0].size(), 2u);
    EXPECT_EQ(memcmp(gHostIpv6Calls[0][0].data(), ips6[0], 16), 0);
    EXPECT_EQ(memcmp(gHostIpv6Calls[0][1].data(), ips6[1], 16), 0);

    gAddrMonitorV6Cb(nullptr, 0);
    ASSERT_EQ(gHostIpv6Calls.size(), 2u);
    EXPECT_TRUE(gHostIpv6Calls[1].empty());
}

TEST_F(NetTest, AttachRxLoanWrapsBufferDirectlyAndReleasesOnFree)
{
    std::vector<uint8_t> dmaBuf(2048, 0);
    const auto payload = frame(99, 256);
    constexpr uint32_t kOff = 40;
    memcpy(dmaBuf.data() + kOff, payload.data(), payload.size());
    std::vector<uint32_t> released;
    const auto release = [](void *ctx, uint32_t id) {
        static_cast<std::vector<uint32_t> *>(ctx)->push_back(id);
    };

    EXPECT_EQ(swlan::net::attachRxLoan(dmaBuf.data(), kOff, 13, dmaBuf.size(), 12, release, &released), nullptr);
    EXPECT_EQ(swlan::net::attachRxLoan(dmaBuf.data(), 2000, 64, dmaBuf.size(), 12, release, &released), nullptr);
    EXPECT_EQ(swlan::net::attachRxLoan(dmaBuf.data(), kOff, payload.size(), dmaBuf.size(), 2048, release, &released),
              nullptr);
    gMbufExhausted = true;
    EXPECT_EQ(swlan::net::attachRxLoan(dmaBuf.data(), kOff, payload.size(), dmaBuf.size(), 12, release, &released),
              nullptr);
    gMbufExhausted = false;
    EXPECT_TRUE(released.empty());

    mbuf_t m = swlan::net::attachRxLoan(dmaBuf.data(), kOff, payload.size(), dmaBuf.size(), 12, release, &released);
    ASSERT_NE(m, nullptr);
    EXPECT_EQ(mbuf_data(m), dmaBuf.data() + kOff);
    EXPECT_EQ(mbuf_pkthdr_len(m), payload.size());
    EXPECT_EQ(received(m), payload);
    EXPECT_TRUE(released.empty());
    mbuf_freem(m);
    ASSERT_EQ(released.size(), 1u);
    EXPECT_EQ(released[0], 12u);
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, CollectKeepalivesForwardsWhenAttachedAndGuardsInvalidInputs)
{
    const uint8_t srcMac[6] = {0x98, 0xB6, 0xE9, 0x5C, 0x10, 0xC8};
    swlan_keepalive_frame f1 = {};
    f1.interval_sec = 20u;
    f1.length = 43u;
    f1.eth[0] = 0xAAu;
    f1.eth[42] = 0xFFu;
    swlan_keepalive_frame f2 = {};
    f2.interval_sec = 45u;
    f2.length = 62u;
    f2.eth[0] = 0x33u;
    f2.eth[61] = 0x77u;
    gKeepaliveFixture = {f1, f2};

    swlan_keepalive_frame out[SWLAN_KEEPALIVE_MAX_FRAMES] = {};
    EXPECT_EQ(swlan::net::collect_keepalives(nullptr, out, SWLAN_KEEPALIVE_MAX_FRAMES), 0u);
    EXPECT_EQ(swlan::net::collect_keepalives(srcMac, nullptr, SWLAN_KEEPALIVE_MAX_FRAMES), 0u);
    EXPECT_EQ(swlan::net::collect_keepalives(srcMac, out, 0u), 0u);
    EXPECT_EQ(gKeepaliveCallCount, 0u);

    const unsigned n = swlan::net::collect_keepalives(srcMac, out, SWLAN_KEEPALIVE_MAX_FRAMES);
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(gKeepaliveCallCount, 1u);
    EXPECT_EQ(gKeepaliveIfp, &gInterface.ifp);
    ASSERT_EQ(gKeepaliveSrcMac.size(), 6u);
    EXPECT_EQ(memcmp(gKeepaliveSrcMac.data(), srcMac, 6u), 0);
    EXPECT_EQ(gKeepaliveMaxOut, SWLAN_KEEPALIVE_MAX_FRAMES);
    EXPECT_EQ(out[0].interval_sec, 20u);
    EXPECT_EQ(out[0].length, 43u);
    EXPECT_EQ(out[0].eth[0], 0xAAu);
    EXPECT_EQ(out[0].eth[42], 0xFFu);
    EXPECT_EQ(out[1].interval_sec, 45u);
    EXPECT_EQ(out[1].length, 62u);
    EXPECT_EQ(out[1].eth[0], 0x33u);
    EXPECT_EQ(out[1].eth[61], 0x77u);

    gInterface.attached = false;
    EXPECT_EQ(swlan::net::collect_keepalives(srcMac, out, SWLAN_KEEPALIVE_MAX_FRAMES), 0u);
    EXPECT_EQ(gKeepaliveCallCount, 1u);
}

TEST_F(NetTest, CollectTcpKeepalivesAndNotifyTimeoutForwardWhenAttached)
{
    const uint8_t srcMac[6] = {0x98, 0xB6, 0xE9, 0x5C, 0x10, 0xC8};
    swlan_keepalive_frame mka = {};
    mka.interval_sec = 20u;
    mka.length = 43u;
    gKeepaliveFixture = {mka};

    swlan_tcp_keepalive tcp1 = {};
    const uint8_t gwMac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    const uint8_t localIp[4] = {192, 168, 1, 10};
    const uint8_t remoteIp[4] = {17, 57, 144, 150};
    memcpy(tcp1.dst_mac, gwMac, 6u);
    memcpy(tcp1.src_ip, localIp, 4u);
    memcpy(tcp1.dst_ip, remoteIp, 4u);
    tcp1.src_port = 51000u;
    tcp1.dst_port = 5223u;
    tcp1.seq = 0x10002000u;
    tcp1.ack = 0x30004000u;
    tcp1.interval_sec = 30u;
    tcp1.retry_interval_sec = 90u;
    gTcpKeepaliveFixture = {tcp1};

    swlan_keepalive_frame mkaOut[SWLAN_KEEPALIVE_MAX_FRAMES] = {};
    swlan_tcp_keepalive tcpOut[SWLAN_TCPKA_MAX_SESSIONS] = {};
    unsigned tcpCount = 99u;

    const unsigned mkaCount = swlan::net::collect_keepalives(srcMac, mkaOut, SWLAN_KEEPALIVE_MAX_FRAMES, tcpOut,
                                                             SWLAN_TCPKA_MAX_SESSIONS, &tcpCount);
    EXPECT_EQ(mkaCount, 1u);
    ASSERT_EQ(tcpCount, 1u);
    EXPECT_EQ(gKeepaliveCallCount, 1u);
    EXPECT_EQ(gKeepaliveTcpMaxOut, SWLAN_TCPKA_MAX_SESSIONS);
    EXPECT_EQ(memcmp(tcpOut[0].src_ip, localIp, 4u), 0);
    EXPECT_EQ(memcmp(tcpOut[0].dst_ip, remoteIp, 4u), 0);
    EXPECT_EQ(tcpOut[0].src_port, 51000u);
    EXPECT_EQ(tcpOut[0].dst_port, 5223u);
    EXPECT_EQ(tcpOut[0].seq, 0x10002000u);

    tcpCount = 0u;
    EXPECT_EQ(swlan::net::collect_keepalives(srcMac, nullptr, 0u, tcpOut, SWLAN_TCPKA_MAX_SESSIONS, &tcpCount), 0u);
    EXPECT_EQ(tcpCount, 1u);
    EXPECT_EQ(gKeepaliveCallCount, 2u);

    gTcpTimeoutReturn = 0;
    EXPECT_EQ(swlan::net::notify_tcp_keepalive_timeout(tcp1), 0);
    EXPECT_EQ(gTcpTimeoutIfp, &gInterface.ifp);
    ASSERT_EQ(gTcpTimeoutCalls.size(), 1u);
    EXPECT_EQ(memcmp(gTcpTimeoutCalls[0].src_ip, localIp, 4u), 0);
    EXPECT_EQ(memcmp(gTcpTimeoutCalls[0].dst_ip, remoteIp, 4u), 0);
    EXPECT_EQ(gTcpTimeoutCalls[0].src_port, 51000u);
    EXPECT_EQ(gTcpTimeoutCalls[0].dst_port, 5223u);

    gTcpTimeoutReturn = EINVAL;
    gLog.clear();
    EXPECT_EQ(swlan::net::notify_tcp_keepalive_timeout(tcp1), 0);
    EXPECT_EQ(gTcpTimeoutCalls.size(), 2u);
    ASSERT_EQ(gLog.size(), 1u);
    EXPECT_NE(gLog[0].find("tcpka timeout notify failed"), std::string::npos);

    gInterface.attached = false;
    tcpCount = 7u;
    EXPECT_EQ(swlan::net::collect_keepalives(srcMac, mkaOut, SWLAN_KEEPALIVE_MAX_FRAMES, tcpOut,
                                             SWLAN_TCPKA_MAX_SESSIONS, &tcpCount),
              0u);
    EXPECT_EQ(tcpCount, 0u);
    EXPECT_EQ(gKeepaliveCallCount, 2u);
    EXPECT_EQ(swlan::net::notify_tcp_keepalive_timeout(tcp1), ENXIO);
    EXPECT_EQ(gTcpTimeoutCalls.size(), 2u);
}

TEST_F(NetTest, GetTcpKaoMaxReportsFirmwareSessionLimit)
{
    EXPECT_EQ(swlan::net::get_tcp_kao_max(nullptr), EINVAL);
    struct ifreq ifr = {};
    EXPECT_EQ(swlan::net::get_tcp_kao_max(&ifr), 0);
    EXPECT_EQ(ifr.ifr_tcp_kao_max, SWLAN_TCPKA_MAX_SESSIONS);
}

TEST_F(NetTest, DualRatesAndLinkQualityReportToInterfaceAndIfnet)
{
    swlan::net::set_link(true);
    switch_wlan_net_rates(65000000ULL, 866500000ULL, 866500000ULL, 866500000ULL);
    switch_wlan_net_lqm(-46);
    ASSERT_FALSE(gController.reports.empty());
    EXPECT_EQ(gController.reports.back().speed, 866500000ULL);
    EXPECT_EQ(gInterface.rateOutMax, 866500000ULL);
    EXPECT_EQ(gInterface.rateInMax, 866500000ULL);
    EXPECT_EQ(gInterface.rateOutEff, 65000000ULL);
    EXPECT_EQ(gInterface.rateInEff, 866500000ULL);
    EXPECT_EQ(gInterface.ifp.linkQuality, 100);

    switch_wlan_net_lqm(-72);
    EXPECT_EQ(gInterface.ifp.linkQuality, 50);
    switch_wlan_net_lqm(-88);
    EXPECT_EQ(gInterface.ifp.linkQuality, 10);
    swlan::net::set_link(false);
    EXPECT_EQ(gInterface.ifp.linkQuality, -2);
    EXPECT_EQ(gInterface.rateInMax, 0ULL);
    EXPECT_EQ(gInterface.rateOutMax, 0ULL);
}

TEST_F(NetTest, LargeRxBurstSplitsFlushesWithinCompatRingLimit)
{
    constexpr uint32_t kTotal = 250;
    std::vector<std::vector<uint8_t>> expected;
    expected.reserve(kTotal);
    for (uint32_t i = 0; i < kTotal; ++i) {
        expected.push_back(frame(i, 64 + (i * 19) % 1400));
        gEvents->rx(expected.back().data(), expected.back().size());
    }
    gEvents->rx_flush();

    ASSERT_EQ(gInterface.delivered.size(), kTotal);
    ASSERT_EQ(gInterface.flushSizes.size(), 3u);
    EXPECT_EQ(gInterface.flushSizes[0], 96u);
    EXPECT_EQ(gInterface.flushSizes[1], 96u);
    EXPECT_EQ(gInterface.flushSizes[2], 58u);
    for (uint32_t i = 0; i < kTotal; ++i)
        ASSERT_EQ(received(gInterface.delivered[i]), expected[i]) << "frame " << i;
}

TEST_F(NetTest, DeferredRxRingCapsBackpressureAndYieldsPerBatch)
{
    constexpr uint32_t kCap = 1024;
    constexpr uint32_t kOverflow = 16;
    gDeferEn0Rx = true;

    std::vector<std::vector<uint8_t>> dmaPool(kCap + kOverflow, std::vector<uint8_t>(2048, 0));
    std::vector<std::vector<uint8_t>> expected;
    expected.reserve(kCap);
    std::vector<uint32_t> released;
    const auto release = [](void *ctx, uint32_t id) {
        static_cast<std::vector<uint32_t> *>(ctx)->push_back(id);
    };

    swlan_net_counters before = {}, after = {};
    switch_wlan_net_counters(&before);

    for (uint32_t i = 0; i < kCap + kOverflow; ++i) {
        auto f = frame(i, 128 + (i % 64));
        memcpy(dmaPool[i].data() + 18, f.data(), f.size());
        const bool loaned = gEvents->rx_loan(dmaPool[i].data(), 18, f.size(), dmaPool[i].size(), i, release, &released);
        if (i < kCap) {
            ASSERT_TRUE(loaned) << "slot " << i;
            expected.push_back(std::move(f));
        } else {
            EXPECT_FALSE(loaned) << "overflow slot " << i;
            gEvents->rx(f.data(), f.size());
        }
    }
    gEvents->rx_flush();
    EXPECT_EQ(gEn0RxSignals, 1u);
    EXPECT_TRUE(gInterface.delivered.empty());

    switch_wlan_net_counters(&after);
    EXPECT_EQ(after.rx_input_errors - before.rx_input_errors, kOverflow);

    unsigned steps = 0;
    while (gInterface.delivered.size() < kCap) {
        const size_t prevDelivered = gInterface.delivered.size();
        const unsigned prevSignals = gEn0RxSignals;
        swlan::net::drain_en0_rx();
        const size_t delta = gInterface.delivered.size() - prevDelivered;
        EXPECT_GT(delta, 0u);
        EXPECT_LE(delta, 96u);
        if (gInterface.delivered.size() < kCap)
            EXPECT_EQ(gEn0RxSignals, prevSignals + 1u);
        else
            EXPECT_EQ(gEn0RxSignals, prevSignals);
        ASSERT_LT(++steps, 32u);
    }

    ASSERT_EQ(gInterface.delivered.size(), kCap);
    for (uint32_t i = 0; i < kCap; ++i)
        ASSERT_EQ(received(gInterface.delivered[i]), expected[i]) << "frame " << i;

    for (mbuf_t m : gInterface.delivered)
        mbuf_freem(m);
    gInterface.delivered.clear();
    EXPECT_EQ(released.size(), kCap);
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, TxReadyWakesIfnetStartDirectly)
{
    const unsigned startsBefore = gInterface.ifp.starts;
    gEvents->tx_ready();
    EXPECT_EQ(gInterface.ifp.starts, startsBefore + 1u);
}

TEST_F(NetTest, TcpKeepaliveTimeoutDefersToNetLoopAndBoundsQueue)
{
    gDeferEn0Events = true;
    swlan_tcp_keepalive ka = {};
    ka.src_port = 50000u;
    ka.dst_port = 443u;

    for (uint16_t i = 0; i < 16u; ++i) {
        ka.seq = 1000u + i;
        EXPECT_EQ(swlan::net::notify_tcp_keepalive_timeout(ka), 0);
    }
    EXPECT_EQ(swlan::net::notify_tcp_keepalive_timeout(ka), ENOBUFS);
    EXPECT_TRUE(gTcpTimeoutCalls.empty());
    EXPECT_EQ(gEn0EventSignals, 16u);
    EXPECT_EQ(gLocksHeld, 0);

    swlan::net::drain_en0_events();
    ASSERT_EQ(gTcpTimeoutCalls.size(), 16u);
    for (uint16_t i = 0; i < 16u; ++i)
        EXPECT_EQ(gTcpTimeoutCalls[i].seq, 1000u + i);
    EXPECT_EQ(gLocksHeld, 0);
}

TEST_F(NetTest, RatesAndLqmDeferLinkReportToNetLoop)
{
    gDeferEn0Events = true;
    gController.reports.clear();
    switch_wlan_net_rates(130000000ULL, 433300000ULL, 433300000ULL, 433300000ULL);
    switch_wlan_net_lqm(-55);
    EXPECT_TRUE(gController.reports.empty());
    EXPECT_GE(gEn0EventSignals, 1u);

    swlan::net::drain_en0_events();
    EXPECT_FALSE(gController.reports.empty());
}

TEST_F(NetTest, OutputBoundsBatchesPerCallAndReschedulesTxStart)
{
    constexpr uint32_t kFrames = 320;
    for (uint32_t i = 0; i < kFrames; ++i)
        gInterface.output.push_back(packet(frame(i, 128)));
    gFree = 1024;
    const unsigned startsBefore = gInterface.ifp.starts;

    const IOReturn first = swlan::net::output(&gInterface);
    EXPECT_EQ(first, kIOReturnSuccess);
    EXPECT_EQ(gSent.size(), 256u);
    EXPECT_EQ(gInterface.ifp.starts, startsBefore + 1u);

    const IOReturn second = swlan::net::output(&gInterface);
    EXPECT_EQ(second, kIOReturnNoFrames);
    ASSERT_EQ(gSent.size(), kFrames);
    for (uint32_t i = 0; i < kFrames; ++i)
        ASSERT_EQ(gSent[i], frame(i, 128)) << "frame " << i;
    EXPECT_EQ(gMbufLive, 0u);
}

TEST_F(NetTest, MulticastNullGroupsWithZeroCountClearsSafely)
{
    const uint8_t groups[1][6] = {{0x01, 0x00, 0x5e, 0, 0, 0xfb}};
    swlan::net::multicast(groups, 1, false);
    ASSERT_EQ(gGroups.size(), 1u);

    swlan::net::multicast(nullptr, 0, false);
    EXPECT_TRUE(gGroups.empty());
    EXPECT_FALSE(gAll);

    swlan::net::multicast(nullptr, 4, false);
    EXPECT_TRUE(gGroups.empty());
    EXPECT_FALSE(gAll);
}
