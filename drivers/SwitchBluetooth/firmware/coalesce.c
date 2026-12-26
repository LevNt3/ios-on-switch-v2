/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "coalesce.h"
#include "abi.h"
#include "filter.h"
#include "rom_symbols.h"

#define SWITCH_BT_COAL_MAX_BYTES 253u
#define SWITCH_BT_HCI_EVENT_TAG  0x00007041u

typedef struct {
    uint32_t timer[8];
    uint32_t dup_bypass;
    uint16_t scan_interval;
    uint16_t scan_window;
    uint8_t scan_enabled;
    uint8_t scan_type;
    uint8_t host_filter_dup;
    uint8_t timer_armed;
    uint8_t in_flush;
    uint8_t count;
    uint8_t len;
    uint8_t buf[SWITCH_BT_COAL_MAX_BYTES];
} switch_bt_coalesce_state_t;

static switch_bt_coalesce_state_t g_coal;

static int is_background_scan(void)
{
    return g_coal.scan_enabled && g_coal.scan_type == 0u &&
           (g_coal.scan_interval == 0u || g_coal.scan_interval > g_coal.scan_window);
}

void switch_bt_coalesce_init(void)
{
    switch_bt_memset(&g_coal, 0, sizeof(g_coal));
#ifdef SWITCH_BT_FW_TEST
    switch_bt_rom_timer_init(g_coal.timer, switch_bt_rom_post_msg, SWITCH_BT_COALESCE_MSG_ID);
#else
    switch_bt_rom_timer_init(g_coal.timer, (switch_bt_timer_cb_fn)SWITCH_BT_ROM_POST_MSG, SWITCH_BT_COALESCE_MSG_ID);
#endif
}

void switch_bt_coalesce_reset(void)
{
    if (g_coal.timer_armed) {
        (void)switch_bt_rom_timer_stop(g_coal.timer);
        g_coal.timer_armed = 0;
    }
    g_coal.dup_bypass = 0;
    g_coal.scan_interval = 0;
    g_coal.scan_window = 0;
    g_coal.scan_enabled = 0;
    g_coal.scan_type = 0;
    g_coal.host_filter_dup = 0;
    g_coal.count = 0;
    g_coal.len = 0;
}

void switch_bt_coalesce_flush(void)
{
    if (g_coal.timer_armed) {
        (void)switch_bt_rom_timer_stop(g_coal.timer);
        g_coal.timer_armed = 0;
    }
    if (g_coal.count == 0u)
        return;

    const uint8_t count = g_coal.count;
    const uint8_t len = g_coal.len;
    g_coal.count = 0;
    g_coal.len = 0;

    uint8_t *ev = (uint8_t *)switch_bt_rom_alloc_try(12u + (uint32_t)len);
    if (!ev)
        return;

    /* Match ROM 0x2598 (bthci_event_TryAllocateEventPacket): [0..3]=0 link, [4..7]=0x7041, [8]=0x3e, [9]=plen. */
    *(uint32_t *)(void *)ev = 0u;
    *(uint32_t *)(void *)(ev + 4u) = SWITCH_BT_HCI_EVENT_TAG;
    ev[8] = 0x3eu;
    ev[9] = (uint8_t)(2u + len);
    ev[10] = 0x02u;
    ev[11] = count;
    switch_bt_memcpy(ev + 12u, g_coal.buf, len);

    g_coal.in_flush = 1;
    switch_bt_rom_send_event(ev);
    g_coal.in_flush = 0;
}

void switch_bt_coalesce_on_scan_params(uint8_t scan_type, uint16_t interval, uint16_t window)
{
    g_coal.scan_type = scan_type;
    g_coal.scan_interval = interval;
    g_coal.scan_window = window;
}

uint8_t switch_bt_coalesce_prepare_scan_enable(uint8_t host_dup)
{
    switch_bt_coalesce_flush();
    return (g_coal.dup_bypass != 0u) ? 0u : host_dup;
}

void switch_bt_coalesce_finish_scan_enable(uint8_t host_dup, int ok)
{
    if (ok)
        g_coal.host_filter_dup = host_dup;
    g_coal.scan_enabled = (uint8_t)(switch_bt_rom_scan_is_enabled() != 0u);
    if (!g_coal.scan_enabled)
        switch_bt_coalesce_flush();
}

