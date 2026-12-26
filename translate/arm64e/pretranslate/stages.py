"""Bazel-native staged subcommands for iOS 27 offline arm64e pretranslation."""

import argparse
import json
import os
import shutil
import sys
import tempfile
from pathlib import Path

from tools.common import hashing
from tools.trustcache.trustcache import trust_module
from translate.arm64e.pretranslate import common, extract_volume

SUBCOMMANDS = (
    'extract-volume',
    'macho-shard',
    'edit-keys',
    'pick-edits',
    'pairs',
    'dsc-plan',
    'dsc-apply',
    'reduce',
)

_parse_shards = extract_volume.parse_shards


def _write_json(path: Path, payload: object, *, indent: int | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, indent=indent))


def _walk_files(root: Path) -> list[Path]:
    if not root.is_dir():
        return []
    found = []
    # Bazel's sandbox stages TreeArtifact input files as symlinks; extract-volume already skipped volume symlinks.
    for dirpath, _, names in os.walk(root, followlinks=True):
        for name in names:
            p = Path(dirpath) / name
            if p.is_file():
                found.append(p)
    return sorted(found, key=lambda p: p.relative_to(root))


def cmd_extract_volume(args: argparse.Namespace) -> None:
    extract_volume.extract_volume(
        role=args.role,
        volume=args.volume,
        macho_shards=_parse_shards(args.macho_shard),
        macho_index=args.macho_index,
        dsc=extract_volume.DscOutputs(
            dk_out=args.dk_out,
            dsc_shards=_parse_shards(args.dsc_shard),
            main_dsc_index=args.main_dsc_index,
        ),
    )


def cmd_macho_shard(args: argparse.Namespace) -> None:
    args.out_dir.mkdir(parents=True, exist_ok=True)
    edits_by_path = common.load_edits(args.edits)
    files_root = args.src_dir / 'files'
    sources = _walk_files(files_root)
    if edits_by_path:
        seen = {'/' + p.relative_to(files_root).as_posix() for p in sources}
        missing = sorted(set(edits_by_path) - seen)
        if missing:
            raise SystemExit(f'{args.role}: edit target(s) not found in volume: {", ".join(missing)}')

    version = common.tool_version(args.tool)
    entries = []
    fallbacks = []
    with tempfile.TemporaryDirectory(prefix='switch-macho-shard-') as tmp:
        work = Path(tmp)
        for idx, src in enumerate(sources):
            rel = src.relative_to(files_root)
            vol_path = '/' + rel.as_posix()
            tmp_out = work / f'{idx}.out'
            record = work / f'{idx}.report.json'
            extra_args = (['--no-opt'] if args.no_opt else []) + common.edit_args(edits_by_path.get(vol_path, []))
            r = common.pretranslate_file(args.tool, src, tmp_out, record, extra_args)
            fallbacks.extend(
                {'path': vol_path, 'why': s.get('why', 'unknown')} for s in r['slices'] if s['status'] == 'fallback'
            )
            translated = [s for s in r['slices'] if s['status'] == 'translated']
            if not translated:
                if vol_path in edits_by_path:
                    raise SystemExit(f'{args.role}: edited binary {vol_path} was not translated')
                tmp_out.unlink(missing_ok=True)
                continue
            dst = args.out_dir / 'files' / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.move(str(tmp_out), str(dst))
            entries.append(
                {
                    'path': vol_path,
                    'file': f'{args.shard_name}/files/{rel.as_posix()}',
                    'sha256_in': hashing.sha256_file(src),
                    'sha256_out': hashing.sha256_file(dst),
                    'slices': [{'cdhash_in': s['cdhash_in'], 'cdhash_out': s['cdhash_out']} for s in translated],
                }
            )

    _write_json(
        args.report,
        {
            'role': args.role,
            'shard': args.shard_name,
            'translator': version,
            'entries': entries,
            'fallbacks': fallbacks,
        },
    )
    if args.manifest_out is not None:
        manifest_files = [
            {
                'path': e['path'],
                'file': e['file'],
                'sha256_in': e['sha256_in'],
                'sha256_out': e['sha256_out'],
                'cdhash': [s['cdhash_out'] for s in e['slices']],
            }
            for e in entries
        ]
        _write_json(args.manifest_out, {'role': args.role, 'translator': version, 'files': manifest_files}, indent=1)


