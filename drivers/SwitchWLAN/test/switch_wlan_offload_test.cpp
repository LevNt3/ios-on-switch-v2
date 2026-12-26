// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include <gtest/gtest.h>
#include "../SwitchWLANOffload.h"
#include "../SwitchWLANStation.h"
#include "../firmware/a3/en0_offload_wire.h"

namespace {

uint32_t ipv4Be(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    const uint8_t bytes[4] = {a, b, c, d};
    uint32_t out = 0;
    memcpy(&out, bytes, sizeof(out));
    return out;
}

void expectPktFilterHeader(const uint8_t *buf, uint32_t id, uint32_t offset, uint32_t sizeBytes)
{
    EXPECT_EQ(switch_le32(buf + 0), id);
    EXPECT_EQ(switch_le32(buf + 4), SWLAN_PKT_FILTER_TYPE_PATTERN);
    EXPECT_EQ(switch_le32(buf + 8), 0u);
    EXPECT_EQ(switch_le32(buf + 12), offset);
    EXPECT_EQ(switch_le32(buf + 16), sizeBytes);
}

bool matchEncodedPktFilter(const uint8_t *encoded, size_t encodedLen, const std::vector<uint8_t> &frame)
{
    if (encodedLen < SWLAN_PKT_FILTER_HEADER_SIZE)
        return false;
    const auto offset = static_cast<int32_t>(switch_le32(encoded + 12));
    const uint32_t size = switch_le32(encoded + 16);
    if (offset < 0 || encodedLen != swlan_pkt_filter_add_size(size))
        return false;
    if (frame.size() < static_cast<size_t>(offset) + size)
        return false;
    const uint8_t *mask = encoded + SWLAN_PKT_FILTER_HEADER_SIZE;
    const uint8_t *pat = mask + size;
    for (size_t i = 0; i < size; ++i) {
        if ((frame[static_cast<size_t>(offset) + i] & mask[i]) != (pat[i] & mask[i]))
            return false;
    }
    return true;
}

std::vector<uint32_t> matchingAwakeFilterIds(const std::vector<uint8_t> &frame)
{
    std::vector<uint32_t> ids;
    for (unsigned i = 0; i < SWLAN_PKT_FILTER_AWAKE_COUNT; ++i) {
        uint8_t buf[SWLAN_PKT_FILTER_MAX_BUF] = {};
        uint32_t id = 0;
        const size_t len = swlan_pkt_filter_awake_encode(i, buf, sizeof(buf), &id);
        if (matchEncodedPktFilter(buf, len, frame))
            ids.push_back(id);
    }
    return ids;
}

bool matchesAnyAwakeFilter(const std::vector<uint8_t> &frame)
{
    return !matchingAwakeFilterIds(frame).empty();
}

std::vector<uint8_t> makeEtherFrame(const uint8_t dst[6], uint16_t ethType, size_t payloadLen = 46)
{
    std::vector<uint8_t> f(14 + payloadLen, 0);
    memcpy(f.data(), dst, 6);
    switch_put_be16(f.data() + 12, ethType);
    return f;
}

std::vector<uint8_t> makeUdpIpv4Frame(const uint8_t dst[6], uint16_t dport, uint8_t verIhl = 0x45, uint8_t proto = 17)
{
    std::vector<uint8_t> f = makeEtherFrame(dst, 0x0800u, 32);
    f[14] = verIhl;
    f[23] = proto;
    switch_put_be16(f.data() + 36, dport);
    return f;
}

std::vector<uint8_t> makeIpv6Frame(const uint8_t dst[6], uint8_t nextHeader, size_t upperLen = 16)
{
    std::vector<uint8_t> f = makeEtherFrame(dst, 0x86DDu, 40 + upperLen);
    f[14] = 0x60u;
    f[20] = nextHeader;
    return f;
}

std::vector<uint8_t> makeUdpIpv6Frame(const uint8_t dst[6], uint16_t dport, uint8_t nextHeader = 17)
{
    std::vector<uint8_t> f = makeIpv6Frame(dst, nextHeader, 16);
    switch_put_be16(f.data() + 56, dport);
    return f;
}

std::vector<uint8_t> makeIcmpv6Frame(const uint8_t dst[6], uint8_t icmpType)
{
    std::vector<uint8_t> f = makeIpv6Frame(dst, 58u, 24);
    f[54] = icmpType;
    return f;
}

}  // namespace

TEST(SwitchWLANOffload, PktFilterAwakeAllWireLengthsAndSetVarFit)
{
    static_assert(SWLAN_PKT_FILTER_AWAKE_COUNT == 11u, "expected 11 awake filters");
    static_assert(SWLAN_PKT_FILTER_AWAKE_COUNT <= 22u, "awake filters must fit firmware 22-slot table");
    static_assert(SWLAN_PKT_FILTER_MAX_PATTERN == 58u, "max pattern size must cover IPv6 UDP dst port");
    static_assert(SWLAN_PKT_FILTER_MAX_BUF == 20u + 2u * 58u, "max wire buffer must be 20 + 2 * 58");

    constexpr size_t kSetVarMaxBuf = 256u;
    constexpr size_t kSetVarNameLen = sizeof("pkt_filter_add");
    static_assert(kSetVarNameLen == 15u, "pkt_filter_add + NUL must be 15 bytes");
    static_assert(SWLAN_PKT_FILTER_MAX_BUF <= kSetVarMaxBuf - kSetVarNameLen, "filters must fit SwitchWLAN::setVar");

    struct ExpectedMeta {
        uint32_t id;
        uint32_t offset;
        uint32_t sizeBytes;
    };

    const ExpectedMeta expected[SWLAN_PKT_FILTER_AWAKE_COUNT] = {
        {SWLAN_PKT_FILTER_ID_LLDP, 12u, 2u},        {SWLAN_PKT_FILTER_ID_IPX, 12u, 2u},
        {SWLAN_PKT_FILTER_ID_WOL, 12u, 2u},         {SWLAN_PKT_FILTER_ID_CTP, 12u, 2u},
        {SWLAN_PKT_FILTER_ID_NETBIOS_DGM, 0u, 38u}, {SWLAN_PKT_FILTER_ID_NETBIOS_NS, 0u, 38u},
        {SWLAN_PKT_FILTER_ID_LLMNR_V4, 0u, 38u},    {SWLAN_PKT_FILTER_ID_LLMNR_V6, 0u, 58u},
        {SWLAN_PKT_FILTER_ID_WSD_V4, 0u, 38u},      {SWLAN_PKT_FILTER_ID_WSD_V6, 0u, 58u},
        {SWLAN_PKT_FILTER_ID_DROPBOX_LSP, 0u, 38u},
    };

    for (unsigned i = 0; i < SWLAN_PKT_FILTER_AWAKE_COUNT; ++i) {
        uint8_t buf[SWLAN_PKT_FILTER_MAX_BUF];
        memset(buf, 0xAA, sizeof(buf));
        uint32_t id = 0;
        const size_t len = swlan_pkt_filter_awake_encode(i, buf, sizeof(buf), &id);
        const size_t expectedLen = 20u + 2u * expected[i].sizeBytes;
        ASSERT_EQ(len, expectedLen) << "index " << i;
        EXPECT_EQ(len, swlan_pkt_filter_add_size(expected[i].sizeBytes)) << "index " << i;
        EXPECT_LE(len, kSetVarMaxBuf - kSetVarNameLen) << "index " << i;
        EXPECT_EQ(id, expected[i].id) << "index " << i;
        EXPECT_EQ(id, swlan_pkt_filter_awake_id(i)) << "index " << i;
        EXPECT_LT(id, SWLAN_PKT_FILTER_WOWL_MIN_ID) << "index " << i;
        expectPktFilterHeader(buf, expected[i].id, expected[i].offset, expected[i].sizeBytes);
    }
}

TEST(SwitchWLANOffload, PktFilterAwakeEtherTypeLayouts)
{
    struct Expected {
        uint32_t id;
        uint8_t hi;
        uint8_t lo;
    };

    const Expected cases[4] = {
        {SWLAN_PKT_FILTER_ID_LLDP, 0x88u, 0xCCu},
        {SWLAN_PKT_FILTER_ID_IPX, 0x81u, 0x37u},
        {SWLAN_PKT_FILTER_ID_WOL, 0x08u, 0x42u},
        {SWLAN_PKT_FILTER_ID_CTP, 0x90u, 0x00u},
    };

    for (unsigned i = 0; i < 4; ++i) {
        uint8_t buf[SWLAN_PKT_FILTER_MAX_BUF];
        memset(buf, 0xAA, sizeof(buf));
        uint32_t id = 0;
        const size_t len = swlan_pkt_filter_awake_encode(i, buf, sizeof(buf), &id);
        ASSERT_EQ(len, 24u);
        EXPECT_EQ(len, swlan_pkt_filter_add_size(2u));
        EXPECT_EQ(id, cases[i].id);
        EXPECT_LT(id, SWLAN_PKT_FILTER_WOWL_MIN_ID);
        expectPktFilterHeader(buf, cases[i].id, 12u, 2u);
        EXPECT_EQ(buf[20], 0xFFu);
        EXPECT_EQ(buf[21], 0xFFu);
        EXPECT_EQ(buf[22], cases[i].hi);
        EXPECT_EQ(buf[23], cases[i].lo);
    }
}

