"""Offline launch-order extent linearizer and selective decmpfs pre-decompressor for writable iOS volumes.

Rewrites hot-boot files on mounted writable volumes (Data, Preboot, Overlay, Pretranslated) in exact fault order using
F_PREALLOCATE (F_ALLOCATECONTIG | F_ALLOCATEALL) and atomic rename so APFS places the cold-boot working set in
contiguous, AU-aligned runs at the lowest free LBAs. Selectively pre-decompresses small/medium zlib decmpfs files
(CMP_Type3 / CMP_Type4) when inflate CPU latency exceeds the DDR200 read delta.
"""

import argparse
import contextlib
import os
import stat
import sys
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from pathlib import Path

from tools.install import linearize_fs as lfs, overlay_index, pretranslate
from tools.install.linearize_fs import (
    VOL_APP_CRYPTEX,
    VOL_DATA,
    VOL_ROOT,
    VOL_SYSTEM_CRYPTEX,
    DecmpfsHeader,
    Extent,
    FsOps,
    ImageKey,
    LinearizeError,
    LocalityMetrics,
    PrefetchRun,
    PrefetchTrace,
    SdTimingModel,
    compute_locality,
    encode_prefetch_trace,
    load_prefetch_trace,
    parse_decmpfs_header,
    parse_prefetch_trace,
)

__all__ = [
    'DEFAULT_HOT_BOOT_RULES',
    'DEFAULT_MAX_DECOMPRESS_BYTES',
    'VOL_APP_CRYPTEX',
    'VOL_DATA',
    'VOL_ROOT',
    'VOL_SYSTEM_CRYPTEX',
    'DecmpfsHeader',
    'Extent',
    'FsOps',
    'ImageKey',
    'LinearizeConfig',
    'LinearizeError',
    'LinearizeReport',
    'LocalityMetrics',
    'PrefetchRun',
    'PrefetchTrace',
    'SdTimingModel',
    'compute_locality',
    'default_hot_rank',
    'encode_prefetch_trace',
    'linearize_volume',
    'load_prefetch_trace',
    'main',
    'measure_locality',
    'parse_decmpfs_header',
    'parse_prefetch_trace',
    'plan_order',
    'should_decompress_decmpfs',
]

COPY_CHUNK = 1 << 20
DEFAULT_MAX_DECOMPRESS_BYTES = 256 << 10
SKIP_DIRS = frozenset({'.fseventsd', '.Spotlight-V100', '.Trashes', '.DocumentRevisions-V100', '.TemporaryItems'})
TMP_SUFFIX = '.linearize.tmp'
STRIPPED_PREFIXES = (pretranslate.OVERLAY + '/', pretranslate.UPDATES + '/', 'Switch/overlay/')

# Deterministic cold-boot and SpringBoard launch tiers used when no device prefetch trace is supplied.
DEFAULT_HOT_BOOT_RULES: tuple[tuple[int, tuple[str, ...]], ...] = (
    (0, ('dyld_shared_cache',)),
    (
        1,
        (
            pretranslate.OVERLAY_INDEX,
            pretranslate.OVERLAY_ORIGINALS,
            'sbin/launchd',
            'usr/lib/dyld',
            'usr/libexec/xpcproxy',
            'usr/libexec/amfid',
            'usr/libexec/trustd',
            'usr/libexec/securityd',
            'usr/libexec/switch-bootstrap',
            'Switch/overlay/usr/lib/',
        ),
    ),
    (2, ('CoreFoundation', 'Foundation.framework', 'libSystem', 'libobjc', 'libdyld', 'libxpc')),
    (
        3,
        (
            'QuartzCore',
            'Metal.framework',
            'IOSurface',
            'IOKit',
            'ngpu/addons/TegraGM20BMetal.bundle/',
            'ngpu/addons/TegraGM20BMetal.pack',
            'ngpu/addons/TegraGM20BMetal.seed/',
            'ngpu/addons/',
        ),
    ),
    (4, ('CoreGraphics', 'CoreText', 'ImageIO', 'CoreUI', 'RenderBox')),
    (5, ('backboardd', 'runningboardd', 'FrontBoard', 'BaseBoard', 'BoardServices', 'AssertionServices')),
    (6, ('UIKitCore', 'UIKit.framework', 'SwiftUI')),
    (7, ('SpringBoard.app/SpringBoard', 'SpringBoardHome', 'SpringBoardServices', 'SpringBoard', 'CoverSheet')),
    (8, ('Preferences.app/Preferences', 'Preferences', 'mobile/Library/Preferences/')),
    (9, (pretranslate.OVERLAY + '/', pretranslate.UPDATES + '/', 'Switch/overlay/', 'staged_system_apps/')),
)


