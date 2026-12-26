#!/usr/bin/env python3
"""Reproducibility check: build the targets twice from scratch and compare every output file bit for bit.

The builds use two fresh output bases and --config=reproducible-check (no disk or remote cache).

    bazel run //tools/repro:check                      # //:kernel //:boot //:gpu
    bazel run //tools/repro:check -- //:kernel         # just these
    bazel run //tools/repro:check -- --keep            # keep the two output bases (under $TMPDIR) afterwards

Each build compiles everything (XNU, every driver, both Rust bridges): expect 10+ minutes and ~2 GB per output base
while it runs. Prints the "INFO: Elapsed / processes" lines of both builds and the comparison.
"""

import argparse
import concurrent.futures
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def _sha256_file(path: Path) -> str:
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def outputs(bazel: str, base: str, workspace: str, targets: list[str], flags: list[str]) -> dict[str, str]:
    files = {}
    query = subprocess.run(
        [
            bazel,
            '--output_base=' + base,
            'cquery',
            *flags,
            '--output=files',
            ' + '.join(targets),
        ],
        cwd=workspace,
        capture_output=True,
        text=True,
        check=True,
    )
    exec_root = subprocess.run(
        [bazel, '--output_base=' + base, 'info', 'execution_root'],
        cwd=workspace,
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()
    for line in query.stdout.split():
        path = Path(exec_root, line)
        items = [p for p in path.rglob('*') if p.is_file()] if path.is_dir() else [path]
        for p in items:
            files[str(p.relative_to(exec_root))] = _sha256_file(p)
    return files


def compare(a: dict[str, str], b: dict[str, str]) -> int:
    differ = sorted(k for k in set(a) | set(b) if a.get(k) != b.get(k))
    print(f'{len(a)} output files, {len(differ)} differ')
    for k in differ[:50]:
        print('  differs:', k)
    if not differ:
        for k, digest in sorted(a.items())[:50]:
            print(digest, k)
    return int(bool(differ))


def _shutdown_and_clean(bazel: str, base: Path, workspace: str) -> None:
    if not base.exists():
        return
    subprocess.run(
        [bazel, '--output_base=' + str(base), 'shutdown'],
        cwd=workspace,
        capture_output=True,
        check=False,
    )
    shutil.rmtree(base, ignore_errors=True)


def _run_build(
    n: int,
    bazel: str,
    scratch: Path,
    workspace: str,
    targets: list[str],
    flags: list[str],
    keep: bool,
) -> tuple[dict[str, str], list[str], str | None]:
    base = scratch / f'base{n}'
    build = subprocess.run(
        [
            bazel,
            '--output_base=' + str(base),
            'build',
            *flags,
            '--execution_log_compact_file=' + str(scratch / f'exec{n}.zst'),
            *targets,
        ],
        cwd=workspace,
        capture_output=True,
        text=True,
        check=False,
    )
    lines = [
        f'build {n}: {line}'
        for line in build.stderr.splitlines()
        if line.startswith('INFO: Elapsed') or ' processes' in line
    ]
    if build.returncode:
        return {}, lines, build.stderr[-4000:]
    result = outputs(bazel, str(base), workspace, targets, flags)
    if not keep:
        _shutdown_and_clean(bazel, base, workspace)
    return result, lines, None


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('targets', nargs='*', default=['//:kernel', '//:boot', '//:gpu'])
    parser.add_argument('--keep', action='store_true')
    parser.add_argument('--remote-only', action='store_true', help='use remote workers for both cold builds')
    args = parser.parse_args()
    workspace = os.environ.get('BUILD_WORKSPACE_DIRECTORY') or sys.exit('run with bazel run')
    bazel = os.environ.get('BAZEL', 'bazel')
    scratch = Path(tempfile.mkdtemp(prefix='switch-repro-'))
    flags = ['--config=reproducible-check', '--experimental_convenience_symlinks=ignore']
    if args.remote_only:
        flags += [
            '--config=agent',
            '--spawn_strategy=remote',
            '--strategy=AssetCatalogCompile=remote',
            '--strategy=BootstrapSources=remote',
            '--strategy=ImagePack=remote',
            '--strategy=Pretranslate=remote',
            '--strategy=TranslatedCryptex=remote',
            '--noremote_local_fallback',
        ]
    failed = True
    try:
        if args.remote_only:
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                futures = [
                    pool.submit(_run_build, n, bazel, scratch, workspace, args.targets, flags, args.keep)
                    for n in (1, 2)
                ]
                runs = [future.result() for future in futures]
        else:
            runs = []
            for n in (1, 2):
                run = _run_build(n, bazel, scratch, workspace, args.targets, flags, args.keep)
                runs.append(run)
                for line in run[1]:
                    print(line)
                if run[2] is not None:
                    sys.exit(run[2])
        if args.remote_only:
            for _, lines, _ in runs:
                for line in lines:
                    print(line)
            for _, _, error in runs:
                if error is not None:
                    sys.exit(error)
        code = compare(runs[0][0], runs[1][0])
        failed = bool(code)
        sys.exit(code)
    finally:
        if not args.keep:
            for n in (1, 2):
                _shutdown_and_clean(bazel, scratch / f'base{n}', workspace)
            if failed:
                print(f'exec logs kept in {scratch}', file=sys.stderr)
            else:
                shutil.rmtree(scratch, ignore_errors=True)


if __name__ == '__main__':
    main()
