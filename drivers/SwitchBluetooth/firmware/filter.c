/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "filter.h"
#include "abi.h"
#include "rom_symbols.h"

extern volatile switch_bt_fw_config_t switch_bt_fw_config;

enum {
    SWITCH_BT_FCE9_ENABLE = 0x01u,
    SWITCH_BT_FCE9_PCF_SELECT = 0x05u,
    SWITCH_BT_FCE9_UUID = 0x07u,
    SWITCH_BT_FCE9_RULES_RESET = 0x1eu,
    SWITCH_BT_FCE9_RULE_ADD = 0x32u,
    SWITCH_BT_FCE9_RULE_REMOVE = 0x33u,
    SWITCH_BT_FCE9_ADDRESSES = 0x35u,
    SWITCH_BT_FCE9_UUID_V2 = 0x50u,
    SWITCH_BT_FCE9_UUID_V3 = 0x61u,

    SWITCH_BT_ACT_ADD = 0x00u,
    SWITCH_BT_ACT_DELETE = 0x01u,
    SWITCH_BT_ACT_CLEAR = 0x02u,

    SWITCH_BT_HCI_OK = 0x00u,
    SWITCH_BT_HCI_UNKNOWN_CMD = 0x01u,
    SWITCH_BT_HCI_MEM_FULL = 0x07u,
    SWITCH_BT_HCI_INVALID_PARAMS = 0x12u,

    SWITCH_BT_RULE_LEN = 54u,
};

typedef struct {
    uint8_t type;
    int8_t rssi;
    uint8_t blob[SWITCH_BT_RULE_BLOB_LEN];
    uint8_t mask[SWITCH_BT_RULE_BLOB_LEN];
} switch_bt_apple_rule_t;

typedef struct {
    uint8_t len;
    uint8_t uuid[16];
} switch_bt_uuid_entry_t;

typedef struct {
    uint8_t type;
    uint8_t addr[6];
} switch_bt_addr_entry_t;

typedef struct {
    uint32_t features;
    uint8_t uuid_filtering;
    uint8_t rule_count;
    uint8_t uuid_count;
    uint8_t addr_count;
    switch_bt_apple_rule_t rules[SWITCH_BT_MAX_RULES];
    switch_bt_uuid_entry_t uuids[SWITCH_BT_MAX_UUIDS];
    switch_bt_addr_entry_t addrs[SWITCH_BT_MAX_ADDRS];
} switch_bt_filter_state_t;

static switch_bt_filter_state_t g_filter;

void switch_bt_filter_reset(void)
{
    switch_bt_memset(&g_filter, 0, sizeof(g_filter));
}

static uint8_t update_uuid(uint8_t action, const uint8_t *uuid, uint8_t ulen)
{
    if (action == SWITCH_BT_ACT_CLEAR) {
        g_filter.uuid_count = 0;
        return SWITCH_BT_HCI_OK;
    }
    if (action != SWITCH_BT_ACT_ADD && action != SWITCH_BT_ACT_DELETE)
        return SWITCH_BT_HCI_INVALID_PARAMS;
    if (ulen != 2u && ulen != 16u)
        return SWITCH_BT_HCI_INVALID_PARAMS;

    uint8_t i = 0;
    while (i < g_filter.uuid_count) {
        if (g_filter.uuids[i].len == ulen && switch_bt_memeq(g_filter.uuids[i].uuid, uuid, ulen))
            break;
        ++i;
    }
    if (action == SWITCH_BT_ACT_ADD) {
        if (i == g_filter.uuid_count) {
            if (g_filter.uuid_count >= SWITCH_BT_MAX_UUIDS)
                return SWITCH_BT_HCI_MEM_FULL;
            g_filter.uuids[i].len = ulen;
            switch_bt_memcpy(g_filter.uuids[i].uuid, uuid, ulen);
            g_filter.uuid_count++;
        }
        return SWITCH_BT_HCI_OK;
    }
    if (i < g_filter.uuid_count)
        g_filter.uuids[i] = g_filter.uuids[--g_filter.uuid_count];
    return SWITCH_BT_HCI_OK;
}

