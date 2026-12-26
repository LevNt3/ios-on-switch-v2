/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "fw_test.h"
#include "guards.h"
#include "rom_symbols.h"

#define MOCK_POOL_SLOTS 16u

typedef struct {
    uint8_t bytes[268];
    uint32_t in_use;
} mock_pkt_t;

/* Real BCM4356A3 ROM 0x00008758 (patchram_install, 58 bytes) executed verbatim on Cortex-M3. */
static const uint16_t kRealPatchramInstall[] = {
    0x2ac0u, 0xd300u, 0xe7e1u, 0xf44fu, 0x1344u, 0x0880u, 0xf843u, 0x0022u, 0x78cbu, 0xf44fu,
    0x2050u, 0x6809u, 0xeb00u, 0x0082u, 0xf363u, 0x611fu, 0x6001u, 0x494eu, 0x0950u, 0xeb01u,
    0x0080u, 0xf002u, 0x011fu, 0x6802u, 0x2301u, 0x408bu, 0x431au, 0x6002u, 0x4770u,
};

switch_bt_test_result_t switch_bt_test_result;
static mock_pkt_t g_pool[MOCK_POOL_SLOTS];
captured_ev_t g_events[MOCK_EV_SLOTS];
uint32_t g_event_count;
uint32_t g_orig_stage_calls;
uint32_t g_orig_stage_rc;
uint32_t g_orig_reset_calls;
uint32_t g_orig_fce2_other_calls;
uint32_t g_orig_fce9_other_calls;
uint32_t g_rpa_done_calls;

uint8_t g_mock_scan_enabled;
uint8_t g_mock_filter_dup;
uint8_t g_mock_last_scan_dup_arg;
uint32_t g_mock_dup_alloc_calls;
uint32_t g_mock_timer_init_calls;
uint32_t g_mock_timer_start_calls;
uint32_t g_mock_timer_stop_calls;
uint32_t g_mock_timer_last_us;
uint32_t g_mock_timer_arg;

uint8_t g_rpa_cb[96];
uint32_t g_rpa_start_rc;
uint32_t g_add_irk_sync_fail_before_rpa;

void test_fail(uint32_t code, uint32_t d0, uint32_t d1)
{
    switch_bt_test_result.fail_code = code;
    switch_bt_test_result.detail0 = d0;
    switch_bt_test_result.detail1 = d1;
    switch_bt_test_result.magic = 0x4641494cu;
    __asm__ volatile("dsb" ::: "memory");
    for (;;)
        __asm__ volatile("wfi");
}

void clear_events(void)
{
    g_event_count = 0;
}

uint8_t *alloc_mock_pkt(void)
{
    for (uint32_t i = 0; i < MOCK_POOL_SLOTS; ++i) {
        if (!g_pool[i].in_use) {
            g_pool[i].in_use = 1;
            switch_bt_memset(g_pool[i].bytes, 0, sizeof(g_pool[i].bytes));
            return g_pool[i].bytes;
        }
    }
    return NULL;
}

void *switch_bt_rom_alloc_try(uint32_t size)
{
    if (size > sizeof(g_pool[0].bytes))
        return NULL;
    uint8_t *p = alloc_mock_pkt();
    if (p)
        switch_bt_memset(p, 0xa5u, size);
    return p;
}

void switch_bt_rom_free(void *pkt)
{
    for (uint32_t i = 0; i < MOCK_POOL_SLOTS; ++i) {
        if (g_pool[i].bytes == pkt) {
            g_pool[i].in_use = 0;
            return;
        }
    }
}

