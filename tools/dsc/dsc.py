"""Fast local dyld_shared_cache / ObjC inspector CLI (<100 ms queries, read-only on mounted cryptex DMGs).

bazel run //tools/dsc -- find <pattern> [--image <name>] [--build 24B119]
bazel run //tools/dsc -- dis <symbol|0xVA> [--count 80] [--build 24B119]
bazel run //tools/dsc -- class <ClassName> [--image <name>] [--build 24B119]
bazel run //tools/dsc -- xrefs <0xVA|symbol|selector> --image <name> [--build 24B119]
"""

from __future__ import annotations

import argparse
import gzip
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

from tools.dsc import cache
from tools.perf import symbols

CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 0x00000002
MH_OBJECT = 1
S_ATTR_PURE_INSTRUCTIONS = 0x80000400

DIS_LINE = re.compile(r'^\s*([0-9a-fA-F]+):\s+(.*)$')
ADRP_RE = re.compile(r'\badrp\s+(x\d+),\s*(?:0x)?(-?[0-9a-fA-F]+)')
ADD_IMM_RE = re.compile(r'\badd\s+(x\d+),\s*(x\d+),\s*#(0x[0-9a-fA-F]+|\d+)')
LDR_IMM_RE = re.compile(r'\bldr\s+(x\d+),\s*\[(x\d+)(?:,\s*#(0x[0-9a-fA-F]+|\d+))?\]')
BRANCH_RE = re.compile(r'\b(?:bl|b|b\.\w+|cbz|cbnz|tbz|tbnz)\b.*?\b0x([0-9a-fA-F]+)\b')


def _build_synthetic_macho(va: int, code: bytes) -> bytes:
    """Wrap raw arm64e instructions in a minimal Mach-O object placed at `va` for instant llvm-objdump/objdump."""
    hdr_size = 32
    seg_cmd_size = 72 + 80
    code_off = hdr_size + seg_cmd_size
    mach_hdr = struct.pack(
        '<IIIIIIII', cache.MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E, MH_OBJECT, 1, seg_cmd_size, 0, 0
    )
    seg_cmd = struct.pack(
        '<II16sQQQQIIII',
        cache.LC_SEGMENT_64,
        seg_cmd_size,
        b'__TEXT',
        va,
        len(code),
        code_off,
        len(code),
        5,
        5,
        1,
        0,
    )
    sect = struct.pack(
        '<16s16sQQIIIIIIII',
        b'__text',
        b'__TEXT',
        va,
        len(code),
        code_off,
        2,
        0,
        0,
        S_ATTR_PURE_INSTRUCTIONS,
        0,
        0,
        0,
    )
    return mach_hdr + seg_cmd + sect + code


def _find_objdump() -> list[str]:
    done = subprocess.run(['xcrun', '-f', 'llvm-objdump'], capture_output=True, text=True, check=False)
    if done.returncode == 0 and done.stdout.strip():
        return [done.stdout.strip(), '-d', '--arch-name=arm64', '--no-show-raw-insn', '--no-leading-headers']
    if obj := shutil.which('objdump'):
        return [obj, '-d', '--macho', '--no-show-raw-insn', '--no-leading-headers']
    raise SystemExit('neither llvm-objdump nor objdump found')


def _iter_symbol_rows(syms: symbols.Symbols) -> Iterator[tuple[int, str, str]]:
    if syms.dsc_functions and syms.dsc_functions.is_file():
        with gzip.open(syms.dsc_functions, 'rt', errors='replace') as f:
            for line in f:
                if line.startswith('S\t'):
                    parts = line.rstrip('\n').split('\t')
                    if len(parts) >= 4:
                        yield int(parts[1], 16), parts[2].rsplit('/', 1)[-1], parts[3]
        return
    for s in syms.dsc.syms:
        yield s.addr, s.image, s.name


def find_symbols(
    syms: symbols.Symbols,
    pattern: str,
    *,
    image_filter: str = '',
    limit: int = 40,
) -> list[tuple[int, str, str]]:
    """Search dsc-functions.tsv.gz (or dsc.tsv) for matching code symbols; returns [(va, image, name)]."""
    rx = re.compile(pattern, re.IGNORECASE)
    img_low = image_filter.lower()
    hits: list[tuple[int, str, str]] = []
    for va, img, name in _iter_symbol_rows(syms):
        if img_low and img_low not in img.lower():
            continue
        if rx.search(name):
            hits.append((va, img, name))
            if len(hits) >= limit:
                break
    return hits


