"""Prune unreferenced Bazel repository cache blobs, stale repo contents, and orphaned output bases.

Dry-run by default: reports what can be reclaimed without deleting anything. Pass --apply to delete.

    bazel run //tools/cache:gc                           # report reclaimable space
    bazel run //tools/cache:gc -- --apply                # delete unreferenced/stale entries
    bazel run //tools/cache:gc -- --apply --prune-ipsw-raw  # also drop >512 MiB raw IPSW blobs
"""

import argparse
import base64
import binascii
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

SHA256_HEX_RE = re.compile(r'\b[0-9a-f]{64}\b')
SHA256_SRI_RE = re.compile(r'sha256-([A-Za-z0-9+/]{43}=?)')
IPSW_RAW_MIN_BYTES = 512 << 20

# Workspace paths scanned for live sha256 references before pruning content_addressable/sha256.
PIN_ROOTS = (
    'MODULE.bazel',
    'MODULE.bazel.lock',
    'bazel',
    'bootstrap',
    'drivers/SwitchFairPlay',
    'gpu',
    'install',
    'ipsw',
    'third_party/mesa/bazel',
)
PIN_SUFFIXES = ('.bzl', '.bazel', '.lock', '.json', 'SHA256SUMS')
EXTERNAL_PIN_PREFIXES = ('rules_rust+', 'rules_python+', 'rules_go+', 'gazelle+', 'rules_apple+', 'rules_swift+')


@dataclass
class Candidate:
    category: str
    path: Path
    apparent_bytes: int
    reason: str


@dataclass
class Plan:
    candidates: list[Candidate] = field(default_factory=list)
    idle_servers: list[tuple[Path, Path]] = field(default_factory=list)


def format_bytes(n: int) -> str:
    value = float(n)
    for unit in ('B', 'KiB', 'MiB', 'GiB', 'TiB'):
        if value < 1024 or unit == 'TiB':
            return f'{value:.1f} {unit}' if unit != 'B' else f'{int(value)} B'
        value /= 1024
    return f'{n} B'


def tree_bytes(path: Path) -> int:
    if path.is_symlink():
        return 0
    if path.is_file():
        return path.stat().st_size
    total = 0
    for root, _, names in os.walk(path):
        for name in names:
            p = Path(root) / name
            try:
                if not p.is_symlink():
                    total += p.stat().st_size
            except OSError:
                pass
    return total


def _extract_digests(text: str, out: set[str]) -> None:
    out.update(SHA256_HEX_RE.findall(text))
    for b64 in SHA256_SRI_RE.findall(text):
        padded = b64 + '=' * (-len(b64) % 4)
        try:
            raw = base64.b64decode(padded, validate=True)
        except binascii.Error:
            continue
        if len(raw) == 32:
            out.add(raw.hex())


def _scan_dir_for_digests(root: Path, out: set[str]) -> None:
    for p in sorted(root.rglob('*')):
        if not p.is_file() or p.is_symlink():
            continue
        if p.name != 'MODULE.bazel' and p.name != 'MODULE.bazel.lock' and not p.name.endswith(PIN_SUFFIXES):
            continue
        try:
            _extract_digests(p.read_text(errors='ignore'), out)
        except OSError:
            pass


def referenced_sha256s(workspace: Path, current_output_base: Path | None = None) -> set[str]:
    """Collect every live sha256 (hex or SRI base64) referenced by workspace pins, lockfile, and active rules_*."""
    digests: set[str] = set()
    for rel in PIN_ROOTS:
        target = workspace / rel
        if not target.exists():
            continue
        if target.is_file():
            try:
                _extract_digests(target.read_text(errors='ignore'), digests)
            except OSError:
                pass
        else:
            _scan_dir_for_digests(target, digests)
    if current_output_base is not None:
        ext = current_output_base / 'external'
        if ext.is_dir():
            for entry in sorted(ext.iterdir()):
                if entry.name.startswith(EXTERNAL_PIN_PREFIXES):
                    resolved = entry.resolve()
                    if resolved.is_dir():
                        _scan_dir_for_digests(resolved, digests)
    return digests