TEST(SwitchWLANOffload, PktFilterIpv4UdpExactLayouts)
{
    struct ExpectedIpv4Udp {
        unsigned index;
        uint32_t id;
        uint8_t dstMac[6];
        uint8_t portHi;
        uint8_t portLo;
    };

    const ExpectedIpv4Udp cases[] = {
        {4u, SWLAN_PKT_FILTER_ID_NETBIOS_DGM, {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, 0x00u, 0x8Au},
        {5u, SWLAN_PKT_FILTER_ID_NETBIOS_NS, {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, 0x00u, 0x89u},
        {6u, SWLAN_PKT_FILTER_ID_LLMNR_V4, {0x01, 0x00, 0x5E, 0x00, 0x00, 0xFC}, 0x14u, 0xEBu},
        {8u, SWLAN_PKT_FILTER_ID_WSD_V4, {0x01, 0x00, 0x5E, 0x7F, 0xFF, 0xFA}, 0x0Eu, 0x76u},
        {10u, SWLAN_PKT_FILTER_ID_DROPBOX_LSP, {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, 0x44u, 0x5Cu},
    };

    for (const auto &c : cases) {
        uint8_t buf[SWLAN_PKT_FILTER_MAX_BUF];
        memset(buf, 0xAA, sizeof(buf));
        uint32_t id = 0;
        const size_t len = swlan_pkt_filter_awake_encode(c.index, buf, sizeof(buf), &id);
        ASSERT_EQ(len, 96u) << "id " << c.id;
        EXPECT_EQ(len, swlan_pkt_filter_add_size(38u)) << "id " << c.id;
        EXPECT_EQ(id, c.id);
        expectPktFilterHeader(buf, c.id, 0u, 38u);

        const uint8_t *mask = buf + 20;
        const uint8_t *pat = buf + 58;
        for (size_t i = 0; i < 38; ++i) {
            const bool expectedMasked = (i < 6) || i == 12 || i == 13 || i == 14 || i == 23 || i == 36 || i == 37;
            EXPECT_EQ(mask[i], expectedMasked ? 0xFFu : 0x00u) << "id " << c.id << " mask byte " << i;
            if (!expectedMasked)
                EXPECT_EQ(pat[i], 0x00u) << "id " << c.id << " pattern byte " << i;
        }
        for (size_t i = 0; i < 6; ++i)
            EXPECT_EQ(pat[i], c.dstMac[i]) << "id " << c.id << " mac byte " << i;
        EXPECT_EQ(pat[12], 0x08u);
        EXPECT_EQ(pat[13], 0x00u);
        EXPECT_EQ(pat[14], 0x45u);
        EXPECT_EQ(pat[23], 17u);
        EXPECT_EQ(pat[36], c.portHi);
        EXPECT_EQ(pat[37], c.portLo);
    }
}

TEST(SwitchWLANOffload, PktFilterIpv6UdpExactLayouts)
{
    struct ExpectedIpv6Udp {
        unsigned index;
        uint32_t id;
        uint8_t dstMac[6];
        uint8_t portHi;
        uint8_t portLo;
    };

    const ExpectedIpv6Udp cases[] = {
        {7u, SWLAN_PKT_FILTER_ID_LLMNR_V6, {0x33, 0x33, 0x00, 0x01, 0x00, 0x03}, 0x14u, 0xEBu},
        {9u, SWLAN_PKT_FILTER_ID_WSD_V6, {0x33, 0x33, 0x00, 0x00, 0x00, 0x0C}, 0x0Eu, 0x76u},
    };

    for (const auto &c : cases) {
        uint8_t buf[SWLAN_PKT_FILTER_MAX_BUF];
        memset(buf, 0xAA, sizeof(buf));
        uint32_t id = 0;
        const size_t len = swlan_pkt_filter_awake_encode(c.index, buf, sizeof(buf), &id);
        ASSERT_EQ(len, 136u) << "id " << c.id;
        EXPECT_EQ(len, swlan_pkt_filter_add_size(58u)) << "id " << c.id;
        EXPECT_EQ(id, c.id);
        expectPktFilterHeader(buf, c.id, 0u, 58u);

        const uint8_t *mask = buf + 20;
        const uint8_t *pat = buf + 78;
        for (size_t i = 0; i < 58; ++i) {
            const bool expectedMasked = (i < 6) || i == 12 || i == 13 || i == 20 || i == 56 || i == 57;
            EXPECT_EQ(mask[i], expectedMasked ? 0xFFu : 0x00u) << "id " << c.id << " mask byte " << i;
            if (!expectedMasked)
                EXPECT_EQ(pat[i], 0x00u) << "id " << c.id << " pattern byte " << i;
        }
        for (size_t i = 0; i < 6; ++i)
            EXPECT_EQ(pat[i], c.dstMac[i]) << "id " << c.id << " mac byte " << i;
        EXPECT_EQ(pat[12], 0x86u);
        EXPECT_EQ(pat[13], 0xDDu);
        EXPECT_EQ(pat[20], 17u);
        EXPECT_EQ(pat[56], c.portHi);
        EXPECT_EQ(pat[57], c.portLo);
    }
}

TEST(SwitchWLANOffload, PktFilterDropsOnlyLanJunkAndPassesLegitimateTraffic)
{
    const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t ucast[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t mdnsV4Mac[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0xFB};
    const uint8_t mdnsV6Mac[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xFB};
    const uint8_t llmnrV4Mac[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0xFC};
    const uint8_t llmnrV6Mac[6] = {0x33, 0x33, 0x00, 0x01, 0x00, 0x03};
    const uint8_t wsdV4Mac[6] = {0x01, 0x00, 0x5E, 0x7F, 0xFF, 0xFA};
    const uint8_t wsdV6Mac[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0x0C};
    const uint8_t allNodesV6Mac[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0x01};
    const uint8_t solicitedNodeV6Mac[6] = {0x33, 0x33, 0xFF, 0x33, 0x44, 0x55};

    constexpr uint16_t kEthArp = 0x0806u;
    constexpr uint16_t kEthEapol = 0x888Eu;
    constexpr uint16_t kEthIpv6 = 0x86DDu;
    constexpr uint8_t kProtoTcp = 6u;
    constexpr uint8_t kProtoUdp = 17u;
    constexpr uint8_t kIpv6ExtHopByHop = 0u;
    constexpr uint8_t kIpv4Ihl5 = 0x45u;
    constexpr uint8_t kIpv4Ihl6Options = 0x46u;
    constexpr uint8_t kIcmpv6Ra = 134u;
    constexpr uint8_t kIcmpv6Ns = 135u;
    constexpr uint8_t kIcmpv6Na = 136u;
    constexpr uint16_t kPortDhcpServer = 67u;
    constexpr uint16_t kPortDhcpClient = 68u;
    constexpr uint16_t kPortSmb = 445u;
    constexpr uint16_t kPortSsdp = 1900u;
    constexpr uint16_t kPortMdns = 5353u;

    EXPECT_EQ(matchingAwakeFilterIds(makeEtherFrame(bcast, 0x88CCu)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_LLDP}));
    EXPECT_EQ(matchingAwakeFilterIds(makeEtherFrame(bcast, 0x8137u)), (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_IPX}));
    EXPECT_EQ(matchingAwakeFilterIds(makeEtherFrame(bcast, 0x0842u)), (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_WOL}));
    EXPECT_EQ(matchingAwakeFilterIds(makeEtherFrame(ucast, 0x9000u)), (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_CTP}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv4Frame(bcast, 138u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_NETBIOS_DGM}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv4Frame(bcast, 137u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_NETBIOS_NS}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv4Frame(llmnrV4Mac, 5355u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_LLMNR_V4}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv6Frame(llmnrV6Mac, 5355u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_LLMNR_V6}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv4Frame(wsdV4Mac, 3702u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_WSD_V4}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv6Frame(wsdV6Mac, 3702u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_WSD_V6}));
    EXPECT_EQ(matchingAwakeFilterIds(makeUdpIpv4Frame(bcast, 17500u)),
              (std::vector<uint32_t>{SWLAN_PKT_FILTER_ID_DROPBOX_LSP}));

    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(wsdV4Mac, kPortSsdp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, kPortSsdp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(wsdV6Mac, kPortSsdp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(mdnsV4Mac, kPortMdns)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(mdnsV6Mac, kPortMdns)));

    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(ucast, 137u)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(ucast, 138u)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(ucast, 3702u)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(ucast, 5355u)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(ucast, 17500u)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(ucast, 3702u)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(ucast, 5355u)));

    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, kPortDhcpServer)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, kPortDhcpClient)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeEtherFrame(bcast, kEthArp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeEtherFrame(ucast, kEthEapol)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeEtherFrame(ucast, kEthIpv6)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeIcmpv6Frame(solicitedNodeV6Mac, kIcmpv6Ns)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeIcmpv6Frame(allNodesV6Mac, kIcmpv6Na)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeIcmpv6Frame(allNodesV6Mac, kIcmpv6Ra)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(ucast, kPortSmb, kIpv4Ihl5, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, kPortSmb, kIpv4Ihl5, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(ucast, kPortSmb, kProtoTcp)));

    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, 137u, kIpv4Ihl6Options, kProtoUdp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, 137u, kIpv4Ihl5, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(llmnrV4Mac, 5355u, kIpv4Ihl5, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(wsdV4Mac, 3702u, kIpv4Ihl5, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv4Frame(bcast, 17500u, kIpv4Ihl5, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(llmnrV6Mac, 5355u, kProtoTcp)));
    EXPECT_FALSE(matchesAnyAwakeFilter(makeUdpIpv6Frame(wsdV6Mac, 3702u, kIpv6ExtHopByHop)));
}

