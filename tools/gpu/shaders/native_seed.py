"""Build native record buckets independently of the runtime stack, stamp the seed, then pack it for the device."""

import argparse
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import tempfile
from collections import Counter
from pathlib import Path

from tools.gpu.shaders import seedpack

DERIVED = '# derived'


def _link_merged_root(target: Path, roots: list[Path]) -> None:
    if len(roots) == 1:
        target.symlink_to(roots[0].absolute())
        return
    target.mkdir(parents=True, exist_ok=True)
    # Symlink base top-level entries except ones also populated by an overlay, which get merged recursively.
    overlay_names: dict[str, list[Path]] = {}
    for overlay in roots[1:]:
        if overlay.is_dir():
            for entry in sorted(overlay.iterdir()):
                overlay_names.setdefault(entry.name, []).append(entry)
    base = roots[0]
    if base.is_dir():
        for entry in sorted(base.iterdir()):
            if entry.name not in overlay_names:
                (target / entry.name).symlink_to(entry.absolute())
            elif entry.is_dir():
                _link_merged_root(target / entry.name, [entry, *overlay_names.pop(entry.name)])
    for name, entries in overlay_names.items():
        if len(entries) == 1:
            (target / name).symlink_to(entries[0].absolute())
        else:
            _link_merged_root(target / name, entries)


def store_view(
    store: Path,
    root: Path | None,
    by_sha: dict[str, str],
    embedded: list[Path],
    overlay_roots: list[Path] | None = None,
) -> None:
    """Lay out the library store native-seed reads: root/ and data/<sha256>.metallib."""
    (store / 'data').mkdir(parents=True)
    roots = [p for p in ([root] if root is not None else []) + list(overlay_roots or ()) if p.is_dir()]
    if roots:
        _link_merged_root(store / 'root', roots)
    else:
        (store / 'root').mkdir(parents=True, exist_ok=True)
    for digest, path in by_sha.items():
        (store / 'data' / (digest + '.metallib')).symlink_to(Path(path).absolute())
    for source in embedded:
        if source.suffix == '.metallib':
            library = source.read_bytes()
        else:
            text = source.read_text()
            library = bytes(
                int(b, 16) for b in re.findall(r'0x([0-9a-fA-F]{2})', text[text.index('{') : text.rindex('}')])
            )
        (store / 'data' / (hashlib.sha256(library).hexdigest() + '.metallib')).write_bytes(library)


def place(source: Path, target: Path) -> None:
    """Put a tool where the run expects it: a hard link to the input, a copy where the file system refuses one."""
    try:
        os.link(os.path.realpath(source), target)
    except OSError:
        shutil.copyfile(source, target)
        target.chmod(0o755)


def run(command: list[Path | str], work: Path) -> None:
    env = {
        'PATH': '/usr/bin:/bin',
        'HOME': str(work / 'home'),
        'TMPDIR': str(work / 'tmp'),
        'DYLD_LIBRARY_PATH': str(work),
        'MESA_SHADER_CACHE_DISABLE': 'true',
    }
    try:
        result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=3600, check=False)
    except OSError as error:
        raise RuntimeError(f'run the native seed tool {command[0]}: {error.strerror} (errno {error.errno})') from error
    if result.returncode:
        output = (result.stdout + result.stderr)[-6000:] or '(it printed nothing)'
        raise RuntimeError(f'native seed tool {command[0]} failed ({result.returncode}) in {work}:\n{output}')


# A compute state's facts alone (kernel_shapes.h factsOnly: kernelharvest's facts lines): the pack takes its answers,
# and the native seed makes no record of it (native_seed_compute.h computeRows)
FACTS_ONLY = 'D ok=1 tg=0,0,0 edge=0,0,0 threads=0 '


def native_lines(lines: list[str]) -> list[str]:
    return [
        line for line in lines if line.startswith(('R ', 'D ')) and ' ok=1 ' in line and not line.startswith(FACTS_ONLY)
    ]


def split_lines(text: str) -> tuple[list[str], list[str]]:
    observed, marker, derived = text.partition(DERIVED + '\n')
    return native_lines(observed.splitlines()), native_lines(derived.splitlines()) if marker else []


# program_pages.h kProgramSlotPage: a slot's entry is whole pages, which the seed pack keeps on pages of their own
SLOT_PAGE_BYTES = 16384


