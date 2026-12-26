/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "reclaim.h"
#include "abi.h"
#include <stdint.h>

extern void switch_a3_arena_add(void *address, uint32_t bytes);
extern void switch_a3_mpu_set_region(uint32_t region, uint32_t base, uint32_t size_control, uint32_t access);
extern volatile struct switch_a3_caps switch_a3_state;
extern uint8_t switch_a3_init_start[], switch_a3_island_end[];

static void switch_a3_reclaim_block(uint32_t address, uint32_t bytes)
{
    volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)address;
    for (uint32_t index = 0; index < bytes / 4u; ++index)
        words[index] = 0;
    switch_a3_arena_add((void *)(uintptr_t)address, bytes);
}

enum {
    SWITCH_A3_GUARD_ZERO,
    SWITCH_A3_GUARD_AP_BRANCH,
};

enum {
    SWITCH_A3_G_NSC,
    SWITCH_A3_G_TRF,
    SWITCH_A3_G_AP,
    SWITCH_A3_G_11U,
    SWITCH_A3_G_STA_MON,
};

#define SWITCH_A3_RECLAIM_BASE              0x180000u
#define SWITCH_A3_RECLAIM_GUARD(addr, kind) ((uint32_t)(addr) | ((uint32_t)(kind) << 24))
#define SWITCH_A3_RECLAIM_ENTRY(addr, bytes, cond) \
    ((((uint32_t)(addr) - SWITCH_A3_RECLAIM_BASE) >> 2) | (((uint32_t)(bytes) >> 2) << 17) | ((uint32_t)(cond) << 28))

static SWITCH_A3_INIT_RODATA const uint32_t switch_a3_reclaim_insns[] = {
    [SWITCH_A3_GUARD_ZERO] = SWITCH_A3_RECLAIM_ZERO_INSN,
    [SWITCH_A3_GUARD_AP_BRANCH] = SWITCH_A3_RECLAIM_AP_GUARD_INSN,
};

static SWITCH_A3_INIT_RODATA const uint32_t switch_a3_reclaim_guards[] = {
    [SWITCH_A3_G_NSC] = SWITCH_A3_RECLAIM_GUARD(SWITCH_A3_RECLAIM_NSC_GUARD_ADDR, SWITCH_A3_GUARD_ZERO),
    [SWITCH_A3_G_TRF] = SWITCH_A3_RECLAIM_GUARD(SWITCH_A3_RECLAIM_TRF_GUARD_ADDR, SWITCH_A3_GUARD_ZERO),
    [SWITCH_A3_G_AP] = SWITCH_A3_RECLAIM_GUARD(SWITCH_A3_RECLAIM_AP_GUARD_ADDR, SWITCH_A3_GUARD_AP_BRANCH),
    [SWITCH_A3_G_11U] = SWITCH_A3_RECLAIM_GUARD(SWITCH_A3_RECLAIM_11U_GUARD_ADDR, SWITCH_A3_GUARD_ZERO),
    [SWITCH_A3_G_STA_MON] = SWITCH_A3_RECLAIM_GUARD(SWITCH_A3_RECLAIM_STA_MON_GUARD_ADDR, SWITCH_A3_GUARD_ZERO),
};

static SWITCH_A3_INIT_RODATA const uint32_t switch_a3_reclaim_entries[] = {
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_NSC_CODE_ADDR, SWITCH_A3_RECLAIM_NSC_CODE_BYTES, SWITCH_A3_G_NSC),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_NSC_DATA_ADDR, SWITCH_A3_RECLAIM_NSC_DATA_BYTES, SWITCH_A3_G_NSC),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_TRF_CODE_ADDR, SWITCH_A3_RECLAIM_TRF_CODE_BYTES, SWITCH_A3_G_TRF),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_TRF_DATA_ADDR, SWITCH_A3_RECLAIM_TRF_DATA_BYTES, SWITCH_A3_G_TRF),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_AP_CODE_ADDR, SWITCH_A3_RECLAIM_AP_CODE_BYTES, SWITCH_A3_G_AP),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_AP_DATA_ADDR, SWITCH_A3_RECLAIM_AP_DATA_BYTES, SWITCH_A3_G_AP),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_11U_CODE_ADDR, SWITCH_A3_RECLAIM_11U_CODE_BYTES, SWITCH_A3_G_11U),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_11U_DATA_ADDR, SWITCH_A3_RECLAIM_11U_DATA_BYTES, SWITCH_A3_G_11U),
    SWITCH_A3_RECLAIM_ENTRY(SWITCH_A3_RECLAIM_STA_MON_CODE_ADDR, SWITCH_A3_RECLAIM_STA_MON_CODE_BYTES,
                            SWITCH_A3_G_STA_MON),
};

static SWITCH_A3_INIT_TEXT inline uint32_t switch_a3_read_guard(uint32_t address)
{
    /* Legacy TRF Thumb-2 guard site is 2-byte aligned; read halfwords for -mno-unaligned-access. */
    const volatile uint16_t *half = (const volatile uint16_t *)(uintptr_t)address;
    return (uint32_t)half[0] | ((uint32_t)half[1] << 16);
}

SWITCH_A3_INIT_TEXT void switch_a3_reclaim_nsc_aloe(void)
{
    uint32_t ready = 0;
    for (uint32_t i = 0; i < sizeof switch_a3_reclaim_guards / sizeof *switch_a3_reclaim_guards; ++i) {
        const uint32_t g = switch_a3_reclaim_guards[i];
        if (switch_a3_read_guard(g & 0xffffffu) == switch_a3_reclaim_insns[g >> 24])
            ready |= 1u << i;
    }
    /* Stock MPU region 3 marks [0x1a0000, 0x1c0000) read-only; disable subregion 0 [0x1a0000, 0x1a4000) for AP_CODE. */
    if (ready & (1u << SWITCH_A3_G_AP))
        switch_a3_mpu_set_region(SWITCH_A3_MPU_RAM_RO_REGION, SWITCH_A3_MPU_RAM_RO_BASE, SWITCH_A3_MPU_RAM_RO_DRSR_SRD0,
                                 SWITCH_A3_MPU_RAM_RO_DRACR);
    for (uint32_t i = 0; i < sizeof switch_a3_reclaim_entries / sizeof *switch_a3_reclaim_entries; ++i) {
        const uint32_t entry = switch_a3_reclaim_entries[i];
        if (!(ready & (1u << (entry >> 28))))
            continue;
        switch_a3_reclaim_block(SWITCH_A3_RECLAIM_BASE + ((entry & 0x1ffffu) << 2), ((entry >> 17) & 0x7ffu) << 2);
    }
}

__attribute__((noinline)) void switch_a3_reclaim_init(void)
{
    if (switch_a3_state.status != SWITCH_A3_ATTACHED)
        return;
    const uint32_t begin = (uint32_t)(uintptr_t)switch_a3_init_start;
    const uint32_t end = (uint32_t)(uintptr_t)switch_a3_island_end;
    if (end <= begin || ((begin | end) & 3u) || end - begin < 16u)
        return;
    switch_a3_reclaim_block(begin, end - begin);
}