TEST(SwitchWLANOffload, PktFilterEnableAndBoundsChecks)
{
    uint8_t en[SWLAN_PKT_FILTER_ENABLE_SIZE] = {};
    ASSERT_EQ(swlan_pkt_filter_enable_encode(en, 3u, true), 8u);
    EXPECT_EQ(switch_le32(en + 0), 3u);
    EXPECT_EQ(switch_le32(en + 4), 1u);

    ASSERT_EQ(swlan_pkt_filter_enable_encode(en, 5u, false), 8u);
    EXPECT_EQ(switch_le32(en + 0), 5u);
    EXPECT_EQ(switch_le32(en + 4), 0u);

    uint8_t smallEthBuf[23] = {};
    EXPECT_EQ(swlan_pkt_filter_awake_encode(0u, smallEthBuf, sizeof(smallEthBuf), nullptr), 0u);

    uint8_t smallV4Buf[95] = {};
    EXPECT_EQ(swlan_pkt_filter_awake_encode(5u, smallV4Buf, sizeof(smallV4Buf), nullptr), 0u);

    uint8_t smallV6Buf[135] = {};
    EXPECT_EQ(swlan_pkt_filter_awake_encode(7u, smallV6Buf, sizeof(smallV6Buf), nullptr), 0u);

    uint8_t buf[SWLAN_PKT_FILTER_MAX_BUF] = {};
    EXPECT_EQ(swlan_pkt_filter_awake_encode(SWLAN_PKT_FILTER_AWAKE_COUNT, buf, sizeof(buf), nullptr), 0u);
    EXPECT_EQ(swlan_pkt_filter_awake_id(SWLAN_PKT_FILTER_AWAKE_COUNT), 0u);

    const uint8_t m[2] = {0xFFu, 0xFFu};
    const uint8_t p[2] = {0x88u, 0xCCu};
    const swlan_pkt_filter_spec reserved = {128u, 0u, 0u, 12, 2u, m, p};
    EXPECT_EQ(swlan_pkt_filter_add_encode(&reserved, buf, sizeof(buf)), 0u);
}

TEST(SwitchWLANOffload, MkeepAliveExactElevenByteLayout)
{
    uint8_t pkt[SWLAN_MKEEP_ALIVE_SIZE] = {};
    ASSERT_EQ(swlan_mkeep_alive_null_encode(pkt, SWLAN_MKEEP_ALIVE_SLOT, SWLAN_MKEEP_ALIVE_PERIOD_MS), 11u);
    EXPECT_EQ(switch_le16(pkt + 0), 1u);
    EXPECT_EQ(switch_le16(pkt + 2), 11u);
    EXPECT_EQ(switch_le32(pkt + 4), 30000u);
    EXPECT_EQ(switch_le16(pkt + 8), 0u);
    EXPECT_EQ(pkt[10], 0u);

    swlan_mkeep_alive_pkt unpacked = {};
    memcpy(&unpacked, pkt, sizeof(unpacked));
    EXPECT_EQ(unpacked.version, 1u);
    EXPECT_EQ(unpacked.length, 11u);
    EXPECT_EQ(unpacked.period_msec, 30000u);
    EXPECT_EQ(unpacked.len_bytes, 0u);
    EXPECT_EQ(unpacked.keep_alive_id, 0u);

    ASSERT_EQ(swlan_mkeep_alive_null_encode(pkt, 2u, 0u), 11u);
    EXPECT_EQ(switch_le32(pkt + 4), 0u);
    EXPECT_EQ(switch_le16(pkt + 8), 0u);
    EXPECT_EQ(pkt[10], 2u);
}

TEST(SwitchWLANOffload, WowlMaskIncludesGtkFailureWhenSecuredAndCapsToValidMask)
{
    EXPECT_EQ(swlan_wowl_mask(0u, false), 0x00000017u);
    EXPECT_EQ(swlan_wowl_mask(0u, true), 0x00000417u);
    EXPECT_EQ(swlan_wowl_mask(0x17u, false), 0x00000017u);
    EXPECT_EQ(swlan_wowl_mask(0x17u, true), 0x00000417u);
    EXPECT_EQ(swlan_wowl_mask(0x1Fu, false), 0x0000001Fu);
    EXPECT_EQ(swlan_wowl_mask(0x1Fu, true), 0x0000041Fu);
    EXPECT_EQ(swlan_wowl_mask(0xFFFFFFFFu, false), 0x0000001Fu);
    EXPECT_EQ(swlan_wowl_mask(0xFFFFFFFFu, true), 0x0000041Fu);
    EXPECT_EQ(swlan_wowl_mask(0x00000400u, false), 0x00000017u);
    EXPECT_EQ(swlan_wowl_mask(0x00000400u, true), 0x00000417u);
}

TEST(SwitchWLANOffload, Ipv4FilterDropsInvalidDeduplicatesAndCapsAtEight)
{
    static_assert(SWLAN_ARP_HOSTIP_MAX == 8u, "hostip cap must be 8");
    const uint32_t input[] = {
        ipv4Be(0, 0, 0, 0),         ipv4Be(127, 0, 0, 1),       ipv4Be(127, 255, 255, 254),
        ipv4Be(224, 0, 0, 1),       ipv4Be(239, 255, 255, 250), ipv4Be(240, 0, 0, 1),
        ipv4Be(255, 255, 255, 255), ipv4Be(192, 168, 1, 10),    ipv4Be(192, 168, 1, 10),  // duplicate
        ipv4Be(169, 254, 10, 20),   ipv4Be(10, 0, 0, 1),        ipv4Be(10, 0, 0, 2),
        ipv4Be(10, 0, 0, 3),        ipv4Be(10, 0, 0, 4),        ipv4Be(10, 0, 0, 5),
        ipv4Be(10, 0, 0, 6),        ipv4Be(10, 0, 0, 7),  // 9th valid unique -> dropped by 8-slot cap
    };

    uint32_t out[SWLAN_ARP_HOSTIP_MAX] = {};
    const unsigned count = swlan_arp_filter_ipv4(input, sizeof(input) / sizeof(input[0]), out, SWLAN_ARP_HOSTIP_MAX);
    ASSERT_EQ(count, 8u);
    EXPECT_EQ(out[0], ipv4Be(192, 168, 1, 10));
    EXPECT_EQ(out[1], ipv4Be(169, 254, 10, 20));
    EXPECT_EQ(out[2], ipv4Be(10, 0, 0, 1));
    EXPECT_EQ(out[3], ipv4Be(10, 0, 0, 2));
    EXPECT_EQ(out[4], ipv4Be(10, 0, 0, 3));
    EXPECT_EQ(out[5], ipv4Be(10, 0, 0, 4));
    EXPECT_EQ(out[6], ipv4Be(10, 0, 0, 5));
    EXPECT_EQ(out[7], ipv4Be(10, 0, 0, 6));

    uint32_t same[SWLAN_ARP_HOSTIP_MAX] = {};
    memcpy(same, out, sizeof(same));
    EXPECT_TRUE(swlan_arp_ipv4_equal(out, count, same, count));
    same[7] = ipv4Be(10, 0, 0, 7);
    EXPECT_FALSE(swlan_arp_ipv4_equal(out, count, same, count));
    EXPECT_FALSE(swlan_arp_ipv4_equal(out, count, same, 7u));
}

