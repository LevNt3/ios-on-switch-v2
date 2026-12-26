/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "abi.h"
#include "reclaim.h"
#include <stdint.h>

uint32_t switch_control_test_results[8];
uint32_t switch_control_test_done;
volatile struct switch_a3_caps switch_a3_state;

#define ARENA_LOG_CAPACITY 24u

static struct {
    uint32_t count;
    uint32_t address[ARENA_LOG_CAPACITY];
    uint32_t bytes[ARENA_LOG_CAPACITY];
    uint32_t nonzero[ARENA_LOG_CAPACITY];
} arena_log;

static struct {
    uint32_t count;
    uint32_t region;
    uint32_t base;
    uint32_t size_control;
    uint32_t access;
    uint32_t arena_count_at_call;
} mpu_log;

struct test_guard {
    uint32_t address;
    uint32_t patched;
};

struct test_region {
    uint32_t address;
    uint32_t bytes;
};

static const struct test_guard test_guards[] = {
    {SWITCH_A3_RECLAIM_NSC_GUARD_ADDR, SWITCH_A3_RECLAIM_ZERO_INSN},
    {SWITCH_A3_RECLAIM_TRF_GUARD_ADDR, SWITCH_A3_RECLAIM_ZERO_INSN},
    {SWITCH_A3_RECLAIM_AP_GUARD_ADDR, SWITCH_A3_RECLAIM_AP_GUARD_INSN},
    {SWITCH_A3_RECLAIM_11U_GUARD_ADDR, SWITCH_A3_RECLAIM_ZERO_INSN},
    {SWITCH_A3_RECLAIM_STA_MON_GUARD_ADDR, SWITCH_A3_RECLAIM_ZERO_INSN},
};

static const struct test_region test_regions[] = {
    {SWITCH_A3_RECLAIM_NSC_CODE_ADDR, SWITCH_A3_RECLAIM_NSC_CODE_BYTES},
    {SWITCH_A3_RECLAIM_NSC_DATA_ADDR, SWITCH_A3_RECLAIM_NSC_DATA_BYTES},
    {SWITCH_A3_RECLAIM_TRF_CODE_ADDR, SWITCH_A3_RECLAIM_TRF_CODE_BYTES},
    {SWITCH_A3_RECLAIM_TRF_DATA_ADDR, SWITCH_A3_RECLAIM_TRF_DATA_BYTES},
    {SWITCH_A3_RECLAIM_AP_CODE_ADDR, SWITCH_A3_RECLAIM_AP_CODE_BYTES},
    {SWITCH_A3_RECLAIM_AP_DATA_ADDR, SWITCH_A3_RECLAIM_AP_DATA_BYTES},
    {SWITCH_A3_RECLAIM_11U_CODE_ADDR, SWITCH_A3_RECLAIM_11U_CODE_BYTES},
    {SWITCH_A3_RECLAIM_11U_DATA_ADDR, SWITCH_A3_RECLAIM_11U_DATA_BYTES},
    {SWITCH_A3_RECLAIM_STA_MON_CODE_ADDR, SWITCH_A3_RECLAIM_STA_MON_CODE_BYTES},
};

void switch_a3_mpu_set_region(uint32_t region, uint32_t base, uint32_t size_control, uint32_t access)
{
    mpu_log.region = region;
    mpu_log.base = base;
    mpu_log.size_control = size_control;
    mpu_log.access = access;
    mpu_log.arena_count_at_call = arena_log.count;
    ++mpu_log.count;
}

void switch_a3_arena_add(void *address, uint32_t bytes)
{
    if (arena_log.count < ARENA_LOG_CAPACITY) {
        const uint32_t i = arena_log.count;
        arena_log.address[i] = (uint32_t)(uintptr_t)address;
        arena_log.bytes[i] = bytes;
        uint32_t nz = 0;
        const volatile uint32_t *words = (const volatile uint32_t *)address;
        for (uint32_t w = 0; w < bytes / 4u; ++w)
            nz |= words[w];
        arena_log.nonzero[i] = nz;
    }
    ++arena_log.count;
}

static void fill_words(uint32_t address, uint32_t bytes, uint32_t value)
{
    volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)address;
    for (uint32_t w = 0; w < bytes / 4u; ++w)
        words[w] = value;
}

static void fill_guarded(uint32_t address, uint32_t bytes)
{
    *(volatile uint32_t *)(uintptr_t)(address - 4u) = 0xa5a5a5a5u;
    fill_words(address, bytes, 0xa5a5a5a5u);
    *(volatile uint32_t *)(uintptr_t)(address + bytes) = 0xa5a5a5a5u;
}

static int sentinels_intact(uint32_t address, uint32_t bytes)
{
    return *(const volatile uint32_t *)(uintptr_t)(address - 4u) == 0xa5a5a5a5u &&
           *(const volatile uint32_t *)(uintptr_t)(address + bytes) == 0xa5a5a5a5u;
}

static int region_untouched(uint32_t address, uint32_t bytes)
{
    if (!sentinels_intact(address, bytes))
        return 0;
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)address;
    for (uint32_t w = 0; w < bytes / 4u; ++w)
        if (words[w] != 0xa5a5a5a5u)
            return 0;
    return 1;
}

