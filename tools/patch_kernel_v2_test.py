#!/usr/bin/env python3
"""Unit tests for tools/patch_kernel_v2.py against synthetic unprelinked ARM64 Mach-O binaries."""

from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools import patch_kernel_v2  # noqa: E402
from tools.common.macho import (  # noqa: E402
    CPU_TYPE_ARM64,
    LC_SEGMENT_64,
    LC_SYMTAB,
    MH_EXECUTE,
    MH_MAGIC_64,
    N_EXT,
    N_SECT,
    NLIST,
)


def _str_uimm32(rt: int, rn: int, offset_bytes: int) -> int:
    assert offset_bytes % 4 == 0
    return 0xB9000000 | ((offset_bytes // 4) << 10) | (rn << 5) | rt


def _adrp_add_pair(pc_va: int, target_va: int, reg: int = 2) -> list[int]:
    page_diff = ((target_va & ~0xFFF) - (pc_va & ~0xFFF)) >> 12
    immlo = page_diff & 3
    immhi = (page_diff >> 2) & 0x7FFFF
    adrp = 0x90000000 | (immlo << 29) | (immhi << 5) | reg
    add = 0x91000000 | ((target_va & 0xFFF) << 10) | (reg << 5) | reg
    return [adrp, add]


def _bl_insn(pc_va: int, target_va: int) -> int:
    imm26 = (target_va - pc_va) >> 2
    return 0x94000000 | (imm26 & 0x03FFFFFF)


def _build_synthetic_macho(
    *,
    include_panel: tuple[str, ...] = (
        '_tegra_panel_set_brightness',
        '_tegra_panel_power_off',
        '_tegra_panel_power_on',
        '_tegra_panel_boot_brightness',
    ),
    thermal_symbol: str = '__ZN13SwitchThermal10fanPowerOnEv',
    include_pwm_sequence: bool = True,
    include_display_running: bool = True,
    large_brightness_fns: bool = True,
) -> tuple[bytes, dict[str, int], dict[str, int]]:
    header_size = 32
    seg_cmd_size = 72 + 80
    symtab_cmd_size = 24
    cmds_size = seg_cmd_size + symtab_cmd_size
    text_fileoff = 0x4000
    text_va = 0xFFFFFFF007004000

    chunks: list[int] = []
    sym_defs: list[tuple[str, int]] = []
    offsets_by_name: dict[str, int] = {}
    vas_by_name: dict[str, int] = {}

    def emit_fn(name: str, words: list[int]) -> None:
        va = text_va + len(chunks) * 4
        offsets_by_name[name] = text_fileoff + len(chunks) * 4
        vas_by_name[name] = va
        sym_defs.append((name, va))
        chunks.extend(words)

    small_words = [0xD503237F, 0xA9BF7BFD, 0x910003FD, 0xD65F03C0]
    large_words = [0xD503237F, 0xA9BF7BFD, 0x910003FD] + [patch_kernel_v2.INSN_NOP] * 28 + [0xD65F03C0]
    for sym in include_panel:
        use_large = large_brightness_fns and sym in ('_tegra_panel_set_brightness', '_tegra_panel_boot_brightness')
        emit_fn(sym, list(large_words if use_large else small_words))

    emit_fn('_ml_io_map', list(small_words))
    ml_io_map_va = vas_by_name['_ml_io_map']
    gcar_va = text_va + 0x2000 + 0xF8
    vas_by_name['gCar'] = gcar_va

    if include_display_running:
        dr_start = len(chunks)
        dr_va = text_va + dr_start * 4
        vas_by_name['displayRunning'] = dr_va
        chunks.extend([0xD503237F, 0xA9BE7BFD, 0x910003FD])
        chunks.append(patch_kernel_v2._encode_adrp(text_va + len(chunks) * 4, gcar_va, 21))
        chunks.extend([patch_kernel_v2.INSN_MOVZ_W0_5420_LSL16, patch_kernel_v2.INSN_MOVZ_W1_2000])
        chunks.append(_bl_insn(text_va + len(chunks) * 4, ml_io_map_va))
        chunks.extend([patch_kernel_v2.INSN_MOVZ_W0_5430_LSL16, 0x52820001])
        chunks.append(_bl_insn(text_va + len(chunks) * 4, ml_io_map_va))
        chunks.extend([0x320387E0, 0x52820001])
        chunks.append(_bl_insn(text_va + len(chunks) * 4, ml_io_map_va))
        chunks.append(patch_kernel_v2._encode_str_x_uimm(0, 21, gcar_va & 0xFFF))
        chunks.extend([0xA8C27BFD, patch_kernel_v2.INSN_RET])

    if include_pwm_sequence:
        thermal_words = [
            0xD503237F,                                    # pacibsp / prologue
            0xD2A00049,                                    # mov x9, #0x20000
            _str_uimm32(9, 8, patch_kernel_v2.CAR_RST_DEV_L_SET),
            _str_uimm32(9, 8, patch_kernel_v2.CAR_CLK_ENB_L_CLR),
            _str_uimm32(10, 8, patch_kernel_v2.CAR_CLK_SOURCE_PWM),
            _str_uimm32(9, 8, patch_kernel_v2.CAR_CLK_ENB_L_SET),
            0x94000010,                                    # bl IODelay(2)
            _str_uimm32(9, 8, patch_kernel_v2.CAR_RST_DEV_L_CLR),
            0xB940050B,                                    # ldr w11, [x8, #4]
            0xD65F03C0,                                    # ret
        ]
    else:
        thermal_words = [0xD503201F, 0xD65F03C0]
    emit_fn(thermal_symbol, thermal_words)

    text_bytes = struct.pack(f'<{len(chunks)}I', *chunks)
    symoff = text_fileoff + ((len(text_bytes) + 15) & ~15)
    nlist_buf = bytearray()
    strtab = bytearray(b'\0')
    for name, va in sym_defs:
        strx = len(strtab)
        strtab.extend(name.encode('ascii') + b'\0')
        nlist_buf.extend(NLIST.pack(strx, N_SECT | N_EXT, 1, 0, va))
    stroff = symoff + len(nlist_buf)
    total_size = stroff + len(strtab)

    seg_size = (total_size - text_fileoff + 0xFFF) & ~0xFFF
    buf = bytearray(total_size)
    struct.pack_into('<8I', buf, 0, MH_MAGIC_64, CPU_TYPE_ARM64, 0, MH_EXECUTE, 2, cmds_size, 0, 0)
    struct.pack_into(
        '<II16s4Q4I',
        buf,
        header_size,
        LC_SEGMENT_64,
        seg_cmd_size,
        b'__TEXT_EXEC',
        text_va,
        seg_size,
        text_fileoff,
        len(text_bytes),
        5,
        5,
        1,
        0,
    )
    struct.pack_into(
        '<16s16sQQ8I',
        buf,
        header_size + 72,
        b'__text',
        b'__TEXT_EXEC',
        text_va,
        len(text_bytes),
        text_fileoff,
        2,
        0,
        0,
        0x80000400,
        0,
        0,
        0,
    )
    struct.pack_into(
        '<6I',
        buf,
        header_size + seg_cmd_size,
        LC_SYMTAB,
        symtab_cmd_size,
        symoff,
        len(sym_defs),
        stroff,
        len(strtab),
    )
    buf[text_fileoff : text_fileoff + len(text_bytes)] = text_bytes
    buf[symoff : symoff + len(nlist_buf)] = nlist_buf
    buf[stroff : stroff + len(strtab)] = strtab
    return bytes(buf), offsets_by_name, vas_by_name


class PatchKernelV2Test(unittest.TestCase):
    def test_patches_tegra_panel_and_shared_pwm_reset(self) -> None:
        raw, offs, vas = _build_synthetic_macho()
        sites = patch_kernel_v2.find_patch_sites(raw, include_pwm=True)
        patched = patch_kernel_v2.apply_patches(raw, sites)

        expected_set = patch_kernel_v2._build_pwm_set_brightness(
            vas['_tegra_panel_set_brightness'], vas['_ml_io_map'], vas['gCar']
        )
        expected_boot = patch_kernel_v2._build_pwm_boot_brightness(
            vas['_tegra_panel_boot_brightness'], vas['_ml_io_map'], vas['gCar']
        )
        self.assertEqual(
            struct.unpack_from(f'<{len(expected_set)}I', patched, offs['_tegra_panel_set_brightness']),
            expected_set,
        )
        self.assertEqual(
            struct.unpack_from('<2I', patched, offs['_tegra_panel_power_off']),
            (patch_kernel_v2.INSN_MOV_W0_0, patch_kernel_v2.INSN_RET),
        )
        self.assertEqual(
            struct.unpack_from('<2I', patched, offs['_tegra_panel_power_on']),
            (patch_kernel_v2.INSN_MOV_W0_0, patch_kernel_v2.INSN_RET),
        )
        self.assertEqual(
            struct.unpack_from(f'<{len(expected_boot)}I', patched, offs['_tegra_panel_boot_brightness']),
            expected_boot,
        )

        fan_off = offs['__ZN13SwitchThermal10fanPowerOnEv']
        before = struct.unpack_from('<10I', raw, fan_off)
        after = struct.unpack_from('<10I', patched, fan_off)
        self.assertEqual(after[2], patch_kernel_v2.INSN_NOP)  # CAR_RST_DEV_L_SET
        self.assertEqual(after[3], patch_kernel_v2.INSN_NOP)  # CAR_CLK_ENB_L_CLR
        # CAR_CLK_SOURCE_PWM (#0x110), CAR_CLK_ENB_L_SET (#0x320), IODelay bl, CAR_RST_DEV_L_CLR (#0x304) untouched.
        for idx in (0, 1, 4, 5, 6, 7, 8, 9):
            self.assertEqual(after[idx], before[idx], f'instruction index {idx} changed unexpectedly')

    def test_fallback_when_fan_power_on_inlined(self) -> None:
        raw, offs, _ = _build_synthetic_macho(thermal_symbol='__ZN13SwitchThermal5startEP9IOService')
        sites = patch_kernel_v2.find_patch_sites(raw, include_pwm=True)
        self.assertEqual(len(sites), 6)
        patched = patch_kernel_v2.apply_patches(raw, sites)
        fan_off = offs['__ZN13SwitchThermal5startEP9IOService']
        self.assertEqual(struct.unpack_from('<I', patched, fan_off + 8)[0], patch_kernel_v2.INSN_NOP)
        self.assertEqual(struct.unpack_from('<I', patched, fan_off + 12)[0], patch_kernel_v2.INSN_NOP)

    def test_fails_closed_if_panel_symbol_missing(self) -> None:
        raw, _, _ = _build_synthetic_macho(include_panel=('_tegra_panel_set_brightness',))
        with self.assertRaises(ValueError):
            patch_kernel_v2.find_patch_sites(raw, include_pwm=True)

    def test_fails_closed_if_pwm_reset_missing(self) -> None:
        raw, _, _ = _build_synthetic_macho(include_pwm_sequence=False)
        with self.assertRaises(ValueError):
            patch_kernel_v2.find_patch_sites(raw, include_pwm=True)
        # --skip-pwm-patch still allows patching TegraPanel alone.
        self.assertEqual(len(patch_kernel_v2.find_patch_sites(raw, include_pwm=False)), 4)

    def test_fails_closed_if_display_running_missing(self) -> None:
        raw, _, _ = _build_synthetic_macho(include_display_running=False)
        with self.assertRaises(ValueError):
            patch_kernel_v2.find_patch_sites(raw, include_pwm=True)

    def test_fails_closed_if_panel_function_too_small(self) -> None:
        raw, _, _ = _build_synthetic_macho(large_brightness_fns=False)
        with self.assertRaises(ValueError):
            patch_kernel_v2.find_patch_sites(raw, include_pwm=True)

    def test_cli_dry_run_writes_nothing(self) -> None:
        raw, _, _ = _build_synthetic_macho()
        with tempfile.TemporaryDirectory() as tmp:
            inp = Path(tmp) / 'kernel.macho'
            inp.write_bytes(raw)
            res = subprocess.run(
                [sys.executable, str(REPO_ROOT / 'tools/patch_kernel_v2.py'), '--input', str(inp), '--dry-run'],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('_tegra_panel_set_brightness', res.stdout)
            self.assertIn('RST_DEV_L_SET', res.stdout)
            self.assertEqual(inp.read_bytes(), raw)

    def test_pwm_aarch64_encodings_and_bitmath(self) -> None:
        fn_set = 0xFFFFFFF007A306EC
        fn_boot = 0xFFFFFFF007A30BCC
        ml_io_map = 0xFFFFFFF007479868
        gcar = 0xFFFFFFF007D2F0F8

        set_words = patch_kernel_v2._build_pwm_set_brightness(fn_set, ml_io_map, gcar)
        self.assertEqual(len(set_words), 27)
        self.assertEqual(set_words[-1], patch_kernel_v2.INSN_RET)
        self.assertEqual(patch_kernel_v2._decode_adrp(fn_set + 6 * 4, set_words[6]), (20, gcar & ~0xFFF))
        self.assertEqual(((set_words[7] >> 10) & 0xFFF) * 8, gcar & 0xFFF)
        self.assertEqual(patch_kernel_v2._decode_bl(fn_set + 12 * 4, set_words[12]), ml_io_map)
        self.assertEqual(((set_words[14] >> 10) & 0xFFF) * 8, gcar & 0xFFF)
        # cbnz x8 -> fast path (idx 16: lsr w0, w19, #3); cbz x0 -> .fail (idx 23: mov w0, #-1); b -> .done (idx 24)
        cbnz_delta = (set_words[8] >> 5) & 0x7FFFF
        cbz_delta = (set_words[13] >> 5) & 0x7FFFF
        b_delta = set_words[22] & 0x03FFFFFF
        self.assertEqual(8 + cbnz_delta, 16)
        self.assertEqual(set_words[16], 0x53037E60)
        self.assertEqual(13 + cbz_delta, 23)
        self.assertEqual(set_words[23], 0x12800000)
        self.assertEqual(22 + b_delta, 24)
        self.assertEqual(set_words[24], 0xA94153F3)

        boot_words = patch_kernel_v2._build_pwm_boot_brightness(fn_boot, ml_io_map, gcar)
        self.assertEqual(len(boot_words), 26)
        self.assertEqual(boot_words[-1], patch_kernel_v2.INSN_RET)
        self.assertEqual(patch_kernel_v2._decode_adrp(fn_boot + 3 * 4, boot_words[3]), (19, gcar & ~0xFFF))
        self.assertEqual(((boot_words[4] >> 10) & 0xFFF) * 8, gcar & 0xFFF)
        self.assertEqual(patch_kernel_v2._decode_bl(fn_boot + 9 * 4, boot_words[9]), ml_io_map)
        self.assertEqual(((boot_words[11] >> 10) & 0xFFF) * 8, gcar & 0xFFF)
        # cbnz x8 -> fast path (idx 13: ldr w0, [x8]); cbz x0, tbz w0, #31 -> .fail (idx 22); b -> .done (idx 23)
        self.assertEqual(5 + ((boot_words[5] >> 5) & 0x7FFFF), 13)
        self.assertEqual(boot_words[13], 0xB9400100)
        self.assertEqual(10 + ((boot_words[10] >> 5) & 0x7FFFF), 22)
        self.assertEqual(14 + ((boot_words[14] >> 5) & 0x3FFF), 22)
        self.assertEqual(boot_words[22], 0x12800000)
        self.assertEqual(21 + (boot_words[21] & 0x03FFFFFF), 23)
        self.assertEqual(boot_words[23], 0xF9400BF3)

        # Verify PWM0 <-> TegraPanel 0..2047 scaling math.
        for level, expected_duty in ((0, 0), (64, 8), (1024, 128), (2047, 255), (3000, 255)):
            clamped = level if level <= 0x7FF else 0x7FF
            duty = clamped >> 3
            self.assertEqual(duty, expected_duty)
            csr = 0x80000000 | (duty << 16)
            self.assertEqual((csr >> 16) & 0xFF, expected_duty)

        for csr, expected_level in (
            (0x00960000, -1),
            (0x80000000, 0),
            (0x80080000, 64),
            (0x80960000, 1204),
            (0x80FF0000, 2047),
            (0x81000000, 2047),
        ):
            if not (csr & 0x80000000):
                got = -1
            else:
                d = (csr >> 16) & 0x1FF
                if d > 0xFF:
                    d = 0xFF
                got = (d << 3) | (d >> 5)
            self.assertEqual(got, expected_level)

    def test_stripped_release_fallback(self) -> None:
        header_size = 32
        seg_cmd_size = 72 + 80
        symtab_cmd_size = 24
        cmds_size = seg_cmd_size + symtab_cmd_size
        text_fileoff = 0x4000
        text_va = 0xFFFFFFF007004000

        strings = b'brightness control\0display off\0sleep in\0scanout restart\0sleep out\0display on\0'
        str_off_map = {
            'brightness_control': 0,
            'display_off': strings.index(b'display off\0'),
            'sleep_in': strings.index(b'sleep in\0'),
            'scanout_restart': strings.index(b'scanout restart\0'),
            'sleep_out': strings.index(b'sleep out\0'),
            'display_on': strings.index(b'display on\0'),
        }

        # Place __text starting after 4 KiB so strings live at text_va + 0.. and code at text_va + 0x1000.
        code_pad = 0x1000
        code_va = text_va + code_pad
        insns: list[int] = []
        fn_vas: dict[str, int] = {}

        def cur_va() -> int:
            return code_va + len(insns) * 4

        # 0. stub ml_io_map target
        fn_vas['ml_io_map'] = cur_va()
        insns.extend([0xD503237F, patch_kernel_v2.INSN_RET])

        # 1. set_brightness: sub sp, stp x29, x30, cmp w0, #0x7ff, adrp+add "brightness control", NOP pad, ret
        fn_vas['set_brightness'] = cur_va()
        insns.extend([0xD10103FF, 0xA9037BFD, patch_kernel_v2.INSN_CMP_W0_7FF])
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['brightness_control']))
        insns.extend([patch_kernel_v2.INSN_NOP] * 26)
        insns.append(patch_kernel_v2.INSN_RET)

        # 2. power_off: sub sp, stp x29, x30, adrp+add "display off", adrp+add "sleep in", ret
        fn_vas['power_off'] = cur_va()
        insns.extend([0xD100C3FF, 0xA9027BFD])
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['display_off']))
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['sleep_in']))
        insns.append(patch_kernel_v2.INSN_RET)

        # 3. power_on: sub sp, stp x29, x30, scanout restart, sleep out, brightness control, display on, ret
        fn_vas['power_on'] = cur_va()
        insns.extend([0xD10143FF, 0xA9047BFD])
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['scanout_restart']))
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['sleep_out']))
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['brightness_control']))
        insns.extend(_adrp_add_pair(cur_va(), text_va + str_off_map['display_on']))
        insns.append(patch_kernel_v2.INSN_RET)

        # 4. boot_brightness: right after power_on ret, stp x20, x19, [sp, #-0x20]!, stp x29, x30, cmn w9, #0xff, pad, ret
        fn_vas['boot_brightness'] = cur_va()
        insns.extend([0xA9BE4FF4, 0xA9017BFD, 0x3103FD3F] + [patch_kernel_v2.INSN_NOP] * 24 + [patch_kernel_v2.INSN_RET])

        # 5. displayRunning() mapping 0x54200000, 0x54300000, 0x60006000 -> gCar
        gcar_va = text_va + 0x3000 + 0xF8
        insns.extend([0xD100C3FF, 0xA9027BFD])
        insns.append(patch_kernel_v2._encode_adrp(cur_va(), gcar_va, 21))
        insns.extend([patch_kernel_v2.INSN_MOVZ_W0_5420_LSL16, patch_kernel_v2.INSN_MOVZ_W1_2000])
        insns.append(_bl_insn(cur_va(), fn_vas['ml_io_map']))
        insns.extend([patch_kernel_v2.INSN_MOVZ_W0_5430_LSL16, 0x52820001])
        insns.append(_bl_insn(cur_va(), fn_vas['ml_io_map']))
        insns.extend([0x320387E0, 0x52820001])
        insns.append(_bl_insn(cur_va(), fn_vas['ml_io_map']))
        insns.append(patch_kernel_v2._encode_str_x_uimm(0, 21, gcar_va & 0xFFF))
        insns.append(patch_kernel_v2.INSN_RET)

        # 6. stripped fanPowerOn CAR stores
        fan_idx = len(insns)
        insns.extend([
            0xD2A00049,
            _str_uimm32(9, 8, patch_kernel_v2.CAR_RST_DEV_L_SET),
            _str_uimm32(9, 8, patch_kernel_v2.CAR_CLK_ENB_L_CLR),
            _str_uimm32(10, 8, patch_kernel_v2.CAR_CLK_SOURCE_PWM),
            _str_uimm32(9, 8, patch_kernel_v2.CAR_CLK_ENB_L_SET),
            0x94000010,
            _str_uimm32(9, 8, patch_kernel_v2.CAR_RST_DEV_L_CLR),
            patch_kernel_v2.INSN_RET,
        ])

        section_bytes = strings.ljust(code_pad, b'\0') + struct.pack(f'<{len(insns)}I', *insns)
        symoff = text_fileoff + ((len(section_bytes) + 15) & ~15)
        strtab = b'\0'
        stroff = symoff
        total_size = stroff + len(strtab)
        seg_size = (total_size - text_fileoff + 0xFFF) & ~0xFFF

        buf = bytearray(total_size)
        struct.pack_into('<8I', buf, 0, MH_MAGIC_64, CPU_TYPE_ARM64, 0, MH_EXECUTE, 2, cmds_size, 0, 0)
        struct.pack_into(
            '<II16s4Q4I',
            buf,
            header_size,
            LC_SEGMENT_64,
            seg_cmd_size,
            b'__TEXT_EXEC',
            text_va,
            seg_size,
            text_fileoff,
            len(section_bytes),
            5,
            5,
            1,
            0,
        )
        struct.pack_into(
            '<16s16sQQ8I',
            buf,
            header_size + 72,
            b'__text',
            b'__TEXT_EXEC',
            text_va,
            len(section_bytes),
            text_fileoff,
            2,
            0,
            0,
            0x80000400,
            0,
            0,
            0,
        )
        struct.pack_into('<6I', buf, header_size + seg_cmd_size, LC_SYMTAB, symtab_cmd_size, symoff, 0, stroff, 1)
        buf[text_fileoff : text_fileoff + len(section_bytes)] = section_bytes

        sites = patch_kernel_v2.find_patch_sites(bytes(buf), include_pwm=True)
        by_sym = {s.symbol: s for s in sites}
        self.assertEqual(by_sym['_tegra_panel_set_brightness'].va, fn_vas['set_brightness'])
        self.assertEqual(by_sym['_tegra_panel_power_off'].va, fn_vas['power_off'])
        self.assertEqual(by_sym['_tegra_panel_power_on'].va, fn_vas['power_on'])
        self.assertEqual(by_sym['_tegra_panel_boot_brightness'].va, fn_vas['boot_brightness'])
        patched = patch_kernel_v2.apply_patches(bytes(buf), sites)
        set_off = text_fileoff + (fn_vas['set_brightness'] - text_va)
        boot_off = text_fileoff + (fn_vas['boot_brightness'] - text_va)
        expected_set = patch_kernel_v2._build_pwm_set_brightness(
            fn_vas['set_brightness'], fn_vas['ml_io_map'], gcar_va
        )
        expected_boot = patch_kernel_v2._build_pwm_boot_brightness(
            fn_vas['boot_brightness'], fn_vas['ml_io_map'], gcar_va
        )
        self.assertEqual(struct.unpack_from(f'<{len(expected_set)}I', patched, set_off), expected_set)
        self.assertEqual(struct.unpack_from(f'<{len(expected_boot)}I', patched, boot_off), expected_boot)
        fan_off = text_fileoff + code_pad + fan_idx * 4
        self.assertEqual(struct.unpack_from('<I', patched, fan_off + 4)[0], patch_kernel_v2.INSN_NOP)
        self.assertEqual(struct.unpack_from('<I', patched, fan_off + 8)[0], patch_kernel_v2.INSN_NOP)


if __name__ == '__main__':
    unittest.main()