static uint8_t update_rule(int add, const uint8_t *params)
{
    uint8_t type_off = switch_bt_fw_config.rule_type_offset;
    uint8_t rssi_off = switch_bt_fw_config.rule_rssi_offset;
    if (type_off >= SWITCH_BT_RULE_LEN || rssi_off >= SWITCH_BT_RULE_LEN) {
        type_off = 52u;
        rssi_off = 53u;
    }
    const uint8_t type = params[type_off];
    const int8_t rssi = (int8_t)params[rssi_off];
    const uint8_t *blob = params + 8u;
    const uint8_t *mask = params + 30u;

    uint8_t i = 0;
    while (i < g_filter.rule_count) {
        const switch_bt_apple_rule_t *r = &g_filter.rules[i];
        if (r->type == type && switch_bt_memeq(r->blob, blob, SWITCH_BT_RULE_BLOB_LEN) &&
            switch_bt_memeq(r->mask, mask, SWITCH_BT_RULE_BLOB_LEN))
            break;
        ++i;
    }
    if (add) {
        if (i == g_filter.rule_count) {
            if (g_filter.rule_count >= SWITCH_BT_MAX_RULES)
                return SWITCH_BT_HCI_MEM_FULL;
            g_filter.rule_count++;
            g_filter.rules[i].type = type;
            switch_bt_memcpy(g_filter.rules[i].blob, blob, SWITCH_BT_RULE_BLOB_LEN);
            switch_bt_memcpy(g_filter.rules[i].mask, mask, SWITCH_BT_RULE_BLOB_LEN);
        }
        g_filter.rules[i].rssi = rssi;
        return SWITCH_BT_HCI_OK;
    }
    if (i < g_filter.rule_count)
        g_filter.rules[i] = g_filter.rules[--g_filter.rule_count];
    return SWITCH_BT_HCI_OK;
}

static uint8_t update_address(uint8_t action, uint8_t type, const uint8_t *addr)
{
    if (action == SWITCH_BT_ACT_CLEAR) {
        g_filter.addr_count = 0;
        return SWITCH_BT_HCI_OK;
    }
    if (action != SWITCH_BT_ACT_ADD && action != SWITCH_BT_ACT_DELETE)
        return SWITCH_BT_HCI_INVALID_PARAMS;

    uint8_t i = 0;
    while (i < g_filter.addr_count && !switch_bt_memeq(g_filter.addrs[i].addr, addr, 6u))
        ++i;
    if (action == SWITCH_BT_ACT_ADD) {
        if (i == g_filter.addr_count) {
            if (g_filter.addr_count >= SWITCH_BT_MAX_ADDRS)
                return SWITCH_BT_HCI_MEM_FULL;
            g_filter.addr_count++;
            switch_bt_memcpy(g_filter.addrs[i].addr, addr, 6u);
        }
        g_filter.addrs[i].type = type;
        return SWITCH_BT_HCI_OK;
    }
    if (i < g_filter.addr_count)
        g_filter.addrs[i] = g_filter.addrs[--g_filter.addr_count];
    return SWITCH_BT_HCI_OK;
}

int switch_bt_filter_handle_fce9(const uint8_t *params, uint8_t plen, uint8_t *status_out)
{
    if (plen == 0u)
        return 0;

    switch (params[0]) {
    case SWITCH_BT_FCE9_ENABLE:
        if (plen < 5u) {
            *status_out = SWITCH_BT_HCI_INVALID_PARAMS;
            return 1;
        }
        g_filter.features = switch_bt_le32(params + 1u);
        *status_out = SWITCH_BT_HCI_OK;
        return 1;

    case SWITCH_BT_FCE9_PCF_SELECT:
        if (plen < 2u) {
            *status_out = SWITCH_BT_HCI_INVALID_PARAMS;
            return 1;
        }
        g_filter.uuid_filtering = (uint8_t)(params[1] == SWITCH_BT_ACT_ADD);
        *status_out = SWITCH_BT_HCI_OK;
        return 1;

    case SWITCH_BT_FCE9_UUID:
    case SWITCH_BT_FCE9_UUID_V2: {
        if (plen < 2u) {
            *status_out = SWITCH_BT_HCI_INVALID_PARAMS;
            return 1;
        }
        const uint8_t off = (params[0] == SWITCH_BT_FCE9_UUID) ? 10u : 13u;
        const uint8_t ulen = (plen > off) ? (uint8_t)(plen - off) : 0u;
        *status_out = update_uuid(params[1], params + off, ulen);
        return 1;
    }

    case SWITCH_BT_FCE9_UUID_V3:
        if (plen >= 2u && params[1] == SWITCH_BT_ACT_CLEAR) {
            g_filter.uuid_count = 0;
            *status_out = SWITCH_BT_HCI_OK;
        } else {
            *status_out = SWITCH_BT_HCI_UNKNOWN_CMD;
        }
        return 1;

    case SWITCH_BT_FCE9_RULE_ADD:
    case SWITCH_BT_FCE9_RULE_REMOVE:
        if (plen < SWITCH_BT_RULE_LEN) {
            *status_out = SWITCH_BT_HCI_INVALID_PARAMS;
            return 1;
        }
        *status_out = update_rule(params[0] == SWITCH_BT_FCE9_RULE_ADD, params);
        return 1;

    case SWITCH_BT_FCE9_RULES_RESET:
        g_filter.rule_count = 0;
        *status_out = SWITCH_BT_HCI_OK;
        return 1;

    case SWITCH_BT_FCE9_ADDRESSES:
        if (plen < 2u || (params[1] != SWITCH_BT_ACT_CLEAR && plen < 9u)) {
            *status_out = SWITCH_BT_HCI_INVALID_PARAMS;
            return 1;
        }
        *status_out = update_address(params[1], plen >= 9u ? params[2] : 0u, params + 3u);
        return 1;

    default:
        return 0;
    }
}

