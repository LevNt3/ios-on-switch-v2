#!/usr/bin/env python3
"""Binary-patch an unprelinked Switch OLED kernel.macho for Switch V2 (Iowa) Stage 1 bring-up.

Runs on Linux with zero Apple toolchain dependencies against inputs/kernel/kernel.macho.
Supports both unstripped/debug Mach-Os (via LC_SYMTAB symbols) and --config=release
LTO-stripped Mach-Os (via __TEXT string ADRP+ADD xrefs and CAR PWM hardware register signatures).

Patches applied:
  1. Neutralize OLED MIPI DCS brightness/power commands in drivers/SwitchBrightness/TegraPanel.cpp:
     - _tegra_panel_set_brightness  -> mov w0, #0; ret
     - _tegra_panel_power_off       -> mov w0, #0; ret
     - _tegra_panel_power_on        -> mov w0, #0; ret
     - _tegra_panel_boot_brightness -> mov w0, #1024; ret (50% mid-scale so SwitchBacklight settles cleanly)
  2. Neutralize the shared PWM controller reset in SwitchThermal::fanPowerOn()
     (drivers/SwitchPower/SwitchThermal.cpp): on Switch V2, PWM0 drives the LCD backlight while
     PWM1 drives the fan behind the same CLK_SOURCE_PWM and RST_DEVICES_L bit 17. Asserting
     RST_DEV_L_SET (CAR +0x300) or gating CLK_ENB_L_CLR (CAR +0x324) kills the V2 LCD backlight;
     NOPing those two stores preserves Hekate's PWM0 backlight while keeping CLK_SOURCE_PWM,
     CLK_ENB_L_SET, and RST_DEV_L_CLR intact for the fan.
"""

from __future__ import annotations

import argparse
import dataclasses
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.common.macho import backed_offset, defined_external, macho, symbols  # noqa: E402

U32_LE = struct.Struct('<I')

INSN_MOV_W0_0 = 0x52800000
INSN_MOV_W0_1024 = 0x52808000
INSN_RET = 0xD65F03C0
INSN_NOP = 0xD503201F
INSN_CMP_W0_7FF = 0x711FFC1F

# CAR offsets in drivers/SwitchPower/SwitchThermal.cpp:184-190.
CAR_CLK_SOURCE_PWM = 0x110
CAR_RST_DEV_L_SET = 0x300
CAR_RST_DEV_L_CLR = 0x304
CAR_CLK_ENB_L_SET = 0x320
CAR_CLK_ENB_L_CLR = 0x324

TEGRA_PANEL_PATCHES: tuple[tuple[str, tuple[int, int]], ...] = (
    ('_tegra_panel_set_brightness', (INSN_MOV_W0_0, INSN_RET)),
    ('_tegra_panel_power_off', (INSN_MOV_W0_0, INSN_RET)),
    ('_tegra_panel_power_on', (INSN_MOV_W0_0, INSN_RET)),
    ('_tegra_panel_boot_brightness', (INSN_MOV_W0_1024, INSN_RET)),
)


@dataclasses.dataclass(frozen=True)
class PatchSite:
    symbol: str
    va: int
    fileoff: int
    old_words: tuple[int, ...]
    new_words: tuple[int, ...]
    note: str


def _exec_sections(image: dict[str, object]) -> list[dict[str, object]]:
    sections = []
    for seg in image['segments']:
        if seg['name'] not in ('__TEXT', '__TEXT_EXEC'):
            continue
        for sec in seg['sections']:
            sections.append(sec)
    if not sections:
        raise ValueError('No executable __TEXT/__TEXT_EXEC sections found in Mach-O')
    return sections


def _section_for_va(sections: list[dict[str, object]], va: int) -> dict[str, object]:
    matches = [s for s in sections if s['va'] <= va < s['va'] + s['size']]
    if len(matches) != 1:
        raise ValueError(f'Address {va:#x} does not lie in a single executable section')
    return matches[0]


def _va_of_file_offset(image: dict[str, object], offset: int) -> int | None:
    for seg in image['segments']:
        if seg['fileoff'] <= offset < seg['fileoff'] + seg['filesize']:
            return seg['va'] + (offset - seg['fileoff'])
    return None


