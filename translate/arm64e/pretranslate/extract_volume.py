"""Pure-stdlib volume extraction for iOS 27 offline arm64e pretranslation.

Kept free of trustcache, hashing, and translation-stage dependencies so edits to
install/APFS/DSC/Mach-O translation tooling never invalidate the multi-gigabyte
Pretranslate volume extraction cache.
"""

import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
from dataclasses import dataclass
from pathlib import Path

MAIN_CACHE_DIR = 'System/Library/Caches/com.apple.dyld'
DRIVERKIT_CACHE_DIR = 'System/DriverKit/System/Library/dyld'
CACHES = {MAIN_CACHE_DIR: '', DRIVERKIT_CACHE_DIR: '.driverkit'}
MACHO_MAGIC = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')  # thin 64, fat BE, fat64 BE


def is_macho(path: Path) -> bool:
    try:
        with open(path, 'rb') as f:
            return f.read(4) in MACHO_MAGIC
    except OSError:
        return False


def find_machos(volume: Path, caches: list[Path]) -> list[Path]:
    machos = []
    for root, _, names in os.walk(volume):
        if any(os.path.abspath(root).startswith(os.path.abspath(cache)) for cache in caches):
            continue
        for name in names:
            p = Path(root) / name
            if not p.is_symlink() and is_macho(p):
                machos.append(p)
    return machos


def subcache_suffixes(main_cache: Path) -> list[str]:
    with open(main_cache, 'rb') as f:
        f.seek(0x188)
        off, count = struct.unpack('<II', f.read(8))
        if not count:
            return []
        f.seek(off)
        table = f.read(56 * count)
    return [table[56 * i + 24 : 56 * i + 56].split(b'\0')[0].decode() for i in range(count)]


def cache_sources(cache: Path) -> list[Path]:
    main_cache = cache / 'dyld_shared_cache_arm64e'
    suffixes = subcache_suffixes(main_cache)
    names = ['dyld_shared_cache_arm64e'] + [f'dyld_shared_cache_arm64e{s}' for s in suffixes]
    return [cache / n for n in names if not n.endswith(('.symbols', '.atlas')) and (cache / n).exists()]


def cache_cdhash_in(src: Path) -> str:
    # dsc-apply reports the new cdhash; the original is read directly for the trust-category lookup.
    with open(src, 'rb') as f:
        f.seek(0x28)
        sig_off, sig_size = struct.unpack('<QQ', f.read(16))
        f.seek(sig_off)
        sig = f.read(sig_size) if sig_size else f.read()
    cd = sig.index(b'\xfa\xde\x0c\x02')
    length = struct.unpack_from('>I', sig, cd + 4)[0]
    return hashlib.sha256(sig[cd : cd + length]).digest()[:20].hex()


def partition_contiguous[T](items: list[T], num_shards: int) -> list[list[T]]:
    if num_shards < 1:
        raise ValueError(f'num_shards must be >= 1, got {num_shards}')
    base, rem = divmod(len(items), num_shards)
    out: list[list[T]] = []
    pos = 0
    for i in range(num_shards):
        size = base + (1 if i < rem else 0)
        out.append(items[pos : pos + size])
        pos += size
    return out


def parse_shards(specs: list[str]) -> list[tuple[str, Path]]:
    out = []
    for spec in specs:
        name, sep, path = spec.partition('=')
        if not sep or not name or not path:
            raise ValueError(f'expected NAME=DIR shard spec, got {spec!r}')
        out.append((name, Path(path)))
    return out


def _write_json(path: Path, payload: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload))


def _copy_files_parallel(pairs: list[tuple[Path, Path]]) -> None:
    if len(pairs) <= 1:
        for src, dst in pairs:
            shutil.copyfile(src, dst)
        return
    workers = min(len(pairs), os.cpu_count() or 4)
    with concurrent.futures.ThreadPoolExecutor(workers) as pool:
        list(pool.map(lambda pair: shutil.copyfile(*pair), pairs))