def resolve_va(target: str, syms: symbols.Symbols, image_filter: str = '') -> tuple[int, str]:
    s = target.strip()
    if re.fullmatch(r'(?:0x)?[0-9a-fA-F]{8,16}', s):
        va = int(s, 16)
        return va, syms.dsc_addr(va)
    hits = find_symbols(syms, f'^{re.escape(s)}$', image_filter=image_filter, limit=5) or find_symbols(
        syms, re.escape(s), image_filter=image_filter, limit=5
    )
    if not hits:
        raise SystemExit(f'symbol not found: {target}')
    va, img, name = hits[0]
    return va, f'{img} {name}'


def _annotate_ptr(dsc: cache.DscCache, syms: symbols.Symbols, target_va: int, *, deref: bool) -> str:
    if deref and (raw := dsc.read_u64(target_va)) and (ptr := dsc.decode_ptr(raw)):
        if cname := dsc.class_name_at(ptr):
            return f'classref {cname}'
        s = dsc.read_cstr(ptr, 96)
        if s and len(s) >= 2 and s.isprintable():
            return f'"{s}"'
        sym = syms.dsc_addr(ptr)
        if not sym.startswith('dsc 0x'):
            return sym
    s = dsc.read_cstr(target_va, 96)
    if s and len(s) >= 2 and s.isprintable():
        return f'"{s}"'
    sym = syms.dsc_addr(target_va)
    return '' if sym.startswith('dsc 0x') else sym


def _annotate_insn(
    dsc: cache.DscCache,
    syms: symbols.Symbols,
    pc: int,
    insn: str,
    pages: dict[str, int],
) -> str:
    note = ''
    if am := ADRP_RE.search(insn):
        reg, imm_s = am.group(1), am.group(2)
        is_hex = imm_s.startswith(('0x', '-0x')) or any(c in 'abcdefABCDEF' for c in imm_s)
        val = int(imm_s, 16) if is_hex else int(imm_s, 0)
        pages[reg] = val if val >= dsc.base_va else ((pc & ~0xFFF) + (val << 12))
    elif bm := BRANCH_RE.search(insn):
        tgt = int(bm.group(1), 16)
        if stub_sel := dsc.decode_objc_stub(tgt):
            note = f'objc_msgSend({stub_sel!r})'
        elif stub_tgt := dsc.decode_branch_stub(tgt):
            note = f'stub -> {syms.dsc_addr(stub_tgt)}'
        else:
            sym = syms.dsc_addr(tgt)
            note = '' if sym.startswith('dsc 0x') else sym
    elif (addm := ADD_IMM_RE.search(insn)) and addm.group(2) in pages:
        rd, rn, imm_s = addm.group(1), addm.group(2), addm.group(3)
        tgt = pages[rn] + int(imm_s, 0)
        if rd != rn:
            pages.pop(rd, None)
        note = _annotate_ptr(dsc, syms, tgt, deref=False) or _annotate_ptr(dsc, syms, tgt, deref=True)
    elif (ldrm := LDR_IMM_RE.search(insn)) and ldrm.group(2) in pages:
        rd, rn, imm_s = ldrm.group(1), ldrm.group(2), ldrm.group(3)
        tgt = pages[rn] + (int(imm_s, 0) if imm_s else 0)
        if rd != rn:
            pages.pop(rd, None)
        note = _annotate_ptr(dsc, syms, tgt, deref=True)
    return note


def disassemble(dsc: cache.DscCache, syms: symbols.Symbols, va: int, count: int = 80) -> list[str]:
    """Disassemble `count` instructions at `va` and annotate branch targets, ObjC stubs, strings, and classrefs."""
    code = dsc.read(va, count * 4)
    if not code:
        raise SystemExit(f'address 0x{va:x} is not mapped in {dsc.primary}')
    objdump = _find_objdump()
    with tempfile.NamedTemporaryFile(suffix='.o') as tmp:
        tmp.write(_build_synthetic_macho(va, code))
        tmp.flush()
        done = subprocess.run([*objdump, tmp.name], capture_output=True, text=True, check=False)
    if done.returncode != 0:
        raise SystemExit(f'disassembler failed: {done.stderr.strip()}')

    pages: dict[str, int] = {}
    out: list[str] = []
    for raw_line in done.stdout.splitlines():
        if m := DIS_LINE.match(raw_line):
            pc, insn = int(m.group(1), 16), m.group(2).strip()
            note = _annotate_insn(dsc, syms, pc, insn, pages)
            out.append(f'0x{pc:x}:  {insn}' + (f'   ; {note}' if note else ''))
    return out