def _decode_str_uimm_32(insn: int) -> tuple[int, int, int] | None:
    """Decode AArch64 `STR Wt, [Xn, #pimm]` (32-bit unsigned offset)."""
    if (insn & 0xFFC00000) != 0xB9000000:
        return None
    imm12 = (insn >> 10) & 0xFFF
    rn = (insn >> 5) & 0x1F
    rt = insn & 0x1F
    return rn, rt, imm12 * 4


def _find_string_xrefs(
    data: bytes,
    image: dict[str, object],
    exec_sec: dict[str, object],
    needles: dict[str, bytes],
) -> tuple[tuple[int, ...], dict[str, list[int]]]:
    """Return (insns, {name: [xref_insn_index, ...]}) for exact C-string ADRP+ADD references."""
    target_vas: dict[str, set[int]] = {}
    for name, needle in needles.items():
        vas: set[int] = set()
        at = 0
        while True:
            pos = data.find(needle, at)
            if pos < 0:
                break
            va = _va_of_file_offset(image, pos)
            if va is not None:
                vas.add(va)
            at = pos + 1
        target_vas[name] = vas

    insns = U32_LE.iter_unpack(data[exec_sec['fileoff'] : exec_sec['fileoff'] + exec_sec['size']])
    insn_tuple = tuple(w for (w,) in insns)
    te_va = exec_sec['va']
    va_to_names: dict[int, list[str]] = {}
    for name, vas in target_vas.items():
        for va in vas:
            va_to_names.setdefault(va, []).append(name)

    xrefs: dict[str, list[int]] = {name: [] for name in needles}
    for i, w in enumerate(insn_tuple):
        if (w & 0x9F000000) != 0x90000000:  # ADRP Xd, #page
            continue
        rd = w & 0x1F
        immlo = (w >> 29) & 3
        immhi = (w >> 5) & 0x7FFFF
        imm = (immhi << 2) | immlo
        if imm & (1 << 20):
            imm -= 1 << 21
        pc = te_va + 4 * i
        page = (pc & ~0xFFF) + (imm << 12)
        for j in range(i + 1, min(len(insn_tuple), i + 7)):
            w2 = insn_tuple[j]
            if (w2 & 0xFF800000) == 0x91000000 and ((w2 >> 5) & 0x1F) == rd:
                off12 = (w2 >> 10) & 0xFFF
                if (w2 >> 22) & 1:
                    off12 <<= 12
                addr = page + off12
                if addr in va_to_names:
                    for name in va_to_names[addr]:
                        xrefs[name].append(i)
    return insn_tuple, xrefs


def _is_prologue_start(insns: tuple[int, ...], idx: int) -> bool:
    if idx < 0 or idx >= len(insns):
        return False
    w = insns[idx]
    is_sub_sp = (w & 0xFF8003FF) == 0xD10003FF
    is_stp_sp_pre = (w & 0xFFC003E0) == 0xA98003E0 and ((w >> 21) & 1) == 1
    if not (is_sub_sp or is_stp_sp_pre):
        return False
    for k in range(idx, min(len(insns), idx + 6)):
        wk = insns[k]
        if (wk & 0xFFC07FFF) in (0xA9007BFD, 0xA9807BFD):  # stp x29, x30, [sp, ...]
            return True
    return False


def _is_prev_terminator(insn: int) -> bool:
    if insn in (INSN_RET, INSN_NOP, 0):
        return True
    if (insn & 0xFC000000) in (0x14000000, 0x94000000):  # b / bl (e.g. ___stack_chk_fail tail)
        return True
    if (insn & 0xFFE0001F) == 0xD4200000:  # brk
        return True
    return False


def _find_function_start(insns: tuple[int, ...], xref_idx: int) -> int:
    start = max(0, xref_idx - 256)
    for idx in range(xref_idx, start - 1, -1):
        if _is_prologue_start(insns, idx):
            if idx == 0 or _is_prev_terminator(insns[idx - 1]):
                return idx
    raise ValueError(f'Could not find AArch64 prologue before instruction index {xref_idx}')


