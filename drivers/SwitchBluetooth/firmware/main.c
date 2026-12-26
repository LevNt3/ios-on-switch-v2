/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "coalesce.h"
#include "filter.h"
#include "guards.h"
#include "rom_symbols.h"

extern uint8_t switch_bt_bss_start[];
extern uint8_t switch_bt_island_end[];

enum {
    SWITCH_BT_OGF_CTRL = 0x03u,
    SWITCH_BT_OGF_LE = 0x08u,
    SWITCH_BT_OGF_VENDOR = 0x3fu,

    SWITCH_BT_OCF_RESET = 0x0003u,
    SWITCH_BT_OCF_LE_SCAN_PARAMS = 0x000bu,
    SWITCH_BT_OCF_LE_SCAN_ENABLE = 0x000cu,
    SWITCH_BT_OCF_OLYMPIC = 0x00e2u,
    SWITCH_BT_OCF_LE_META = 0x00e9u,

    SWITCH_BT_OP_ADD_RSLV_LIST = 0x2027u,
    SWITCH_BT_OP_OLYMPIC = 0xfce2u,
    SWITCH_BT_OP_LE_META = 0xfce9u,

    SWITCH_BT_OLYMPIC_DUP_BYPASS = 0x1eu,
    SWITCH_BT_FCE9_ADD_IRK = 0x02u,
    SWITCH_BT_EV_CMD_COMPLETE = 0x0eu,
    SWITCH_BT_EV_LE_META = 0x3eu,
    SWITCH_BT_LE_SUB_CONN_COMPLETE = 0x01u,
    SWITCH_BT_LE_SUB_ADV_REPORT = 0x02u,
    SWITCH_BT_LE_SUB_ENH_CONN_COMPLETE = 0x0au,
};

/* Host HCD patching overwrites rule offsets in RAM before boot; volatile stops LTO from constant-folding them. */
#ifndef SWITCH_BT_FW_TEST
__attribute__((section(".switch_bt_config"), used))
#endif
volatile switch_bt_fw_config_t switch_bt_fw_config = {
    .magic = SWITCH_BT_CFG_MAGIC,
    .version = SWITCH_BT_FW_VERSION,
    .rule_type_offset = 52u,
    .rule_rssi_offset = 53u,
    .reserved = 0u,
};

static switch_bt_stage_fn g_orig_stage_cb;
static switch_bt_cmd_lookup_fn g_orig_cmd_lookup;
static switch_bt_event_hook_fn g_orig_event_hook;
static switch_bt_rpa_hook_fn g_orig_rpa_hook;
static switch_bt_msg_hook_fn g_orig_msg_hook;

static switch_bt_cmd_fn g_orig_reset_fn;
static switch_bt_cmd_fn g_orig_scan_params_fn;
static switch_bt_cmd_fn g_orig_scan_enable_fn;
static switch_bt_cmd_fn g_orig_fce9_fn;

static uint8_t g_in_vsc_add_irk;
static uint8_t g_rpa_pending_from_vsc;
static uint8_t g_suppress_async_2027;

static void cmd_reset(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    switch_bt_coalesce_reset();
    switch_bt_filter_reset();
    g_in_vsc_add_irk = 0;
    g_rpa_pending_from_vsc = 0;
    g_suppress_async_2027 = 0;
    if (g_orig_reset_fn)
        g_orig_reset_fn(cmd_pkt, free_flag, ev_buf);
}

static void cmd_le_scan_params(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    switch_bt_coalesce_flush();
    if (g_orig_scan_params_fn)
        g_orig_scan_params_fn(cmd_pkt, free_flag, ev_buf);
    if (!ev_buf || ev_buf[5] == 0u) {
        const uint8_t *p = cmd_pkt + 12u;
        switch_bt_coalesce_on_scan_params(p[0], switch_bt_le16(p + 1u), switch_bt_le16(p + 3u));
    }
}