void switch_bt_rom_send_event(void *ev_pkt)
{
    uint8_t *ev = (uint8_t *)ev_pkt;
    CHECK(ev != NULL && *(uint32_t *)(void *)ev == 0u && *(uint32_t *)(void *)(ev + 4u) == 0x7041u, 2u,
          ev ? *(uint32_t *)(void *)ev : 0u, ev ? *(uint32_t *)(void *)(ev + 4u) : 0u);
    switch_bt_event_hook_fn hook = (switch_bt_event_hook_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_EVENT_HOOK);
    if (hook && hook(&ev_pkt) && ev_pkt == NULL)
        return;
    ev = (uint8_t *)ev_pkt;
    if (g_event_count < MOCK_EV_SLOTS) {
        captured_ev_t *dst = &g_events[g_event_count++];
        dst->code = ev[8];
        dst->plen = ev[9];
        switch_bt_memcpy(dst->params, ev + 10u, dst->plen);
    }
    switch_bt_rom_free(ev_pkt);
}

void switch_bt_rom_send_cc_params(uint16_t opcode, uint8_t status, uint8_t len, const void *extra)
{
    uint8_t *ev = alloc_mock_pkt();
    CHECK(ev != NULL, 1u, opcode, len);
    *(uint32_t *)(void *)(ev + 4u) = 0x7041u;
    ev[8] = 0x0eu;
    ev[9] = (uint8_t)(4u + len);
    ev[10] = 1u;
    ev[11] = (uint8_t)opcode;
    ev[12] = (uint8_t)(opcode >> 8);
    ev[13] = status;
    if (len != 0u && extra != NULL)
        switch_bt_memcpy(ev + 14u, extra, len);
    switch_bt_rom_send_event(ev);
}

void switch_bt_rom_patchram_install(uint32_t rom_addr, const uint32_t *word_ptr, uint32_t slot)
{
    ((void (*)(uint32_t, const uint32_t *, uint32_t))SWITCH_BT_ROM_PATCHRAM_SET)(rom_addr, word_ptr, slot);
}

void switch_bt_rom_post_msg(uint32_t msg_id)
{
    (void)msg_id;
}

void switch_bt_rom_timer_init(void *timer, switch_bt_timer_cb_fn cb, uint32_t arg)
{
    (void)cb;
    switch_bt_memset(timer, 0, 32u);
    g_mock_timer_init_calls++;
    g_mock_timer_arg = arg;
}

void switch_bt_rom_timer_start(void *timer, uint32_t us)
{
    (void)timer;
    g_mock_timer_start_calls++;
    g_mock_timer_last_us = us;
}

uint32_t switch_bt_rom_timer_stop(void *timer)
{
    (void)timer;
    g_mock_timer_stop_calls++;
    return 1u;
}

uint32_t switch_bt_rom_dup_table_alloc(void)
{
    g_mock_dup_alloc_calls++;
    switch_bt_write32(SWITCH_BT_RAM_DUP_TBL_PTR, 0x00215000u);
    return 1u;
}

uint32_t switch_bt_rom_scan_is_enabled(void)
{
    return g_mock_scan_enabled;
}

void switch_bt_rom_scan_set_filter_dup(uint32_t on)
{
    g_mock_filter_dup = (uint8_t)on;
}

uint32_t switch_bt_rom_rpa_start(void *arg)
{
    (void)arg;
    if (g_rpa_start_rc == 0u) {
        g_rpa_cb[70] = 1u;
        *(uint32_t *)(void *)(g_rpa_cb + 12u) = 0x00214000u;
        *(uint32_t *)(void *)(g_rpa_cb + 80u) = 0x00214000u;
    }
    return g_rpa_start_rc;
}

uint32_t switch_bt_rom_rpa_async_done(void)
{
    g_rpa_done_calls++;
    if (*(uint32_t *)(void *)(g_rpa_cb + 12u) != *(uint32_t *)(void *)(g_rpa_cb + 80u))
        return 0u;
    g_rpa_cb[70] = 0u;
    switch_bt_rom_send_cc_params(0x2027u, 0x00u, 0u, NULL);
    return 0u;
}

uint32_t mock_rom_80306(uint32_t op, void *arg)
{
    uint32_t ret = 0;
    switch_bt_rpa_hook_fn hook = (switch_bt_rpa_hook_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_RPA_HOOK);
    if (hook && hook(op, arg, &ret))
        return ret;
    if (op == 0u)
        return switch_bt_rom_rpa_start(arg);
    if (op == 2u)
        return switch_bt_rom_rpa_async_done();
    return 0x1fu;
}