def cmd_edit_keys(args: argparse.Namespace) -> None:
    edits = common.load_edits(args.edits)
    _write_json(args.out, {'paths': sorted(edits, key=common.path_sort_key)})


def cmd_pick_edits(args: argparse.Namespace) -> None:
    edit_paths: list[str] = json.loads(args.edit_paths.read_text())['paths']
    shard_map: dict[str, str] = json.loads(args.macho_index.read_text())['shards']
    shard_dirs = dict(_parse_shards(args.macho_shard))
    missing = sorted(set(edit_paths) - set(shard_map))
    if missing:
        raise SystemExit(f'{args.role}: edit target(s) not found in volume: {", ".join(missing)}')
    args.out_dir.mkdir(parents=True, exist_ok=True)
    for vol_path in edit_paths:
        rel = vol_path.lstrip('/')
        src = shard_dirs[shard_map[vol_path]] / 'files' / rel
        dst = args.out_dir / 'files' / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)


def _merge_macho_reports(
    report_paths: list[Path], edited_report_path: Path | None
) -> tuple[list[dict], list[dict], list[str]]:
    by_path: dict[str, dict] = {}
    fallbacks: list[dict] = []
    versions: list[str] = []
    for path in report_paths:
        data = json.loads(path.read_text())
        if data.get('translator'):
            versions.append(data['translator'])
        for entry in data['entries']:
            by_path[entry['path']] = entry
        fallbacks.extend(data.get('fallbacks', []))
    if edited_report_path is not None:
        edited = json.loads(edited_report_path.read_text())
        if edited.get('translator'):
            versions.append(edited['translator'])
        edited_paths = {e['path'] for e in edited['entries']}
        fallbacks = [fb for fb in fallbacks if fb['path'] not in edited_paths]
        fallbacks.extend(edited.get('fallbacks', []))
        for entry in edited['entries']:
            by_path[entry['path']] = entry
    ordered = [by_path[p] for p in sorted(by_path, key=common.path_sort_key)]
    fallbacks.sort(key=lambda fb: common.path_sort_key(fb['path']))
    return ordered, fallbacks, versions


def cmd_pairs(args: argparse.Namespace) -> None:
    ordered, _, _ = _merge_macho_reports(args.macho_report, args.edited_report)
    pairs = [(s['cdhash_in'], s['cdhash_out']) for entry in ordered for s in entry['slices']]
    pairs.extend(common.external_pairs(args.cdhash_pairs))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(''.join(f'{a} {b}\n' for a, b in pairs))


def cmd_dsc_plan(args: argparse.Namespace) -> None:
    args.out.parent.mkdir(parents=True, exist_ok=True)
    plan_flags: list[str] = []
    if args.splices:
        plan_flags += ['-p', str(args.splices)]
    if args.bolt_profile:
        plan_flags += ['-B', str(args.bolt_profile)]
    if args.opt_kb:
        plan_flags += ['-O', str(args.opt_kb)]

    if args.cache_dir is not None:
        index = json.loads((args.cache_dir / 'index.json').read_text())
        if not index.get('present'):
            args.out.write_bytes(b'')
            return
        common.run_tool(
            args.tool, 'plan', *plan_flags, '-o', str(args.out), str(args.cache_dir / 'dyld_shared_cache_arm64e')
        )
        return

    if args.main_dsc_index is None:
        raise ValueError('dsc-plan requires either --cache-dir or --main-dsc-index')
    index = json.loads(args.main_dsc_index.read_text())
    if not index.get('present'):
        args.out.write_bytes(b'')
        return
    shard_dirs = dict(_parse_shards(args.dsc_shard))
    with tempfile.TemporaryDirectory(prefix='switch-dsc-plan-') as tmp:
        stage = Path(tmp)
        for item in index['files']:
            src = os.path.abspath(shard_dirs[item['shard']] / item['name'])
            os.symlink(src, stage / item['name'])
        common.run_tool(args.tool, 'plan', *plan_flags, '-o', str(args.out), str(stage / 'dyld_shared_cache_arm64e'))