@dataclass(frozen=True)
class LinearizeConfig:
    volume: int = VOL_DATA
    decompress_zlib: bool = True
    max_decompress_bytes: int = DEFAULT_MAX_DECOMPRESS_BYTES
    hot_only: bool = True
    dry_run: bool = False
    preferred_paths: tuple[str, ...] = ()
    timing: SdTimingModel = field(default_factory=SdTimingModel)


@dataclass(frozen=True)
class LinearizeReport:
    root: Path
    read_only: bool
    skipped_reason: str | None
    before: LocalityMetrics
    after: LocalityMetrics
    files_considered: int = 0
    files_linearized: int = 0
    files_decompressed: int = 0
    decompressed_bytes_added: int = 0
    index_entries_updated: int = 0
    skipped_hardlinks: int = 0
    skipped_clones: int = 0
    skipped_flags: int = 0
    skipped_compressed: int = 0
    skipped_errors: int = 0
    ordered_paths: tuple[str, ...] = ()

    @property
    def extents_reduced(self) -> int:
        return self.before.total_extents - self.after.total_extents

    @property
    def lba_span_reduced_bytes(self) -> int:
        return self.before.lba_span_bytes - self.after.lba_span_bytes

    @property
    def seek_time_saved_ms(self) -> float:
        return self.before.estimated_seek_ms - self.after.estimated_seek_ms

    @property
    def total_time_saved_ms(self) -> float:
        return self.before.estimated_total_ms - self.after.estimated_total_ms

    def format_summary(self) -> str:
        if self.skipped_reason:
            return f'linearize: {self.root.name} skipped ({self.skipped_reason})'
        b_mib, a_mib = self.before.lba_span_bytes / (1 << 20), self.after.lba_span_bytes / (1 << 20)
        return (
            f'linearize: {self.root.name}: {self.files_linearized}/{self.files_considered} files '
            f'({self.files_decompressed} decmpfs inflated, +{self.decompressed_bytes_added >> 10} KiB), '
            f'extents {self.before.total_extents}->{self.after.total_extents}, span {b_mib:.1f}->{a_mib:.1f} MiB, '
            f'est. saved {self.seek_time_saved_ms:.1f} ms seek / {self.total_time_saved_ms:.1f} ms total'
        )


def should_decompress_decmpfs(header: DecmpfsHeader | None, compressed_bytes: int, config: LinearizeConfig) -> bool:
    """Return whether a decmpfs file should be inflated based on type, size cap, and DDR200 vs inflate cost."""
    if not config.decompress_zlib or header is None:
        return False
    if header.compression_type in lfs.DATALESS_TYPES or header.compression_type not in lfs.SLOW_ZLIB_TYPES:
        return False
    if header.uncompressed_size <= 0 or header.uncompressed_size > config.max_decompress_bytes:
        return False
    read_delta_us = (max(0, header.uncompressed_size - compressed_bytes) / 1024.0) * config.timing.read_us_per_kib
    return lfs.zlib_inflate_us(header, config.timing) > read_delta_us


def default_hot_rank(rel_path: str) -> tuple[int, int] | None:
    """Return (tier, rule_index) if `rel_path` matches the default cold-boot hot manifest, else None."""
    normalized = rel_path.lstrip('/')
    if normalized.startswith('Switch-Staging/') and normalized.endswith('.dmg'):
        return 0, 0
    candidates = [normalized, *(normalized[len(p) :] for p in STRIPPED_PREFIXES if normalized.startswith(p))]
    for tier, patterns in DEFAULT_HOT_BOOT_RULES:
        for rule_index, pattern in enumerate(patterns, start=1 if tier == 0 else 0):
            if any(pattern in candidate for candidate in candidates):
                return tier, rule_index
    return None


