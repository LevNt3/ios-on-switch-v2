"""iOS 27's user space, translated to plain arm64 (//translate/arm64e/pretranslate), placed while the image is composed.

Bazel makes each role's delta (delta.py) from its mounted volume (install/translated.bzl). The SystemOS cryptex goes
last: the prebuilt loaders in its dyld cache check the binaries of every volume by cdhash, so its run takes the cdhash
pairs the System volume's and the App cryptex's runs wrote, or each launch falls back to a slower loader.

The System volume stays sealed as Apple shipped it. Its translated files go to Data under Switch/pretranslated, at
their System paths, its own tree because a deploy replaces Switch/overlay whole; the kernel shows them at those paths
from the tree's own index (overlay_index.py), made from Switch/pretranslated.json and the files' ids once they are
placed.
"""

import concurrent.futures
import json
import os
import shutil
import stat
from collections.abc import Callable
from pathlib import Path

from tools.common import files, hashing
from tools.install import delta, host, overlay_index, owners as ownership, progress, renamed

OVERLAY = renamed.DATA_FOLDER + '/pretranslated'
OVERLAY_MANIFEST = OVERLAY + '.json'
OVERLAY_INDEX = OVERLAY + '/' + overlay_index.NAME
OVERLAY_ORIGINALS = OVERLAY + '/' + overlay_index.ORIGINALS_NAME
# installd verifies each staged system app against Apple's detached signature (/System/Library/AppSignatures), whose
# CodeDirectory hashes the original executable's pages: Data's copies keep Apple's bytes, the translations go to the
# tree, root's (the System volume gives them mobile's owner), and the kernel finds them by the original's CDHash.
STAGED_APPS = '/private/var/staged_system_apps/'
COMPRESSED = 0x20

ORDER = ('os', 'app_cryptex', 'system_cryptex')
SystemStat = Callable[[str], os.stat_result]
# What the boot package needs of a run (trust modules, the device tree's list of translated cache cdhashes).
KEPT = ('{role}.trustcache', '{role}.cdhash-pairs', 'a64x-cache-pretranslated.bin')
# The boot package's own translations of files the tree holds, {System path: CDHash}, pinned beside the trust modules
# (ipsw/pretranslated/<kind>/os.updates.json): what a deploy puts under UPDATES (tools/deploy/translated_tree.py).
UPDATES_PINS = '{role}.updates.json'
UPDATES = renamed.DATA_FOLDER + '/pretranslated-updates'
UPDATES_LIST = 'updates.json'


def _cdhash(cdhash: list[str]) -> bytes:
    return bytes.fromhex(cdhash[0]) if cdhash else b'\x00' * overlay_index.CDHASH


def _owner(e: dict, original: os.stat_result) -> tuple[int, int]:
    return (0, 0) if e['path'].startswith(STAGED_APPS) else (original.st_uid, original.st_gid)


def _place_file(root: Path, e: dict, original: os.stat_result) -> tuple[Path, int]:
    target = root / e['path'].lstrip('/')
    target.parent.mkdir(parents=True, exist_ok=True)
    with files.replacing(target) as partial:
        copied, digest = hashing.copy_and_sha256(e['source'], partial)
        if digest != e['sha256_out']:
            raise host.HostError(f'{e["path"]}: the translated file does not match its manifest')
    target.chmod(original.st_mode & 0o7777)
    return target, copied


def _place(root: Path, e: dict, original: os.stat_result) -> Path:
    """Copy e's translated file to its System path below root, with the System file's mode."""
    target, copied = _place_file(root, e, original)
    progress.advance(copied)
    return target


def carried_updates(
    delta_dir: Path, role: str, pinned: dict[str, str], out: Path, manifest: Path | None = None
) -> None:
    """Copy the delta's translations of the files `pinned` names ({System path: CDHash}) to out/<path>, with the list.

    A translation with any other CDHash means the pins are older than the edits: regenerate the update list.
    """
    manifest_path = Path(delta_dir) / f'{role}.manifest.json' if manifest is None else Path(manifest)
    entries = {e['path']: e for e in delta.load(manifest_path, root=Path(delta_dir))}
    out_root = Path(out)
    jobs: list[tuple[Path, Path]] = []
    for path, cdhash in sorted(pinned.items()):
        e = entries.get(path)
        if e is None:
            raise host.HostError(f"{path}: {role}'s translation has no such file")
        if e.get('cdhash') != [cdhash]:
            raise host.HostError(
                f"{path}: this translation's CDHash is {e.get('cdhash')}, the pinned update list says {cdhash}: "
                f'regenerate ipsw/pretranslated/<kind>/{UPDATES_PINS.format(role=role)} with the trust modules'
            )
        target = out_root / path.lstrip('/')
        target.parent.mkdir(parents=True, exist_ok=True)
        jobs.append((e['source'], target))

    def copy_one(src: Path, dst: Path) -> None:
        shutil.copyfile(src, dst)
        dst.chmod(0o755)

    if len(jobs) <= 1:
        for src, dst in jobs:
            copy_one(src, dst)
    else:
        with concurrent.futures.ThreadPoolExecutor(min(len(jobs), os.cpu_count() or 4)) as pool:
            list(pool.map(lambda pair: copy_one(*pair), jobs))
    out_root.mkdir(parents=True, exist_ok=True)
    (out_root / UPDATES_LIST).write_text(json.dumps(dict(sorted(pinned.items())), indent=1) + '\n')