def cmd_dsc_apply(args: argparse.Namespace) -> None:
    args.out_dir.mkdir(parents=True, exist_ok=True)
    index = json.loads((args.src_dir / args.index_name).read_text())
    version = common.tool_version(args.tool)
    if not index.get('present') or not index.get('files'):
        _write_json(
            args.report, {'present': bool(index.get('present')), 'translator': version, 'entries': [], 'listed': []}
        )
        return

    cache_dir = Path(index['cache_dir'])
    entries = []
    listed = []
    with tempfile.TemporaryDirectory(prefix='switch-dsc-apply-') as tmp:
        work = Path(tmp)
        for idx, item in enumerate(index['files']):
            name = item['name']
            src = args.src_dir / name
            rel = cache_dir / name
            tmp_out = work / f'{idx}.out'
            sha_in = hashing.sha256_file(src)
            line = common.run_tool(
                args.tool, 'dsc-apply', '-c', str(args.pairs), str(args.plan), str(src), str(tmp_out)
            )
            cdhash = line.split()[0]
            sha_out = hashing.sha256_file(tmp_out)
            if sha_out == sha_in:
                tmp_out.unlink(missing_ok=True)
                listed.append({'cdhash': cdhash, 'original': None})
                continue
            dst = args.out_dir / 'files' / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.move(str(tmp_out), str(dst))
            entries.append(
                {
                    'path': '/' + rel.as_posix(),
                    'file': f'{args.shard_name}/files/{rel.as_posix()}',
                    'sha256_in': sha_in,
                    'sha256_out': sha_out,
                    'cdhash': [cdhash],
                }
            )
            listed.append({'cdhash': cdhash, 'original': item['cdhash_in']})

    _write_json(args.report, {'present': True, 'translator': version, 'entries': entries, 'listed': listed})


def _fold_dsc_reports(
    report_paths: list[Path],
    apple: dict[str, tuple[int, int]],
    manifest_files: list[dict],
    trust: list[tuple[bytes, int, int]],
) -> tuple[list[bytes], list[str]]:
    listed: list[bytes] = []
    versions: list[str] = []
    for path in report_paths:
        data = json.loads(path.read_text())
        if data.get('translator'):
            versions.append(data['translator'])
        manifest_files.extend(data['entries'])
        for item in data['listed']:
            cdhash = bytes.fromhex(item['cdhash'])
            listed.append(cdhash)
            original = item.get('original')
            if original:
                trust.append((cdhash, *apple.get(original, (0, 0))))
    return listed, versions


def cmd_reduce(args: argparse.Namespace) -> None:
    apple = common.apple_trust_entries(args.apple_trustcache)
    ordered_macho, fallbacks, macho_versions = _merge_macho_reports(args.macho_report, args.edited_report)

    manifest_files: list[dict] = []
    trust: list[tuple[bytes, int, int]] = []
    pairs: list[tuple[str, str]] = []
    no_category = 0

    for fb in fallbacks:
        print(f'{args.role}: fallback {fb["path"]}: {fb["why"]}', file=sys.stderr)

    for entry in ordered_macho:
        slices = entry['slices']
        manifest_files.append(
            {
                'path': entry['path'],
                'file': entry['file'],
                'sha256_in': entry['sha256_in'],
                'sha256_out': entry['sha256_out'],
                'cdhash': [s['cdhash_out'] for s in slices],
            }
        )
        for s in slices:
            pairs.append((s['cdhash_in'], s['cdhash_out']))
            no_category += int(s['cdhash_in'] not in apple)
            flags, cat = apple.get(s['cdhash_in'], (0, 0))
            trust.append((bytes.fromhex(s['cdhash_out']), flags, cat))

    listed, dsc_versions = _fold_dsc_reports(args.dsc_report, apple, manifest_files, trust)
    versions = list(dict.fromkeys(v for v in (*macho_versions, *dsc_versions) if v))
    manifest = {'role': args.role, 'translator': '+'.join(versions), 'files': manifest_files}

    _write_json(args.manifest_out, manifest, indent=1)
    args.trustcache_out.parent.mkdir(parents=True, exist_ok=True)
    args.trustcache_out.write_bytes(trust_module(trust))
    args.cdhash_pairs_out.parent.mkdir(parents=True, exist_ok=True)
    args.cdhash_pairs_out.write_text(''.join(f'{a} {b}\n' for a, b in pairs))
    if args.cache_list_out is not None:
        args.cache_list_out.parent.mkdir(parents=True, exist_ok=True)
        args.cache_list_out.write_bytes(b''.join(listed))

    if fallbacks:
        print(f'{args.role}: WARNING {len(fallbacks)} slices fell back to load-time translation', file=sys.stderr)
    if no_category:
        print(
            f"{args.role}: WARNING {no_category} binaries not in Apple's trust caches (trust category 0)",
            file=sys.stderr,
        )


