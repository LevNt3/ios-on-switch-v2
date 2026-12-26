#!/usr/bin/env python3
"""Convert SwitchKprof user-space DSC samples into an a64plan2 --bolt-profile.

Reads SwitchKprof user lines from macOS .logarchive bundles or plain syslog text files,
deduplicates overlapping captures by (timestamp, message), optionally remaps samples that
landed in already-cloned BOLT/a64opt functions back to their original DSC function VAs
using the matching .a64xplan clonemap table, and emits exact node weights (`0x<va> <wt>`)
plus 64-byte DSC PC buckets (`B 0x<va> <wt>`) for a64plan2 to match against LC_FUNCTION_STARTS.
"""

from __future__ import annotations

import argparse
import bisect
import re
import struct
import subprocess
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
from typing import NamedTuple

PLAN_MAGIC = b'A64XPLN1'
PLAN_HEADER = struct.Struct('<8s16sIIQQQQ')
PLAN_PAGE = struct.Struct('<QII')
PLAN_WORD = struct.Struct('<HHI')
CLONEMAP_MAGIC = 0x504D4341  # 'ACMP'
CLONEMAP_HDR = struct.Struct('<IIQQ')
CLONEMAP_SHIFT = 2
BUCKET_BYTES = 64

SYSLOG_PREFIX = re.compile(
    r'^(?P<ts>\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d+[+-]\d{4})\s+.*?(?P<msg>SwitchKprof user \d+/\d+:.*)$'
)
PROC_HEADER = re.compile(r'SwitchKprof user \d+/\d+:\s*(?P<proc>[^\[\s]+)\[\d+\]\s+\d+')
DSC_BUCKET = re.compile(r'\bdsc\s+([0-9a-fA-F]+)\s+(\d+)')


class ClonemapEntry(NamedTuple):
    clone_lo: int
    clone_hi: int
    orig_va: int
    orig_len: int


class ImageRange(NamedTuple):
    lo: int
    hi: int
    name: str


@dataclass
class ProfileResult:
    nodes: Counter[int] = field(default_factory=Counter)
    buckets: Counter[int] = field(default_factory=Counter)
    lines_seen: int = 0
    lines_deduped: int = 0
    total_samples: int = 0
    remapped_samples: int = 0
    direct_samples: int = 0
    dropped_gap_samples: int = 0
    dropped_min_weight: int = 0
    proc_samples: Counter[str] = field(default_factory=Counter)


def _plan_read_word(data: bytes, npages: int, pages_off: int, words_off: int, target_va: int) -> tuple[int, int] | None:
    page_va = target_va & ~4095
    lo, hi = 0, npages
    while lo < hi:
        mid = (lo + hi) // 2
        mva = struct.unpack_from('<Q', data, pages_off + mid * PLAN_PAGE.size)[0]
        if mva < page_va:
            lo = mid + 1
        else:
            hi = mid
    if lo >= npages:
        return None
    pva, first, count = PLAN_PAGE.unpack_from(data, pages_off + lo * PLAN_PAGE.size)
    if pva != page_va:
        return None
    target_idx = (target_va & 4095) // 4
    wlo, whi = 0, count
    base = words_off + first * PLAN_WORD.size
    while wlo < whi:
        wm = (wlo + whi) // 2
        wi = struct.unpack_from('<H', data, base + wm * PLAN_WORD.size)[0]
        if wi < target_idx:
            wlo = wm + 1
        else:
            whi = wm
    if wlo >= count:
        return None
    wi, _, word = PLAN_WORD.unpack_from(data, base + wlo * PLAN_WORD.size)
    if wi != target_idx:
        return None
    return first + wlo, word


def _find_clonemap_header(data: bytes, npages: int, pages_off: int, words_off: int) -> tuple[int, int, int] | None:
    for pi in range(npages):
        pva, first, count = PLAN_PAGE.unpack_from(data, pages_off + pi * PLAN_PAGE.size)
        base = words_off + first * PLAN_WORD.size
        for j in range(count):
            idx, _, w = PLAN_WORD.unpack_from(data, base + j * PLAN_WORD.size)
            if w != CLONEMAP_MAGIC:
                continue
            va = pva + idx * 4
            hdr_words = [
                got[1]
                for k in range(6)
                if (got := _plan_read_word(data, npages, pages_off, words_off, va + 4 * k)) is not None
            ]
            if len(hdr_words) != 6:
                continue
            m2, cnt, dsc_base, hdr_va = CLONEMAP_HDR.unpack(struct.pack('<6I', *hdr_words))
            if m2 == CLONEMAP_MAGIC and hdr_va == va and 0 < cnt < 1_000_000 and (dsc_base & 0xFFF) == 0:
                return first + j, cnt, dsc_base
    return None