def add_record(row: dict, root: Path, stack: str, artifacts: dict) -> None:
    relative = Path(row['artifact'])
    if relative.parts != (f'rec-{stack}', row['name'] + '.rec'):
        raise ValueError('native record path does not match its stack and key')
    path = root / relative
    try:
        st = path.lstat()
    except OSError as error:
        raise ValueError(f'missing native record: {relative}') from error
    if not stat.S_ISREG(st.st_mode):
        raise ValueError(f'missing native record: {relative}')
    if row['artifact'] not in artifacts:
        artifacts[row['artifact']] = {'bytes': st.st_size}
    for slot in row.get('slots', []):
        relative = Path(slot['path'])
        if relative.parts != (f'rec-{stack}', slot['name'] + '.slot'):
            raise ValueError('native program slot path does not match its stack and bytes')
        path = root / relative
        try:
            st = path.lstat()
        except OSError as error:
            raise ValueError(f'missing native program slot: {relative}') from error
        if not stat.S_ISREG(st.st_mode):
            raise ValueError(f'missing native program slot: {relative}')
        if slot['path'] not in artifacts:
            if st.st_size % SLOT_PAGE_BYTES:
                raise ValueError(f'native program slot of part of a page: {relative}')
            artifacts[slot['path']] = {'bytes': st.st_size}


def region_signatures(line: str) -> dict[int, tuple[list[int], bool]] | None:
    match = re.match(r'D ok=1 tg=(\d+),(\d+),(\d+) edge=(\d+),(\d+),(\d+) threads=([01])(?: |$)', line)
    if not match:
        return None
    values = list(map(int, match.groups()))
    local, edge = values[:3], values[3:6]
    if any(not 0 < n <= 1024 or not 0 <= e < n for n, e in zip(local, edge, strict=True)) or (
        not values[6] and any(edge)
    ):
        return None
    return {
        mask: ([edge[i] if mask & (1 << i) else local[i] for i in range(3)], any(edge))
        for mask in range(8)
        if all(not mask & (1 << i) or edge[i] for i in range(3))
    }


def _operation_groups(records: list[dict]) -> list[list[dict]]:
    groups = {}
    for index, row in enumerate(records):
        identity = (
            (row['source'], row['line'], row['input'], row['derived'])
            if all(key in row for key in ('source', 'line', 'input', 'derived'))
            else ('legacy', index)
        )
        groups.setdefault(identity, []).append(row)
    return list(groups.values())


def _check_compute_regions(rows: list[dict], signatures: dict[int, tuple[list[int], bool]]) -> None:
    actual = {}
    for row in rows:
        mask = row.get('region')
        if type(mask) is not int or mask not in signatures or mask in actual:
            raise ValueError('missing, duplicate or unexpected compute region')
        shape, mode = signatures[mask]
        if row.get('local') != shape or row.get('regionMode') is not mode:
            raise ValueError('compute region shape differs from the original dispatch')
        key = row.get('key')
        if key is not None and (
            f' | tg={shape[0]},{shape[1]},{shape[2]} |' not in key or key.endswith(' | region=1') != mode
        ):
            raise ValueError('compute artifact key differs from its region specialization')
        actual[mask] = row
    if actual.keys() != signatures.keys():
        raise ValueError('native dispatch lacks an expected region')


def _check_provenance(rows: list[dict], kind: str) -> None:
    first = rows[0]
    if kind != 'compute':
        if len(rows) != 1:
            raise ValueError('duplicate native operation')
        return
    signatures = region_signatures(first.get('input', ''))
    whole_refusal = len(rows) == 1 and first['status'] != 'made' and 'region' not in first
    if signatures is not None and not whole_refusal:
        _check_compute_regions(rows, signatures)
    elif len(rows) != 1 or ('input' in first and first['status'] == 'made'):
        raise ValueError('invalid native dispatch provenance')


def _operation_status(rows: list[dict]) -> str:
    statuses = {row['status'] for row in rows}
    if statuses == {'made'}:
        return 'made'
    for value in ('failed', 'missing-library', 'missing-function', 'refused'):
        if value in statuses:
            return value
    raise ValueError('invalid native operation status')


def operation_rows(records: list[dict]) -> list[tuple[dict, str]]:
    operations = []
    for rows in _operation_groups(records):
        first = rows[0]
        kind = first.get('kind', 'render')
        if any(row.get('kind', 'render') != kind for row in rows):
            raise ValueError('native operation has inconsistent record kinds')
        _check_provenance(rows, kind)
        operations.append((first, _operation_status(rows)))
    return operations