static void write_guard(uint32_t address, uint32_t value)
{
    volatile uint16_t *half = (volatile uint16_t *)(uintptr_t)address;
    half[0] = (uint16_t)value;
    half[1] = (uint16_t)(value >> 16);
}

static void reset_regions(int patch_all)
{
    arena_log.count = 0;
    mpu_log.count = 0;
    mpu_log.region = 0;
    mpu_log.base = 0;
    mpu_log.size_control = 0;
    mpu_log.access = 0;
    mpu_log.arena_count_at_call = 0;
    for (uint32_t i = 0; i < sizeof test_guards / sizeof *test_guards; ++i)
        write_guard(test_guards[i].address, patch_all ? test_guards[i].patched : 0xdeadbeefu);
    for (uint32_t i = 0; i < sizeof test_regions / sizeof *test_regions; ++i)
        fill_guarded(test_regions[i].address, test_regions[i].bytes);
    fill_guarded(0x220000u, 0x400u);
}

void switch_control_test_run(void)
{
    const uint32_t region_count = (uint32_t)(sizeof test_regions / sizeof *test_regions);

    reset_regions(0);
    switch_a3_reclaim_nsc_aloe();
    if (arena_log.count != 0u || mpu_log.count != 0u)
        switch_control_test_results[0] = __LINE__;
    for (uint32_t i = 0; i < region_count; ++i)
        if (!region_untouched(test_regions[i].address, test_regions[i].bytes)) {
            switch_control_test_results[0] = __LINE__;
            break;
        }

    reset_regions(0);
    write_guard(SWITCH_A3_RECLAIM_STA_MON_GUARD_ADDR, SWITCH_A3_RECLAIM_ZERO_INSN);
    switch_a3_reclaim_nsc_aloe();
    if (mpu_log.count != 0u || arena_log.count != 1u || arena_log.address[0] != SWITCH_A3_RECLAIM_STA_MON_CODE_ADDR ||
        arena_log.bytes[0] != SWITCH_A3_RECLAIM_STA_MON_CODE_BYTES || arena_log.nonzero[0] != 0u)
        switch_control_test_results[1] = __LINE__;

    reset_regions(0);
    write_guard(SWITCH_A3_RECLAIM_AP_GUARD_ADDR, SWITCH_A3_RECLAIM_AP_GUARD_INSN);
    switch_a3_reclaim_nsc_aloe();
    if (mpu_log.count != 1u || mpu_log.region != SWITCH_A3_MPU_RAM_RO_REGION ||
        mpu_log.base != SWITCH_A3_MPU_RAM_RO_BASE || mpu_log.size_control != SWITCH_A3_MPU_RAM_RO_DRSR_SRD0 ||
        mpu_log.access != SWITCH_A3_MPU_RAM_RO_DRACR || mpu_log.arena_count_at_call != 0u || arena_log.count != 2u ||
        arena_log.address[0] != SWITCH_A3_RECLAIM_AP_CODE_ADDR ||
        arena_log.bytes[0] != SWITCH_A3_RECLAIM_AP_CODE_BYTES ||
        arena_log.address[1] != SWITCH_A3_RECLAIM_AP_DATA_ADDR || arena_log.bytes[1] != SWITCH_A3_RECLAIM_AP_DATA_BYTES)
        switch_control_test_results[2] = __LINE__;

    reset_regions(1);
    switch_a3_reclaim_nsc_aloe();
    if (arena_log.count != region_count || mpu_log.count != 1u || mpu_log.arena_count_at_call != 0u)
        switch_control_test_results[3] = __LINE__;

    uint32_t total_bytes = 0;
    for (uint32_t i = 0; i < region_count; ++i) {
        const uint32_t begin = arena_log.address[i];
        const uint32_t end = begin + arena_log.bytes[i];
        total_bytes += arena_log.bytes[i];
        if (begin != test_regions[i].address || arena_log.bytes[i] != test_regions[i].bytes ||
            arena_log.nonzero[i] != 0u || (end > 0x1a4000u && begin < 0x1c0000u)) {
            switch_control_test_results[4] = __LINE__;
            break;
        }
    }
    if (total_bytes != 16136u)
        switch_control_test_results[4] = __LINE__;

    for (uint32_t i = 0; i < region_count; ++i)
        if (!sentinels_intact(test_regions[i].address, test_regions[i].bytes)) {
            switch_control_test_results[5] = __LINE__;
            break;
        }

    arena_log.count = 0;
    switch_a3_state.status = SWITCH_A3_ROM_MISMATCH;
    switch_a3_reclaim_init();
    if (arena_log.count != 0u || *(const volatile uint32_t *)(uintptr_t)0x220000u != 0xa5a5a5a5u)
        switch_control_test_results[6] = __LINE__;

    switch_a3_state.status = SWITCH_A3_ATTACHED;
    switch_a3_reclaim_init();
    if (arena_log.count != 1u || arena_log.address[0] != 0x220000u || arena_log.bytes[0] != 0x400u ||
        arena_log.nonzero[0] != 0u || !sentinels_intact(0x220000u, 0x400u))
        switch_control_test_results[7] = __LINE__;

    switch_control_test_done = 0x53574133u;
}