def load_plan_clonemap(plan_path: Path) -> list[ClonemapEntry]:
    data = plan_path.read_bytes()
    if len(data) < PLAN_HEADER.size:
        raise ValueError(f'{plan_path}: truncated plan header')
    magic, _, _, npages, _, pages_off, words_off, total_size = PLAN_HEADER.unpack_from(data, 0)
    if magic != PLAN_MAGIC:
        raise ValueError(f'{plan_path}: unexpected plan magic {magic!r}')
    if total_size > len(data):
        raise ValueError(f'{plan_path}: truncated plan payload ({len(data)} < {total_size})')
    nwords = (len(data) - words_off) // PLAN_WORD.size

    found = _find_clonemap_header(data, npages, pages_off, words_off)
    if found is None:
        return []

    start_word_idx, count, dsc_base = found
    if start_word_idx + 6 + count * 4 > nwords:
        raise ValueError(f'{plan_path}: clonemap extends past plan words')

    entries: list[ClonemapEntry] = []
    for i in range(count):
        wi = start_word_idx + 6 + i * 4
        c_off = struct.unpack_from('<I', data, words_off + (wi + 0) * PLAN_WORD.size + 4)[0]
        c_len = struct.unpack_from('<I', data, words_off + (wi + 1) * PLAN_WORD.size + 4)[0]
        o_off = struct.unpack_from('<I', data, words_off + (wi + 2) * PLAN_WORD.size + 4)[0]
        o_len = struct.unpack_from('<I', data, words_off + (wi + 3) * PLAN_WORD.size + 4)[0]
        if c_len == 0 or o_len == 0:
            continue
        c_va = dsc_base + (c_off << CLONEMAP_SHIFT)
        o_va = dsc_base + (o_off << CLONEMAP_SHIFT)
        entries.append(ClonemapEntry(c_va, c_va + c_len * 4, o_va, o_len * 4))
    entries.sort(key=lambda e: e.clone_lo)
    return entries


def load_dsc_image_ranges(dsc_tsv: Path) -> list[ImageRange]:
    ranges: list[ImageRange] = []
    with dsc_tsv.open('r', errors='replace') as f:
        for line in f:
            if not line.startswith('I\t'):
                continue
            parts = line.rstrip('\n').split('\t')
            if len(parts) < 4:
                continue
            lo = int(parts[1], 16)
            hi = int(parts[2], 16)
            if hi > lo:
                ranges.append(ImageRange(lo, hi, parts[3].rsplit('/', 1)[-1]))
    ranges.sort(key=lambda r: r.lo)
    return ranges


def in_image_ranges(va: int, ranges: list[ImageRange], starts: list[int]) -> bool:
    if not ranges:
        return True
    i = bisect.bisect_right(starts, va + BUCKET_BYTES - 1) - 1
    while i >= 0 and ranges[i].hi > va:
        if ranges[i].lo < va + BUCKET_BYTES:
            return True
        i -= 1
    return False


