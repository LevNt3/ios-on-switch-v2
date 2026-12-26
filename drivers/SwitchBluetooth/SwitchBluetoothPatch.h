/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BLUETOOTH_PATCH_H
#define SWITCH_BLUETOOTH_PATCH_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "firmware/abi.h"

#ifdef __cplusplus
#define SWITCH_BT_PATCH_FN inline
extern "C" {
#else
#define SWITCH_BT_PATCH_FN static inline
#endif

enum {
    SWITCH_BT_HCD_OP_WRITE_RAM = 0xfc4cu,
    SWITCH_BT_HCD_OP_LAUNCH_RAM = 0xfc4eu,
    SWITCH_BT_HCD_MAX_CHUNK = 200u,
    SWITCH_BT_HCD_INIT_TLV_LEN = 7u,
};

typedef struct {
    uint32_t cfgd_addr;
    uint32_t cfgd_body_len;
    uint32_t cfgd_end_addr;
    uint32_t launch_offset;
} switch_bt_hcd_plan;

typedef struct {
    const uint8_t *hcd;
    uint32_t size;
    switch_bt_hcd_plan plan;
    bool patched;
    uint32_t island_begin;
    uint32_t island_entry;
    const uint8_t *payload;
    uint32_t payload_len;
    uint8_t rule_type_offset;
    uint8_t rule_rssi_offset;
    uint8_t stage;
    uint32_t at;
    uint32_t records;
} switch_bt_hcd_iter;

typedef int (*switch_bt_hcd_emit_fn)(void *ctx, uint16_t opcode, const uint8_t *params, uint8_t length);

SWITCH_BT_PATCH_FN uint16_t switch_bt_patch_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

SWITCH_BT_PATCH_FN uint32_t switch_bt_patch_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

SWITCH_BT_PATCH_FN void switch_bt_patch_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

SWITCH_BT_PATCH_FN bool switch_bt_hcd_ranges_overlap(uint32_t a_start, uint32_t a_len, uint32_t b_start, uint32_t b_len)
{
    if (a_len == 0u || b_len == 0u)
        return false;
    const uint64_t a_end = (uint64_t)a_start + a_len;
    const uint64_t b_end = (uint64_t)b_start + b_len;
    return (uint64_t)a_start < b_end && (uint64_t)b_start < a_end;
}

/* Reconstructs contiguous RAM bytes written by stock 0xFC4C records; returns false if any byte is unwritten. */
SWITCH_BT_PATCH_FN bool switch_bt_hcd_read_ram(const uint8_t *hcd, uint32_t size, uint32_t addr, uint8_t *out,
                                               uint32_t len)
{
    if (len == 0u || len > 32u)
        return false;
    uint32_t filled = 0u;
    uint32_t at = 0u;
    while (at + 3u <= size) {
        const uint16_t op = switch_bt_patch_le16(hcd + at);
        const uint8_t plen = hcd[at + 2u];
        if (at + 3u + plen > size)
            return false;
        if (op == SWITCH_BT_HCD_OP_WRITE_RAM && plen > 4u) {
            const uint32_t raddr = switch_bt_patch_le32(hcd + at + 3u);
            const uint32_t dlen = (uint32_t)(plen - 4u);
            const uint8_t *data = hcd + at + 7u;
            for (uint32_t i = 0u; i < len; ++i) {
                const uint32_t target = addr + i;
                if (target >= raddr && target - raddr < dlen) {
                    out[i] = data[target - raddr];
                    filled |= (1u << i);
                }
            }
        }
        at += 3u + plen;
    }
    const uint32_t want = (len == 32u) ? 0xffffffffu : ((1u << len) - 1u);
    return filled == want;
}

/* Validates stock HCD records, locates BRCMcfgD and its 0xFE end marker, and checks for RAM overlap. */
SWITCH_BT_PATCH_FN bool switch_bt_hcd_plan_init(const uint8_t *hcd, uint32_t size, uint32_t island_begin,
                                                uint32_t island_end, switch_bt_hcd_plan *plan)
{
    static const uint8_t kCfgdMagic[8] = {'B', 'R', 'C', 'M', 'c', 'f', 'g', 'D'};
    if (!hcd || !plan || island_end <= island_begin)
        return false;

    const uint32_t island_len = island_end - island_begin;
    uint32_t at = 0u;
    uint32_t launch_offset = 0u;
    bool have_launch = false;
    bool have_cfgd = false;
    uint32_t cfgd_addr = 0u;

    while (at + 3u <= size) {
        const uint16_t op = switch_bt_patch_le16(hcd + at);
        const uint8_t plen = hcd[at + 2u];
        if (at + 3u + plen > size)
            return false;
        if (op == SWITCH_BT_HCD_OP_LAUNCH_RAM) {
            if (have_launch || at + 3u + plen != size)
                return false;
            launch_offset = at;
            have_launch = true;
        } else if (op == SWITCH_BT_HCD_OP_WRITE_RAM) {
            if (plen < 4u)
                return false;
            const uint32_t raddr = switch_bt_patch_le32(hcd + at + 3u);
            const uint32_t dlen = (uint32_t)(plen - 4u);
            const uint8_t *data = hcd + at + 7u;
            if (switch_bt_hcd_ranges_overlap(raddr, dlen, island_begin, island_len))
                return false;
            if (!have_cfgd && dlen >= sizeof(kCfgdMagic)) {
                for (uint32_t i = 0u; i + sizeof(kCfgdMagic) <= dlen; ++i) {
                    if (memcmp(data + i, kCfgdMagic, sizeof(kCfgdMagic)) == 0) {
                        cfgd_addr = raddr + i;
                        have_cfgd = true;
                        break;
                    }
                }
            }
        } else {
            return false;
        }
        at += 3u + plen;
    }

    if (!have_launch || !have_cfgd || at != size)
        return false;

    uint8_t hdr[16];
    if (!switch_bt_hcd_read_ram(hcd, size, cfgd_addr, hdr, sizeof(hdr)))
        return false;
    if (memcmp(hdr, kCfgdMagic, sizeof(kCfgdMagic)) != 0 || switch_bt_patch_le32(hdr + 8u) != 0u)
        return false;

    const uint32_t body_len = switch_bt_patch_le32(hdr + 12u);
    if (body_len < 3u || body_len > 0x10000u)
        return false;
    const uint32_t end_addr = cfgd_addr + 16u + body_len;

    uint8_t tail[3];
    if (!switch_bt_hcd_read_ram(hcd, size, end_addr - 3u, tail, sizeof(tail)))
        return false;
    if (tail[0] != 0xfeu || tail[1] != 0x00u || tail[2] != 0x00u)
        return false;

    /* Ensure the 7 bytes appended past BRCMcfgD do not collide with any stock write or our island. */
    if (switch_bt_hcd_ranges_overlap(end_addr, SWITCH_BT_HCD_INIT_TLV_LEN, island_begin, island_len))
        return false;
    at = 0u;
    while (at < launch_offset) {
        const uint8_t plen = hcd[at + 2u];
        const uint32_t raddr = switch_bt_patch_le32(hcd + at + 3u);
        const uint32_t dlen = (uint32_t)(plen - 4u);
        if (switch_bt_hcd_ranges_overlap(raddr, dlen, end_addr, SWITCH_BT_HCD_INIT_TLV_LEN))
            return false;
        at += 3u + plen;
    }

    plan->cfgd_addr = cfgd_addr;
    plan->cfgd_body_len = body_len;
    plan->cfgd_end_addr = end_addr;
    plan->launch_offset = launch_offset;
    return true;
}

SWITCH_BT_PATCH_FN bool switch_bt_hcd_iter_init_patched(switch_bt_hcd_iter *it, const uint8_t *hcd, uint32_t size,
                                                        const switch_bt_hcd_plan *plan, uint32_t island_begin,
                                                        uint32_t island_entry, const uint8_t *payload,
                                                        uint32_t payload_len, uint8_t rule_type_offset,
                                                        uint8_t rule_rssi_offset)
{
    if (!it || !hcd || !plan || !payload || payload_len < sizeof(switch_bt_fw_config_t) ||
        switch_bt_patch_le32(payload) != SWITCH_BT_CFG_MAGIC || plan->launch_offset + 3u > size)
        return false;
    memset(it, 0, sizeof(*it));
    it->hcd = hcd;
    it->size = size;
    it->plan = *plan;
    it->patched = true;
    it->island_begin = island_begin;
    it->island_entry = island_entry;
    it->payload = payload;
    it->payload_len = payload_len;
    it->rule_type_offset = rule_type_offset;
    it->rule_rssi_offset = rule_rssi_offset;
    return true;
}

SWITCH_BT_PATCH_FN void switch_bt_hcd_iter_init_raw(switch_bt_hcd_iter *it, const uint8_t *hcd, uint32_t size)
{
    memset(it, 0, sizeof(*it));
    it->hcd = hcd;
    it->size = size;
}

SWITCH_BT_PATCH_FN bool switch_bt_hcd_iter_next(switch_bt_hcd_iter *it, uint16_t *opcode_out, uint8_t params_out[255],
                                                uint8_t *len_out)
{
    if (!it || !it->hcd || !opcode_out || !params_out || !len_out)
        return false;

    if (!it->patched) {
        if (it->at + 3u > it->size)
            return false;
        const uint16_t op = switch_bt_patch_le16(it->hcd + it->at);
        const uint8_t plen = it->hcd[it->at + 2u];
        if (it->at + 3u + plen > it->size)
            return false;
        *opcode_out = op;
        if (plen)
            memcpy(params_out, it->hcd + it->at + 3u, plen);
        *len_out = plen;
        it->at += 3u + plen;
        ++it->records;
        return true;
    }

    for (;;) {
        switch (it->stage) {
        case 0u:
            if (it->at < it->plan.launch_offset) {
                const uint16_t op = switch_bt_patch_le16(it->hcd + it->at);
                const uint8_t plen = it->hcd[it->at + 2u];
                *opcode_out = op;
                if (plen)
                    memcpy(params_out, it->hcd + it->at + 3u, plen);
                *len_out = plen;
                it->at += 3u + plen;
                ++it->records;
                return true;
            }
            it->stage = 1u;
            break;
        case 1u:
            /* Update BRCMcfgD body length (+7 bytes for TLV 0x0106). */
            switch_bt_patch_put32(params_out, it->plan.cfgd_addr + 12u);
            switch_bt_patch_put32(params_out + 4u, it->plan.cfgd_body_len + SWITCH_BT_HCD_INIT_TLV_LEN);
            *opcode_out = SWITCH_BT_HCD_OP_WRITE_RAM;
            *len_out = 8u;
            it->stage = 2u;
            ++it->records;
            return true;
        case 2u:
            /* Insert TLV 0x0106 before 0xFE 00 00; ROM 0x081f2 ORs | 1 (Thumb bit) before blx. */
            switch_bt_patch_put32(params_out, it->plan.cfgd_end_addr - 3u);
            params_out[4] = 0x06u;
            params_out[5] = 0x01u;
            params_out[6] = 0x04u;
            switch_bt_patch_put32(params_out + 7u, it->island_entry & ~1u);
            params_out[11] = 0xfeu;
            params_out[12] = 0x00u;
            params_out[13] = 0x00u;
            *opcode_out = SWITCH_BT_HCD_OP_WRITE_RAM;
            *len_out = 14u;
            it->stage = 3u;
            it->at = 0u;
            ++it->records;
            return true;
        case 3u:
            if (it->at < it->payload_len) {
                const uint32_t rem = it->payload_len - it->at;
                const uint8_t take = (uint8_t)(rem > SWITCH_BT_HCD_MAX_CHUNK ? SWITCH_BT_HCD_MAX_CHUNK : rem);
                switch_bt_patch_put32(params_out, it->island_begin + it->at);
                memcpy(params_out + 4u, it->payload + it->at, take);
                if (it->at == 0u) {
                    params_out[4u + 5u] = it->rule_type_offset;
                    params_out[4u + 6u] = it->rule_rssi_offset;
                }
                *opcode_out = SWITCH_BT_HCD_OP_WRITE_RAM;
                *len_out = (uint8_t)(4u + take);
                it->at += take;
                ++it->records;
                return true;
            }
            it->stage = 4u;
            break;
        case 4u: {
            const uint16_t launch_op = switch_bt_patch_le16(it->hcd + it->plan.launch_offset);
            const uint8_t launch_len = it->hcd[it->plan.launch_offset + 2u];
            *opcode_out = launch_op;
            if (launch_len)
                memcpy(params_out, it->hcd + it->plan.launch_offset + 3u, launch_len);
            *len_out = launch_len;
            it->stage = 5u;
            ++it->records;
            return true;
        }
        default:
            return false;
        }
    }
}

/* Streams stock Write_RAM records, appends the 0x0106 init TLV + island payload, then emits Launch_RAM. */
SWITCH_BT_PATCH_FN int switch_bt_hcd_emit_patched(const uint8_t *hcd, uint32_t size, const switch_bt_hcd_plan *plan,
                                                  uint32_t island_begin, uint32_t island_entry, const uint8_t *payload,
                                                  uint32_t payload_len, uint8_t rule_type_offset,
                                                  uint8_t rule_rssi_offset, switch_bt_hcd_emit_fn emit, void *ctx,
                                                  uint32_t *records_out)
{
    switch_bt_hcd_iter it;
    if (!emit || !switch_bt_hcd_iter_init_patched(&it, hcd, size, plan, island_begin, island_entry, payload,
                                                  payload_len, rule_type_offset, rule_rssi_offset)) {
        if (records_out)
            *records_out = 0u;
        return -1;
    }

    uint16_t op = 0u;
    uint8_t params[255];
    uint8_t len = 0u;
    while (switch_bt_hcd_iter_next(&it, &op, params, &len)) {
        const int err = emit(ctx, op, params, len);
        if (err) {
            if (records_out)
                *records_out = it.records;
            return err;
        }
    }
    if (records_out)
        *records_out = it.records;
    return 0;
}

SWITCH_BT_PATCH_FN bool switch_bt_fw_probe_ok(const uint8_t *reply, uint8_t length, uint8_t expected_type_off,
                                              uint8_t expected_rssi_off, uint8_t *features_out)
{
    if (!reply || length < SWITCH_BT_PROBE_REPLY_LEN)
        return false;
    if (reply[0] != 0x00u || switch_bt_patch_le32(reply + 1u) != SWITCH_BT_CFG_MAGIC ||
        reply[5] != SWITCH_BT_FW_VERSION)
        return false;
    if ((reply[6] & SWITCH_BT_FEAT_ALL) != SWITCH_BT_FEAT_ALL)
        return false;
    if (reply[7] != expected_type_off || reply[8] != expected_rssi_off)
        return false;
    if (features_out)
        *features_out = reply[6];
    return true;
}

#ifdef __cplusplus
}
#endif

#undef SWITCH_BT_PATCH_FN
#endif