TEST(SwitchWLANOffload, CapTokenMatchingAndPolicyConstants)
{
    const uint8_t caps[] = "ap sta wme 802.11d aoe pktfilter awdl";
    EXPECT_TRUE(swlan_cap_has(caps, sizeof(caps) - 1, "aoe"));
    EXPECT_TRUE(swlan_cap_has(caps, sizeof(caps) - 1, "ap"));
    EXPECT_TRUE(swlan_cap_has(caps, sizeof(caps) - 1, "awdl"));
    EXPECT_FALSE(swlan_cap_has(caps, sizeof(caps) - 1, "ao"));
    EXPECT_FALSE(swlan_cap_has(caps, sizeof(caps) - 1, "oe"));
    EXPECT_FALSE(swlan_cap_has(caps, sizeof(caps) - 1, "ndoe"));

    EXPECT_EQ(SWLAN_ARP_OL_AWAKE, 0x0Fu);
    EXPECT_EQ(SWLAN_ARP_OL_WOW, 0x09u);
    EXPECT_EQ(SWLAN_BCN_LI_BCN_AWAKE, 0u);
    EXPECT_EQ(SWLAN_BCN_LI_DTIM_AWAKE, 1u);
    EXPECT_EQ(SWLAN_BCN_LI_DTIM_WOW, 3u);
    EXPECT_EQ(SWLAN_WOWL_NET, 0x00000002u);
}

TEST(SwitchWLANOffload, WowlPatternClrAndAddExactWireLayouts)
{
    static_assert(SWLAN_WOWL_PATTERN_MAX_COUNT == 8u, "max pattern count must be 8");
    static_assert(SWLAN_WOWL_PATTERN_MAX_LEN == 128u, "max pattern length must be 128");
    static_assert(SWLAN_WOWL_PATTERN_MAX_MASK == 16u, "max bitmask size must be 16");
    static_assert(SWLAN_WOWL_PATTERN_HDR_SIZE == 28u, "pattern header must be 28 bytes");
    static_assert(SWLAN_WOWL_PATTERN_MAX_BODY == 172u, "max pattern body must be 172 bytes");
    static_assert(SWLAN_WOWL_PATTERN_MAX_WIRE == 176u, "max pattern wire must be 176 bytes");
    static_assert(SWLAN_WOWL_PATTERN_CLR_WIRE == 4u, "clr wire must be 4 bytes");
    static_assert(SWLAN_WOW_PATTERN_MAX == SWLAN_WOWL_PATTERN_MAX_COUNT, "station max count matches offload");
    static_assert(SWLAN_WOW_PATTERN_MAX_LEN == SWLAN_WOWL_PATTERN_MAX_LEN, "station max len matches offload");
    static_assert(sizeof("wowl_pattern") + SWLAN_WOWL_PATTERN_MAX_WIRE <= 256u, "wowl_pattern must fit setVar");

    uint8_t clr[SWLAN_WOWL_PATTERN_CLR_WIRE];
    memset(clr, 0xAA, sizeof(clr));
    ASSERT_EQ(swlan_wowl_pattern_clr_encode(clr), 4u);
    EXPECT_EQ(clr[0], 'c');
    EXPECT_EQ(clr[1], 'l');
    EXPECT_EQ(clr[2], 'r');
    EXPECT_EQ(clr[3], 0u);
    EXPECT_EQ(swlan_wowl_pattern_clr_encode(nullptr), 0u);

    struct PatternCase {
        uint32_t id;
        uint32_t offset;
        uint32_t len;
        std::vector<uint8_t> expectedMask;
    };

    const PatternCase cases[] = {
        {1u, 0u, 1u, {0x01u}},
        {2u, 14u, 7u, {0x7Fu}},
        {3u, 0u, 8u, {0xFFu}},
        {4u, 42u, 9u, {0xFFu, 0x01u}},
        {8u, 0u, 128u, std::vector<uint8_t>(16u, 0xFFu)},
    };

    for (const auto &c : cases) {
        std::vector<uint8_t> pat(c.len);
        for (uint32_t i = 0; i < c.len; ++i)
            pat[i] = static_cast<uint8_t>(0x30u + (i * 7u));

        uint8_t wire[SWLAN_WOWL_PATTERN_MAX_WIRE];
        memset(wire, 0xAA, sizeof(wire));
        const size_t expectedMaskSize = (c.len + 7u) / 8u;
        const size_t expectedPatOff = SWLAN_WOWL_PATTERN_HDR_SIZE + expectedMaskSize;
        const size_t expectedTotal = 4u + expectedPatOff + c.len;

        const size_t n = swlan_wowl_pattern_add_encode(c.id, c.offset, pat.data(), c.len, wire, sizeof(wire));
        ASSERT_EQ(n, expectedTotal) << "len " << c.len;
        EXPECT_LE(sizeof("wowl_pattern") + n, 256u) << "len " << c.len;
        EXPECT_EQ(wire[0], 'a');
        EXPECT_EQ(wire[1], 'd');
        EXPECT_EQ(wire[2], 'd');
        EXPECT_EQ(wire[3], 0u);
        EXPECT_EQ(switch_le32(wire + 4u), expectedMaskSize);
        EXPECT_EQ(switch_le32(wire + 8u), c.offset);
        EXPECT_EQ(switch_le32(wire + 12u), expectedPatOff);
        EXPECT_EQ(switch_le32(wire + 16u), c.len);
        EXPECT_EQ(switch_le32(wire + 20u), c.id);
        EXPECT_EQ(switch_le32(wire + 24u), 0u);
        EXPECT_EQ(switch_le32(wire + 28u), 0u);

        ASSERT_EQ(c.expectedMask.size(), expectedMaskSize);
        for (size_t i = 0; i < expectedMaskSize; ++i)
            EXPECT_EQ(wire[32u + i], c.expectedMask[i]) << "len " << c.len << " mask byte " << i;
        for (size_t i = 0; i < c.len; ++i)
            EXPECT_EQ(wire[4u + expectedPatOff + i], pat[i]) << "len " << c.len << " pat byte " << i;

        EXPECT_EQ(swlan_wowl_pattern_add_encode(c.id, c.offset, pat.data(), c.len, wire, expectedTotal - 1u), 0u);
    }

    uint8_t wire[SWLAN_WOWL_PATTERN_MAX_WIRE] = {};
    uint8_t pat[SWLAN_WOWL_PATTERN_MAX_LEN + 1u] = {0x11u};
    EXPECT_EQ(swlan_wowl_pattern_add_encode(1u, 0u, nullptr, 1u, wire, sizeof(wire)), 0u);
    EXPECT_EQ(swlan_wowl_pattern_add_encode(1u, 0u, pat, 1u, nullptr, sizeof(wire)), 0u);
    EXPECT_EQ(swlan_wowl_pattern_add_encode(1u, 0u, pat, 0u, wire, sizeof(wire)), 0u);
    EXPECT_EQ(swlan_wowl_pattern_add_encode(1u, 0u, pat, SWLAN_WOWL_PATTERN_MAX_LEN + 1u, wire, sizeof(wire)), 0u);
}

