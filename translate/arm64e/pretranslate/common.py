"""Shared Mach-O, edit-table, trust-cache and dyld-cache helpers for pretranslate_tree and its staged actions."""

import hashlib
import json
import re
import struct
import subprocess
from collections.abc import Iterable
from pathlib import Path

from tools.common import hashing
from translate.arm64e.pretranslate import extract_volume

MAIN_CACHE_DIR = extract_volume.MAIN_CACHE_DIR
DRIVERKIT_CACHE_DIR = extract_volume.DRIVERKIT_CACHE_DIR
CACHES = extract_volume.CACHES
MACHO_MAGIC = extract_volume.MACHO_MAGIC
is_macho = extract_volume.is_macho
find_machos = extract_volume.find_machos
subcache_suffixes = extract_volume.subcache_suffixes
cache_sources = extract_volume.cache_sources
cache_cdhash_in = extract_volume.cache_cdhash_in
partition_contiguous = extract_volume.partition_contiguous


def key_sha256(path: Path) -> str | None:
    try:
        return hashing.sha256_file(path)
    except OSError:
        return None


def apple_trust_entries(paths: Iterable[str]) -> dict[str, tuple[int, int]]:
    """Cdhash (hex) -> (flags, category) from Apple's trust cache IM4Ps (version-2 modules)."""
    out = {}
    for p in paths:
        data = Path(p).read_bytes()
        payload = _im4p_payload(data)
        version = struct.unpack_from('<I', payload)[0]
        count = struct.unpack_from('<I', payload, 20)[0]
        stride = 24 if version == 2 else 22
        for i in range(count):
            e = payload[24 + stride * i : 24 + stride * (i + 1)]
            out[e[:20].hex()] = (e[21], e[22] if version == 2 else 0)
    return out


def _im4p_payload(data: bytes) -> bytes:
    def tlv(at: int) -> tuple[int, int, int]:
        tag, length = data[at], data[at + 1]
        at += 2
        if length & 0x80:
            n = length & 0x7F
            length = int.from_bytes(data[at : at + n], 'big')
            at += n
        return tag, at, length

    _, at, length = tlv(0)
    end = at + length
    fields = []
    while at < end:
        tag, start, length = tlv(at)
        fields.append((tag, data[start : start + length]))
        at = start + length
    return next(v for t, v in fields[1:] if t == 0x04)


def run_tool(tool: str, *args: str) -> str:
    return subprocess.run([tool, *args], capture_output=True, text=True, check=True).stdout


def _parse_edit_entry(path: Path, target: str, entry: dict) -> dict:
    fileoff = entry['fileoff']
    if isinstance(fileoff, bool) or not isinstance(fileoff, (int, str)):
        raise ValueError(f'{path}: {target}: invalid fileoff {fileoff!r}')
    off = fileoff if isinstance(fileoff, int) else int(fileoff.strip(), 0)
    if off < 0:
        raise ValueError(f'{path}: {target}: negative fileoff {fileoff!r}')
    at = entry.get('at', 0)
    if isinstance(at, bool) or not isinstance(at, int):
        raise ValueError(f'{path}: {target}: invalid at {at!r}')
    stock = entry['stock']
    patched = entry.get('patched', '')
    if (
        not isinstance(stock, str)
        or not stock
        or len(stock) % 2
        or not re.fullmatch(r'[0-9a-fA-F]+', stock)
        or not isinstance(patched, str)
        or len(patched) % 2
        or not re.fullmatch(r'[0-9a-fA-F]*', patched)
    ):
        raise ValueError(f'{path}: {target}: invalid hex bytes')
    if at < 0 or at + len(patched) // 2 > len(stock) // 2:
        raise ValueError(f'{path}: {target}: patch range exceeds stock length')
    return {'fileoff': hex(off), 'stock': stock.lower(), 'at': at, 'patched': patched.lower()}


def load_edits(path: Path | None) -> dict[str, list[dict]]:
    """Read an optional checked byte-edit table ({files: {path: [{fileoff, stock, at, patched}]}})."""
    if path is None:
        return {}
    data = json.loads(path.read_text())
    files_map = data.get('files', {})
    if not isinstance(files_map, dict):
        raise ValueError(f'{path}: files must be an object')
    out: dict[str, list[dict]] = {}
    for target, entries in files_map.items():
        if not isinstance(target, str) or not target.startswith('/') or not isinstance(entries, list) or not entries:
            raise ValueError(f'{path}: invalid edit entry for {target!r}')
        out[target] = [_parse_edit_entry(path, target, entry) for entry in entries]
    return out


def edit_args(edits: list[dict]) -> list[str]:
    args: list[str] = []
    for e in edits:
        args.extend(['-e', f'{e["fileoff"]}:{e["stock"]}:{e["at"]}:{e["patched"]}'])
    return args


def pretranslate_file(
    tool: str, src: Path, out_path: Path, report_path: Path, extra_args: Iterable[str] = ()
) -> dict:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    run_tool(tool, 'pretranslate', *extra_args, '-r', str(report_path), str(src), str(out_path))
    return json.loads(report_path.read_text())


def external_pairs(paths: Iterable[str]) -> list[tuple[str, str]]:
    pairs = []
    for p in paths:
        for line in Path(p).read_text().splitlines():
            old, new = line.split()
            pairs.append((old, new))
    return pairs


def tool_version(tool: str) -> str:
    return hashlib.sha256(Path(tool).read_bytes()).hexdigest()[:16]


def path_sort_key(vol_path: str) -> Path:
    # Matches sorted(Path) over volume paths (component-wise comparison, not raw '/' vs '-' string order).
    return Path(vol_path.lstrip('/'))