def validate_inputs(records: list[dict], inputs: list[tuple[str, list[str], list[str]]]) -> None:
    expected = Counter(
        (source, line, text, derived)
        for source, observed, guesses in inputs
        for derived, lines in ((False, observed), (True, guesses))
        for line, text in enumerate(lines, 1)
    )
    actual = Counter((row['source'], row['line'], row['input'], row['derived']) for row, _ in operation_rows(records))
    if actual != expected:
        raise ValueError('native seed operation provenance differs from its input lines')


def coverage(manifest: dict, expected: int, root: Path, ipsw: str, tools: dict) -> dict:
    if manifest['stack'] != tools['stack'] or manifest['schema'] != 1:
        raise ValueError('native seed and installed compiler identity differ')
    counts: dict[str, Counter] = {'observed': Counter(), 'derived': Counter()}
    variants: dict[str, Counter] = {'observed': Counter(), 'derived': Counter()}
    kinds: dict[str, Counter] = {'render': Counter(), 'compute': Counter()}
    artifacts = {}
    for row, status in operation_rows(manifest['records']):
        tier = 'derived' if row['derived'] else 'observed'
        counts[tier][status] += 1
        kind = row.get('kind', 'render')
        if kind not in kinds:
            raise ValueError(f'unknown native record kind: {kind}')
        if tier == 'observed':
            kinds[kind][status] += 1
    for row in manifest['records']:
        variants['derived' if row['derived'] else 'observed'][row['status']] += 1
        if row['status'] == 'made':
            add_record(row, root, tools['stack'], artifacts)
    actual = sum(counts['observed'].values())
    if actual != expected:
        raise ValueError(f'native seed accounted for {actual} observed render/dispatch states, expected {expected}')
    return {
        'schema': 1,
        'scope': 'resolved-native-render-and-dispatch-records',
        'ipsw': ipsw,
        'stack': tools['stack'],
        'packVersion': manifest['packVersion'],
        'cacheVersion': manifest['cacheVersion'],
        'counts': {key: dict(value) for key, value in counts.items()},
        'kinds': {key: dict(value) for key, value in kinds.items()},
        'variants': {key: dict(value) for key, value in variants.items()},
        'expected_observed': expected,
        'complete': expected > 0 and counts['observed']['made'] == expected,
        'artifacts': artifacts,
    }


def _is_empty_bucket(path: Path) -> bool:
    manifest = json.loads((path / 'manifest.json').read_text())
    if manifest.get('empty') is True:
        if manifest.get('records') != []:
            raise ValueError(f'empty native bucket {path} contains records')
        return True
    return False


def bucket(args: argparse.Namespace, work: Path) -> None:
    observed, derived = split_lines(args.lines.read_text())
    if not observed and not derived:
        args.out.mkdir(parents=True, exist_ok=True)
        (args.out / 'manifest.json').write_text(
            json.dumps({'schema': 1, 'empty': True, 'records': []}, sort_keys=True) + '\n'
        )
        return
    place(args.raw / 'native-seed', work / 'native-seed')
    place(args.raw / 'libmock_iokit.dylib', work / 'libmock_iokit.dylib')
    store_view(
        work / 'store', args.root, json.loads(args.store.read_text()), args.embedded, getattr(args, 'overlay_root', [])
    )
    for name, lines in (('observed', observed), ('derived', derived)):
        (work / f'{name}.log').write_text(''.join(line + '\n' for line in lines))
    run(
        [
            work / 'native-seed',
            '--libs',
            work / 'store',
            args.qc.absolute(),
            '0',
            args.out.absolute(),
            work / 'observed.log',
            '--derived',
            work / 'derived.log',
        ],
        work,
    )
    path = args.out / 'manifest.json'
    manifest = json.loads(path.read_text())
    validate_inputs(
        manifest['records'], [(str(work / 'observed.log'), observed, []), (str(work / 'derived.log'), [], derived)]
    )
    for row in manifest['records']:
        row['source'] = args.lines.name
    path.write_text(json.dumps(manifest, sort_keys=True) + '\n')


