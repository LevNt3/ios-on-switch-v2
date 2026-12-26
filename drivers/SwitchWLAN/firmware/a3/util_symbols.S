/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.syntax unified
.thumb
.global switch_a3_rom_memcmp
.thumb_set switch_a3_rom_memcmp, 0x2e35
.global switch_a3_rom_memcpy
.thumb_set switch_a3_rom_memcpy, 0x2e5d
.global switch_a3_rom_memset
.thumb_set switch_a3_rom_memset, 0x2f65

.section .bss.switch_a3_en0_activity,"aw",%nobits
.balign 4
.global switch_a3_en0_activity
.type switch_a3_en0_activity,%object
switch_a3_en0_activity:
    .space 4
.size switch_a3_en0_activity, 4