def _walk_regular_files(root: Path) -> list[tuple[Path, str, os.stat_result]]:
    found: list[tuple[Path, str, os.stat_result]] = []
    for directory, dirs, names in os.walk(root, followlinks=False):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        for name in sorted(names):
            if name.endswith(TMP_SUFFIX):
                continue
            path = Path(directory) / name
            with contextlib.suppress(OSError):
                info = os.lstat(path)
                if stat.S_ISREG(info.st_mode) and info.st_size > 0:
                    found.append((path, path.relative_to(root).as_posix(), info))
    return found


def _load_overlay_index(root: Path) -> tuple[list[tuple[str, int, int, bytes]], list[int]] | None:
    index_path = root / pretranslate.OVERLAY_INDEX
    if not index_path.is_file() or index_path.is_symlink():
        return None
    try:
        return overlay_index.decode(index_path.read_bytes())
    except (OSError, overlay_index.OverlayIndexError):
        return None


def _keep_earliest(ranks: dict[str, tuple[int, int, int]], rel: str, rank: tuple[int, int, int]) -> None:
    prev = ranks.get(rel)
    if prev is None or rank < prev:
        ranks[rel] = rank


def _trace_ranks(
    traces: Sequence[PrefetchTrace],
    volume: int,
    ino_to_rel: dict[int, str],
    extra_map: dict[tuple[int, int], str],
) -> dict[str, tuple[int, int, int]]:
    ranks: dict[str, tuple[int, int, int]] = {}
    for phase, trace in enumerate(traces):
        for img_idx, image in enumerate(trace.images):
            rel = ino_to_rel.get(image.file_id)
            if rel is not None and rel.startswith('Switch-Staging/'):
                _keep_earliest(ranks, rel, (phase, 0, img_idx))
        for run_idx, run in enumerate(trace.runs):
            rel = extra_map.get((run.volume, run.file_id))
            if rel is None and run.volume == volume:
                rel = ino_to_rel.get(run.file_id)
            if rel is not None:
                _keep_earliest(ranks, rel, (phase, run.when, run_idx + lfs.PREFETCH_CRYPTEX_COUNT))
    return ranks


def plan_order(
    root: Path,
    traces: Sequence[PrefetchTrace],
    config: LinearizeConfig,
    file_id_map: dict[tuple[int, int], str] | None = None,
) -> list[Path]:
    """Order candidate regular files under `root` in fault order (traces first, then default hot-boot tiers)."""
    entries = _walk_regular_files(root)
    ino_to_rel = {info.st_ino: rel for _, rel, info in entries}
    extra_map: dict[tuple[int, int], str] = dict(file_id_map or {})
    index_data = _load_overlay_index(root)
    if index_data is not None:
        for _, sys_ino, data_ino, _ in index_data[0]:
            if data_ino in ino_to_rel:
                extra_map.setdefault((VOL_ROOT, sys_ino), ino_to_rel[data_ino])
    traced = _trace_ranks(traces, config.volume, ino_to_rel, extra_map)
    preferred = {p.lstrip('/'): idx for idx, p in enumerate(config.preferred_paths)}
    ranked: list[tuple[tuple[int, int, int, int, str], Path]] = []
    for path, rel, _ in entries:
        if rel in traced:
            ranked.append(((0, *traced[rel], rel), path))
        elif rel in preferred:
            ranked.append(((1, preferred[rel], 0, 0, rel), path))
        elif (hot := default_hot_rank(rel)) is not None:
            ranked.append(((2, hot[0], hot[1], 0, rel), path))
        elif not config.hot_only:
            ranked.append(((3, 0, 0, 0, rel), path))
    ranked.sort(key=lambda item: item[0])
    return [path for _, path in ranked]


def measure_locality(ordered: Sequence[Path], config: LinearizeConfig, ops: FsOps) -> LocalityMetrics:
    samples: list[tuple[list[Extent], float]] = []
    for path in ordered:
        try:
            info, flags, _ = ops.stat_meta(path)
        except OSError:
            continue
        if not stat.S_ISREG(info.st_mode) or info.st_size <= 0:
            continue
        inflate_us = 0.0
        if flags & lfs.UF_COMPRESSED:
            header = ops.get_decmpfs_header(path)
            if header is not None and header.compression_type in lfs.SLOW_ZLIB_TYPES:
                inflate_us = lfs.zlib_inflate_us(header, config.timing)
        samples.append((ops.file_extents(path, info.st_size), inflate_us))
    return compute_locality(samples, config.timing)