static void cmd_le_scan_enable(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    uint8_t *p = cmd_pkt + 12u;
    const uint8_t host_dup = p[1];
    p[1] = switch_bt_coalesce_prepare_scan_enable(host_dup);
    if (g_orig_scan_enable_fn)
        g_orig_scan_enable_fn(cmd_pkt, free_flag, ev_buf);
    p[1] = host_dup;
    switch_bt_coalesce_finish_scan_enable(host_dup, !ev_buf || ev_buf[5] == 0u);
}

static void cmd_fce2_dup_bypass(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)free_flag;
    (void)ev_buf;
    const uint8_t plen = cmd_pkt[11];
    const uint8_t *p = cmd_pkt + 12u;
    const uint8_t sub = SWITCH_BT_OLYMPIC_DUP_BYPASS;
    uint8_t status = 0x12u;
    if (plen >= 8u) {
        switch_bt_coalesce_flush();
        status = switch_bt_coalesce_set_dup_bypass(switch_bt_le32(p + 4u));
    }
    switch_bt_rom_send_cc_params(SWITCH_BT_OP_OLYMPIC, status, 1u, &sub);
}

static void cmd_fce9(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    const uint8_t plen = cmd_pkt[11];
    const uint8_t *p = cmd_pkt + 12u;
    if (plen >= 1u && p[0] == SWITCH_BT_FCE9_ADD_IRK) {
        g_in_vsc_add_irk = 1;
        if (g_orig_fce9_fn)
            g_orig_fce9_fn(cmd_pkt, free_flag, ev_buf);
        g_in_vsc_add_irk = 0;
        return;
    }
    uint8_t status = 0;
    if (switch_bt_filter_handle_fce9(p, plen, &status)) {
        switch_bt_coalesce_flush();
        if (ev_buf)
            ev_buf[0] = 0u;
        const uint8_t sub = p[0];
        switch_bt_rom_send_cc_params(SWITCH_BT_OP_LE_META, status, 1u, &sub);
        return;
    }
    if (g_orig_fce9_fn)
        g_orig_fce9_fn(cmd_pkt, free_flag, ev_buf);
}

static void cmd_fw_probe(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)cmd_pkt;
    (void)free_flag;
    (void)ev_buf;
    const uint8_t reply[SWITCH_BT_PROBE_REPLY_LEN - 1u] = {
        (uint8_t)(SWITCH_BT_CFG_MAGIC & 0xffu),
        (uint8_t)((SWITCH_BT_CFG_MAGIC >> 8) & 0xffu),
        (uint8_t)((SWITCH_BT_CFG_MAGIC >> 16) & 0xffu),
        (uint8_t)((SWITCH_BT_CFG_MAGIC >> 24) & 0xffu),
        SWITCH_BT_FW_VERSION,
        SWITCH_BT_FEAT_ALL,
        switch_bt_fw_config.rule_type_offset,
        switch_bt_fw_config.rule_rssi_offset,
    };
    switch_bt_rom_send_cc_params(SWITCH_BT_OP_FW_PROBE, 0u, (uint8_t)sizeof(reply), reply);
}