uint32_t mock_rom_8034c(void *arg)
{
    uint32_t status = g_add_irk_sync_fail_before_rpa ? 0x0cu : mock_rom_80306(0u, arg);
    if (status != 0u)
        switch_bt_rom_send_cc_params(0x2027u, (uint8_t)status, 0u, NULL);
    return status;
}

static void mock_orig_reset(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)cmd_pkt;
    (void)free_flag;
    (void)ev_buf;
    g_orig_reset_calls++;
    g_mock_scan_enabled = 0;
    g_mock_filter_dup = 0;
    switch_bt_rom_send_cc_params(0x0c03u, 0x00u, 0u, NULL);
}

static void mock_orig_scan_params(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)cmd_pkt;
    (void)free_flag;
    ev_buf[5] = 0u;
}

static void mock_orig_scan_enable(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)free_flag;
    g_mock_scan_enabled = cmd_pkt[12];
    g_mock_last_scan_dup_arg = cmd_pkt[13];
    g_mock_filter_dup = cmd_pkt[13];
    ev_buf[5] = 0u;
}

static void mock_orig_fce2(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)free_flag;
    (void)ev_buf;
    g_orig_fce2_other_calls++;
    const uint8_t sub = cmd_pkt[12];
    switch_bt_rom_send_cc_params(0xfce2u, 0x00u, 1u, &sub);
}

static void mock_orig_fce9(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf)
{
    (void)free_flag;
    (void)ev_buf;
    const uint8_t sub = cmd_pkt[12];
    if (sub == 0x02u) {
        const uint32_t st = mock_rom_8034c(cmd_pkt + 13u);
        const uint8_t extra[2] = {0x02u, 0x07u};
        switch_bt_rom_send_cc_params(0xfce9u, (uint8_t)st, st == 0u ? 2u : 1u, extra);
        return;
    }
    g_orig_fce9_other_calls++;
    switch_bt_rom_send_cc_params(0xfce9u, 0x00u, 1u, &sub);
}

void mock_orig_cmd_lookup(uint8_t *cmd_pkt, void *raw_desc, uint16_t ocf, uint16_t ogf)
{
    (void)cmd_pkt;
    switch_bt_cmd_desc_t *desc = (switch_bt_cmd_desc_t *)raw_desc;
    desc->fn = NULL;
    desc->expected_len = 0;
    desc->reply_len = 0;
    if (ogf == 0x03u && ocf == 0x003u) {
        desc->fn = mock_orig_reset;
        desc->expected_len = 3u;
    } else if (ogf == 0x08u && ocf == 0x00bu) {
        desc->fn = mock_orig_scan_params;
        desc->expected_len = 10u;
        desc->reply_len = 6u;
    } else if (ogf == 0x08u && ocf == 0x00cu) {
        desc->fn = mock_orig_scan_enable;
        desc->expected_len = 5u;
        desc->reply_len = 6u;
    } else if (ogf == 0x3fu && ocf == 0x0e2u) {
        desc->fn = mock_orig_fce2;
    } else if (ogf == 0x3fu && ocf == 0x0e9u) {
        desc->fn = mock_orig_fce9;
    }
}

uint32_t mock_orig_stage_cb(uint32_t stage)
{
    g_orig_stage_calls++;
    if (g_orig_stage_rc != 0u)
        return g_orig_stage_rc;
    if (stage == 4u)
        switch_bt_write32(SWITCH_BT_RAM_CMD_LOOKUP, (uint32_t)(uintptr_t)mock_orig_cmd_lookup);
    return 0u;
}

