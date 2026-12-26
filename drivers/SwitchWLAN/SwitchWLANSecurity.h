// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../../kits/SwitchEndian/SwitchEndian.h"
#include "../../kits/SwitchEndian/SwitchHex.h"
#include "firmware/a3/sec_wire.h"

namespace swlan::sec {

inline constexpr uint16_t kEthPae = 0x888E;
inline constexpr uint32_t kWpa2AuthPsk = 0x80;
inline constexpr uint32_t kAuthUpperNone = 0;
inline constexpr uint32_t kAuthUpperWpa2Psk = 0x0008;
inline constexpr uint32_t kAuthUpperSha256Psk = 0x0400;
inline constexpr uint32_t kAuthUpperWpa3Sae = 0x1000;
inline constexpr uint8_t kAssocFlagMfpCapable = 0x40;
inline constexpr uint8_t kAssocFlagMfpRequired = 0xc0;

inline constexpr uint8_t kAkmNone = 0;
inline constexpr uint8_t kAkmPsk = 2;
inline constexpr uint8_t kAkmPskSha256 = 6;
inline constexpr uint8_t kAkmSae = 8;

inline bool isEapol(const uint8_t *frame, size_t length)
{
    return length >= 14 && switch_be16(frame + 12) == kEthPae;
}

inline uint16_t copyCompleteIes(uint8_t *dst, size_t dstCap, const uint8_t *src, size_t srcLen)
{
    size_t keep = 0;
    while (keep + 2 <= srcLen) {
        const size_t next = keep + 2 + src[keep + 1];
        if (next > srcLen || next > dstCap)
            break;
        keep = next;
    }
    if (keep)
        memcpy(dst, src, keep);
    return static_cast<uint16_t>(keep);
}

inline const uint8_t *element(const uint8_t *ies, size_t length, uint8_t id, size_t *elementLength)
{
    for (size_t k = 0; k + 2 <= length;) {
        const size_t end = k + 2 + ies[k + 1];
        if (end > length)
            return nullptr;
        if (ies[k] == id) {
            if (elementLength)
                *elementLength = end - k;
            return ies + k;
        }
        k = end;
    }
    return nullptr;
}

inline bool pmkFromHex(const uint8_t *text, size_t length, uint8_t pmk[32])
{
    return text && length == 64 && switch_hex_decode(reinterpret_cast<const char *>(text), pmk, 32);
}

struct ApSecurity {
    bool hasRsn = false;
    bool hasWpa1 = false;
    bool privacy = false;
    bool groupCcmp = false;
    bool pairwiseCcmp = false;
    bool akmPsk = false;
    bool akmPskSha256 = false;
    bool akmSae = false;
    bool mfpc = false;
    bool mfpr = false;
    bool bip128 = true;
    bool saeH2e = false;
    const char *rsnError = nullptr;
};

inline void parseApSecurity(const uint8_t *ies, size_t ieLen, uint16_t caps, ApSecurity &out)
{
    out = {};
    out.privacy = (caps & (1u << 4)) != 0u;
    for (size_t at = 0; at + 2 <= ieLen; at += 2 + ies[at + 1]) {
        if (at + 2 + ies[at + 1] > ieLen)
            break;
        if (ies[at] == 221 && ies[at + 1] >= 4 && ies[at + 2] == 0x00 && ies[at + 3] == 0x50 && ies[at + 4] == 0xF2 &&
            ies[at + 5] == 0x01) {
            out.hasWpa1 = true;
        }
    }

    size_t rsnxeLen = 0;
    if (const uint8_t *rsnxe = element(ies, ieLen, 244, &rsnxeLen)) {
        if (rsnxeLen >= 3 && (rsnxe[2] & 0x20u) != 0u)
            out.saeH2e = true;
    }

    size_t rsnLen = 0;
    const uint8_t *rsn = element(ies, ieLen, 48, &rsnLen);
    if (!rsn)
        return;
    out.hasRsn = true;
    if (rsnLen < 10) {
        out.rsnError = "truncated RSN element";
        return;
    }
    const uint8_t *b = rsn + 2;
    const size_t n = rsnLen - 2;
    static const uint8_t kOdf[3] = {0x00, 0x0F, 0xAC};
    if (switch_le16(b) != 1) {
        out.rsnError = "unknown RSN version";
        return;
    }
    out.groupCcmp = !memcmp(b + 2, kOdf, 3) && b[5] == 4;
    const size_t pairwiseCount = switch_le16(b + 6);
    if (8 + 4 * pairwiseCount > n) {
        out.rsnError = "truncated RSN element";
        return;
    }
    for (size_t i = 0; i < pairwiseCount; ++i) {
        const uint8_t *s = b + 8 + 4 * i;
        if (!memcmp(s, kOdf, 3) && s[3] == 4)
            out.pairwiseCcmp = true;
    }
    const size_t akmAt = 8 + 4 * pairwiseCount;
    if (akmAt + 2 > n) {
        out.rsnError = "no key management in the RSN element";
        return;
    }
    const size_t akmCount = switch_le16(b + akmAt);
    if (akmAt + 2 + 4 * akmCount > n) {
        out.rsnError = "truncated RSN element";
        return;
    }
    for (size_t i = 0; i < akmCount; ++i) {
        const uint8_t *s = b + akmAt + 2 + 4 * i;
        if (memcmp(s, kOdf, 3) != 0)
            continue;
        if (s[3] == kAkmPsk)
            out.akmPsk = true;
        else if (s[3] == kAkmPskSha256)
            out.akmPskSha256 = true;
        else if (s[3] == kAkmSae)
            out.akmSae = true;
    }
    size_t pos = akmAt + 2 + 4 * akmCount;
    if (pos + 2 <= n) {
        const uint16_t rsnCaps = switch_le16(b + pos);
        out.mfpr = (rsnCaps & (1u << 6)) != 0u;
        out.mfpc = (rsnCaps & (1u << 7)) != 0u;
        pos += 2;
        if (pos + 2 <= n) {
            const size_t pmkidCount = switch_le16(b + pos);
            pos += 2;
            if (pmkidCount <= (n - pos) / 16) {
                pos += pmkidCount * 16;
                if (pos + 4 <= n)
                    out.bip128 = !memcmp(b + pos, kOdf, 3) && b[pos + 3] == 6;
            }
        }
    }
}

struct JoinInput {
    const uint8_t *apIes;
    size_t apIeLen;
    uint16_t apCaps;
    uint32_t authUpper;
    uint8_t assocFlags;
    const uint8_t *key;
    size_t keyLen;
    bool keyIsPmk;
    const uint8_t *fallbackPmk;
    size_t fallbackPmkLen;
};

struct Plan {
    bool secured = false;
    uint8_t akm = kAkmNone;
    uint8_t mfpMode = 0;
    uint32_t wpaAuth = 0;
    uint32_t authUpper = kAuthUpperNone;
    uint8_t flags = 0;
    uint8_t key[64] = {};
    uint8_t keyLen = 0;
    uint8_t rsnIe[64] = {};
    uint8_t rsnIeLen = 0;
    uint8_t rsnXe[8] = {};
    uint8_t rsnXeLen = 0;
};

enum class Status {
    kOk,
    kBadKey,
    kUnsupported,
};

inline Status selectSecurity(const JoinInput &in, Plan &out, const char **why)
{
    out = {};
    if (why)
        *why = nullptr;

    ApSecurity ap;
    parseApSecurity(in.apIes, in.apIeLen, in.apCaps, ap);
    if (!ap.hasRsn) {
        if (ap.hasWpa1 || ap.privacy) {
            if (why)
                *why = ap.hasWpa1 ? "WPA (TKIP) networks are not supported" : "WEP networks are not supported";
            return Status::kUnsupported;
        }
        return Status::kOk;
    }
    if (ap.rsnError) {
        if (why)
            *why = ap.rsnError;
        return Status::kUnsupported;
    }
    if (!ap.groupCcmp) {
        if (why)
            *why = "group cipher is not CCMP";
        return Status::kUnsupported;
    }
    if (!ap.pairwiseCcmp) {
        if (why)
            *why = "no CCMP pairwise cipher";
        return Status::kUnsupported;
    }

    const bool hasKey = in.key && in.keyLen > 0;
    const bool hasFallbackPmk = in.fallbackPmk && in.fallbackPmkLen == 32;
    if (!hasKey && !hasFallbackPmk)
        return Status::kBadKey;

    const bool allowSae = ap.akmSae && ap.mfpc && ap.bip128 && hasKey && !in.keyIsPmk &&
                          (in.authUpper == kAuthUpperNone || (in.authUpper & kAuthUpperWpa3Sae) != 0u);
    const bool allowSha256 = ap.akmPskSha256 && ap.mfpc && ap.bip128 &&
                             (in.authUpper == kAuthUpperNone || (in.authUpper & kAuthUpperSha256Psk) != 0u);
    const bool allowPsk = ap.akmPsk && (!ap.mfpr || (ap.mfpc && ap.bip128)) &&
                          (in.authUpper == kAuthUpperNone || (in.authUpper & kAuthUpperWpa2Psk) != 0u ||
                           (hasFallbackPmk && (in.authUpper & kAuthUpperWpa3Sae) != 0u));

    if (allowSae) {
        out.akm = kAkmSae;
        out.authUpper = kAuthUpperWpa3Sae;
    } else if (allowSha256) {
        out.akm = kAkmPskSha256;
        out.authUpper = kAuthUpperSha256Psk;
    } else if (allowPsk) {
        out.akm = kAkmPsk;
        out.authUpper = kAuthUpperWpa2Psk;
    } else {
        if (why)
            *why = ap.akmSae && in.keyIsPmk ? "WPA3-SAE requires a passphrase" : "no supported personal AKM";
        return Status::kUnsupported;
    }

    out.secured = true;
    out.wpaAuth = kWpa2AuthPsk;

    if (out.akm == kAkmSae) {
        if (in.keyLen < 1 || in.keyLen > 63) {
            if (why)
                *why = "SAE passphrase must be 1 to 63 bytes";
            return Status::kBadKey;
        }
        memcpy(out.key, in.key, in.keyLen);
        out.keyLen = static_cast<uint8_t>(in.keyLen);
        out.mfpMode = 2;
        out.flags = SWITCH_A3_SEC_FLAG_MFP_CAP | SWITCH_A3_SEC_FLAG_MFP_REQ;
        if (ap.saeH2e) {
            out.flags |= SWITCH_A3_SEC_FLAG_SAE_H2E;
            out.rsnXe[0] = 244;
            out.rsnXe[1] = 1;
            out.rsnXe[2] = 0x20;
            out.rsnXeLen = 3;
        }
    } else {
        uint8_t hexPmk[32] = {};
        if (hasKey && in.keyIsPmk && in.keyLen == 32) {
            memcpy(out.key, in.key, 32);
            out.keyLen = 32;
            out.flags |= SWITCH_A3_SEC_FLAG_PMK_READY;
        } else if (hasFallbackPmk) {
            memcpy(out.key, in.fallbackPmk, 32);
            out.keyLen = 32;
            out.flags |= SWITCH_A3_SEC_FLAG_PMK_READY;
        } else if (hasKey && pmkFromHex(in.key, in.keyLen, hexPmk)) {
            memcpy(out.key, hexPmk, 32);
            out.keyLen = 32;
            out.flags |= SWITCH_A3_SEC_FLAG_PMK_READY;
            memset(hexPmk, 0, sizeof hexPmk);
        } else if (hasKey && in.keyLen >= 8 && in.keyLen <= 63) {
            memcpy(out.key, in.key, in.keyLen);
            out.keyLen = static_cast<uint8_t>(in.keyLen);
        } else {
            if (why)
                *why = "passphrase of 8 to 63 characters needed";
            return Status::kBadKey;
        }

        const bool wantMfp = ap.mfpc && ap.bip128 &&
                             (out.akm == kAkmPskSha256 || ap.mfpr || (in.assocFlags & kAssocFlagMfpCapable) != 0u);
        if (wantMfp) {
            const bool reqMfp = ap.mfpr || (in.assocFlags & kAssocFlagMfpRequired) == kAssocFlagMfpRequired;
            out.mfpMode = reqMfp ? 2 : 1;
            out.flags |= SWITCH_A3_SEC_FLAG_MFP_CAP | (reqMfp ? SWITCH_A3_SEC_FLAG_MFP_REQ : 0u);
        }
    }

    static constexpr uint8_t kRsnBase[28] = {
        48, 20, 1,    0,    0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
        1,  0,  0x00, 0x0F, 0xAC, 0,    0,    0, 0, 0, 0x00, 0x0F, 0xAC, 6,
    };
    const bool withMfp = (out.flags & SWITCH_A3_SEC_FLAG_MFP_CAP) != 0u;
    const uint16_t rsnCaps = static_cast<uint16_t>(((out.flags & SWITCH_A3_SEC_FLAG_MFP_CAP) ? (1u << 7) : 0u) |
                                                   ((out.flags & SWITCH_A3_SEC_FLAG_MFP_REQ) ? (1u << 6) : 0u));
    out.rsnIeLen = withMfp ? 28 : 22;
    memcpy(out.rsnIe, kRsnBase, out.rsnIeLen);
    out.rsnIe[1] = static_cast<uint8_t>(out.rsnIeLen - 2);
    out.rsnIe[19] = out.akm;
    switch_put_le16(out.rsnIe + 20, rsnCaps);
    return Status::kOk;
}

inline void fillSecCfg(const Plan &plan, const uint8_t *ssid, size_t ssidLen, const uint8_t *bssid, bool hasBssid,
                       struct switch_a3_sec_cfg &cfg)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = SWITCH_A3_SEC_CFG_MAGIC;
    cfg.version = SWITCH_A3_SEC_CFG_VERSION;
    cfg.size = sizeof cfg;
    if (!plan.secured) {
        cfg.op = SWITCH_A3_SEC_OP_CLEAR;
        return;
    }
    cfg.op = SWITCH_A3_SEC_OP_CONFIGURE;
    cfg.akm = plan.akm;
    cfg.flags = plan.flags;
    if (hasBssid && bssid) {
        cfg.flags |= SWITCH_A3_SEC_FLAG_HAS_BSSID;
        memcpy(cfg.target_bssid, bssid, 6);
    }
    cfg.ssid_len = static_cast<uint8_t>(ssidLen <= sizeof cfg.ssid ? ssidLen : sizeof cfg.ssid);
    memcpy(cfg.ssid, ssid, cfg.ssid_len);
    cfg.key_len = plan.keyLen;
    memcpy(cfg.key, plan.key, plan.keyLen);
    cfg.rsn_ie_len = plan.rsnIeLen;
    memcpy(cfg.rsn_ie, plan.rsnIe, plan.rsnIeLen);
    cfg.rsnxe_len = plan.rsnXeLen;
    if (plan.rsnXeLen)
        memcpy(cfg.rsnxe, plan.rsnXe, plan.rsnXeLen);
}

inline const char *describePlan(const Plan &plan)
{
    if (!plan.secured)
        return "open";
    if (plan.akm == kAkmSae)
        return (plan.flags & SWITCH_A3_SEC_FLAG_SAE_H2E) ? "WPA3-SAE H2E" : "WPA3-SAE HnP";
    if (plan.akm == kAkmPskSha256)
        return "WPA2-PSK-SHA256";
    return (plan.flags & SWITCH_A3_SEC_FLAG_MFP_CAP) ? "WPA2-PSK+MFP" : "WPA2-PSK";
}

}  // namespace swlan::sec