def output_bases(bazel_user_root: Path) -> tuple[list[tuple[Path, Path | None]], list[tuple[Path, str]]]:
    """Partition Bazel output bases into (live, orphaned) using DO_NOT_BUILD_HERE."""
    live: list[tuple[Path, Path | None]] = []
    orphaned: list[tuple[Path, str]] = []
    if not bazel_user_root.is_dir():
        return live, orphaned
    for entry in sorted(bazel_user_root.iterdir()):
        if len(entry.name) != 32 or not entry.is_dir():
            continue
        marker = entry / 'DO_NOT_BUILD_HERE'
        if not marker.is_file():
            continue
        ws_text = marker.read_text(errors='ignore').strip()
        ws = Path(ws_text) if ws_text.startswith('/') else None
        if ws is not None and ws.exists():
            live.append((entry, ws))
        else:
            orphaned.append((entry, ws_text or '(unknown workspace)'))
    return live, orphaned


def active_contents_targets(live_bases: list[tuple[Path, Path | None]]) -> set[Path]:
    """Return resolved repo_contents_cache directories symlinked by any live output base."""
    referenced: set[Path] = set()
    for base, _ in live_bases:
        ext = base / 'external'
        if not ext.is_dir():
            continue
        for entry in ext.iterdir():
            if entry.is_symlink():
                try:
                    target = entry.resolve()
                except OSError:
                    continue
                referenced.add(target)
                referenced.add(target.parent)
    return referenced


def server_running(base: Path) -> bool:
    pid_file = base / 'server' / 'server.pid.txt'
    if not pid_file.is_file():
        return False
    try:
        pid = int(pid_file.read_text().strip())
        os.kill(pid, 0)
        return True
    except (OSError, ValueError):
        return False


def build_plan(
    workspace: Path,
    repo_cache: Path,
    bazel_user_root: Path,
    *,
    min_age_hours: float,
    cas_min_age_days: float,
    prune_ipsw_raw: bool,
    stop_idle_servers: bool,
    now: float | None = None,
) -> Plan:
    now = time.time() if now is None else now
    contents_cutoff = now - min_age_hours * 3600.0
    cas_cutoff = now - cas_min_age_days * 86400.0
    plan = Plan()

    live_bases, orphaned_bases = output_bases(bazel_user_root)
    for base, ws_text in orphaned_bases:
        plan.candidates.append(
            Candidate('orphaned_output_base', base, tree_bytes(base), f'workspace deleted: {ws_text}')
        )

    ws_resolved = workspace.resolve()
    current_base: Path | None = None
    for base, ws in live_bases:
        if ws is not None and ws.resolve() == ws_resolved:
            current_base = base
        elif stop_idle_servers and ws is not None and server_running(base):
            plan.idle_servers.append((base, ws))

    contents_dir = repo_cache / 'contents'
    if contents_dir.is_dir():
        active = active_contents_targets(live_bases)
        for key_dir in sorted(contents_dir.iterdir()):
            if not key_dir.is_dir():
                continue
            if key_dir.resolve() in active:
                continue
            newest = max((p.stat().st_mtime for p in key_dir.iterdir()), default=key_dir.stat().st_mtime)
            if newest > contents_cutoff:
                continue
            plan.candidates.append(
                Candidate('stale_repo_contents', key_dir, tree_bytes(key_dir), 'not symlinked by any live worktree')
            )

    cas_dir = repo_cache / 'content_addressable' / 'sha256'
    if cas_dir.is_dir():
        live_digests = referenced_sha256s(workspace, current_base)
        for entry in sorted(cas_dir.iterdir()):
            if not entry.is_dir():
                continue
            blob = entry / 'file'
            size = blob.stat().st_size if blob.is_file() else tree_bytes(entry)
            mtime = blob.stat().st_mtime if blob.is_file() else entry.stat().st_mtime
            if entry.name not in live_digests:
                if mtime <= cas_cutoff:
                    plan.candidates.append(
                        Candidate('unreferenced_download', entry, size, 'sha256 not pinned in workspace or lockfile')
                    )
            elif prune_ipsw_raw and size >= IPSW_RAW_MIN_BYTES:
                plan.candidates.append(
                    Candidate('ipsw_raw_download', entry, size, 'raw >512 MiB cached download (--prune-ipsw-raw)')
                )

    return plan


