/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_BT_FW_GUARDS_H
#define SWITCH_BT_FW_GUARDS_H

#include <stdint.h>

typedef struct {
    uint32_t addr;
    uint32_t word0;
    uint32_t word1;
} switch_bt_rom_guard_t;

extern const switch_bt_rom_guard_t switch_bt_rom_guards[];
extern const uint32_t switch_bt_rom_guard_count;

int switch_bt_rom_compatible(void);

#endif
