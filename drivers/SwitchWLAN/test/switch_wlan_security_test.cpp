// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cstdint>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>

#include "../SwitchWLANSecurity.h"

namespace {

using namespace swlan::sec;

std::vector<uint8_t> buildApRsn(const std::vector<uint8_t> &akms, uint16_t rsnCaps, uint8_t groupCipher = 4,
                                uint8_t groupMgmtCipher = 0, bool withRsnXeH2e = false)
{
    std::vector<uint8_t> rsn;
    rsn.push_back(48);
    rsn.push_back(0);
    rsn.push_back(1);
    rsn.push_back(0);
    rsn.insert(rsn.end(), {0x00, 0x0F, 0xAC, groupCipher});
    rsn.push_back(1);
    rsn.push_back(0);
    rsn.insert(rsn.end(), {0x00, 0x0F, 0xAC, 4});
    rsn.push_back(static_cast<uint8_t>(akms.size()));
    rsn.push_back(0);
    for (uint8_t akm : akms)
        rsn.insert(rsn.end(), {0x00, 0x0F, 0xAC, akm});
    rsn.push_back(static_cast<uint8_t>(rsnCaps & 0xFFu));
    rsn.push_back(static_cast<uint8_t>(rsnCaps >> 8));
    if (groupMgmtCipher) {
        rsn.push_back(0);
        rsn.push_back(0);
        rsn.insert(rsn.end(), {0x00, 0x0F, 0xAC, groupMgmtCipher});
    }
    rsn[1] = static_cast<uint8_t>(rsn.size() - 2);
    if (withRsnXeH2e)
        rsn.insert(rsn.end(), {244, 1, 0x20});
    return rsn;
}

TEST(SwitchWLANSecurity, OpenNetworkAndUnsupportedLegacy)
{
    Plan plan;
    const char *why = nullptr;
    JoinInput in = {};
    EXPECT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_FALSE(plan.secured);
    EXPECT_EQ(plan.akm, kAkmNone);

    in.apCaps = 1u << 4;
    EXPECT_EQ(selectSecurity(in, plan, &why), Status::kUnsupported);
    ASSERT_NE(why, nullptr);

    const uint8_t wpa1[] = {221, 6, 0x00, 0x50, 0xF2, 0x01, 1, 0};
    in.apIes = wpa1;
    in.apIeLen = sizeof wpa1;
    EXPECT_EQ(selectSecurity(in, plan, &why), Status::kUnsupported);
}

TEST(SwitchWLANSecurity, Wpa3OnlyH2eAndHnp)
{
    const auto iesH2e = buildApRsn({kAkmSae}, 0x00c0, 4, 6, true);
    const char pass[] = "short";
    JoinInput in = {};
    in.apIes = iesH2e.data();
    in.apIeLen = iesH2e.size();
    in.apCaps = 1u << 4;
    in.authUpper = kAuthUpperWpa3Sae;
    in.assocFlags = kAssocFlagMfpRequired;
    in.key = reinterpret_cast<const uint8_t *>(pass);
    in.keyLen = sizeof pass - 1;

    Plan plan;
    const char *why = nullptr;
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_TRUE(plan.secured);
    EXPECT_EQ(plan.akm, kAkmSae);
    EXPECT_EQ(plan.mfpMode, 2u);
    EXPECT_EQ(plan.authUpper, kAuthUpperWpa3Sae);
    EXPECT_EQ(plan.flags, SWITCH_A3_SEC_FLAG_MFP_CAP | SWITCH_A3_SEC_FLAG_MFP_REQ | SWITCH_A3_SEC_FLAG_SAE_H2E);
    EXPECT_EQ(plan.rsnIeLen, 28u);
    EXPECT_EQ(plan.rsnIe[19], kAkmSae);
    EXPECT_EQ(plan.rsnIe[20], 0xc0u);
    EXPECT_EQ(plan.rsnIe[27], 6u);
    EXPECT_EQ(plan.rsnXeLen, 3u);
    EXPECT_EQ(plan.rsnXe[0], 244u);
    EXPECT_EQ(plan.rsnXe[2], 0x20u);

    const auto iesHnp = buildApRsn({kAkmSae}, 0x00c0, 4, 0, false);
    in.apIes = iesHnp.data();
    in.apIeLen = iesHnp.size();
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_EQ(plan.akm, kAkmSae);
    EXPECT_EQ(plan.flags & SWITCH_A3_SEC_FLAG_SAE_H2E, 0u);
    EXPECT_EQ(plan.rsnXeLen, 0u);
}

TEST(SwitchWLANSecurity, TransitionModePrefersSaeWithPassphraseAndUsesPmkForPsk)
{
    const auto ies = buildApRsn({kAkmPsk, kAkmSae}, 0x0080, 4, 6, true);
    const char pass[] = "correct horse battery";
    JoinInput in = {};
    in.apIes = ies.data();
    in.apIeLen = ies.size();
    in.apCaps = 1u << 4;
    in.key = reinterpret_cast<const uint8_t *>(pass);
    in.keyLen = sizeof pass - 1;

    Plan plan;
    const char *why = nullptr;
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_EQ(plan.akm, kAkmSae);
    EXPECT_EQ(plan.mfpMode, 2u);
    EXPECT_NE(plan.flags & SWITCH_A3_SEC_FLAG_SAE_H2E, 0u);

    const uint8_t pmk[32] = {0x42};
    in.key = pmk;
    in.keyLen = sizeof pmk;
    in.keyIsPmk = true;
    in.authUpper = kAuthUpperWpa2Psk;
    in.assocFlags = kAssocFlagMfpCapable;
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_EQ(plan.akm, kAkmPsk);
    EXPECT_EQ(plan.mfpMode, 1u);
    EXPECT_NE(plan.flags & SWITCH_A3_SEC_FLAG_PMK_READY, 0u);
    EXPECT_NE(plan.flags & SWITCH_A3_SEC_FLAG_MFP_CAP, 0u);
    EXPECT_EQ(plan.flags & SWITCH_A3_SEC_FLAG_MFP_REQ, 0u);
    EXPECT_EQ(plan.rsnIeLen, 28u);
    EXPECT_EQ(plan.rsnIe[19], kAkmPsk);
    EXPECT_EQ(plan.rsnIe[20], 0x80u);
}

TEST(SwitchWLANSecurity, FallbackPmkUsedWhenApOnlyOffersWpa2)
{
    const auto ies = buildApRsn({kAkmPsk}, 0x0000);
    const char pass[] = "sae-passphrase";
    uint8_t fallback[32];
    memset(fallback, 0xa5, sizeof fallback);

    JoinInput in = {};
    in.apIes = ies.data();
    in.apIeLen = ies.size();
    in.apCaps = 1u << 4;
    in.authUpper = kAuthUpperWpa3Sae;
    in.key = reinterpret_cast<const uint8_t *>(pass);
    in.keyLen = sizeof pass - 1;
    in.fallbackPmk = fallback;
    in.fallbackPmkLen = sizeof fallback;

    Plan plan;
    const char *why = nullptr;
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_EQ(plan.akm, kAkmPsk);
    EXPECT_EQ(plan.mfpMode, 0u);
    EXPECT_EQ(plan.flags, SWITCH_A3_SEC_FLAG_PMK_READY);
    EXPECT_EQ(memcmp(plan.key, fallback, 32), 0);
    EXPECT_EQ(plan.rsnIeLen, 22u);

    in.authUpper = kAuthUpperWpa2Psk;
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_EQ(plan.akm, kAkmPsk);
    EXPECT_EQ(plan.flags, SWITCH_A3_SEC_FLAG_PMK_READY);
    EXPECT_EQ(memcmp(plan.key, fallback, 32), 0);
}

TEST(SwitchWLANSecurity, Wpa2PskSha256AndHexPmkAndWireSerialization)
{
    const auto ies = buildApRsn({kAkmPskSha256}, 0x00c0, 4, 6, false);
    const char hexPmk[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    JoinInput in = {};
    in.apIes = ies.data();
    in.apIeLen = ies.size();
    in.apCaps = 1u << 4;
    in.authUpper = kAuthUpperSha256Psk;
    in.key = reinterpret_cast<const uint8_t *>(hexPmk);
    in.keyLen = 64;

    Plan plan;
    const char *why = nullptr;
    ASSERT_EQ(selectSecurity(in, plan, &why), Status::kOk);
    EXPECT_EQ(plan.akm, kAkmPskSha256);
    EXPECT_EQ(plan.mfpMode, 2u);
    EXPECT_NE(plan.flags & SWITCH_A3_SEC_FLAG_PMK_READY, 0u);
    EXPECT_EQ(plan.key[0], 0x01u);
    EXPECT_EQ(plan.key[1], 0x23u);
    EXPECT_EQ(plan.key[7], 0xefu);

    const uint8_t ssid[] = {'l', 'a', 'b'};
    const uint8_t bssid[6] = {1, 2, 3, 4, 5, 6};
    switch_a3_sec_cfg cfg = {};
    fillSecCfg(plan, ssid, sizeof ssid, bssid, true, cfg);
    EXPECT_EQ(cfg.magic, SWITCH_A3_SEC_CFG_MAGIC);
    EXPECT_EQ(cfg.version, SWITCH_A3_SEC_CFG_VERSION);
    EXPECT_EQ(cfg.size, sizeof cfg);
    EXPECT_EQ(cfg.op, SWITCH_A3_SEC_OP_CONFIGURE);
    EXPECT_EQ(cfg.akm, kAkmPskSha256);
    EXPECT_NE(cfg.flags & SWITCH_A3_SEC_FLAG_HAS_BSSID, 0u);
    EXPECT_EQ(cfg.ssid_len, sizeof ssid);
    EXPECT_EQ(cfg.key_len, 32u);
    EXPECT_EQ(cfg.rsn_ie_len, 28u);
}

TEST(SwitchWLANSecurity, RejectsUnsupportedGroupMgmtCipherWhenMfpRequired)
{
    const auto ies = buildApRsn({kAkmSae}, 0x00c0, 4, 12, true);
    const char pass[] = "passphrase";
    JoinInput in = {};
    in.apIes = ies.data();
    in.apIeLen = ies.size();
    in.apCaps = 1u << 4;
    in.key = reinterpret_cast<const uint8_t *>(pass);
    in.keyLen = sizeof pass - 1;

    Plan plan;
    const char *why = nullptr;
    EXPECT_EQ(selectSecurity(in, plan, &why), Status::kUnsupported);
}

TEST(SwitchWLANSecurity, CopyCompleteIesPreservesTrailingRsnxeAndNeverCutsMidTlv)
{
    std::vector<uint8_t> beacon;
    const auto rsn = buildApRsn({kAkmPsk, kAkmSae}, 0x0080, 4, 6, false);
    beacon.insert(beacon.end(), rsn.begin(), rsn.end());
    for (int i = 0; i < 6; ++i) {
        beacon.push_back(221);
        beacon.push_back(64);
        beacon.insert(beacon.end(), 64, 0x33);
    }
    beacon.insert(beacon.end(), {244, 1, 0x20});
    ASSERT_GT(beacon.size(), 384u);

    uint8_t dst[1024] = {};
    const uint16_t kept = copyCompleteIes(dst, sizeof dst, beacon.data(), beacon.size());
    EXPECT_EQ(kept, beacon.size());
    ApSecurity ap;
    parseApSecurity(dst, kept, 1u << 4, ap);
    EXPECT_TRUE(ap.akmSae);
    EXPECT_TRUE(ap.saeH2e);

    std::vector<uint8_t> oversize;
    for (int i = 0; i < 16; ++i) {
        oversize.push_back(221);
        oversize.push_back(64);
        oversize.insert(oversize.end(), 64, static_cast<uint8_t>(i));
    }
    ASSERT_EQ(oversize.size(), 16u * 66u);
    const uint16_t bounded = copyCompleteIes(dst, sizeof dst, oversize.data(), oversize.size());
    EXPECT_EQ(bounded, 15u * 66u);

    std::vector<uint8_t> malformed = {1, 2, 0x82, 0x84, 221, 10, 0xaa, 0xbb};
    EXPECT_EQ(copyCompleteIes(dst, sizeof dst, malformed.data(), malformed.size()), 4u);
}

}  // namespace