TEST(SwitchWLANOffload, NdIpv6UsableAndLinkLocalClassification)
{
    const uint8_t zero[16] = {};
    const uint8_t loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t allNodes[16] = {0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t solNode[16] = {0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xFF, 0x11, 0x22, 0x33};
    const uint8_t llLow[16] = {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t llHigh[16] = {0xFE, 0xBF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t belowLl[16] = {0xFE, 0x7F, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t siteLocal[16] = {0xFE, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t ula[16] = {0xFD, 0x12, 0x34, 0x56, 0x78, 0x9A, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const uint8_t global[16] = {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

    EXPECT_FALSE(swlan_nd_ipv6_usable(nullptr));
    EXPECT_FALSE(swlan_nd_ipv6_usable(zero));
    EXPECT_FALSE(swlan_nd_ipv6_usable(loopback));
    EXPECT_FALSE(swlan_nd_ipv6_usable(allNodes));
    EXPECT_FALSE(swlan_nd_ipv6_usable(solNode));
    EXPECT_TRUE(swlan_nd_ipv6_usable(llLow));
    EXPECT_TRUE(swlan_nd_ipv6_usable(llHigh));
    EXPECT_TRUE(swlan_nd_ipv6_usable(ula));
    EXPECT_TRUE(swlan_nd_ipv6_usable(global));

    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(nullptr));
    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(zero));
    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(allNodes));
    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(belowLl));
    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(siteLocal));
    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(ula));
    EXPECT_FALSE(swlan_nd_ipv6_is_link_local(global));
    EXPECT_TRUE(swlan_nd_ipv6_is_link_local(llLow));
    EXPECT_TRUE(swlan_nd_ipv6_is_link_local(llHigh));
}

TEST(SwitchWLANOffload, NdIpv6PrioritizeOrdersTiersDeduplicatesFiltersAndCaps)
{
    static_assert(SWLAN_ND_HOSTIP_MAX == 8u, "nd hostip cap must be 8");
    static_assert(SWLAN_ND_HOSTIP_MAX == SWITCH_A3_EN0_IPV6_MAX, "nd hostip cap must match A3 wire");
    EXPECT_LE(strlen(SWITCH_A3_EN0_IOVAR) + 1u + sizeof(struct switch_a3_en0_config), 256u);

    const uint8_t input[][16] = {
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
        {0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x99},
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x98},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10},
        {0xFD, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x20},
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10},
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01},
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x12},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x97},
    };
    const bool deprecated[] = {
        false, false, false, true, true, false, false, false, true, false, false, false, false, false, true,
    };
    static_assert(sizeof(input) / sizeof(input[0]) == sizeof(deprecated) / sizeof(deprecated[0]),
                  "test input mismatch");

    uint8_t out[SWLAN_ND_HOSTIP_MAX][16] = {};
    const unsigned count =
        swlan_nd_ipv6_prioritize(input, deprecated, sizeof(input) / sizeof(input[0]), out, SWLAN_ND_HOSTIP_MAX);
    ASSERT_EQ(count, 8u);
    EXPECT_EQ(memcmp(out[0], input[7], 16), 0);
    EXPECT_EQ(memcmp(out[1], input[10], 16), 0);
    EXPECT_EQ(memcmp(out[2], input[5], 16), 0);
    EXPECT_EQ(memcmp(out[3], input[6], 16), 0);
    EXPECT_EQ(memcmp(out[4], input[11], 16), 0);
    EXPECT_EQ(memcmp(out[5], input[12], 16), 0);
    EXPECT_EQ(memcmp(out[6], input[13], 16), 0);
    EXPECT_EQ(memcmp(out[7], input[3], 16), 0);

    uint8_t small[3][16] = {};
    const unsigned smallCount =
        swlan_nd_ipv6_prioritize(input, deprecated, sizeof(input) / sizeof(input[0]), small, 3u);
    ASSERT_EQ(smallCount, 3u);
    EXPECT_EQ(memcmp(small[0], input[7], 16), 0);
    EXPECT_EQ(memcmp(small[1], input[10], 16), 0);
    EXPECT_EQ(memcmp(small[2], input[5], 16), 0);

    uint8_t nullDep[SWLAN_ND_HOSTIP_MAX][16] = {};
    const unsigned nullDepCount =
        swlan_nd_ipv6_prioritize(input, nullptr, sizeof(input) / sizeof(input[0]), nullDep, SWLAN_ND_HOSTIP_MAX);
    ASSERT_EQ(nullDepCount, 8u);
    EXPECT_EQ(memcmp(nullDep[0], input[4], 16), 0);

    const uint8_t tierMix[][16] = {
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x98},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x99},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10},
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01},
    };
    const bool tierMixDep[] = {true, true, false, false};
    uint8_t tierOut[SWLAN_ND_HOSTIP_MAX][16] = {};
    ASSERT_EQ(swlan_nd_ipv6_prioritize(tierMix, tierMixDep, 4u, tierOut, SWLAN_ND_HOSTIP_MAX), 4u);
    EXPECT_EQ(memcmp(tierOut[0], tierMix[3], 16), 0);
    EXPECT_EQ(memcmp(tierOut[1], tierMix[2], 16), 0);
    EXPECT_EQ(memcmp(tierOut[2], tierMix[0], 16), 0);
    EXPECT_EQ(memcmp(tierOut[3], tierMix[1], 16), 0);

    EXPECT_EQ(swlan_nd_ipv6_prioritize(nullptr, deprecated, 1u, out, SWLAN_ND_HOSTIP_MAX), 0u);
    EXPECT_EQ(swlan_nd_ipv6_prioritize(input, deprecated, 1u, nullptr, SWLAN_ND_HOSTIP_MAX), 0u);
    EXPECT_EQ(swlan_nd_ipv6_prioritize(input, deprecated, 0u, out, SWLAN_ND_HOSTIP_MAX), 0u);
    EXPECT_EQ(swlan_nd_ipv6_prioritize(input, deprecated, 1u, out, 0u), 0u);
}

TEST(SwitchWLANOffload, NdIpv6EqualComparesCountsAndBytes)
{
    const uint8_t a[2][16] = {
        {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
        {0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2},
    };
    uint8_t b[2][16] = {};
    memcpy(b, a, sizeof(b));

    EXPECT_TRUE(swlan_nd_ipv6_equal(nullptr, 0u, nullptr, 0u));
    EXPECT_TRUE(swlan_nd_ipv6_equal(a, 0u, nullptr, 0u));
    EXPECT_TRUE(swlan_nd_ipv6_equal(a, 2u, b, 2u));
    EXPECT_FALSE(swlan_nd_ipv6_equal(a, 2u, b, 1u));
    EXPECT_FALSE(swlan_nd_ipv6_equal(nullptr, 1u, b, 1u));
    EXPECT_FALSE(swlan_nd_ipv6_equal(a, 1u, nullptr, 1u));

    b[1][15] = 3;
    EXPECT_FALSE(swlan_nd_ipv6_equal(a, 2u, b, 2u));
}

TEST(SwitchWLANOffload, MkeepAliveFrameEncodeLayoutsDisableAndRejectsInvalidInputs)
{
    static_assert(SWLAN_MKEEP_ALIVE_SLOT_COUNT == 4u, "expected 4 mkeep_alive slots");
    static_assert(SWLAN_MKEEP_ALIVE_OFFLOAD_FIRST == 1u, "offload slots start at 1");
    static_assert(SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT == 3u, "3 offload slots (1..3)");
    static_assert(SWLAN_MKEEP_ALIVE_MIN_PERIOD_MS == 300u, "firmware min period is 300 ms");
    static_assert(SWLAN_MKEEP_ALIVE_MAX_FRAME == 128u, "max offloaded eth frame is 128 B");
    static_assert(SWLAN_MKEEP_ALIVE_MAX_BUF == 139u, "max mkeep_alive wire buffer is 139 B");
    static_assert(SWLAN_KEEPALIVE_MAX_FRAMES == SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT, "station max frames match offload");
    static_assert(SWLAN_KEEPALIVE_MAX_ETH_LEN == SWLAN_MKEEP_ALIVE_MAX_FRAME, "station max eth len matches offload");
    static_assert(sizeof("mkeep_alive") + SWLAN_MKEEP_ALIVE_MAX_BUF <= 256u, "mkeep_alive must fit setVar");
    EXPECT_LE(strlen("mkeep_alive") + 1u + SWLAN_MKEEP_ALIVE_MAX_BUF, 256u);

    std::vector<uint8_t> eth(43u);
    for (size_t i = 0; i < eth.size(); ++i)
        eth[i] = static_cast<uint8_t>(0x10u + i);

    uint8_t buf[SWLAN_MKEEP_ALIVE_MAX_BUF];
    for (uint8_t slot = SWLAN_MKEEP_ALIVE_OFFLOAD_FIRST; slot < SWLAN_MKEEP_ALIVE_SLOT_COUNT; ++slot) {
        memset(buf, 0xAA, sizeof(buf));
        const uint32_t periodMs = 20000u + static_cast<uint32_t>(slot) * 1000u;
        const size_t n = swlan_mkeep_alive_frame_encode(buf, sizeof(buf), slot, periodMs, eth.data(), eth.size());
        ASSERT_EQ(n, SWLAN_MKEEP_ALIVE_SIZE + eth.size());
        EXPECT_EQ(switch_le16(buf + 0), SWLAN_MKEEP_ALIVE_VERSION);
        EXPECT_EQ(switch_le16(buf + 2), n);
        EXPECT_EQ(switch_le32(buf + 4), periodMs);
        EXPECT_EQ(switch_le16(buf + 8), eth.size());
        EXPECT_EQ(buf[10], slot);
        EXPECT_EQ(memcmp(buf + SWLAN_MKEEP_ALIVE_SIZE, eth.data(), eth.size()), 0);
    }

    std::vector<uint8_t> minEth(14u, 0x5Au);
    memset(buf, 0xAA, sizeof(buf));
    ASSERT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 1u, SWLAN_MKEEP_ALIVE_MIN_PERIOD_MS, minEth.data(),
                                             minEth.size()),
              25u);
    EXPECT_EQ(switch_le32(buf + 4), 300u);
    EXPECT_EQ(switch_le16(buf + 8), 14u);

    std::vector<uint8_t> maxEth(SWLAN_MKEEP_ALIVE_MAX_FRAME, 0xC3u);
    memset(buf, 0xAA, sizeof(buf));
    ASSERT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 3u, 60000u, maxEth.data(), maxEth.size()),
              SWLAN_MKEEP_ALIVE_MAX_BUF);
    EXPECT_EQ(switch_le16(buf + 2), SWLAN_MKEEP_ALIVE_MAX_BUF);
    EXPECT_EQ(switch_le16(buf + 8), SWLAN_MKEEP_ALIVE_MAX_FRAME);
    EXPECT_EQ(memcmp(buf + SWLAN_MKEEP_ALIVE_SIZE, maxEth.data(), maxEth.size()), 0);

    memset(buf, 0xAA, sizeof(buf));
    ASSERT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 2u, 0u, nullptr, 0u), SWLAN_MKEEP_ALIVE_SIZE);
    EXPECT_EQ(switch_le16(buf + 0), 1u);
    EXPECT_EQ(switch_le16(buf + 2), SWLAN_MKEEP_ALIVE_SIZE);
    EXPECT_EQ(switch_le32(buf + 4), 0u);
    EXPECT_EQ(switch_le16(buf + 8), 0u);
    EXPECT_EQ(buf[10], 2u);
    EXPECT_EQ(swlan_mkeep_alive_frame_encode(buf, SWLAN_MKEEP_ALIVE_SIZE - 1u, 2u, 0u, nullptr, 0u), 0u);

    EXPECT_EQ(swlan_mkeep_alive_frame_encode(nullptr, sizeof(buf), 1u, 1000u, eth.data(), eth.size()), 0u);
    EXPECT_EQ(
        swlan_mkeep_alive_frame_encode(buf, sizeof(buf), SWLAN_MKEEP_ALIVE_SLOT_COUNT, 1000u, eth.data(), eth.size()),
        0u);
    EXPECT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 1u, SWLAN_MKEEP_ALIVE_MIN_PERIOD_MS - 1u, eth.data(),
                                             eth.size()),
              0u);
    EXPECT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 1u, 1000u, nullptr, eth.size()), 0u);
    EXPECT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 1u, 1000u, eth.data(), 13u), 0u);
    std::vector<uint8_t> overEth(SWLAN_MKEEP_ALIVE_MAX_FRAME + 1u, 0x11u);
    EXPECT_EQ(swlan_mkeep_alive_frame_encode(buf, sizeof(buf), 1u, 1000u, overEth.data(), overEth.size()), 0u);
    EXPECT_EQ(swlan_mkeep_alive_frame_encode(buf, SWLAN_MKEEP_ALIVE_SIZE + eth.size() - 1u, 1u, 1000u, eth.data(),
                                             eth.size()),
              0u);
}