static void switch_bt_cmd_lookup(uint8_t *cmd_pkt, switch_bt_cmd_desc_t *desc, uint16_t ocf, uint16_t ogf)
{
    if (g_orig_cmd_lookup)
        g_orig_cmd_lookup(cmd_pkt, desc, ocf, ogf);

    if (ogf == SWITCH_BT_OGF_CTRL && ocf == SWITCH_BT_OCF_RESET && desc->fn) {
        g_orig_reset_fn = desc->fn;
        desc->fn = cmd_reset;
    } else if (ogf == SWITCH_BT_OGF_LE && ocf == SWITCH_BT_OCF_LE_SCAN_PARAMS && desc->fn) {
        g_orig_scan_params_fn = desc->fn;
        desc->fn = cmd_le_scan_params;
    } else if (ogf == SWITCH_BT_OGF_LE && ocf == SWITCH_BT_OCF_LE_SCAN_ENABLE && desc->fn) {
        g_orig_scan_enable_fn = desc->fn;
        desc->fn = cmd_le_scan_enable;
    } else if (ogf == SWITCH_BT_OGF_VENDOR && ocf == SWITCH_BT_OCF_LE_META && desc->fn) {
        g_orig_fce9_fn = desc->fn;
        desc->fn = cmd_fce9;
    } else if (ogf == SWITCH_BT_OGF_VENDOR && ocf == SWITCH_BT_OCF_OLYMPIC && cmd_pkt[11] >= 1u &&
               cmd_pkt[12] == SWITCH_BT_OLYMPIC_DUP_BYPASS) {
        desc->fn = cmd_fce2_dup_bypass;
        desc->expected_len = 0;
        desc->reply_len = 0;
    } else if (ogf == SWITCH_BT_OGF_VENDOR && ocf == SWITCH_BT_OCF_FW_PROBE) {
        desc->fn = cmd_fw_probe;
        desc->expected_len = 0;
        desc->reply_len = 0;
    }
}

/* RAM[0x2059e0]: intercept RPA async start (op=0) and completion (op=2) to track ownership without clobbering an
 * already-active job when a second Add IRK fails synchronously. */
static int switch_bt_rpa_hook(uint32_t op, void *arg, uint32_t *ret_out)
{
    if (op == 0u) {
        const uint32_t rc = switch_bt_rom_rpa_start(arg);
        if (rc == 0u)
            g_rpa_pending_from_vsc = g_in_vsc_add_irk;
        *ret_out = rc;
        return 1;
    }
    if (op == 2u && g_rpa_pending_from_vsc) {
        const uint8_t *rpa_cb = (const uint8_t *)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_RPA_CB_PTR);
        /* Match ROM 0x7ffdc..0x7ffec: only the active==pending && op==1 path emits Command Complete(0x2027). */
        if (rpa_cb && rpa_cb[70] == 1u && switch_bt_le32(rpa_cb + 12u) == switch_bt_le32(rpa_cb + 80u)) {
            g_rpa_pending_from_vsc = 0;
            g_suppress_async_2027 = 1;
            *ret_out = switch_bt_rom_rpa_async_done();
            g_suppress_async_2027 = 0;
            return 1;
        }
    }
    if (g_orig_rpa_hook)
        return g_orig_rpa_hook(op, arg, ret_out);
    return 0;
}

static int switch_bt_event_hook(void **ev_pkt_ptr)
{
    uint8_t *ev = (uint8_t *)*ev_pkt_ptr;
    if (!ev)
        return 0;

    const uint8_t code = ev[8];
    const uint8_t plen = ev[9];

    if (code == SWITCH_BT_EV_CMD_COMPLETE && plen >= 4u && switch_bt_le16(ev + 11u) == SWITCH_BT_OP_ADD_RSLV_LIST &&
        (g_in_vsc_add_irk || g_suppress_async_2027)) {
        switch_bt_rom_free(ev);
        *ev_pkt_ptr = NULL;
        return 1;
    }

    if (code == SWITCH_BT_EV_LE_META && plen >= 1u) {
        const uint8_t sub = ev[10];
        if (sub == SWITCH_BT_LE_SUB_ADV_REPORT) {
            if (switch_bt_coalesce_handle_adv_event(ev_pkt_ptr))
                return 1;
        } else if (sub == SWITCH_BT_LE_SUB_CONN_COMPLETE || sub == SWITCH_BT_LE_SUB_ENH_CONN_COMPLETE) {
            switch_bt_coalesce_flush();
        }
    }

    if (g_orig_event_hook)
        return g_orig_event_hook(ev_pkt_ptr);
    return 0;
}