@dataclass
class _RunState:
    config: LinearizeConfig
    ops: FsOps
    pinned_inodes: frozenset[int]
    ino_remap: dict[int, int] = field(default_factory=dict)
    linearized: int = 0
    decompressed: int = 0
    decompressed_bytes_added: int = 0
    skipped_hardlinks: int = 0
    skipped_clones: int = 0
    skipped_flags: int = 0
    skipped_compressed: int = 0
    skipped_errors: int = 0


def _atomic_replace(
    path: Path,
    meta: tuple[os.stat_result, int],
    ops: FsOps,
    write_body: Callable[[int], None],
    *,
    strip_compression: bool,
) -> int:
    info, flags = meta
    xattrs = [
        (name, value)
        for name in ops.list_xattrs(path)
        if not (strip_compression and name in (lfs.DECMPFS_XATTR, lfs.RESOURCE_FORK_XATTR))
        and (value := ops.get_xattr(path, name)) is not None
    ]
    tmp = path.with_name(f'.{path.name}{TMP_SUFFIX}')
    tmp.unlink(missing_ok=True)
    try:
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try:
            write_body(fd)
            os.fsync(fd)
        finally:
            os.close(fd)
        for name, value in xattrs:
            ops.set_xattr(tmp, name, value)
        if os.geteuid() == 0:
            os.lchown(tmp, info.st_uid, info.st_gid)
        os.chmod(tmp, stat.S_IMODE(info.st_mode))
        os.utime(tmp, ns=(info.st_atime_ns, info.st_mtime_ns), follow_symlinks=False)
        if kept_flags := flags & ~lfs.UF_COMPRESSED:
            ops.set_flags(tmp, kept_flags)
        os.replace(tmp, path)
        return os.lstat(path).st_ino
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def _copy_body(source: Path, size: int, ops: FsOps) -> Callable[[int], None]:
    def write_body(fd: int) -> None:
        ops.preallocate(fd, size)
        written = 0
        with source.open('rb') as src:
            while chunk := src.read(COPY_CHUNK):
                lfs.write_all(fd, chunk)
                written += len(chunk)
        if written != size:
            raise OSError(f'{source}: short read ({written} of {size} bytes)')

    return write_body


def _process_candidate(path: Path, state: _RunState) -> None:
    try:
        info, flags, disk_bytes = state.ops.stat_meta(path)
    except OSError:
        state.skipped_errors += 1
        return
    if not stat.S_ISREG(info.st_mode) or info.st_size <= 0:
        return
    if info.st_nlink > 1:
        state.skipped_hardlinks += 1
        return
    if (flags & lfs.SKIP_FILE_FLAGS) or info.st_ino in state.pinned_inodes:
        state.skipped_flags += 1
        return
    if state.ops.is_clone(path):
        state.skipped_clones += 1
        return
    _rewrite_candidate(path, (info, flags, disk_bytes), state)


def _rewrite_candidate(path: Path, meta: tuple[os.stat_result, int, int], state: _RunState) -> None:
    info, flags, disk_bytes = meta
    decompress = False
    if flags & lfs.UF_COMPRESSED:
        header = state.ops.get_decmpfs_header(path)
        decompress = should_decompress_decmpfs(header, disk_bytes, state.config)
        if not decompress:
            state.skipped_compressed += 1
            return
    if not state.config.dry_run:
        try:
            body = _copy_body(path, info.st_size, state.ops)
            new_ino = _atomic_replace(path, (info, flags), state.ops, body, strip_compression=decompress)
        except OSError:
            state.skipped_errors += 1
            return
        if new_ino != info.st_ino:
            state.ino_remap[info.st_ino] = new_ino
    state.linearized += 1
    if decompress:
        state.decompressed += 1
        state.decompressed_bytes_added += max(0, info.st_size - disk_bytes)


def _pinned_index_inodes(root: Path, ops: FsOps) -> frozenset[int]:
    index_path = root / pretranslate.OVERLAY_INDEX
    decoded = _load_overlay_index(root)
    if decoded is None:
        return frozenset()
    try:
        _, flags, _ = ops.stat_meta(index_path)
    except OSError:
        return frozenset(data_ino for _, _, data_ino, _ in decoded[0])
    return frozenset(data_ino for _, _, data_ino, _ in decoded[0]) if flags & lfs.SKIP_FILE_FLAGS else frozenset()