def _add_dsc_parsers(sub: argparse._SubParsersAction) -> None:
    pr = sub.add_parser('pairs')
    pr.add_argument('--macho-report', action='append', default=[], type=Path)
    pr.add_argument('--edited-report', type=Path)
    pr.add_argument('--cdhash-pairs', action='append', default=[])
    pr.add_argument('--out', required=True, type=Path)

    dp = sub.add_parser('dsc-plan')
    dp.add_argument('--tool', required=True)
    dp.add_argument('--cache-dir', type=Path)
    dp.add_argument('--main-dsc-index', type=Path)
    dp.add_argument('--dsc-shard', action='append', default=[])
    dp.add_argument('--splices', type=Path)
    dp.add_argument('--bolt-profile', type=Path)
    dp.add_argument('--opt-kb', type=int, default=0)
    dp.add_argument('--out', required=True, type=Path)

    da = sub.add_parser('dsc-apply')
    da.add_argument('--tool', required=True)
    da.add_argument('--src-dir', required=True, type=Path)
    da.add_argument('--index-name', default='shard_index.json')
    da.add_argument('--plan', required=True, type=Path)
    da.add_argument('--pairs', required=True, type=Path)
    da.add_argument('--out-dir', required=True, type=Path)
    da.add_argument('--shard-name', required=True)
    da.add_argument('--report', required=True, type=Path)


def _parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest='command', required=True)

    ex = sub.add_parser('extract-volume')
    ex.add_argument('--role', required=True, choices=('os', 'system_cryptex', 'app_cryptex'))
    ex.add_argument('--volume', required=True, type=Path)
    ex.add_argument('--macho-shard', action='append', required=True)
    ex.add_argument('--macho-index', required=True, type=Path)
    ex.add_argument('--dk-out', type=Path)
    ex.add_argument('--dsc-shard', action='append', default=[])
    ex.add_argument('--main-dsc-index', type=Path)

    ms = sub.add_parser('macho-shard')
    ms.add_argument('--role', required=True, choices=('os', 'system_cryptex', 'app_cryptex'))
    ms.add_argument('--tool', required=True)
    ms.add_argument('--src-dir', required=True, type=Path)
    ms.add_argument('--out-dir', required=True, type=Path)
    ms.add_argument('--shard-name', required=True)
    ms.add_argument('--report', required=True, type=Path)
    ms.add_argument('--edits', type=Path)
    ms.add_argument('--manifest-out', type=Path)
    ms.add_argument('--no-opt', action='store_true')

    ek = sub.add_parser('edit-keys')
    ek.add_argument('--edits', required=True, type=Path)
    ek.add_argument('--out', required=True, type=Path)

    pe = sub.add_parser('pick-edits')
    pe.add_argument('--role', required=True, choices=('os', 'system_cryptex', 'app_cryptex'))
    pe.add_argument('--edit-paths', required=True, type=Path)
    pe.add_argument('--macho-index', required=True, type=Path)
    pe.add_argument('--macho-shard', action='append', required=True)
    pe.add_argument('--out-dir', required=True, type=Path)

    _add_dsc_parsers(sub)

    rd = sub.add_parser('reduce')
    rd.add_argument('--role', required=True, choices=('os', 'system_cryptex', 'app_cryptex'))
    rd.add_argument('--macho-report', action='append', default=[], type=Path)
    rd.add_argument('--edited-report', type=Path)
    rd.add_argument('--dsc-report', action='append', default=[], type=Path)
    rd.add_argument('--apple-trustcache', action='append', default=[])
    rd.add_argument('--manifest-out', required=True, type=Path)
    rd.add_argument('--trustcache-out', required=True, type=Path)
    rd.add_argument('--cdhash-pairs-out', required=True, type=Path)
    rd.add_argument('--cache-list-out', type=Path)

    return ap


DISPATCH = {
    'extract-volume': cmd_extract_volume,
    'macho-shard': cmd_macho_shard,
    'edit-keys': cmd_edit_keys,
    'pick-edits': cmd_pick_edits,
    'pairs': cmd_pairs,
    'dsc-plan': cmd_dsc_plan,
    'dsc-apply': cmd_dsc_apply,
    'reduce': cmd_reduce,
}


def main(argv: list[str] | None = None) -> None:
    args = _parser().parse_args(argv)
    DISPATCH[args.command](args)