TEST(SwitchWLANOffload, KeepaliveFrameBuildEthFramesIpv4Ipv6AndValidatesBounds)
{
    const uint8_t dst[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    const uint8_t src[6] = {0x98, 0xB6, 0xE9, 0x5C, 0x10, 0xC8};
    const uint8_t ip4[29] = {0x45, 0x00, 0x00, 0x1D, 0x12, 0x34, 0x00, 0x00, 0x40, 0x11, 0x00, 0x00, 192,  168, 1,
                             10,   198,  51,   100,  1,    0x11, 0x94, 0x11, 0x94, 0x00, 0x09, 0x00, 0x00, 0xFF};

    uint8_t eth[SWLAN_KEEPALIVE_MAX_ETH_LEN];
    memset(eth, 0x55, sizeof(eth));
    const size_t v4Len = swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, src, 0x0800u, ip4, sizeof(ip4));
    ASSERT_EQ(v4Len, 14u + sizeof(ip4));
    EXPECT_EQ(memcmp(eth + 0, dst, 6u), 0);
    EXPECT_EQ(memcmp(eth + 6, src, 6u), 0);
    EXPECT_EQ(eth[12], 0x08u);
    EXPECT_EQ(eth[13], 0x00u);
    EXPECT_EQ(memcmp(eth + 14, ip4, sizeof(ip4)), 0);

    uint8_t wire[SWLAN_MKEEP_ALIVE_MAX_BUF] = {};
    ASSERT_EQ(swlan_mkeep_alive_frame_encode(wire, sizeof(wire), 1u, 20000u, eth, v4Len),
              SWLAN_MKEEP_ALIVE_SIZE + v4Len);
    EXPECT_EQ(memcmp(wire + SWLAN_MKEEP_ALIVE_SIZE, eth, v4Len), 0);

    std::vector<uint8_t> ip6(48u, 0x60u);
    memset(eth, 0x55, sizeof(eth));
    const size_t v6Len = swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, src, 0x86DDu, ip6.data(), ip6.size());
    ASSERT_EQ(v6Len, 14u + ip6.size());
    EXPECT_EQ(eth[12], 0x86u);
    EXPECT_EQ(eth[13], 0xDDu);
    EXPECT_EQ(memcmp(eth + 14, ip6.data(), ip6.size()), 0);

    std::vector<uint8_t> maxIp(SWLAN_MKEEP_ALIVE_MAX_FRAME - 14u, 0x42u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, src, 0x0800u, maxIp.data(), maxIp.size()),
              SWLAN_MKEEP_ALIVE_MAX_FRAME);

    std::vector<uint8_t> overIp(SWLAN_MKEEP_ALIVE_MAX_FRAME - 13u, 0x42u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, src, 0x0800u, overIp.data(), overIp.size()), 0u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(nullptr, sizeof(eth), dst, src, 0x0800u, ip4, sizeof(ip4)), 0u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, sizeof(eth), nullptr, src, 0x0800u, ip4, sizeof(ip4)), 0u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, nullptr, 0x0800u, ip4, sizeof(ip4)), 0u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, src, 0x0800u, nullptr, sizeof(ip4)), 0u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, sizeof(eth), dst, src, 0x0800u, ip4, 0u), 0u);
    EXPECT_EQ(swlan_keepalive_frame_build_eth(eth, 14u + sizeof(ip4) - 1u, dst, src, 0x0800u, ip4, sizeof(ip4)), 0u);
}

namespace {

std::vector<uint8_t> makeIpv4TcpProbe(const uint8_t srcIp[4], const uint8_t dstIp[4], uint16_t ipid, uint8_t ttl,
                                      uint16_t srcPort, uint16_t dstPort, uint32_t wireSeq, uint32_t wireAck,
                                      uint8_t tcpFlags, uint16_t win, size_t ipOptBytes = 0u)
{
    const size_t ihl = 20u + ipOptBytes;
    std::vector<uint8_t> pkt(ihl + 20u, 0u);
    pkt[0] = static_cast<uint8_t>(0x40u | (ihl / 4u));
    switch_put_be16(pkt.data() + 2u, static_cast<uint16_t>(pkt.size()));
    switch_put_be16(pkt.data() + 4u, ipid);
    pkt[8] = ttl;
    pkt[9] = 6u;
    memcpy(pkt.data() + 12u, srcIp, 4u);
    memcpy(pkt.data() + 16u, dstIp, 4u);

    uint8_t *tcp = pkt.data() + ihl;
    switch_put_be16(tcp + 0u, srcPort);
    switch_put_be16(tcp + 2u, dstPort);
    switch_put_be32(tcp + 4u, wireSeq);
    switch_put_be32(tcp + 8u, wireAck);
    tcp[12] = 0x50u;
    tcp[13] = tcpFlags;
    switch_put_be16(tcp + 14u, win);
    return pkt;
}

}  // namespace

TEST(SwitchWLANOffload, TcpkaWireSizesWowlBitsAndGetVarWithFit)
{
    static_assert(SWLAN_TCPKA_MAX_SESSIONS == 4u, "BCM4356A3 supports 4 TCPKA sessions");
    static_assert(sizeof(swlan_tcpka_conn_add) == 116u, "tcpka_conn_add must be 116 bytes");
    static_assert(sizeof(swlan_tcpka_conn_enable) == 20u, "tcpka_conn_enable must be 20 bytes");
    static_assert(sizeof(swlan_tcpka_wake_cause) == 8u, "tcpka_wake_cause must be 8 bytes");
    static_assert(SWLAN_WOWL_TCPKEEP_TIME == 0x00020000u, "WL_WOWL_TCPKEEP_TIME bit");
    static_assert(SWLAN_WOWL_TCPKEEP_DATA == 0x00100000u, "WL_WOWL_TCPKEEP_DATA bit");
    static_assert((SWLAN_WOWL_VALID_MASK & (SWLAN_WOWL_TCPKEEP_TIME | SWLAN_WOWL_TCPKEEP_DATA)) ==
                      (SWLAN_WOWL_TCPKEEP_TIME | SWLAN_WOWL_TCPKEEP_DATA),
                  "valid mask covers TCPKA bits");
    static_assert(sizeof("tcpka_conn_add") + SWLAN_TCPKA_CONN_ADD_SIZE <= 256u, "tcpka_conn_add must fit getVarWith");
    static_assert(sizeof("tcpka_conn_enable") + SWLAN_TCPKA_CONN_ENABLE_SIZE <= 256u,
                  "tcpka_conn_enable must fit getVarWith");
    static_assert(sizeof("tcpka_conn_del") + 4u <= 256u, "tcpka_conn_del must fit setVar");

    EXPECT_EQ(sizeof("tcpka_conn_add") + SWLAN_TCPKA_CONN_ADD_SIZE, 131u);
    EXPECT_EQ(sizeof("tcpka_conn_enable") + SWLAN_TCPKA_CONN_ENABLE_SIZE, 38u);
    EXPECT_EQ(swlan_wowl_mask(SWLAN_WOWL_TCPKEEP_DATA | SWLAN_WOWL_TCPKEEP_TIME, false), SWLAN_WOWL_DEFAULT_MASK);
}