static uint32_t switch_bt_msg_hook(uint32_t msg_id, uint32_t phase)
{
    if (phase == 1u && msg_id == SWITCH_BT_COALESCE_MSG_ID) {
        switch_bt_coalesce_flush();
        return 0u;
    }
    if (g_orig_msg_hook)
        return g_orig_msg_hook(msg_id, phase);
    return msg_id;
}

/* ROM 0x534..0x596 aborts boot if any stage callback returns non-zero; stage 4 runs right after HCI init (0x588). */
static uint32_t switch_bt_stage_hook(uint32_t stage)
{
    const uint32_t rc = g_orig_stage_cb ? g_orig_stage_cb(stage) : 0u;
    if (rc != 0u || stage != 4u)
        return rc;

    g_orig_cmd_lookup = (switch_bt_cmd_lookup_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_CMD_LOOKUP);
    switch_bt_write32(SWITCH_BT_RAM_CMD_LOOKUP, (uint32_t)(uintptr_t)switch_bt_cmd_lookup);

    g_orig_event_hook = (switch_bt_event_hook_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_EVENT_HOOK);
    switch_bt_write32(SWITCH_BT_RAM_EVENT_HOOK, (uint32_t)(uintptr_t)switch_bt_event_hook);

    g_orig_rpa_hook = (switch_bt_rpa_hook_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_RPA_HOOK);
    switch_bt_write32(SWITCH_BT_RAM_RPA_HOOK, (uint32_t)(uintptr_t)switch_bt_rpa_hook);

    g_orig_msg_hook = (switch_bt_msg_hook_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_MSG_HOOK);
    switch_bt_write32(SWITCH_BT_RAM_MSG_HOOK, (uint32_t)(uintptr_t)switch_bt_msg_hook);

    switch_bt_coalesce_init();
    return 0u;
}

static void install_adv_interval_patches(void)
{
    const uint32_t w2006 = SWITCH_BT_ROM_ADV_2006_PATCH;
    const uint32_t wfd4a = SWITCH_BT_ROM_ADV_FD4A_PATCH;
    const uint32_t wfd54 = SWITCH_BT_ROM_ADV_FD54_PATCH;
    switch_bt_rom_patchram_install(SWITCH_BT_ROM_ADV_2006_ADDR, &w2006, SWITCH_BT_PATCHRAM_SLOT_2006);
    switch_bt_rom_patchram_install(SWITCH_BT_ROM_ADV_FD4A_ADDR, &wfd4a, SWITCH_BT_PATCHRAM_SLOT_FD4A);
    switch_bt_rom_patchram_install(SWITCH_BT_ROM_ADV_FD54_ADDR, &wfd54, SWITCH_BT_PATCHRAM_SLOT_FD54);
}

/* Invoked by our appended BRCMcfgD 0x0106 TLV immediately after stock 0x0d7808 sets RAM[0x20052c] = 0x20d5e8.
 * Any ROM/SRAM mismatch exits untouched so ROM reclaims 0x20d5e8+ and the host falls back cleanly. */
__attribute__((section(".text.switch_bt_early_init"), used)) void switch_bt_early_init(void)
{
    if (switch_bt_fw_config.magic != SWITCH_BT_CFG_MAGIC || switch_bt_fw_config.version != SWITCH_BT_FW_VERSION)
        return;
    if (!switch_bt_rom_compatible())
        return;

    const uintptr_t bss_start = (uintptr_t)switch_bt_bss_start;
    const uintptr_t end = ((uintptr_t)switch_bt_island_end + 3u) & ~(uintptr_t)3u;
    switch_bt_memset((void *)bss_start, 0, (size_t)(end - bss_start));
    switch_bt_write32(SWITCH_BT_RAM_ALLOC_BOT, (uint32_t)end);

    install_adv_interval_patches();

    g_orig_stage_cb = (switch_bt_stage_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_STAGE_CB);
    switch_bt_write32(SWITCH_BT_RAM_STAGE_CB, (uint32_t)(uintptr_t)switch_bt_stage_hook);
}