def _resolve_overlay_entries(
    root: Path, system: SystemStat, entries: list[dict]
) -> tuple[list[tuple[dict, os.stat_result]], list[tuple[int, dict, os.stat_result]]]:
    resolved: list[tuple[dict, os.stat_result]] = []
    unique_by_ino: dict[int, dict] = {}
    unique_jobs: list[tuple[int, dict, os.stat_result]] = []
    for e in entries:
        original = system(e['path'])
        if not stat.S_ISREG(original.st_mode):
            raise host.HostError(f'{e["path"]}: not a regular file on the System volume')
        resolved.append((e, original))
        first = unique_by_ino.get(original.st_ino)
        if first is not None:
            if (first['sha256_out'], first.get('cdhash')) != (e['sha256_out'], e.get('cdhash')):
                raise host.HostError(f'{first["path"]} and {e["path"]} are one System file translated two ways')
            continue
        unique_by_ino[original.st_ino] = e
        unique_jobs.append((original.st_ino, e, original))
        (root / e['path'].lstrip('/')).parent.mkdir(parents=True, exist_ok=True)
    return resolved, unique_jobs


def _place_unique_entries(root: Path, unique_jobs: list[tuple[int, dict, os.stat_result]]) -> dict[int, Path]:
    work = sum(e['source'].stat().st_size for _, e, _ in unique_jobs)
    placed_targets: dict[int, Path] = {}
    with progress.step('System: placing the translated files on Data', work):
        if len(unique_jobs) <= 1:
            for ino, e, original in unique_jobs:
                target, copied = _place_file(root, e, original)
                placed_targets[ino] = target
                progress.advance(copied)
            return placed_targets
        workers = min(len(unique_jobs), os.cpu_count() or 4)
        with concurrent.futures.ThreadPoolExecutor(workers) as pool:
            futures = {pool.submit(_place_file, root, e, original): ino for ino, e, original in unique_jobs}
            try:
                for done in concurrent.futures.as_completed(futures):
                    target, copied = done.result()
                    placed_targets[futures[done]] = target
                    progress.advance(copied)
            finally:
                for pending in futures:
                    pending.cancel()
    return placed_targets