static int match_address(uint8_t addr_type, const uint8_t *addr)
{
    for (uint8_t i = 0; i < g_filter.addr_count; ++i) {
        const switch_bt_addr_entry_t *a = &g_filter.addrs[i];
        if (!switch_bt_memeq(a->addr, addr, 6u))
            continue;
        if (a->type == 0xffu || (addr_type & 1u) == (a->type & 1u))
            return 1;
    }
    return 0;
}

static int match_uuid_bytes(const uint8_t *bytes, uint8_t len)
{
    for (uint8_t i = 0; i < g_filter.uuid_count; ++i) {
        if (g_filter.uuids[i].len == len && switch_bt_memeq(g_filter.uuids[i].uuid, bytes, len))
            return 1;
    }
    return 0;
}

static int match_apple_tlv(uint8_t ctype, const uint8_t *cdata, uint8_t clen, int8_t rssi)
{
    for (uint8_t i = 0; i < g_filter.rule_count; ++i) {
        const switch_bt_apple_rule_t *r = &g_filter.rules[i];
        if (r->type != ctype || rssi < r->rssi)
            continue;
        int ok = 1;
        for (uint8_t j = 0; j < SWITCH_BT_RULE_BLOB_LEN; ++j) {
            const uint8_t m = r->mask[j];
            if (m == 0u)
                continue;
            if (j >= clen || ((cdata[j] ^ r->blob[j]) & m) != 0u) {
                ok = 0;
                break;
            }
        }
        if (ok)
            return 1;
    }
    return 0;
}

int switch_bt_filter_match_report(const uint8_t *report, uint8_t rlen)
{
    const int check_uuid = g_filter.uuid_filtering && g_filter.uuid_count != 0u;
    const int check_rule = g_filter.rule_count != 0u;
    const int check_addr = g_filter.addr_count != 0u;
    if (!check_uuid && !check_rule && !check_addr)
        return 1;
    if (rlen < 10u)
        return 0;

    const uint8_t dlen = report[8];
    if ((uint32_t)dlen + 10u != rlen)
        return 0;

    if (check_addr && match_address(report[1], report + 2u))
        return 1;
    if (!check_uuid && !check_rule)
        return 0;

    const uint8_t *ad = report + 9u;
    const int8_t rssi = (int8_t)report[9u + dlen];
    uint8_t pos = 0;

    while (pos < dlen) {
        const uint8_t len = ad[pos];
        if (len == 0u || (uint32_t)pos + 1u + len > dlen)
            break;
        const uint8_t ad_type = ad[pos + 1u];
        const uint8_t *val = ad + pos + 2u;
        const uint8_t vlen = (uint8_t)(len - 1u);

        if (check_uuid) {
            if (ad_type == 0x02u || ad_type == 0x03u || ad_type == 0x14u) {
                for (uint8_t k = 0; (uint32_t)k + 2u <= vlen; k = (uint8_t)(k + 2u)) {
                    if (match_uuid_bytes(val + k, 2u))
                        return 1;
                }
            } else if (ad_type == 0x16u && vlen >= 2u) {
                if (match_uuid_bytes(val, 2u))
                    return 1;
            } else if (ad_type == 0x06u || ad_type == 0x07u || ad_type == 0x15u) {
                for (uint8_t k = 0; (uint32_t)k + 16u <= vlen; k = (uint8_t)(k + 16u)) {
                    if (match_uuid_bytes(val + k, 16u))
                        return 1;
                }
            } else if (ad_type == 0x21u && vlen >= 16u) {
                if (match_uuid_bytes(val, 16u))
                    return 1;
            }
        }

        if (check_rule && ad_type == 0xffu && vlen >= 2u && val[0] == 0x4cu && val[1] == 0x00u) {
            const uint8_t *tlv = val + 2u;
            const uint8_t rem = (uint8_t)(vlen - 2u);
            uint8_t tpos = 0;
            while ((uint32_t)tpos + 2u <= rem) {
                const uint8_t ctype = tlv[tpos];
                const uint8_t clen = tlv[tpos + 1u];
                if ((uint32_t)tpos + 2u + clen > rem)
                    break;
                if (match_apple_tlv(ctype, tlv + tpos + 2u, clen, rssi))
                    return 1;
                tpos = (uint8_t)(tpos + 2u + clen);
            }
        }

        pos = (uint8_t)(pos + 1u + len);
    }
    return 0;
}
