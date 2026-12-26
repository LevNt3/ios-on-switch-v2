/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.syntax unified
.thumb

.global switch_a3_bsscfg_cubby_reserve
.thumb_set switch_a3_bsscfg_cubby_reserve, 0x001ec2ed

.global switch_a3_scb_cubby_reserve
.thumb_set switch_a3_scb_cubby_reserve, 0x001f23f5

.global switch_a3_mfp_module_register
.thumb_set switch_a3_mfp_module_register, 0x00027675

.global switch_a3_rom_mfp_bss_init
.thumb_set switch_a3_rom_mfp_bss_init, 0x0005c711

.global switch_a3_rom_mfp_scb_init
.thumb_set switch_a3_rom_mfp_scb_init, 0x0005cbd5

.global switch_a3_rom_mfp_scb_deinit
.thumb_set switch_a3_rom_mfp_scb_deinit, 0x0005cba1

.global switch_a3_rom_mfp_doiovar
.thumb_set switch_a3_rom_mfp_doiovar, 0x0005c725

.global switch_a3_rom_mfp_iovars
.set switch_a3_rom_mfp_iovars, 0x00088670