def _collect_selector_targets(dsc: cache.DscCache, secs: list[cache.Section], selector: str) -> set[int]:
    out: set[int] = set()
    for s in secs:
        if s.section == '__objc_stubs' and s.size:
            out.update(va for va in range(s.addr, s.addr + s.size, 32) if dsc.decode_objc_stub(va) == selector)
        elif s.section == '__objc_selrefs' and s.size and (raw := dsc.read(s.addr, s.size)):
            out.update(
                s.addr + idx * 8
                for idx, (p,) in enumerate(struct.iter_unpack('<Q', raw))
                if dsc.read_cstr(dsc.decode_ptr(p)) == selector
            )
    return out


def _match_data_ref(word: int, pages: dict[int, int], target_vas: set[int]) -> str:
    rn = (word >> 5) & 0x1F
    if rn not in pages:
        return ''
    if (word & 0xFFC00000) == 0x91000000:
        off = ((word >> 10) & 0xFFF) << (12 if (word >> 22) & 1 else 0)
        tgt = pages[rn] + off
        return f'adrp+add 0x{tgt:x}' if tgt in target_vas else ''
    if (word & 0xFFC00000) == 0xF9400000:
        tgt = pages[rn] + (((word >> 10) & 0xFFF) << 3)
        return f'adrp+ldr 0x{tgt:x}' if tgt in target_vas else ''
    return ''


@dataclass(frozen=True)
class XrefQuery:
    target_va: int = 0
    selector: str = ''
    limit: int = 60


def _match_branch(
    dsc: cache.DscCache,
    pc: int,
    word: int,
    target_vas: set[int],
    stub_state: tuple[str, dict[int, bool]],
) -> str:
    selector, stub_cache = stub_state
    imm26 = word & 0x03FFFFFF
    tgt = pc + ((imm26 - (1 << 26) if imm26 & (1 << 25) else imm26) << 2)
    matched = tgt in target_vas
    if not matched and selector:
        if tgt not in stub_cache:
            stub_cache[tgt] = dsc.decode_objc_stub(tgt) == selector
        matched = stub_cache[tgt]
    return f'{"bl" if (word >> 26) == 0x25 else "b"} 0x{tgt:x}' if matched else ''


def _scan_text_section(
    dsc: cache.DscCache,
    syms: symbols.Symbols,
    sec: cache.Section,
    target_vas: set[int],
    query: XrefQuery,
) -> list[tuple[int, str, str]]:
    if not (raw := dsc.read(sec.addr, sec.size)):
        return []
    target_pages = {v & ~0xFFF for v in target_vas}
    stub_state: tuple[str, dict[int, bool]] = (query.selector, {})
    pages: dict[int, int] = {}
    hits: list[tuple[int, str, str]] = []
    pc = sec.addr
    for (word,) in struct.iter_unpack('<I', raw):
        if (word >> 26) in (0x05, 0x25):
            if kind := _match_branch(dsc, pc, word, target_vas, stub_state):
                hits.append((pc, syms.dsc_addr(pc), kind))
        elif target_pages and (word & 0x9F000000) == 0x90000000:
            rd, page = word & 0x1F, cache._adrp_page(pc, word)
            if page in target_pages:
                pages[rd] = page
            else:
                pages.pop(rd, None)
        elif pages and (kind := _match_data_ref(word, pages, target_vas)):
            hits.append((pc, syms.dsc_addr(pc), kind))
        if len(hits) >= query.limit:
            break
        pc += 4
    return hits


def scan_xrefs(
    dsc: cache.DscCache,
    syms: symbols.Symbols,
    image_name: str,
    *,
    query: XrefQuery | None = None,
) -> list[tuple[int, str, str]]:
    """Scan an image's __TEXT.__text for direct branch/adrp references to a VA or ObjC stubs of a selector."""
    q = query or XrefQuery()
    found_img = dsc.find_image(image_name)
    if not found_img:
        raise SystemExit(f'image not found in DSC: {image_name}')
    secs = dsc.sections(found_img[1])
    text_secs = [s for s in secs if s.segment == '__TEXT' and s.section == '__text' and s.size]
    if not text_secs:
        raise SystemExit(f'no __TEXT.__text found in {image_name}')
    target_vas = ({q.target_va} if q.target_va else set()) | (
        _collect_selector_targets(dsc, secs, q.selector) if q.selector else set()
    )
    if not target_vas and not q.selector:
        return []
    hits: list[tuple[int, str, str]] = []
    for sec in text_secs:
        rem = XrefQuery(q.target_va, q.selector, q.limit - len(hits))
        hits.extend(_scan_text_section(dsc, syms, sec, target_vas, rem))
        if len(hits) >= q.limit:
            break
    return hits