def _update_overlay_index(root: Path, ino_remap: dict[int, int], ops: FsOps) -> int:
    decoded = _load_overlay_index(root) if ino_remap else None
    if decoded is None:
        return 0
    entries, directories = decoded
    updated_count = sum(1 for _, _, data_ino, _ in entries if data_ino in ino_remap)
    if updated_count == 0:
        return 0
    raw = overlay_index.encode([(p, s, ino_remap.get(d, d), c) for p, s, d, c in entries], directories)
    index_path = root / pretranslate.OVERLAY_INDEX
    info, flags, _ = ops.stat_meta(index_path)

    def write_index(fd: int) -> None:
        ops.preallocate(fd, len(raw))
        lfs.write_all(fd, raw)

    _atomic_replace(index_path, (info, flags), ops, write_index, strip_compression=False)
    return updated_count


def linearize_volume(
    root: Path,
    *,
    traces: Sequence[PrefetchTrace | Path] = (),
    config: LinearizeConfig | None = None,
    file_id_map: dict[tuple[int, int], str] | None = None,
    ops: FsOps | None = None,
) -> LinearizeReport:
    """Linearize hot files on a mounted writable volume in launch order and return before/after locality metrics."""
    root, cfg, fs = Path(root), config or LinearizeConfig(), ops or FsOps()
    resolved = [t if isinstance(t, PrefetchTrace) else load_prefetch_trace(t) for t in traces]
    ordered = plan_order(root, resolved, cfg, file_id_map)
    rel_paths = tuple(p.relative_to(root).as_posix() for p in ordered)
    before = measure_locality(ordered, cfg, fs)
    if fs.is_read_only(root):
        return LinearizeReport(
            root, True, 'read-only or sealed volume', before, before, len(ordered), ordered_paths=rel_paths
        )
    if (
        ordered
        and before.files_measured == len(ordered)
        and before.fragmented_files == 0
        and before.discontinuities == 0
        and before.backward_seeks == 0
        and (not cfg.decompress_zlib or before.estimated_inflate_ms == 0.0)
    ):
        return LinearizeReport(
            root, False, 'already contiguous in order', before, before, len(ordered), ordered_paths=rel_paths
        )
    state = _RunState(cfg, fs, _pinned_index_inodes(root, fs))
    for path in ordered:
        _process_candidate(path, state)
    index_updated = 0 if cfg.dry_run else _update_overlay_index(root, state.ino_remap, fs)
    after = before if cfg.dry_run else measure_locality(ordered, cfg, fs)
    return LinearizeReport(
        root,
        False,
        None,
        before,
        after,
        len(ordered),
        state.linearized,
        state.decompressed,
        state.decompressed_bytes_added,
        index_updated,
        state.skipped_hardlinks,
        state.skipped_clones,
        state.skipped_flags,
        state.skipped_compressed,
        state.skipped_errors,
        rel_paths,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('root', type=Path, help='mounted writable volume root (Data, Preboot, or staging tree)')
    parser.add_argument('--trace', action='append', default=[], type=Path, help='SWCHPF03 prefetch trace path')
    parser.add_argument('--volume', type=int, default=VOL_DATA, choices=range(lfs.PREFETCH_VOLUME_COUNT))
    parser.add_argument('--max-decompress-kib', type=int, default=DEFAULT_MAX_DECOMPRESS_BYTES >> 10)
    parser.add_argument('--no-decompress', action='store_true', help='leave all decmpfs files compressed')
    parser.add_argument('--all-files', action='store_true', help='linearize cold files after hot-boot tiers')
    parser.add_argument('--dry-run', action='store_true', help='report metrics and plan without modifying files')
    args = parser.parse_args(argv)
    cfg = LinearizeConfig(
        volume=args.volume,
        decompress_zlib=not args.no_decompress,
        max_decompress_bytes=args.max_decompress_kib << 10,
        hot_only=not args.all_files,
        dry_run=args.dry_run,
    )
    with contextlib.suppress(BrokenPipeError):
        print(linearize_volume(args.root, traces=args.trace, config=cfg).format_summary())
    return 0


if __name__ == '__main__':
    sys.exit(main())