void dispatch_hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen)
{
    uint8_t cmd_pkt[270];
    switch_bt_memset(cmd_pkt, 0, sizeof(cmd_pkt));
    cmd_pkt[9] = (uint8_t)opcode;
    cmd_pkt[10] = (uint8_t)(opcode >> 8);
    cmd_pkt[11] = plen;
    if (plen != 0u && params != NULL)
        switch_bt_memcpy(cmd_pkt + 12u, params, plen);

    switch_bt_cmd_desc_t desc = {NULL, 0, 0};
    switch_bt_cmd_lookup_fn lookup = (switch_bt_cmd_lookup_fn)(uintptr_t)switch_bt_read32(SWITCH_BT_RAM_CMD_LOOKUP);
    CHECK(lookup != NULL, 10u, opcode, 0);
    lookup(cmd_pkt, &desc, (uint16_t)(opcode & 0x03ffu), (uint16_t)(opcode >> 10));
    CHECK(desc.fn != NULL, 11u, opcode, plen);
    if (desc.expected_len != 0u)
        CHECK(plen == (uint8_t)(desc.expected_len - 3u), 12u, opcode, plen);

    uint8_t free_flag = 1u;
    uint8_t *ev_pkt = NULL;
    uint8_t *ev_buf = NULL;
    if (desc.reply_len >= 6u) {
        ev_pkt = alloc_mock_pkt();
        CHECK(ev_pkt != NULL, 13u, opcode, desc.reply_len);
        *(uint32_t *)(void *)(ev_pkt + 4u) = 0x7041u;
        ev_pkt[8] = 0x0eu;
        ev_pkt[9] = (uint8_t)(desc.reply_len - 2u);
        ev_pkt[10] = 1u;
        ev_pkt[11] = (uint8_t)opcode;
        ev_pkt[12] = (uint8_t)(opcode >> 8);
        ev_buf = ev_pkt + 8u;
    }
    desc.fn(cmd_pkt, &free_flag, ev_buf);
    if (ev_pkt != NULL) {
        if (ev_pkt[8] != 0u)
            switch_bt_rom_send_event(ev_pkt);
        else
            switch_bt_rom_free(ev_pkt);
    }
}

void send_adv_report(uint8_t ev_type, uint8_t addr_type, const uint8_t addr[6], const uint8_t *ad, uint8_t dlen,
                     int8_t rssi)
{
    uint8_t *ev = alloc_mock_pkt();
    CHECK(ev != NULL, 20u, dlen, 0);
    *(uint32_t *)(void *)(ev + 4u) = 0x7041u;
    ev[8] = 0x3eu;
    ev[9] = (uint8_t)(12u + dlen);
    ev[10] = 0x02u;
    ev[11] = 1u;
    ev[12] = ev_type;
    ev[13] = addr_type;
    switch_bt_memcpy(ev + 14u, addr, 6u);
    ev[20] = dlen;
    if (dlen != 0u)
        switch_bt_memcpy(ev + 21u, ad, dlen);
    ev[21u + dlen] = (uint8_t)rssi;
    switch_bt_rom_send_event(ev);
}

void populate_guards_and_patchram_code(void)
{
    for (uint32_t i = 0; i < switch_bt_rom_guard_count; ++i) {
        switch_bt_write32(switch_bt_rom_guards[i].addr, switch_bt_rom_guards[i].word0);
        switch_bt_write32(switch_bt_rom_guards[i].addr + 4u, switch_bt_rom_guards[i].word1);
    }
    switch_bt_memcpy((void *)0x00008758u, kRealPatchramInstall, sizeof(kRealPatchramInstall));
    switch_bt_write32(0x000088b4u, 0x00310204u);
    switch_bt_write32(0x00310210u, 0u);
    switch_bt_write32(SWITCH_BT_RAM_ALLOC_BOT, SWITCH_BT_ISLAND_BASE);
    switch_bt_write32(SWITCH_BT_RAM_STAGE_CB, (uint32_t)(uintptr_t)mock_orig_stage_cb);
    switch_bt_write32(SWITCH_BT_RAM_EVENT_HOOK, 0u);
    switch_bt_write32(SWITCH_BT_RAM_RPA_HOOK, 0u);
    switch_bt_write32(SWITCH_BT_RAM_MSG_HOOK, 0u);
    switch_bt_write32(SWITCH_BT_RAM_RPA_CB_PTR, (uint32_t)(uintptr_t)g_rpa_cb);
}