def format_class(path: str, info: cache.ClassInfo) -> str:
    sup = f' : {info.super_name}' if info.super_name else ''
    out = [f'{info.name}{sup} @ 0x{info.va:x} (instance_size=0x{info.instance_size:x}, {path})']
    if info.ivars:
        out.append(f'  ivars ({len(info.ivars)}):')
        out.extend(f'    +0x{iv.offset:03x}  {iv.name}  ({iv.type_enc}, size {iv.size})' for iv in info.ivars)
    if info.class_methods:
        out.append(f'  class methods ({len(info.class_methods)}):')
        out.extend(f'    0x{m.imp:x}  +{m.name}' for m in info.class_methods)
    if info.methods:
        out.append(f'  instance methods ({len(info.methods)}):')
        out.extend(f'    0x{m.imp:x}  -{m.name}' for m in info.methods)
    return '\n'.join(out) + '\n'


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--dsc', help='path to dyld_shared_cache_arm64e (default: auto-discover under /Volumes)')
    parser.add_argument('--build', default='', help='IPSW build ID (e.g. 24B119) for symbol tables')
    parser.add_argument('--symbols', help='symbol directory override')
    sub = parser.add_subparsers(dest='command', required=True)

    p_find = sub.add_parser('find', help='search DSC function symbols by regex')
    p_find.add_argument('pattern')
    p_find.add_argument('--image', default='')
    p_find.add_argument('--limit', type=int, default=40)

    p_dis = sub.add_parser('dis', help='disassemble a symbol or unslid VA with annotations')
    p_dis.add_argument('target', help='symbol name/substring or 0xVA')
    p_dis.add_argument('--count', type=int, default=80)
    p_dis.add_argument('--image', default='')

    p_cls = sub.add_parser('class', help='inspect an ObjC class: superclass, ivars, methods, and IMP VAs')
    p_cls.add_argument('name')
    p_cls.add_argument('--image', default='')

    p_xr = sub.add_parser('xrefs', help='find callers/references to a VA, symbol, or ObjC selector inside an image')
    p_xr.add_argument('target', help='0xVA, symbol name, or ObjC selector (with --selector)')
    p_xr.add_argument('--image', required=True, help='image name to scan (e.g. SpringBoard, UIKitCore, QuartzCore)')
    p_xr.add_argument('--selector', action='store_true', help='treat target as an ObjC selector name')
    p_xr.add_argument('--limit', type=int, default=60)
    return parser


def _dispatch_dsc(args: argparse.Namespace, dsc: cache.DscCache, syms: symbols.Symbols) -> int:
    if args.command == 'dis':
        va, label = resolve_va(args.target, syms, args.image)
        print(f'# {label} @ 0x{va:x}')
        for line in disassemble(dsc, syms, va, count=args.count):
            print(line)
        return 0
    if args.command == 'class':
        found = dsc.find_class(args.name, args.image)
        if not found:
            print(f'class not found: {args.name}', file=sys.stderr)
            return 1
        sys.stdout.write(format_class(*found))
        return 0
    query = (
        XrefQuery(selector=args.target, limit=args.limit)
        if args.selector
        else XrefQuery(target_va=resolve_va(args.target, syms)[0], limit=args.limit)
    )
    hits = scan_xrefs(dsc, syms, args.image, query=query)
    for pc, sym, kind in hits:
        print(f'0x{pc:x}  {sym}  [{kind}]')
    return 0 if hits else 1


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    dsc_path: Path | None = Path(args.dsc) if args.dsc else None
    build = args.build
    if args.command != 'find' or not build:
        try:
            auto_path, auto_build = cache.discover_dsc(build)
            dsc_path = dsc_path or auto_path
            build = build or auto_build
        except FileNotFoundError:
            if args.command != 'find':
                raise
    syms = symbols.load(None, None, args.symbols, build)
    if args.command == 'find':
        hits = find_symbols(syms, args.pattern, image_filter=args.image, limit=args.limit)
        for va, img, name in hits:
            print(f'0x{va:x}  {img}  {name}')
        return 0 if hits else 1
    assert dsc_path is not None
    dsc = cache.DscCache(dsc_path)
    try:
        return _dispatch_dsc(args, dsc, syms)
    finally:
        dsc.close()


if __name__ == '__main__':
    raise SystemExit(main())
