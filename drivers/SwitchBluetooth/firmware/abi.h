/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BT_FW_ABI_H
#define SWITCH_BT_FW_ABI_H

#include <stdint.h>

/* Reserved at the start of the BCM4356A3 dynamic bump allocator (RAM[0x20052c] after stock 0x0d7808 init). */
#define SWITCH_BT_ISLAND_BASE   0x0020d5e8u
#define SWITCH_BT_ISLAND_MAX    0x00001800u
#define SWITCH_BT_RAM_ALLOC_BOT 0x0020052cu

#define SWITCH_BT_CFG_MAGIC  0x54425753u /* "SWBT" little-endian */
#define SWITCH_BT_FW_VERSION 1u

/* Unused Broadcom vendor opcode (ROM 0x2cb12 caps OCF at < 0x192, plus 0x3ce/0x3ed). */
#define SWITCH_BT_OP_FW_PROBE  0xfdf0u
#define SWITCH_BT_OCF_FW_PROBE 0x01f0u

#define SWITCH_BT_FEAT_ADD_IRK_FIX   (1u << 0)
#define SWITCH_BT_FEAT_ADV_INTERVAL  (1u << 1)
#define SWITCH_BT_FEAT_SCAN_COALESCE (1u << 2)
#define SWITCH_BT_FEAT_APPLE_FILTER  (1u << 3)
#define SWITCH_BT_FEAT_ALL                                                                     \
    (SWITCH_BT_FEAT_ADD_IRK_FIX | SWITCH_BT_FEAT_ADV_INTERVAL | SWITCH_BT_FEAT_SCAN_COALESCE | \
     SWITCH_BT_FEAT_APPLE_FILTER)

#define SWITCH_BT_PROBE_REPLY_LEN 9u

#define SWITCH_BT_COALESCE_US     25000u
#define SWITCH_BT_COALESCE_MSG_ID 0x000070feu

#define SWITCH_BT_MAX_RULES     32u
#define SWITCH_BT_MAX_UUIDS     16u
#define SWITCH_BT_MAX_ADDRS     16u
#define SWITCH_BT_RULE_BLOB_LEN 22u

/* Stored at offset 0 of the island; host HCD patcher sets the IPSW-specific 0xFCE9/0x32 rule byte offsets. */
typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t rule_type_offset;
    uint8_t rule_rssi_offset;
    uint8_t reserved;
} switch_bt_fw_config_t;

#endif
