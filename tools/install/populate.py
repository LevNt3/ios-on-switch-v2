"""What goes into the composed container's Data and Preboot volumes, mounted on the Mac.

Who owns each file goes to an owner sink (owners.py): a Journal given offline after a run as the user, or Immediate
for a run as root; None leaves owners alone (an unprivileged test, not bootable).

Data     the System volume's /private/var (once), mobile's Preferences, the boot package's overlay, the Metal bundle
         (its stager, as //deploy:sd --stage-gpu) and the shader seed
Preboot  the two cryptex images, checked against the IPSW pins
"""

import concurrent.futures
import os
import shutil
import sys
from collections.abc import Sequence
from pathlib import Path

from tools.common import files, hashing
from tools.install import cryptex_record, host, linearize, owners as ownership, progress

SKIP = ('.fseventsd', '.Spotlight-V100', '.Trashes')


def seed_data(system: Path, data: Path, owners: ownership.Owners | None, log: host.Log, reseed: bool = False) -> None:
    if (data / 'mobile').is_dir() and not reseed:
        log('data: already seeded (mobile/ exists); kept (--reseed-data replaces it)')
        return
    entries = [p for p in data.iterdir() if p.name not in SKIP]
    if entries:
        if not reseed:
            raise host.HostError('Data is not empty but has no mobile/: refusing to merge (use --reseed-data)')
        log('data: --reseed-data: clearing', len(entries), 'entries')
        for p in entries:
            if p.is_dir() and not p.is_symlink():
                shutil.rmtree(p)
            else:
                p.unlink()
    start = shutil.disk_usage(data).used
    with progress.step(
        'data: seeding from System /private/var',
        allocated(system / 'private/var'),
        probe=lambda: shutil.disk_usage(data).used - start,
    ):
        host.run(
            'ditto',
            '--rsrc',
            '--extattr',
            '--acl',
            '--preserveHFSCompression',
            '--nocache',
            str(system / 'private/var'),
            str(data),
            log=log,
        )
    prefs = data / 'mobile/Library/Preferences'
    prefs.mkdir(parents=True, exist_ok=True)
    data.chmod(0o755)
    if owners:
        owners.set(data, 0, 0, 0o755)
        for p in (data / 'mobile/Library', prefs):
            owners.set(p, 501, 501)
    log(
        'data: seeded from System /private/var ({} entries){}'.format(
            sum(1 for _ in data.rglob('*')), '' if owners else ' WITHOUT owners (unprivileged test: not bootable)'
        )
    )


def allocated(root: Path) -> int:
    """Return the bytes the files below `root` take on disk (compressed files count as stored)."""
    return sum(
        os.lstat(os.path.join(directory, name)).st_blocks * 512
        for directory, _, names in os.walk(root)
        for name in names
    )


def cryptex_images(
    spec: dict, pins: dict, sources: dict[str, str | Path], expected: dict[str, str] | None = None
) -> dict[str, tuple[Path, str]]:
    """Return {member: (image, sha256)} for the cryptexes the spec lists.

    `sources`: {"system_cryptex": path, "app_cryptex": path}; `expected`: {member: sha256} for rebuilt images, which
    the IPSW pins do not describe.
    """
    expected = expected or {}
    images = {}
    for item in spec['cryptexes']:
        member = item['member']
        images[member] = (Path(sources[member]), expected.get(member) or pins['members'][member]['content_sha256'])
    return images


