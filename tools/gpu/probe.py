#!/usr/bin/env python3
"""Make one bucket of the driver's pipeline pack directly in-process (pack/directbucket.py)."""

import argparse
import hashlib
import os
import re
import shutil
import tempfile
from pathlib import Path

from drivers.TegraGM20BMetal.pack import directbucket

# What the link reads of a bucket (directlink.py)
KEPT = ('records.bin', 'context.log')
CONTENT_NAME = re.compile(r'[0-9a-f]{64}\.metallib')


def fresh(path: Path) -> Path:
    """Return `path` as an empty directory."""
    shutil.rmtree(path, ignore_errors=True)
    path.mkdir(parents=True)
    return path


def content_name(library: Path) -> str:
    return hashlib.sha256(library.read_bytes()).hexdigest() + '.metallib'


def crawled_name(library: Path) -> str:
    if not CONTENT_NAME.fullmatch(library.name):
        raise ValueError(f'{library}: a --data-dir library is named <SHA-256>.metallib')
    return library.name


def library_view(libraries: list[Path], crawled: list[Path], destination: Path) -> Path:
    """Link every library into `destination` as <SHA-256>.metallib, the first of each name.

    `crawled` are a --data-dir's, which the crawl already names so (tools/gpu/shaders/crawl.py, inputs.py embedded).
    """
    destination.mkdir()
    named = [(content_name(source), source) for source in libraries]
    named += [(crawled_name(source), source) for source in crawled]
    for name, source in named:
        target = destination / name
        if not target.exists():
            target.symlink_to(source.resolve())
    return destination


def _merged_root(target: Path, roots: list[Path]) -> Path:
    if len(roots) == 1:
        return roots[0].resolve()
    target.mkdir(parents=True, exist_ok=True)
    overlay_names: dict[str, list[Path]] = {}
    for overlay in roots[1:]:
        if overlay.is_dir():
            for entry in sorted(overlay.iterdir()):
                overlay_names.setdefault(entry.name, []).append(entry)
    base = roots[0]
    if base.is_dir():
        for entry in sorted(base.iterdir()):
            if entry.name not in overlay_names:
                (target / entry.name).symlink_to(entry.resolve())
            elif entry.is_dir():
                _merged_root(target / entry.name, [entry, *overlay_names.pop(entry.name)])
    for name, entries in overlay_names.items():
        if len(entries) == 1:
            (target / name).symlink_to(entries[0].resolve())
        else:
            _merged_root(target / name, entries)
    return target


def probe(args: argparse.Namespace, work: Path) -> None:
    out = fresh(Path(args.out).resolve())
    is_own: bool | None = True if args.own else (False if args.no_own else None)
    if is_own is False and not directbucket.has_state_lines(Path(args.lines)):
        (out / 'records.bin').write_bytes(b'')
        print(f'make_pack: {out.name}: empty unit, skipped directpack')
        return
    shutil.copyfile(args.lines, out / 'corpus.log')
    crawled = sorted(p for d in args.data_dir if Path(d).is_dir() for p in Path(d).glob('*.metallib'))
    data = library_view([Path(p) for p in args.data], crawled, work / 'data')
    roots = [p for p in ([Path(args.root)] if args.root else []) + [Path(p) for p in args.overlay_root] if p.is_dir()]
    root_path: Path | None = _merged_root(work / 'root', roots) if roots else None
    env = directbucket.probe_env(root=root_path, data_libs=data)
    env['PATH'] = '/usr/bin:/bin'
    env['ZERO_AR_DATE'] = '1'
    env['HOME'] = str(work / 'home')
    env['TMPDIR'] = os.environ.get('TMPDIR', str(work))
    output = directbucket.bucket(Path(args.raw).resolve(), out, Path(args.qc).resolve(), env, is_own=is_own)
    print(output.rstrip())
    for path in out.iterdir():
        if path.is_file() and path.name not in KEPT:
            path.unlink()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('raw', 'qc', 'lines', 'out'):
        parser.add_argument('--' + name, required=True)
    parser.add_argument('--root')
    parser.add_argument('--overlay-root', action='append', default=[])
    parser.add_argument('--data-dir', action='append', default=[])
    parser.add_argument('--data', action='append', default=[])
    parser.add_argument('--own', action='store_true')
    parser.add_argument('--no-own', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='_probe_', dir=Path.cwd()) as tmp:
        work = Path(tmp)
        (work / 'home').mkdir()
        probe(args, work)


if __name__ == '__main__':
    main()