uint8_t switch_bt_coalesce_set_dup_bypass(uint32_t dup_bypass)
{
    const uint32_t prev = g_coal.dup_bypass;
    g_coal.dup_bypass = dup_bypass;

    if (switch_bt_rom_scan_is_enabled() == 0u || g_coal.host_filter_dup == 0u)
        return 0u;

    if (prev == 0u && dup_bypass != 0u) {
        switch_bt_rom_scan_set_filter_dup(0u);
    } else if (prev != 0u && dup_bypass == 0u) {
        /* Turning duplicate filtering back on mid-scan needs the ROM dup table if scanning started with dup=0. */
        if (switch_bt_read32(SWITCH_BT_RAM_DUP_TBL_PTR) == 0u)
            (void)switch_bt_rom_dup_table_alloc();
        if (switch_bt_read32(SWITCH_BT_RAM_DUP_TBL_PTR) != 0u)
            switch_bt_rom_scan_set_filter_dup(1u);
    }
    return 0u;
}

static void enqueue_report(const uint8_t *report, uint8_t rlen)
{
    if (rlen > SWITCH_BT_COAL_MAX_BYTES)
        return;
    if (g_coal.count != 0u && ((uint32_t)g_coal.len + rlen > SWITCH_BT_COAL_MAX_BYTES || g_coal.count == 255u))
        switch_bt_coalesce_flush();
    switch_bt_memcpy(g_coal.buf + g_coal.len, report, rlen);
    g_coal.len = (uint8_t)(g_coal.len + rlen);
    g_coal.count++;
    if (!g_coal.timer_armed) {
        switch_bt_rom_timer_start(g_coal.timer, SWITCH_BT_COALESCE_US);
        g_coal.timer_armed = 1;
    }
}

int switch_bt_coalesce_handle_adv_event(void **ev_pkt_ptr)
{
    if (g_coal.in_flush)
        return 0;

    uint8_t *ev = (uint8_t *)*ev_pkt_ptr;
    const uint8_t plen = ev[9];
    if (plen < 2u)
        return 0;

    const uint8_t num = ev[11];
    if (num == 0u)
        return 0;

    const uint8_t *params = ev + 10u;
    uint8_t pos = 2u;
    for (uint8_t i = 0; i < num; ++i) {
        if ((uint32_t)pos + 10u > plen)
            return 0;
        const uint8_t dlen = params[pos + 8u];
        const uint32_t next = (uint32_t)pos + 10u + dlen;
        if (next > plen)
            return 0;
        pos = (uint8_t)next;
    }

    const int background = is_background_scan();
    if (!background && num == 1u) {
        if (switch_bt_filter_match_report(params + 2u, (uint8_t)(pos - 2u)))
            return 0;
        switch_bt_rom_free(ev);
        *ev_pkt_ptr = NULL;
        return 1;
    }

    if (!background) {
        uint8_t out_pos = 2u;
        uint8_t kept = 0;
        pos = 2u;
        for (uint8_t i = 0; i < num; ++i) {
            const uint8_t rlen = (uint8_t)(10u + params[pos + 8u]);
            if (switch_bt_filter_match_report(params + pos, rlen)) {
                if (out_pos != pos)
                    switch_bt_memcpy(ev + 10u + out_pos, params + pos, rlen);
                out_pos = (uint8_t)(out_pos + rlen);
                kept++;
            }
            pos = (uint8_t)(pos + rlen);
        }
        if (kept == 0u) {
            switch_bt_rom_free(ev);
            *ev_pkt_ptr = NULL;
            return 1;
        }
        ev[9] = out_pos;
        ev[11] = kept;
        return 0;
    }

    pos = 2u;
    for (uint8_t i = 0; i < num; ++i) {
        const uint8_t rlen = (uint8_t)(10u + params[pos + 8u]);
        if (switch_bt_filter_match_report(params + pos, rlen))
            enqueue_report(params + pos, rlen);
        pos = (uint8_t)(pos + rlen);
    }
    switch_bt_rom_free(ev);
    *ev_pkt_ptr = NULL;
    return 1;
}
