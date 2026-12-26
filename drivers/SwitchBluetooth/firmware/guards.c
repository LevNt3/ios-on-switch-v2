/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guards.h"
#include "abi.h"
#include "rom_symbols.h"

/* Verified 4-byte-aligned instruction pairs from BCM4356A3 ROM and CYW4356A3_001.004.009.0092.0095 SRAM. */
const switch_bt_rom_guard_t switch_bt_rom_guards[] = {
    {0x000023d4u, 0x4db6f9bdu, 0xb1316869u}, /* bthci_event_SendEvent hook */
    {0x00003474u, 0xe92d4770u, 0x460443feu}, /* bthci_cmd_HandleCommand */
    {0x00008758u, 0xd3002ac0u, 0xf44fe7e1u}, /* patchram_install */
    {0x0001ef4cu, 0xb11a68eau, 0x46202101u}, /* main task msg hook */
    {0x00024d2cu, 0x29a0d103u, 0x716ad201u}, /* 0x2006 cmp #0xa0 */
    {0x00024f0cu, 0xb570e7d2u, 0xf1004615u}, /* 0x200B LE Set Scan Params */
    {0x00024f68u, 0xb570bd70u, 0xf1004615u}, /* 0x200C LE Set Scan Enable */
    {0x0002eb34u, 0xd3d529a0u, 0xd0e32801u}, /* 0xFD4A cmp #0xa0 */
    {0x0002f060u, 0x28a0d101u, 0xf01dd3d3u}, /* 0xFD54 cmp #0xa0 */
    {0x0004cd48u, 0x41f0e92du, 0x460f4604u}, /* timer_start */
    {0x00062c54u, 0xb538e7f5u, 0x2b307b03u}, /* 0xFCE9 dispatch */
    {0x00062da4u, 0xf01d4668u, 0xf010fad1u}, /* 0xFCE9/0x02 call 0x8034c */
    {0x00080054u, 0x0227f242u, 0x0108f100u}, /* RPA async 0x2027 CC */
    {0x00080118u, 0xe92de7f9u, 0xf8df4ff0u}, /* RPA async start */
    {0x0008030cu, 0x48ed9000u, 0xf8d0460du}, /* RPA 0x80306 hook */
    {0x0008037cu, 0xf2427344u, 0xf1000227u}, /* RPA sync 0x2027 CC */
    {0x000d77f0u, 0xd1072804u, 0x48164917u}, /* stock SRAM stage callback */
    {0x000d7808u, 0xb5104915u, 0x60084813u}, /* stock SRAM init */
    {0x000d7888u, 0x4614b570u, 0x460d2200u}, /* stock SRAM cmd lookup */
};

const uint32_t switch_bt_rom_guard_count = (uint32_t)(sizeof(switch_bt_rom_guards) / sizeof(switch_bt_rom_guards[0]));

int switch_bt_rom_compatible(void)
{
    if (switch_bt_read32(SWITCH_BT_RAM_ALLOC_BOT) != SWITCH_BT_ISLAND_BASE)
        return 0;
    for (uint32_t i = 0; i < switch_bt_rom_guard_count; ++i) {
        const switch_bt_rom_guard_t *g = &switch_bt_rom_guards[i];
        if (switch_bt_read32(g->addr) != g->word0 || switch_bt_read32(g->addr + 4u) != g->word1)
            return 0;
    }
    return 1;
}