def _find_tegra_panel_sites_by_symbols(
    data: bytes,
    image: dict[str, object],
    ext_by_name: dict[str, list],
    sorted_vas: list[int],
    exec_secs: list[dict[str, object]],
) -> list[PatchSite]:
    sites: list[PatchSite] = []
    for sym_name, new_words in TEGRA_PANEL_PATCHES:
        matches = ext_by_name.get(sym_name, [])
        if len(matches) != 1:
            raise ValueError(f'Expected 1 defined external symbol {sym_name}, found {len(matches)}')
        sym = matches[0]
        sec = _section_for_va(exec_secs, sym.value)
        next_vas = [va for va in sorted_vas if va > sym.value]
        limit_va = min(sec['va'] + sec['size'], next_vas[0] if next_vas else sec['va'] + sec['size'])
        need_bytes = len(new_words) * 4
        if limit_va - sym.value < need_bytes:
            raise ValueError(f'{sym_name} ({sym.value:#x}) is smaller than {need_bytes} bytes')
        fileoff = backed_offset(image['segments'], sym.value, need_bytes, len(data))
        old_words = tuple(U32_LE.unpack_from(data, fileoff + 4 * i)[0] for i in range(len(new_words)))
        sites.append(PatchSite(sym_name, sym.value, fileoff, old_words, new_words, 'neutralize OLED DCS panel call'))
    return sites


def _find_tegra_panel_sites_stripped(
    data: bytes,
    image: dict[str, object],
    exec_secs: list[dict[str, object]],
) -> list[PatchSite]:
    # Under --config=release LTO + strip -x, TegraPanel's C symbols are stripped, but its
    # string literals in __TEXT and unique AArch64 guards remain intact in __TEXT_EXEC.
    text_sec = max((s for s in exec_secs if s['name'] == '__text'), key=lambda s: s['size'])
    needles = {
        'brightness_control': b'brightness control\0',
        'display_off': b'display off\0',
        'sleep_in': b'sleep in\0',
        'scanout_restart': b'scanout restart\0',
        'sleep_out': b'sleep out\0',
        'display_on': b'display on\0',
    }
    insns, xrefs = _find_string_xrefs(data, image, text_sec, needles)
    fn_for = {k: {_find_function_start(insns, idx) for idx in idxs} for k, idxs in xrefs.items()}

    off_fns = fn_for['display_off'] & fn_for['sleep_in']
    on_fns = fn_for['scanout_restart'] & fn_for['sleep_out'] & fn_for['display_on']
    if len(off_fns) != 1:
        raise ValueError(f'Expected 1 TegraPanel power_off candidate, found {sorted(off_fns)}')
    if len(on_fns) != 1:
        raise ValueError(f'Expected 1 TegraPanel power_on candidate, found {sorted(on_fns)}')
    power_off_idx = next(iter(off_fns))
    power_on_idx = next(iter(on_fns))

    set_candidates = [
        idx
        for idx in (fn_for['brightness_control'] - on_fns)
        if INSN_CMP_W0_7FF in insns[idx : min(len(insns), idx + 24)]
    ]
    if len(set_candidates) != 1:
        raise ValueError(f'Expected 1 TegraPanel set_brightness candidate, found {set_candidates}')
    set_bright_idx = set_candidates[0]

    # tegra_panel_boot_brightness() is emitted right after tegra_panel_power_on() and clamps via cmn w?, #0xff.
    boot_candidates = []
    ret_idx = None
    for idx in range(power_on_idx + 1, min(len(insns), power_on_idx + 256)):
        if insns[idx] == INSN_RET:
            ret_idx = idx
            break
    if ret_idx is not None:
        for idx in range(ret_idx + 1, min(len(insns), ret_idx + 64)):
            if _is_prologue_start(insns, idx):
                window = insns[idx : min(len(insns), idx + 48)]
                if any((w & 0xFFFFFC1F) == 0x3103FC1F for w in window):  # cmn w?, #0xff
                    boot_candidates.append(idx)
                break
    if len(boot_candidates) != 1:
        raise ValueError(f'Expected 1 TegraPanel boot_brightness candidate, found {boot_candidates}')
    boot_bright_idx = boot_candidates[0]

    resolved = {
        '_tegra_panel_set_brightness': set_bright_idx,
        '_tegra_panel_power_off': power_off_idx,
        '_tegra_panel_power_on': power_on_idx,
        '_tegra_panel_boot_brightness': boot_bright_idx,
    }
    if len(set(resolved.values())) != 4:
        raise ValueError(f'Resolved TegraPanel functions collided: {resolved}')

    sites: list[PatchSite] = []
    for sym_name, new_words in TEGRA_PANEL_PATCHES:
        idx = resolved[sym_name]
        va = text_sec['va'] + idx * 4
        need_bytes = len(new_words) * 4
        fileoff = backed_offset(image['segments'], va, need_bytes, len(data))
        old_words = tuple(U32_LE.unpack_from(data, fileoff + 4 * i)[0] for i in range(len(new_words)))
        sites.append(
            PatchSite(sym_name, va, fileoff, old_words, new_words, 'neutralize OLED DCS panel call (xref)')
        )
    return sites