def stamp(args: argparse.Namespace, work: Path) -> None:
    place(args.raw / 'native-seed', work / 'native-seed')
    place(args.raw / 'libmock_iokit.dylib', work / 'libmock_iokit.dylib')
    tools = json.loads(args.manifest.read_text())
    non_empty = [path for path in args.bucket if not _is_empty_bucket(path)]
    if not non_empty:
        raise ValueError('cannot stamp native seed: all input buckets are empty')
    run(
        [
            work / 'native-seed',
            '--restamp',
            tools['stack'],
            args.out.absolute(),
            *(path.absolute() for path in non_empty),
        ],
        work,
    )
    manifest = json.loads((args.out / 'manifest.json').read_text())
    inputs = [(path.name, *split_lines(path.read_text())) for path in args.lines]
    validate_inputs(manifest['records'], inputs)
    expected = sum(len(observed) for _, observed, _ in inputs)
    report = coverage(manifest, expected, args.out, args.ipsw, tools)
    (args.out / 'coverage.json').write_text(json.dumps(report, sort_keys=True, indent=1) + '\n')


def pack_lists(manifest: dict) -> dict[str, tuple[int, str]]:
    """Return the made records' {name: (tier, path below the stamped seed)}: 0 observed, 1 derived."""
    records: dict[str, tuple[int, str]] = {}
    for row in manifest['records']:
        if row['status'] != 'made':
            continue
        slots = [(slot['name'], slot['path']) for slot in row.get('slots', [])]
        for name, path in [(row['name'], row['artifact']), *slots]:
            tier, known = int(bool(row['derived'])), records.get(name)
            if known and known[1] != path:
                raise ValueError(f'native seed has two files named {name}')
            records[name] = (min(tier, known[0]) if known else tier, path)
    return records


def pack(args: argparse.Namespace, work: Path) -> None:
    """Pack the stamped seed as the device reads it: <out>/raw-<stack> (kits/SwitchSeedPack).

    Its index names the stack its records were stamped for.
    """
    manifest = json.loads((args.seed / 'manifest.json').read_text())
    records = pack_lists(manifest)
    args.out.mkdir(parents=True, exist_ok=True)
    stack = manifest['stack']
    listing = work / f'rec-{stack}.list'
    listing.write_text(
        ''.join(f'{tier}\t{name}\t{(args.seed / path).absolute()}\n' for name, (tier, path) in sorted(records.items()))
    )
    identity = int(stack, 16).to_bytes(32, 'little').hex()
    out_dir = args.out.absolute() / f'rec-{stack}'
    if args.tool:
        run([args.tool.absolute(), out_dir, '8', identity, listing], work)
    else:
        seedpack.write_from_listing(out_dir, 8, identity, listing)


def check(args: argparse.Namespace) -> None:
    report = json.loads((args.seed / 'coverage.json').read_text())
    if args.strict and not report['complete']:
        raise ValueError(f'native release render/dispatch seed incomplete: {report["counts"]["observed"]}')
    args.out.write_text(
        json.dumps({key: value for key, value in report.items() if key != 'artifacts'}, sort_keys=True) + '\n'
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    steps = parser.add_subparsers(dest='step', required=True)
    for step, names in (
        ('bucket', ('raw', 'store', 'qc', 'lines', 'out')),
        ('stamp', ('raw', 'manifest', 'out')),
        ('pack', ('seed', 'out')),
        ('check', ('seed', 'out')),
    ):
        command = steps.add_parser(step)
        for name in names:
            command.add_argument('--' + name, type=Path, required=True)
    steps.choices['pack'].add_argument('--tool', type=Path)
    steps.choices['bucket'].add_argument('--root', type=Path)
    steps.choices['bucket'].add_argument('--overlay-root', type=Path, action='append', default=[])
    steps.choices['bucket'].add_argument('--embedded', type=Path, action='append', default=[])
    steps.choices['stamp'].add_argument('--bucket', type=Path, action='append', default=[])
    steps.choices['stamp'].add_argument('--lines', type=Path, action='append', default=[])
    steps.choices['stamp'].add_argument('--ipsw', required=True)
    steps.choices['check'].add_argument('--strict', action='store_true')
    args = parser.parse_args()
    if args.step == 'check':
        check(args)
        return
    with tempfile.TemporaryDirectory(prefix='_native_seed_', dir=Path.cwd()) as directory:
        work = Path(directory)
        (work / 'home').mkdir()
        (work / 'tmp').mkdir()
        {'bucket': bucket, 'stamp': stamp, 'pack': pack}[args.step](args, work)


if __name__ == '__main__':
    main()
