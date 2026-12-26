/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BT_FW_ROM_SYMBOLS_H
#define SWITCH_BT_FW_ROM_SYMBOLS_H

#include <stddef.h>
#include <stdint.h>

/* HCI command descriptor populated by RAM[0x203168] (bthci_cmd_LookupHandler). */
typedef struct {
    void (*fn)(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf);
    uint16_t expected_len;
    uint16_t reply_len;
} switch_bt_cmd_desc_t;

typedef void (*switch_bt_cmd_fn)(uint8_t *cmd_pkt, uint8_t *free_flag, uint8_t *ev_buf);
typedef void (*switch_bt_cmd_lookup_fn)(uint8_t *cmd_pkt, switch_bt_cmd_desc_t *desc, uint16_t ocf, uint16_t ogf);
typedef uint32_t (*switch_bt_stage_fn)(uint32_t stage);
typedef int (*switch_bt_event_hook_fn)(void **ev_pkt_ptr);
typedef int (*switch_bt_rpa_hook_fn)(uint32_t op, void *arg, uint32_t *ret_out);
typedef uint32_t (*switch_bt_msg_hook_fn)(uint32_t msg_id, uint32_t phase);
typedef void (*switch_bt_timer_cb_fn)(uint32_t arg);

/* Verified BCM4356A3 ROM/SRAM hook RAM slots and state pointers. */
#define SWITCH_BT_RAM_MSG_HOOK    0x00202220u
#define SWITCH_BT_RAM_EVENT_HOOK  0x002028d8u
#define SWITCH_BT_RAM_RPA_CB_PTR  0x002029f4u
#define SWITCH_BT_RAM_CMD_LOOKUP  0x00203168u
#define SWITCH_BT_RAM_STAGE_CB    0x00203c8cu
#define SWITCH_BT_RAM_RPA_HOOK    0x002059e0u
#define SWITCH_BT_RAM_DUP_TBL_PTR 0x002079d4u

/* Free hardware PatchRAM slots (stock BRCMcfgD uses 0..117 of 128). */
#define SWITCH_BT_PATCHRAM_SLOT_2006 118u
#define SWITCH_BT_PATCHRAM_SLOT_FD4A 119u
#define SWITCH_BT_PATCHRAM_SLOT_FD54 120u

/* ROM advertising interval checks (0x00A0 -> 0x0020 for non-connectable/scannable adverts). */
#define SWITCH_BT_ROM_ADV_2006_ADDR  0x00024d2cu
#define SWITCH_BT_ROM_ADV_2006_PATCH 0x2920d103u
#define SWITCH_BT_ROM_ADV_FD4A_ADDR  0x0002eb34u
#define SWITCH_BT_ROM_ADV_FD4A_PATCH 0xd3d52920u
#define SWITCH_BT_ROM_ADV_FD54_ADDR  0x0002f060u
#define SWITCH_BT_ROM_ADV_FD54_PATCH 0x2820d101u

/* ROM Thumb entry points (LSB set). */
#define SWITCH_BT_ROM_SEND_EVENT      0x00002359u
#define SWITCH_BT_ROM_SEND_CC_PARAMS  0x000025f1u
#define SWITCH_BT_ROM_PATCHRAM_SET    0x00008759u
#define SWITCH_BT_ROM_POST_MSG        0x0001f039u
#define SWITCH_BT_ROM_ALLOC_TRY       0x00049dafu
#define SWITCH_BT_ROM_FREE            0x00049f8du
#define SWITCH_BT_ROM_TIMER_INIT      0x0004c9dbu
#define SWITCH_BT_ROM_TIMER_START     0x0004cd49u
#define SWITCH_BT_ROM_TIMER_STOP      0x0004cd7fu
#define SWITCH_BT_ROM_DUP_TBL_ALLOC   0x00072d81u
#define SWITCH_BT_ROM_SCAN_IS_ENABLED 0x0007bbf1u
#define SWITCH_BT_ROM_SCAN_SET_DUP    0x0007bc2bu
#define SWITCH_BT_ROM_RPA_ASYNC_DONE  0x0007ffc7u
#define SWITCH_BT_ROM_RPA_START       0x0008011bu

#ifdef SWITCH_BT_FW_TEST