def _scan_pwm_reset_in_range(
    data: bytes,
    image: dict[str, object],
    sym_name: str,
    start_va: int,
    byte_len: int,
) -> list[PatchSite]:
    byte_len &= ~3
    if byte_len < 20:
        return []
    base_off = backed_offset(image['segments'], start_va, byte_len, len(data))
    insns = tuple(w for (w,) in U32_LE.iter_unpack(data[base_off : base_off + byte_len]))

    # Match the CAR init block in SwitchThermal::fanPowerOn() (drivers/SwitchPower/SwitchThermal.cpp:530-537):
    #   STR Wt, [Xn, #0x300]  (RST_DEV_L_SET)
    #   STR Wt, [Xn, #0x324]  (CLK_ENB_L_CLR)
    # followed within a short window on the same CAR base Xn by #0x110 (CLK_SOURCE_PWM),
    # #0x320 (CLK_ENB_L_SET, same Wt), and #0x304 (RST_DEV_L_CLR, same Wt).
    window = 24
    found: list[PatchSite] = []
    seen_offsets: set[int] = set()
    for i, insn in enumerate(insns):
        rst_set = _decode_str_uimm_32(insn)
        if not rst_set or rst_set[2] != CAR_RST_DEV_L_SET:
            continue
        car_reg, bit_reg, _ = rst_set
        clk_clr_idx = None
        saw_source = False
        saw_clk_set = False
        saw_rst_clr = False
        for j in range(i + 1, min(len(insns), i + 1 + window)):
            decoded = _decode_str_uimm_32(insns[j])
            if not decoded:
                continue
            rn, rt, off = decoded
            if rn != car_reg:
                continue
            if off == CAR_CLK_ENB_L_CLR and rt == bit_reg and clk_clr_idx is None:
                clk_clr_idx = j
            elif off == CAR_CLK_SOURCE_PWM and clk_clr_idx is not None:
                saw_source = True
            elif off == CAR_CLK_ENB_L_SET and rt == bit_reg and clk_clr_idx is not None:
                saw_clk_set = True
            elif off == CAR_RST_DEV_L_CLR and rt == bit_reg and saw_source and saw_clk_set:
                saw_rst_clr = True
                break
        if clk_clr_idx is None or not saw_rst_clr:
            continue
        for idx, reg_name in ((i, 'RST_DEV_L_SET'), (clk_clr_idx, 'CLK_ENB_L_CLR')):
            off = base_off + 4 * idx
            if off in seen_offsets:
                continue
            seen_offsets.add(off)
            found.append(
                PatchSite(
                    sym_name,
                    start_va + 4 * idx,
                    off,
                    (insns[idx],),
                    (INSN_NOP,),
                    f'skip CAR {reg_name} on shared PWM controller',
                )
            )
    return found