TEST(SwitchWLANOffload, TcpkaParseIpv4ProbeRecoversXnuSeqAndConvertsTicks)
{
    const uint8_t dstMac[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    const uint8_t srcIp[4] = {192, 168, 1, 42};
    const uint8_t dstIp[4] = {17, 57, 144, 150};
    constexpr uint32_t kSndUna = 0x12345678u;
    constexpr uint32_t kRcvNxt = 0x9ABCDEF0u;

    // XNU tcp_make_keepalive_frame(is_probe=TRUE) writes th_seq = htonl(snd_una - 1).
    const auto probe =
        makeIpv4TcpProbe(srcIp, dstIp, 0x4321u, 64u, 52230u, 5223u, kSndUna - 1u, kRcvNxt, 0x10u, 0x4000u);
    swlan_tcp_keepalive ka = {};
    ASSERT_TRUE(swlan_tcpka_parse_ipv4_probe(probe.data(), probe.size(), dstMac, 30000u, 5000u, 3u, &ka));
    EXPECT_EQ(memcmp(ka.dst_mac, dstMac, 6u), 0);
    EXPECT_EQ(memcmp(ka.src_ip, srcIp, 4u), 0);
    EXPECT_EQ(memcmp(ka.dst_ip, dstIp, 4u), 0);
    EXPECT_EQ(ka.src_port, 52230u);
    EXPECT_EQ(ka.dst_port, 5223u);
    EXPECT_EQ(ka.ipid, 0x4321u);
    EXPECT_EQ(ka.ip_ttl, 64u);
    EXPECT_EQ(ka.seq, kSndUna);
    EXPECT_EQ(ka.ack, kRcvNxt);
    EXPECT_EQ(ka.tcp_flags, SWLAN_TCPKA_TH_ACK);
    EXPECT_EQ(ka.tcp_win, 0x4000u);
    EXPECT_EQ(ka.interval_sec, 30u);
    EXPECT_EQ(ka.retry_interval_sec, 45u);

    const auto wrapProbe =
        makeIpv4TcpProbe(srcIp, dstIp, 0u, 64u, 12345u, 443u, 0xFFFFFFFFu, 0x00000001u, 0x10u, 0x2000u);
    ASSERT_TRUE(swlan_tcpka_parse_ipv4_probe(wrapProbe.data(), wrapProbe.size(), dstMac, 1u, 0u, 0u, &ka));
    EXPECT_EQ(ka.seq, 0u);
    EXPECT_EQ(ka.ack, 1u);
    EXPECT_EQ(ka.interval_sec, 1u);
    EXPECT_EQ(ka.retry_interval_sec, 0u);

    const auto optProbe = makeIpv4TcpProbe(srcIp, dstIp, 0x1111u, 128u, 50000u, 443u, 99u, 200u, 0x10u, 0x8000u, 4u);
    ASSERT_TRUE(swlan_tcpka_parse_ipv4_probe(optProbe.data(), optProbe.size(), dstMac, 56320u, 9464u, 8u, &ka));
    EXPECT_EQ(ka.src_port, 50000u);
    EXPECT_EQ(ka.dst_port, 443u);
    EXPECT_EQ(ka.seq, 100u);
    EXPECT_EQ(ka.ack, 200u);
    EXPECT_EQ(ka.interval_sec, 57u);
    EXPECT_EQ(ka.retry_interval_sec, 57u + 8u * 10u);

    EXPECT_EQ(swlan_tcpka_xnu_ticks_to_sec(0u), 0u);
    EXPECT_EQ(swlan_tcpka_xnu_ticks_to_sec(1u), 1u);
    EXPECT_EQ(swlan_tcpka_xnu_ticks_to_sec(1000u), 1u);
    EXPECT_EQ(swlan_tcpka_xnu_ticks_to_sec(1001u), 2u);
    EXPECT_EQ(swlan_tcpka_xnu_ticks_to_sec(65535u), 66u);

    const uint8_t zeroMac[6] = {};
    const uint8_t zeroIp[4] = {};
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(nullptr, probe.size(), dstMac, 30000u, 5000u, 3u, &ka));
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(probe.data(), probe.size(), nullptr, 30000u, 5000u, 3u, &ka));
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(probe.data(), probe.size(), dstMac, 30000u, 5000u, 3u, nullptr));
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(probe.data(), 39u, dstMac, 30000u, 5000u, 3u, &ka));
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(probe.data(), probe.size(), zeroMac, 30000u, 5000u, 3u, &ka));
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(probe.data(), probe.size(), dstMac, 0u, 5000u, 3u, &ka));

    auto bad = probe;
    bad[0] = 0x60u;
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(bad.data(), bad.size(), dstMac, 30000u, 5000u, 3u, &ka));

    bad = probe;
    bad[0] = 0x44u;
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(bad.data(), bad.size(), dstMac, 30000u, 5000u, 3u, &ka));

    bad = probe;
    bad[0] = 0x46u;
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(bad.data(), bad.size(), dstMac, 30000u, 5000u, 3u, &ka));

    bad = probe;
    bad[9] = 17u;
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(bad.data(), bad.size(), dstMac, 30000u, 5000u, 3u, &ka));

    const auto badSrcPort = makeIpv4TcpProbe(srcIp, dstIp, 1u, 64u, 0u, 443u, 10u, 20u, 0x10u, 0x1000u);
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(badSrcPort.data(), badSrcPort.size(), dstMac, 30000u, 5000u, 3u, &ka));

    const auto badDstPort = makeIpv4TcpProbe(srcIp, dstIp, 1u, 64u, 5000u, 0u, 10u, 20u, 0x10u, 0x1000u);
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(badDstPort.data(), badDstPort.size(), dstMac, 30000u, 5000u, 3u, &ka));

    const auto badSrcIp = makeIpv4TcpProbe(zeroIp, dstIp, 1u, 64u, 5000u, 443u, 10u, 20u, 0x10u, 0x1000u);
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(badSrcIp.data(), badSrcIp.size(), dstMac, 30000u, 5000u, 3u, &ka));

    const auto badDstIp = makeIpv4TcpProbe(srcIp, zeroIp, 1u, 64u, 5000u, 443u, 10u, 20u, 0x10u, 0x1000u);
    EXPECT_FALSE(swlan_tcpka_parse_ipv4_probe(badDstIp.data(), badDstIp.size(), dstMac, 30000u, 5000u, 3u, &ka));
}