void switch_bt_rom_send_event(void *ev_pkt);
void switch_bt_rom_send_cc_params(uint16_t opcode, uint8_t status, uint8_t len, const void *extra);
void switch_bt_rom_patchram_install(uint32_t rom_addr, const uint32_t *word_ptr, uint32_t slot);
void switch_bt_rom_post_msg(uint32_t msg_id);
void *switch_bt_rom_alloc_try(uint32_t size);
void switch_bt_rom_free(void *pkt);
void switch_bt_rom_timer_init(void *timer, switch_bt_timer_cb_fn cb, uint32_t arg);
void switch_bt_rom_timer_start(void *timer, uint32_t us);
uint32_t switch_bt_rom_timer_stop(void *timer);
uint32_t switch_bt_rom_dup_table_alloc(void);
uint32_t switch_bt_rom_scan_is_enabled(void);
void switch_bt_rom_scan_set_filter_dup(uint32_t on);
uint32_t switch_bt_rom_rpa_async_done(void);
uint32_t switch_bt_rom_rpa_start(void *arg);

#else

static inline void switch_bt_rom_send_event(void *ev_pkt)
{
    ((void (*)(void *))SWITCH_BT_ROM_SEND_EVENT)(ev_pkt);
}

static inline void switch_bt_rom_send_cc_params(uint16_t opcode, uint8_t status, uint8_t len, const void *extra)
{
    ((void (*)(uint16_t, uint8_t, uint8_t, const void *))SWITCH_BT_ROM_SEND_CC_PARAMS)(opcode, status, len, extra);
}

static inline void switch_bt_rom_patchram_install(uint32_t rom_addr, const uint32_t *word_ptr, uint32_t slot)
{
    ((void (*)(uint32_t, const uint32_t *, uint32_t))SWITCH_BT_ROM_PATCHRAM_SET)(rom_addr, word_ptr, slot);
}

static inline void *switch_bt_rom_alloc_try(uint32_t size)
{
    return ((void *(*)(uint32_t))SWITCH_BT_ROM_ALLOC_TRY)(size);
}

static inline void switch_bt_rom_free(void *pkt)
{
    ((void (*)(void *))SWITCH_BT_ROM_FREE)(pkt);
}

static inline void switch_bt_rom_timer_init(void *timer, switch_bt_timer_cb_fn cb, uint32_t arg)
{
    ((void (*)(void *, switch_bt_timer_cb_fn, uint32_t))SWITCH_BT_ROM_TIMER_INIT)(timer, cb, arg);
}

static inline void switch_bt_rom_timer_start(void *timer, uint32_t us)
{
    ((void (*)(void *, uint32_t))SWITCH_BT_ROM_TIMER_START)(timer, us);
}

static inline uint32_t switch_bt_rom_timer_stop(void *timer)
{
    return ((uint32_t (*)(void *))SWITCH_BT_ROM_TIMER_STOP)(timer);
}

static inline uint32_t switch_bt_rom_dup_table_alloc(void)
{
    return ((uint32_t (*)(void))SWITCH_BT_ROM_DUP_TBL_ALLOC)();
}

static inline uint32_t switch_bt_rom_scan_is_enabled(void)
{
    return ((uint32_t (*)(void))SWITCH_BT_ROM_SCAN_IS_ENABLED)();
}

static inline void switch_bt_rom_scan_set_filter_dup(uint32_t on)
{
    ((void (*)(uint32_t))SWITCH_BT_ROM_SCAN_SET_DUP)(on);
}

static inline uint32_t switch_bt_rom_rpa_async_done(void)
{
    return ((uint32_t (*)(void))SWITCH_BT_ROM_RPA_ASYNC_DONE)();
}

static inline uint32_t switch_bt_rom_rpa_start(void *arg)
{
    return ((uint32_t (*)(void *))SWITCH_BT_ROM_RPA_START)(arg);
}

#endif

static inline uint32_t switch_bt_read32(uint32_t addr)
{
    return *(volatile const uint32_t *)(uintptr_t)addr;
}

static inline void switch_bt_write32(uint32_t addr, uint32_t value)
{
    *(volatile uint32_t *)(uintptr_t)addr = value;
}

static inline uint16_t switch_bt_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t switch_bt_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void switch_bt_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--)
        *d++ = *s++;
}

static inline void switch_bt_memset(void *dst, uint8_t val, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--)
        *d++ = val;
}

static inline int switch_bt_memeq(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    while (n--) {
        if (*x++ != *y++)
            return 0;
    }
    return 1;
}

#endif