def remap_bucket(
    bucket_va: int, weight: int, clonemap: list[ClonemapEntry], c_starts: list[int]
) -> list[tuple[int, int]]:
    if not clonemap or weight <= 0:
        return []
    b_lo = bucket_va
    b_hi = bucket_va + BUCKET_BYTES
    idx = bisect.bisect_right(c_starts, b_hi - 1) - 1
    overlaps: list[tuple[int, int]] = []
    while idx >= 0 and clonemap[idx].clone_hi > b_lo:
        e = clonemap[idx]
        ov_lo = max(b_lo, e.clone_lo)
        ov_hi = min(b_hi, e.clone_hi)
        if ov_hi > ov_lo:
            overlaps.append((e.orig_va, ov_hi - ov_lo))
        idx -= 1
    if not overlaps:
        return []
    if len(overlaps) == 1:
        return [(overlaps[0][0], weight)]
    tot_ov = sum(ov for _, ov in overlaps)
    out: list[tuple[int, int]] = []
    for orig_va, ov in overlaps:
        part = (weight * ov + tot_ov // 2) // tot_ov
        if part > 0:
            out.append((orig_va, part))
    if not out:
        best_va = max(overlaps, key=lambda x: (x[1], -x[0]))[0]
        out.append((best_va, weight))
    return out


def parse_kprof_user_line(line: str) -> tuple[tuple[str, str] | None, str, list[tuple[int, int]]]:
    if 'SwitchKprof user ' not in line:
        return None, '', []
    dedup_key: tuple[str, str] | None = None
    msg = line
    if m := SYSLOG_PREFIX.match(line.strip()):
        dedup_key = (m['ts'], m['msg'])
        msg = m['msg']
    proc = ''
    if pm := PROC_HEADER.search(msg):
        proc = pm['proc']
    samples: list[tuple[int, int]] = []
    for dm in DSC_BUCKET.finditer(msg):
        va = int(dm.group(1), 16)
        cnt = int(dm.group(2))
        if va > 0 and cnt > 0:
            samples.append((va & ~(BUCKET_BYTES - 1), cnt))
    return dedup_key, proc, samples


def read_archive_lines(archive: Path, start: str | None = None) -> list[str]:
    cmd = [
        '/usr/bin/log',
        'show',
        '--archive',
        str(archive),
        '--timezone',
        'UTC',
        '--predicate',
        'eventMessage CONTAINS "SwitchKprof user"',
        '--style',
        'syslog',
    ]
    if start:
        cmd += ['--start', start]
    proc = subprocess.run(cmd, capture_output=True, text=True, errors='replace', check=True)
    return proc.stdout.splitlines()


@dataclass(frozen=True)
class _LookupContext:
    clonemap: list[ClonemapEntry]
    c_starts: list[int]
    images: list[ImageRange]
    img_starts: list[int]


def _record_samples(result: ProfileResult, proc: str, samples: list[tuple[int, int]], ctx: _LookupContext) -> None:
    for b_va, cnt in samples:
        result.total_samples += cnt
        if proc:
            result.proc_samples[proc] += cnt
        remapped = remap_bucket(b_va, cnt, ctx.clonemap, ctx.c_starts)
        if remapped:
            for orig_va, part in remapped:
                result.nodes[orig_va] += part
            result.remapped_samples += cnt
        elif in_image_ranges(b_va, ctx.images, ctx.img_starts):
            result.buckets[b_va] += cnt
            result.direct_samples += cnt
        else:
            result.dropped_gap_samples += cnt


def convert_sources(
    sources: list[tuple[list[str], list[ClonemapEntry]]],
    *,
    image_ranges: list[ImageRange] = (),
    min_weight: int = 1,
) -> ProfileResult:
    result = ProfileResult()
    seen_keys: set[tuple[str, str]] = set()
    img_list = list(image_ranges)
    img_starts = [r.lo for r in img_list]

    for lines, clonemap in sources:
        ctx = _LookupContext(clonemap, [e.clone_lo for e in clonemap], img_list, img_starts)
        for line in lines:
            dedup_key, proc, samples = parse_kprof_user_line(line)
            if not samples and dedup_key is None:
                continue
            result.lines_seen += 1
            if dedup_key is not None:
                if dedup_key in seen_keys:
                    result.lines_deduped += 1
                    continue
                seen_keys.add(dedup_key)
            _record_samples(result, proc, samples, ctx)

    if min_weight > 1:
        for table in (result.nodes, result.buckets):
            for va in [k for k, v in table.items() if v < min_weight]:
                result.dropped_min_weight += table.pop(va)

    return result


def write_bolt_profile(out_path: Path, result: ProfileResult, header_notes: list[str] = ()) -> None:
    summary = (
        f'# lines={result.lines_seen - result.lines_deduped} (deduped={result.lines_deduped}) '
        f'samples={result.total_samples} (direct={result.direct_samples}, '
        f'remapped={result.remapped_samples}, dropped_gap={result.dropped_gap_samples})'
    )
    lines = [
        '# SwitchKprof profile-guided BOLT layout profile',
        summary,
        f'# entries: {len(result.nodes)} exact nodes, {len(result.buckets)} 64B DSC buckets',
    ]
    lines.extend(f'# {note[:116]}' for note in header_notes)
    lines.extend(f'0x{va:x} {result.nodes[va]}' for va in sorted(result.nodes))
    lines.extend(f'B 0x{va:x} {result.buckets[va]}' for va in sorted(result.buckets))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text('\n'.join(lines) + '\n')


def _wrap_source_notes(source_names: list[str]) -> list[str]:
    notes: list[str] = []
    cur = 'sources:'
    for name in source_names:
        sep = ' ' if cur == 'sources:' else ', '
        if len(cur) + len(sep) + len(name) > 108:
            notes.append(cur)
            cur = f'sources: {name}'
        else:
            cur += sep + name
    notes.append(cur)
    return notes


def _load_cli_sources(args: argparse.Namespace) -> tuple[list[tuple[list[str], list[ClonemapEntry]]], list[str]]:
    plan_cache: dict[Path, list[ClonemapEntry]] = {}

    def get_clonemap(plan_str: str) -> list[ClonemapEntry]:
        p = Path(plan_str).resolve()
        if p not in plan_cache:
            plan_cache[p] = load_plan_clonemap(p)
        return plan_cache[p]

    sources: list[tuple[list[str], list[ClonemapEntry]]] = []
    source_names: list[str] = []
    for arch_str, plan_str in args.mapped_archive:
        arch = Path(arch_str)
        sources.append((read_archive_lines(arch, args.start), get_clonemap(plan_str)))
        source_names.append(f'{arch.parent.name} (mapped)')
    for log_str, plan_str in args.mapped_log_file:
        log_path = Path(log_str)
        sources.append((log_path.read_text(errors='replace').splitlines(), get_clonemap(plan_str)))
        source_names.append(f'{log_path.name} (mapped)')
    for arch_str in args.archive:
        arch = Path(arch_str)
        sources.append((read_archive_lines(arch, args.start), []))
        source_names.append(arch.parent.name)
    for log_str in args.log_file:
        log_path = Path(log_str)
        sources.append((log_path.read_text(errors='replace').splitlines(), []))
        source_names.append(log_path.name)
    return sources, source_names


def _arguments(argv: list[str] | None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument(
        '--mapped-archive',
        action='append',
        nargs=2,
        metavar=('ARCHIVE', 'PLAN'),
        default=[],
        help='.logarchive paired with the .a64xplan running during that capture (remaps cloned PCs)',
    )
    ap.add_argument(
        '--mapped-log-file',
        action='append',
        nargs=2,
        metavar=('LOG', 'PLAN'),
        default=[],
        help='plain syslog text file paired with its matching .a64xplan',
    )
    ap.add_argument('--archive', action='append', default=[], help='.logarchive without a matching .a64xplan')
    ap.add_argument('--log-file', action='append', default=[], help='plain syslog text file')
    ap.add_argument('--start', help='optional UTC start timestamp passed to /usr/bin/log show --start')
    ap.add_argument(
        '--symbols-dir',
        type=Path,
        help='optional symbols dir containing dsc.tsv (filters out unremapped RX gap buckets)',
    )
    ap.add_argument('--min-weight', type=int, default=1, help='drop entries below this total sample weight')
    ap.add_argument('--out', required=True, type=Path, help='output --bolt-profile path')
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = _arguments(argv)
    if not (args.mapped_archive or args.mapped_log_file or args.archive or args.log_file):
        raise SystemExit(
            'kprof_to_bolt: pass at least one --archive, --mapped-archive, --log-file, or --mapped-log-file'
        )

    image_ranges: list[ImageRange] = []
    if args.symbols_dir and (dsc_tsv := args.symbols_dir / 'dsc.tsv').is_file():
        image_ranges = load_dsc_image_ranges(dsc_tsv)

    sources, source_names = _load_cli_sources(args)
    result = convert_sources(sources, image_ranges=image_ranges, min_weight=args.min_weight)
    write_bolt_profile(args.out, result, header_notes=_wrap_source_notes(source_names))

    kept_lines = result.lines_seen - result.lines_deduped
    print(
        f'kprof_to_bolt: {kept_lines} lines ({result.lines_deduped} deduped), '
        f'{result.total_samples} samples -> {len(result.nodes)} nodes ({result.remapped_samples} samples) + '
        f'{len(result.buckets)} buckets ({result.direct_samples} samples), '
        f'{result.dropped_gap_samples} gap samples dropped -> {args.out}',
        file=sys.stderr,
    )
    return 0


if __name__ == '__main__':
    sys.exit(main())