def stage_cryptexes(
    preboot: Path, spec: dict, images: dict[str, tuple[Path, str]], owners: ownership.Owners | None, log: host.Log
) -> None:
    """Stage the cryptex images (cryptex_images) into Preboot, each checked against its sha256 and recorded."""
    for item in spec['cryptexes']:
        member = item['member']
        source, want = images[member]
        relative = item['path'][len('/private/preboot/') :]
        if Path(relative).name != source.name:
            raise host.HostError('{}: the kernel opens {}, the image is {}'.format(member, item['path'], source))
        target = preboot / relative
        if cryptex_record.read(target) == want or (
            target.is_file() and target.stat().st_size == source.stat().st_size and hashing.sha256_file(target) == want
        ):
            cryptex_record.write(target, want)
            if owners:
                owners.set(cryptex_record.path(target), 0, 0, 0o644)
            log(f'preboot: {relative} unchanged')
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        with (
            files.replacing(target) as partial,
            progress.step(f'preboot: staging {source.name}', 2 * source.stat().st_size),
        ):
            host.copy_file_parallel(source, partial)
            if hashing.sha256_file(partial, progress.advance) != want:
                raise host.HostError(f'{relative}: copy does not match its sha256')
        target.chmod(0o644)
        cryptex_record.write(target, want)
        if owners:
            owners.set(preboot, 0, 0, 0o755)
            owners.set(target.parent, 0, 0)
            owners.set(target, 0, 0, 0o644)
            owners.set(cryptex_record.path(target), 0, 0, 0o644)
        log(f'preboot: {relative} staged ({source.stat().st_size} bytes)')
    host.run('sync')


def stage_gpu(data: Path, stager: str, gpu_base: str, log: host.Log) -> None:
    with progress.step('gpu: staging the Metal bundle'):
        result = host.stream([sys.executable, stager, str(data), '--build', str(gpu_base), '--progress'], progress.ours)
    log('gpu:', (result.stdout + result.stderr).strip())
    if result.returncode:
        raise host.HostError('the Metal bundle was not staged')


def merge_tree(source: str | Path, target: Path, owners: ownership.Owners | None, log: host.Log, what: str) -> None:
    """Copy `source` onto `target` (directories merged, files replaced): directories 0755, files 0644, root's."""
    source_root = Path(source)
    target_root = Path(target)
    paths = sorted(source_root.rglob('*'))
    entries: list[tuple[Path, bool]] = []
    file_jobs: list[tuple[Path, Path, int]] = []
    for path in paths:
        destination = target_root / path.relative_to(source_root)
        is_dir = path.is_dir()
        entries.append((destination, is_dir))
        if is_dir:
            destination.mkdir(exist_ok=True)
            destination.chmod(0o755)
        else:
            file_jobs.append((path, destination, path.stat().st_size))

    def copy_one(src: Path, dst: Path, size: int) -> int:
        shutil.copyfile(src, dst)
        dst.chmod(0o644)
        return size

    with progress.step(f'{what}: copying', sum(size for _, _, size in file_jobs)):
        if len(file_jobs) <= 1:
            for src, dst, size in file_jobs:
                progress.advance(copy_one(src, dst, size))
        else:
            workers = min(len(file_jobs), os.cpu_count() or 4)
            with concurrent.futures.ThreadPoolExecutor(workers) as pool:
                futures = [pool.submit(copy_one, src, dst, size) for src, dst, size in file_jobs]
                try:
                    for done in concurrent.futures.as_completed(futures):
                        progress.advance(done.result())
                finally:
                    for pending in futures:
                        pending.cancel()
    if owners:
        for destination, is_dir in entries:
            owners.set(destination, 0, 0, 0o755 if is_dir else 0o644)
    log(f'{what}: {len(file_jobs)} files')


def _preboot_order(spec: dict | None) -> tuple[str, ...]:
    if not spec:
        return ()
    return tuple(item['path'].removeprefix('/private/preboot/') for item in spec.get('cryptexes', ()))


def optimize_layout(
    data: Path | None,
    preboot: Path | None,
    log: host.Log,
    *,
    traces: Sequence[Path] = (),
    spec: dict | None = None,
) -> dict[str, linearize.LinearizeReport]:
    """Linearize hot-boot files on mounted writable Data and Preboot volumes in launch order."""
    reports: dict[str, linearize.LinearizeReport] = {}
    if data is not None:
        reports['data'] = linearize.linearize_volume(
            data,
            traces=traces,
            config=linearize.LinearizeConfig(volume=linearize.VOL_DATA, decompress_zlib=True),
        )
        log(reports['data'].format_summary())
    if preboot is not None:
        reports['preboot'] = linearize.linearize_volume(
            preboot,
            traces=traces,
            config=linearize.LinearizeConfig(
                volume=linearize.VOL_SYSTEM_CRYPTEX,
                decompress_zlib=False,
                preferred_paths=_preboot_order(spec),
            ),
        )
        log(reports['preboot'].format_summary())
    return reports