def _remove_tree(path: Path) -> None:
    if path.is_symlink() or path.is_file():
        path.unlink(missing_ok=True)
        return
    for root, dirs, files in os.walk(path):
        for name in dirs:
            p = Path(root) / name
            if not p.is_symlink():
                try:
                    p.chmod(p.stat().st_mode | 0o700)
                except OSError:
                    pass
        for name in files:
            p = Path(root) / name
            if not p.is_symlink():
                try:
                    p.chmod(p.stat().st_mode | 0o600)
                except OSError:
                    pass
    shutil.rmtree(path, ignore_errors=False)


def apply_plan(plan: Plan, *, bazel: str = 'bazel') -> None:
    for base, ws in plan.idle_servers:
        subprocess.run([bazel, f'--output_base={base}', 'shutdown'], cwd=ws, capture_output=True, check=False)
    for item in plan.candidates:
        if item.category == 'orphaned_output_base' and server_running(item.path):
            subprocess.run([bazel, f'--output_base={item.path}', 'shutdown'], capture_output=True, check=False)
        _remove_tree(item.path)


def print_plan(plan: Plan, *, apply: bool) -> None:
    by_cat: dict[str, list[Candidate]] = {}
    for item in plan.candidates:
        by_cat.setdefault(item.category, []).append(item)
    total = sum(item.apparent_bytes for item in plan.candidates)
    verb = 'Removed' if apply else 'Reclaimable (dry-run; pass --apply to delete)'
    print(f'{verb}: {format_bytes(total)} apparent across {len(plan.candidates)} items')
    for cat, items in sorted(by_cat.items()):
        cat_total = sum(i.apparent_bytes for i in items)
        print(f'  {cat}: {len(items)} items, {format_bytes(cat_total)}')
        for item in sorted(items, key=lambda x: -x.apparent_bytes)[:8]:
            print(f'    {format_bytes(item.apparent_bytes):>10s}  {item.path}  ({item.reason})')
    if plan.idle_servers:
        action = 'Shut down' if apply else 'Would shut down'
        print(f'  {action} {len(plan.idle_servers)} idle Bazel servers from other worktrees:')
        for base, ws in plan.idle_servers:
            print(f'    {base.name[:10]}  ({ws})')


def default_bazel_user_root() -> Path:
    user = os.environ.get('USER', 'user')
    if sys.platform == 'darwin':
        return Path.home() / 'Library/Caches/bazel' / f'_bazel_{user}'
    return Path.home() / '.cache/bazel' / f'_bazel_{user}'


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--apply', action='store_true', help='delete reclaimable entries instead of dry-run')
    parser.add_argument(
        '--min-age-hours',
        type=float,
        default=24.0,
        help='keep stale repo_contents_cache entries newer than this many hours (default: 24)',
    )
    parser.add_argument(
        '--cas-min-age-days',
        type=float,
        default=14.0,
        help='keep unreferenced content_addressable downloads newer than this many days (default: 14)',
    )
    parser.add_argument(
        '--prune-ipsw-raw',
        action='store_true',
        help='also remove >512 MiB raw downloads from content_addressable (re-fetched if needed for //:image)',
    )
    parser.add_argument(
        '--stop-idle-servers',
        action='store_true',
        help='shut down running Bazel servers belonging to other worktrees',
    )
    parser.add_argument(
        '--repo-cache',
        type=Path,
        default=Path.home() / 'Library/Caches/switch-ios-bazel/repository',
        help='path to --repository_cache',
    )
    parser.add_argument('--bazel-user-root', type=Path, default=default_bazel_user_root())
    parser.add_argument('--workspace', type=Path, default=None)
    args = parser.parse_args(argv)

    workspace = args.workspace or Path(os.environ.get('BUILD_WORKSPACE_DIRECTORY') or Path.cwd())
    plan = build_plan(
        workspace,
        args.repo_cache,
        args.bazel_user_root,
        min_age_hours=args.min_age_hours,
        cas_min_age_days=args.cas_min_age_days,
        prune_ipsw_raw=args.prune_ipsw_raw,
        stop_idle_servers=args.stop_idle_servers,
    )
    if args.apply:
        apply_plan(plan)
    print_plan(plan, apply=args.apply)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