class Deltas:
    """iOS 27's deltas, made by Bazel (install/translated.bzl), and what of them the boot package keeps."""

    def __init__(self, dirs: dict[str, str | Path], kept: Path, log: host.Log) -> None:
        """`dirs`: {role: the role's delta directory}; `kept`: where keep() puts the files the boot package pins."""
        unknown = set(dirs) - set(ORDER)
        if unknown:
            raise host.HostError(f'unknown pretranslate roles: {sorted(unknown)}')
        self.dirs, self.kept, self.log = {r: Path(d) for r, d in dirs.items()}, Path(kept), log

    def __contains__(self, role: str) -> bool:
        return role in self.dirs

    def entries(self, role: str) -> list[dict]:
        """Return the role's delta, ready for delta.apply; its files are Bazel's and are only read."""
        entries = delta.load(self.dirs[role] / f'{role}.manifest.json')
        self.log(f'{role}: {len(entries)} files translated')
        return entries

    def keep(self) -> None:
        if self.kept.exists():
            shutil.rmtree(self.kept)
        self.kept.mkdir(parents=True)
        for role, directory in sorted(self.dirs.items()):
            for name in KEPT:
                path = directory / name.format(role=role)
                if path.is_file():
                    shutil.copyfile(path, self.kept / path.name)

    def artifacts(self) -> list[Path]:
        return sorted(self.kept.iterdir()) if self.kept.is_dir() else []

    def check_pins(self, pins: dict[str, str]) -> None:
        """Compare the kept files with the ones the boot package was built with ({name: sha256}).

        A translation that made other trust modules or another cache list would not run on the kernel.
        """
        kept = {p.name: p for p in self.artifacts()}
        # The update list is no delta's output: //install:pretranslated_updates checks it against the delta.
        updates = {UPDATES_PINS.format(role=role) for role in ORDER}
        wrong = [
            name
            for name, digest in sorted(pins.items())
            if name not in updates and (name not in kept or hashing.sha256_file(kept[name]) != digest)
        ]
        if wrong:
            raise host.HostError(
                'this translation differs from the pinned one the boot package carries: {}'.format(', '.join(wrong))
            )
        self.log(f'pretranslate: {len(pins)} files match the pins')

    def _originals(self, translated: list[bytes]) -> list[tuple[bytes, bytes]]:
        """Return (original, translation) for each translated CDHash, from the os role's pairs."""
        pairs = (self.dirs['os'] / 'os.cdhash-pairs').read_text().split('\n')
        original_of = {bytes.fromhex(new): bytes.fromhex(old) for old, new in (line.split() for line in pairs if line)}
        missing = [cdhash.hex() for cdhash in translated if cdhash not in original_of]
        if missing:
            raise host.HostError(f'staged system app translations without an original CDHash: {missing[:3]}')
        return [(original_of[cdhash], cdhash) for cdhash in translated]

    def _write_tables(self, data: Path, ids: list, directories: list[Path]) -> list[Path]:
        """Write the kernel's index of the tree and, for staged system apps, .originals; return the files written."""
        staged = [cdhash for path, _, _, cdhash in ids if path.startswith(STAGED_APPS)]
        tables = [data / OVERLAY_INDEX]
        tables[0].write_bytes(overlay_index.encode(ids, [os.lstat(d).st_ino for d in directories]))
        if staged:
            tables.append(data / OVERLAY_ORIGINALS)
            tables[1].write_bytes(overlay_index.encode_originals(self._originals(staged)))
        for table in tables:
            table.chmod(0o644)
        return tables

    def overlay_system(
        self, data: Path, system: SystemStat, entries: list[dict], owners: ownership.Owners | None
    ) -> dict:
        """Place the System volume's translated files on Data (OVERLAY); return their manifest.

        `system(path)` is the System file's lstat, from a mount that shows its owners. Each translated file gets its
        System file's owner, mode and flags, then the manifest and the kernel's index made from it go beside them; the
        manifest is also kept for the boot package. Every file and directory of the tree ends root's and
        system-immutable: the device's kernel refuses any change to the tree anyway, the flag is a second layer.

        Hard links of one System file get one Data file, placed at the first of their paths, and an index entry for
        each path. A link on Data would give the kernel's redirect a Data file whose parent changes with each lookup.
        The staged system apps' translations also get .originals, from the role's CDHash pairs.
        """
        root = Path(data) / OVERLAY
        resolved, unique_jobs = _resolve_overlay_entries(root, system, entries)
        placed_targets = _place_unique_entries(root, unique_jobs)
        files, ids, placed = [], [], []
        by_inode: dict[int, tuple[int, dict]] = {}
        for e, original in resolved:
            ino = original.st_ino
            if ino not in by_inode:
                target = placed_targets[ino]
                placed.append((target, original, e))
                data_id = os.lstat(target).st_ino
                record = {
                    'trust': True,
                    'mode': f'{original.st_mode & 0o7777:04o}',
                    'sha256': e['sha256_out'],
                    'cdhash': e.get('cdhash', []),
                }
                by_inode[ino] = (data_id, record)
            else:
                data_id, record = by_inode[ino]
            ids.append((e['path'], ino, data_id, _cdhash(e.get('cdhash') or [])))
            files.append({'path': e['path'], **record})
        manifest = {'files': files}
        text = json.dumps(manifest, indent=1) + '\n'
        root.mkdir(parents=True, exist_ok=True)
        (Path(data) / OVERLAY_MANIFEST).write_text(text)
        self.kept.mkdir(parents=True, exist_ok=True)
        (self.kept / 'os.overlay.json').write_text(text)
        directories = [root, *(p for p in root.rglob('*') if p.is_dir())]
        for directory in directories:
            directory.chmod(0o755)
        tables = self._write_tables(Path(data), ids, directories)
        if owners:
            for target, original, e in placed:
                flags = (original.st_flags & ~COMPRESSED) | stat.SF_IMMUTABLE
                owners.set(target, *_owner(e, original), original.st_mode & 0o7777, flags)
            for table in tables:
                owners.set(table, 0, 0, 0o644, stat.SF_IMMUTABLE)
            for directory in reversed(directories):
                owners.set(directory, 0, 0, 0o755, stat.SF_IMMUTABLE)
        self.log(f'System: {len(files)} translated files on Data under {OVERLAY}')
        return manifest