TEST(SwitchWLANOffload, TcpkaConnAddEncodeExactLayoutClampingAndGuards)
{
    swlan_tcp_keepalive ka = {};
    const uint8_t dstMac[6] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    const uint8_t srcIp[4] = {10, 0, 1, 25};
    const uint8_t dstIp[4] = {17, 57, 145, 3};
    memcpy(ka.dst_mac, dstMac, 6u);
    memcpy(ka.src_ip, srcIp, 4u);
    memcpy(ka.dst_ip, dstIp, 4u);
    ka.src_port = 51000u;
    ka.dst_port = 5223u;
    ka.ipid = 0xBEEFu;
    ka.ip_ttl = 64u;
    ka.seq = 0xA1B2C3D4u;
    ka.ack = 0x55667788u;
    ka.tcp_flags = SWLAN_TCPKA_TH_ACK;
    ka.tcp_win = 0x3210u;
    ka.interval_sec = 30u;
    ka.retry_interval_sec = 90u;

    uint8_t wire[SWLAN_TCPKA_CONN_ADD_SIZE];
    memset(wire, 0xAA, sizeof(wire));
    ASSERT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, sizeof(wire)), SWLAN_TCPKA_CONN_ADD_SIZE);

    EXPECT_EQ(switch_le32(wire + 0x00u), 0u);
    EXPECT_EQ(switch_le16(wire + 0x04u), 29u);
    EXPECT_EQ(switch_le16(wire + 0x06u), 89u);
    EXPECT_EQ(memcmp(wire + 0x08u, dstMac, 6u), 0);
    EXPECT_EQ(memcmp(wire + 0x0Eu, srcIp, 4u), 0);
    EXPECT_EQ(memcmp(wire + 0x12u, dstIp, 4u), 0);
    EXPECT_EQ(switch_le16(wire + 0x16u), 0xBEEFu);
    EXPECT_EQ(switch_le16(wire + 0x18u), 51000u);
    EXPECT_EQ(switch_le16(wire + 0x1Au), 5223u);
    EXPECT_EQ(wire[0x1Cu], 64u);
    EXPECT_EQ(wire[0x1Du], 0u);
    EXPECT_EQ(wire[0x1Eu], 0u);
    EXPECT_EQ(wire[0x1Fu], 0u);
    EXPECT_EQ(switch_le32(wire + 0x20u), 0xA1B2C3D4u);
    EXPECT_EQ(switch_le32(wire + 0x24u), 0x55667788u);
    EXPECT_EQ(switch_le32(wire + 0x28u), 0u);
    EXPECT_EQ(switch_le16(wire + 0x2Cu), 0x0010u);
    EXPECT_EQ(switch_le16(wire + 0x2Eu), 0x3210u);
    for (size_t i = 0; i < SWLAN_TCPKA_MAX_PAYLOAD; ++i)
        EXPECT_EQ(wire[0x30u + i], 0u) << "payload byte " << i;
    EXPECT_EQ(switch_le32(wire + 0x70u), 0xFFFFFFFEu);

    swlan_tcpka_conn_add unpacked = {};
    memcpy(&unpacked, wire, sizeof(unpacked));
    EXPECT_EQ(unpacked.reserved, 0u);
    EXPECT_EQ(unpacked.interval, 29u);
    EXPECT_EQ(unpacked.retry_interval, 89u);
    EXPECT_EQ(unpacked.ipid, 0xBEEFu);
    EXPECT_EQ(unpacked.src_port, 51000u);
    EXPECT_EQ(unpacked.dst_port, 5223u);
    EXPECT_EQ(unpacked.ip_ttl, 64u);
    EXPECT_EQ(unpacked.seq, 0xA1B2C3D4u);
    EXPECT_EQ(unpacked.ack, 0x55667788u);
    EXPECT_EQ(unpacked.tcpka_payload_len, 0u);
    EXPECT_EQ(unpacked.tcp_flags, 0x0010u);
    EXPECT_EQ(unpacked.tcp_win, 0x3210u);
    EXPECT_EQ(unpacked.rst_delay, -2);

    ka.interval_sec = 1u;
    ka.retry_interval_sec = 0u;
    ka.tcp_flags = 0u;
    ASSERT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, sizeof(wire)), SWLAN_TCPKA_CONN_ADD_SIZE);
    EXPECT_EQ(switch_le16(wire + 0x04u), 1u);
    EXPECT_EQ(switch_le16(wire + 0x06u), 0u);
    EXPECT_EQ(switch_le16(wire + 0x2Cu), SWLAN_TCPKA_TH_ACK);

    ka.interval_sec = 2u;
    ASSERT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, sizeof(wire)), SWLAN_TCPKA_CONN_ADD_SIZE);
    EXPECT_EQ(switch_le16(wire + 0x04u), 1u);

    ka.interval_sec = 30u;
    ka.retry_interval_sec = 10u;
    ASSERT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, sizeof(wire)), SWLAN_TCPKA_CONN_ADD_SIZE);
    EXPECT_EQ(switch_le16(wire + 0x04u), 29u);
    EXPECT_EQ(switch_le16(wire + 0x06u), 29u + SWLAN_TCPKA_MIN_ACK_GRACE_SEC);

    ka.interval_sec = 0u;
    ka.retry_interval_sec = 1u;
    ASSERT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, sizeof(wire)), SWLAN_TCPKA_CONN_ADD_SIZE);
    EXPECT_EQ(switch_le16(wire + 0x04u), 0u);
    EXPECT_EQ(switch_le16(wire + 0x06u), 1u);

    ka.interval_sec = 65535u;
    ka.retry_interval_sec = 10u;
    ASSERT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, sizeof(wire)), SWLAN_TCPKA_CONN_ADD_SIZE);
    EXPECT_EQ(switch_le16(wire + 0x04u), 65534u);
    EXPECT_EQ(switch_le16(wire + 0x06u), 65535u);

    EXPECT_EQ(swlan_tcpka_conn_add_encode(nullptr, wire, sizeof(wire)), 0u);
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&ka, nullptr, sizeof(wire)), 0u);
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&ka, wire, SWLAN_TCPKA_CONN_ADD_SIZE - 1u), 0u);

    auto invalid = ka;
    invalid.src_port = 0u;
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&invalid, wire, sizeof(wire)), 0u);

    invalid = ka;
    invalid.dst_port = 0u;
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&invalid, wire, sizeof(wire)), 0u);

    invalid = ka;
    memset(invalid.dst_mac, 0, sizeof(invalid.dst_mac));
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&invalid, wire, sizeof(wire)), 0u);

    invalid = ka;
    memset(invalid.src_ip, 0, sizeof(invalid.src_ip));
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&invalid, wire, sizeof(wire)), 0u);

    invalid = ka;
    memset(invalid.dst_ip, 0, sizeof(invalid.dst_ip));
    EXPECT_EQ(swlan_tcpka_conn_add_encode(&invalid, wire, sizeof(wire)), 0u);
}

TEST(SwitchWLANOffload, TcpkaConnEnableAndWakeCauseWireLayouts)
{
    uint8_t en[SWLAN_TCPKA_CONN_ENABLE_SIZE];
    for (uint32_t id = 1u; id <= SWLAN_TCPKA_MAX_SESSIONS; ++id) {
        memset(en, 0xAA, sizeof(en));
        ASSERT_EQ(swlan_tcpka_conn_enable_encode(id, true, en, sizeof(en)), SWLAN_TCPKA_CONN_ENABLE_SIZE);
        EXPECT_EQ(switch_le32(en + 0x00u), id);
        EXPECT_EQ(switch_le32(en + 0x04u), 1u);
        for (size_t i = 8u; i < sizeof(en); ++i)
            EXPECT_EQ(en[i], 0u);

        memset(en, 0xAA, sizeof(en));
        ASSERT_EQ(swlan_tcpka_conn_enable_encode(id, false, en, sizeof(en)), SWLAN_TCPKA_CONN_ENABLE_SIZE);
        EXPECT_EQ(switch_le32(en + 0x00u), id);
        EXPECT_EQ(switch_le32(en + 0x04u), 0u);
    }

    EXPECT_EQ(swlan_tcpka_conn_enable_encode(0u, true, en, sizeof(en)), 0u);
    EXPECT_EQ(swlan_tcpka_conn_enable_encode(SWLAN_TCPKA_MAX_SESSIONS + 1u, true, en, sizeof(en)), 0u);
    EXPECT_EQ(swlan_tcpka_conn_enable_encode(1u, true, nullptr, sizeof(en)), 0u);
    EXPECT_EQ(swlan_tcpka_conn_enable_encode(1u, true, en, SWLAN_TCPKA_CONN_ENABLE_SIZE - 1u), 0u);

    const uint8_t rawCause[8] = {0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00};
    uint32_t sessId = 0u;
    uint32_t cause = 0u;
    ASSERT_TRUE(swlan_tcpka_wake_cause_decode(rawCause, sizeof(rawCause), &sessId, &cause));
    EXPECT_EQ(sessId, 3u);
    EXPECT_EQ(cause, SWLAN_TCPKA_WAKE_TIMEOUT);
    EXPECT_FALSE(swlan_tcpka_wake_cause_decode(nullptr, sizeof(rawCause), &sessId, &cause));
    EXPECT_FALSE(swlan_tcpka_wake_cause_decode(rawCause, 7u, &sessId, &cause));
    EXPECT_FALSE(swlan_tcpka_wake_cause_decode(rawCause, sizeof(rawCause), nullptr, &cause));
    EXPECT_FALSE(swlan_tcpka_wake_cause_decode(rawCause, sizeof(rawCause), &sessId, nullptr));
}

TEST(SwitchWLANOffload, SleepKeepaliveStackSnapshotBoundsStayCompact)
{
    static_assert(SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT * sizeof(swlan_keepalive_frame) +
                          SWLAN_TCPKA_MAX_SESSIONS * sizeof(swlan_tcp_keepalive) <=
                      1024u,
                  "sleep keepalive stack buffers must stay small for lock-free snapshot collection");
    static_assert(SWLAN_MKEEP_ALIVE_WOW_PERIOD_MS > SWLAN_MKEEP_ALIVE_PERIOD_MS,
                  "WoWLAN null keepalive period must be longer than awake period");
    EXPECT_LE(SWLAN_MKEEP_ALIVE_OFFLOAD_COUNT, SWLAN_KEEPALIVE_MAX_FRAMES);

    uint8_t pkt[SWLAN_MKEEP_ALIVE_SIZE] = {};
    swlan_mkeep_alive_null_encode(pkt, SWLAN_MKEEP_ALIVE_SLOT, SWLAN_MKEEP_ALIVE_WOW_PERIOD_MS);
    EXPECT_EQ(switch_le32(pkt + 4u), SWLAN_MKEEP_ALIVE_WOW_PERIOD_MS);
    EXPECT_EQ(pkt[10], SWLAN_MKEEP_ALIVE_SLOT);
}