def _extract_driverkit(volume: Path, dk_out: Path) -> None:
    dk_out.mkdir(parents=True, exist_ok=True)
    cache = volume / DRIVERKIT_CACHE_DIR
    if not (cache / 'dyld_shared_cache_arm64e').is_file():
        _write_json(dk_out / 'index.json', {'present': False, 'cache_dir': DRIVERKIT_CACHE_DIR, 'files': []})
        return
    sources = cache_sources(cache)
    _copy_files_parallel([(src, dk_out / src.name) for src in sources])
    entries = [{'name': src.name, 'cdhash_in': cache_cdhash_in(src)} for src in sources]
    _write_json(dk_out / 'index.json', {'present': True, 'cache_dir': DRIVERKIT_CACHE_DIR, 'files': entries})


def _extract_main_dsc(volume: Path, dsc_shards: list[tuple[str, Path]], index_out: Path) -> None:
    for _, shard_dir in dsc_shards:
        shard_dir.mkdir(parents=True, exist_ok=True)
    cache = volume / MAIN_CACHE_DIR
    if not (cache / 'dyld_shared_cache_arm64e').is_file():
        empty = {'present': False, 'cache_dir': MAIN_CACHE_DIR, 'files': []}
        for _, shard_dir in dsc_shards:
            _write_json(shard_dir / 'shard_index.json', empty)
        _write_json(index_out, empty)
        return
    sources = cache_sources(cache)
    buckets = partition_contiguous(sources, len(dsc_shards))
    copy_jobs: list[tuple[Path, Path]] = []
    for (_, shard_dir), bucket in zip(dsc_shards, buckets, strict=True):
        copy_jobs.extend((src, shard_dir / src.name) for src in bucket)
    _copy_files_parallel(copy_jobs)
    all_entries = []
    for (shard_name, shard_dir), bucket in zip(dsc_shards, buckets, strict=True):
        shard_entries = []
        for src in bucket:
            cdhash_in = cache_cdhash_in(src)
            shard_entries.append({'name': src.name, 'cdhash_in': cdhash_in})
            all_entries.append({'name': src.name, 'shard': shard_name, 'cdhash_in': cdhash_in})
        _write_json(
            shard_dir / 'shard_index.json',
            {'present': True, 'cache_dir': MAIN_CACHE_DIR, 'files': shard_entries},
        )
    _write_json(index_out, {'present': True, 'cache_dir': MAIN_CACHE_DIR, 'files': all_entries})


@dataclass(frozen=True)
class DscOutputs:
    dk_out: Path | None = None
    dsc_shards: list[tuple[str, Path]] = ()
    main_dsc_index: Path | None = None


def extract_volume(
    *,
    role: str,
    volume: Path,
    macho_shards: list[tuple[str, Path]],
    macho_index: Path,
    dsc: DscOutputs | None = None,
) -> int:
    for _, shard_dir in macho_shards:
        shard_dir.mkdir(parents=True, exist_ok=True)
    caches = [volume / directory for directory in CACHES]
    machos = sorted(find_machos(volume, caches))
    buckets = partition_contiguous(machos, len(macho_shards))
    ordered_paths: list[str] = []
    shard_map: dict[str, str] = {}
    copy_jobs: list[tuple[Path, Path]] = []
    for (shard_name, shard_dir), bucket in zip(macho_shards, buckets, strict=True):
        for src in bucket:
            rel = src.relative_to(volume)
            dst = shard_dir / 'files' / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            copy_jobs.append((src, dst))
            vol_path = '/' + rel.as_posix()
            ordered_paths.append(vol_path)
            shard_map[vol_path] = shard_name
    _copy_files_parallel(copy_jobs)
    _write_json(macho_index, {'role': role, 'paths': ordered_paths, 'shards': shard_map})
    if role == 'system_cryptex' and dsc is not None:
        if dsc.dk_out is not None:
            _extract_driverkit(volume, dsc.dk_out)
        if dsc.dsc_shards and dsc.main_dsc_index is not None:
            _extract_main_dsc(volume, dsc.dsc_shards, dsc.main_dsc_index)
    return len(ordered_paths)