def _find_thermal_pwm_sites(
    data: bytes,
    image: dict[str, object],
    ext_by_name: dict[str, list],
    sorted_vas: list[int],
    exec_secs: list[dict[str, object]],
) -> list[PatchSite]:
    fan_syms = ext_by_name.get('__ZN13SwitchThermal10fanPowerOnEv', [])
    if len(fan_syms) == 1:
        candidates = fan_syms
        strict_single = True
    elif not fan_syms:
        candidates = [
            sym for name, syms in ext_by_name.items() if name.startswith('__ZN13SwitchThermal') for sym in syms
        ]
        strict_single = False
    else:
        raise ValueError(f'Expected at most 1 __ZN13SwitchThermal10fanPowerOnEv symbol, found {len(fan_syms)}')

    if candidates:
        all_hits: list[PatchSite] = []
        for sym in candidates:
            sec = _section_for_va(exec_secs, sym.value)
            next_vas = [va for va in sorted_vas if va > sym.value]
            end_va = min(sec['va'] + sec['size'], next_vas[0] if next_vas else sec['va'] + sec['size'])
            all_hits.extend(_scan_pwm_reset_in_range(data, image, sym.name, sym.value, min(end_va - sym.value, 4096)))
        expected_min = 2
        if len(all_hits) < expected_min or (strict_single and len(all_hits) != expected_min):
            raise ValueError(
                f'Expected CAR PWM reset+clock-clear sequence in SwitchThermal, matched {len(all_hits)} store(s)'
            )
        return all_hits

    # Stripped release kernel: scan entire __TEXT_EXEC __text section for the unique 5-store CAR PWM block.
    text_sec = max((s for s in exec_secs if s['name'] == '__text'), key=lambda s: s['size'])
    hits = _scan_pwm_reset_in_range(
        data,
        image,
        'SwitchThermal::fanPowerOn (stripped)',
        text_sec['va'],
        text_sec['size'],
    )
    if len(hits) != 2:
        raise ValueError(
            f'Expected 1 unique CAR PWM reset+clock-clear pair (2 stores) in __TEXT_EXEC, matched {len(hits)}'
        )
    return hits


def find_patch_sites(data: bytes, include_pwm: bool = True) -> list[PatchSite]:
    image = macho(data, subtypes=(0, None))
    exec_secs = _exec_sections(image)
    ext_syms = symbols(data, image, defined_external)
    ext_by_name: dict[str, list] = {}
    exec_vas: set[int] = set()
    for sym in ext_syms:
        ext_by_name.setdefault(sym.name, []).append(sym)
        if any(s['va'] <= sym.value < s['va'] + s['size'] for s in exec_secs):
            exec_vas.add(sym.value)
    sorted_vas = sorted(exec_vas)

    if any(name in ext_by_name for name, _ in TEGRA_PANEL_PATCHES):
        sites = _find_tegra_panel_sites_by_symbols(data, image, ext_by_name, sorted_vas, exec_secs)
    else:
        sites = _find_tegra_panel_sites_stripped(data, image, exec_secs)

    if include_pwm:
        sites.extend(_find_thermal_pwm_sites(data, image, ext_by_name, sorted_vas, exec_secs))
    return sites


def apply_patches(data: bytes, sites: list[PatchSite]) -> bytes:
    buf = bytearray(data)
    for site in sites:
        for i, word in enumerate(site.new_words):
            U32_LE.pack_into(buf, site.fileoff + 4 * i, word)
    return bytes(buf)


def format_words(words: tuple[int, ...]) -> str:
    return ' '.join(f'{w:08x}' for w in words)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--input', required=True, type=Path, help='unprelinked inputs/kernel/kernel.macho')
    parser.add_argument('--output', type=Path, help='output path for patched kernel.macho')
    parser.add_argument('--in-place', action='store_true', help='allow writing directly to --input')
    parser.add_argument('--dry-run', action='store_true', help='print patch sites without writing an output file')
    parser.add_argument(
        '--skip-pwm-patch',
        action='store_true',
        help='skip NOPing CAR RST_DEV_L_SET/CLK_ENB_L_CLR in SwitchThermal::fanPowerOn()',
    )
    args = parser.parse_args()

    if not args.dry_run and not args.output:
        parser.error('--output is required unless --dry-run is set')
    if args.output and args.output.resolve() == args.input.resolve() and not args.in_place:
        parser.error('refusing to overwrite --input without --in-place')

    data = args.input.read_bytes()
    sites = find_patch_sites(data, include_pwm=not args.skip_pwm_patch)
    for site in sites:
        print(
            f'{site.symbol} @ va={site.va:#x} off={site.fileoff:#x}: '
            f'{format_words(site.old_words)} -> {format_words(site.new_words)} ({site.note})'
        )
    if args.dry_run:
        return
    patched = apply_patches(data, sites)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(patched)
    print(f'wrote {args.output} ({len(patched)} bytes, {len(sites)} patch sites)')


if __name__ == '__main__':
    main()
