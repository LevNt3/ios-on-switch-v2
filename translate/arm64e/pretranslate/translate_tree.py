"""Translate one mounted volume (the System volume, the SystemOS cryptex or the App cryptex) offline.

    translate_tree --role ROLE --tool arm64e --volume MNT --out DIR [--apple-trustcache IM4P]... [--progress]
    translate_tree <stage> ARGS...

Standalone mode translates a mounted volume in one invocation and keeps an optional content-addressed memo across runs.
Staged subcommands (stages.py) split the same work into sandboxed Bazel actions (install/translated.bzl).
"""

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import sys
import tempfile
from collections.abc import Callable
from pathlib import Path
from typing import NamedTuple

if __package__ in (None, ''):
    _root = str(Path(os.path.abspath(__file__)).parents[3])
    if _root not in sys.path:
        sys.path.insert(0, _root)

from tools.common import files, hashing
from tools.trustcache.trustcache import trust_module
from translate.arm64e.pretranslate import common, stages

CACHES = common.CACHES
MACHO_MAGIC = common.MACHO_MAGIC
key_sha256 = common.key_sha256
is_macho = common.is_macho
apple_trust_entries = common.apple_trust_entries
run_tool = common.run_tool
load_edits = common.load_edits
pretranslate_file = common.pretranslate_file


def _edit_sha(edits: list[dict]) -> str:
    return hashlib.sha256(json.dumps(edits, sort_keys=True).encode()).hexdigest() if edits else ''


class Translator(NamedTuple):
    tool: str
    version: str


class Memo(NamedTuple):
    """Translations kept across runs, each under the hash of every input that decides it.

    A key part that is None (an input that could not be hashed) is a miss: produce runs, and nothing is kept.
    """

    root: Path

    def run(self, parts: list[str | None], dst: Path, produce: Callable[[], dict]) -> dict:
        """Return produce()'s record with its dst written, restored from an earlier run of the same key if kept."""
        if any(p is None for p in parts):
            return produce()
        key = hashlib.sha256('\0'.join(parts).encode()).hexdigest()
        record, data = self.root / f'{key}.json', self.root / f'{key}.out'
        kept = json.loads(record.read_text()) if record.is_file() else {}
        if '_sha_out' in kept:
            sha_out = kept.pop('_sha_out')
            if sha_out is None:
                dst.unlink(missing_ok=True)
                return kept
            if data.is_file() and hashing.sha256_file(data) == sha_out:
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(data, dst)
                return kept
        result = produce()
        self.root.mkdir(parents=True, exist_ok=True)
        sha_out = None
        if dst.is_file():
            shutil.copyfile(dst, data)
            sha_out = hashing.sha256_file(data)
        files.write_text(record, json.dumps(dict(result, _sha_out=sha_out)))
        return result


def _report(args: argparse.Namespace, what: str) -> None:
    if args.progress:
        print('progress', what, flush=True)


def _arguments(argv: list[str] | None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--role', required=True, choices=('os', 'system_cryptex', 'app_cryptex'))
    ap.add_argument('--tool', required=True, help='the arm64e CLI')
    ap.add_argument('--volume', required=True, type=Path, help='the mounted, read-only volume')
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--apple-trustcache', action='append', default=[], help='Apple trust cache IM4P (flags/category)')
    ap.add_argument(
        '--cdhash-pairs',
        action='append',
        default=[],
        help="another role's <role>.cdhash-pairs, for the cache's prebuilt loaders",
    )
    ap.add_argument(
        '--memo', type=Path, help='keep translations here across runs, keyed by their inputs (default: none)'
    )
    ap.add_argument('--edits', type=Path, help='checked byte-edit table JSON applied before re-signing')
    ap.add_argument('--splices', type=Path, help='native arm64 DSC splice bundle for the main dyld cache')
    ap.add_argument('--bolt-profile', type=Path, help='profile-guided BOLT layout profile for the main dyld cache')
    ap.add_argument('--opt-kb', type=int, default=0, help='a64opt RX-gap clone budget in KiB for the main dyld cache')
    ap.add_argument('--manifest-out', type=Path, help='optional extra path to write <role>.manifest.json')
    ap.add_argument('--trustcache-out', type=Path, help='optional extra path to write <role>.trustcache')
    ap.add_argument('--cdhash-pairs-out', type=Path, help='optional extra path to write <role>.cdhash-pairs')
    ap.add_argument('--cache-list-out', type=Path, help='optional extra path to write a64x-cache-pretranslated.bin')
    ap.add_argument('--progress', action='store_true', help='print how far it is (progress DONE/TOTAL files)')
    return ap.parse_args(argv)


def _write_text_both(primary: Path, extra: Path | None, text: str) -> None:
    primary.write_text(text)
    if extra is not None:
        extra.parent.mkdir(parents=True, exist_ok=True)
        extra.write_text(text)


def _write_bytes_both(primary: Path, extra: Path | None, data: bytes) -> None:
    primary.write_bytes(data)
    if extra is not None:
        extra.parent.mkdir(parents=True, exist_ok=True)
        extra.write_bytes(data)


def main(argv: list[str] | None = None) -> None:
    raw_argv = sys.argv[1:] if argv is None else argv
    if raw_argv and raw_argv[0] in stages.SUBCOMMANDS:
        stages.main(raw_argv)
        return

    args = _arguments(raw_argv)
    memo = Memo(args.memo) if args.memo else None
    edits_by_path = common.load_edits(args.edits)

    out = args.out
    out.mkdir(parents=True, exist_ok=True)
    translator = Translator(args.tool, common.tool_version(args.tool))
    apple = common.apple_trust_entries(args.apple_trustcache)

    manifest = {'role': args.role, 'translator': translator.version, 'files': []}
    trust = []  # (cdhash_bytes, flags, category)
    # (old_hex, new_hex): prebuilt loaders in the cache validate on-disk binaries of every volume, so the cache apply
    # takes this role's pairs and those of the roles run before it (os and app_cryptex, for system_cryptex).
    pairs = []
    external_pairs = common.external_pairs(args.cdhash_pairs)
    no_category = 0
    fallbacks = 0

    caches = [args.volume / directory for directory in common.CACHES]
    _report(args, 'finding the Mach-O files')
    machos = sorted(common.find_machos(args.volume, caches))
    seen_paths = {'/' + str(p.relative_to(args.volume)) for p in machos}
    missing = sorted(set(edits_by_path) - seen_paths)
    if missing:
        raise SystemExit(f'{args.role}: edit target(s) not found in volume: {", ".join(missing)}')

    with tempfile.TemporaryDirectory(prefix='switch-pretranslate-') as tmp:
        work = Path(tmp)

        def translate(src: Path) -> tuple[Path, Path, str | None, dict]:
            rel = src.relative_to(args.volume)
            dst = out / 'files' / rel
            record = work / (str(rel).replace('/', '_') + '.report.json')
            file_edits = edits_by_path.get('/' + str(rel), [])
            edit_flags = common.edit_args(file_edits)
            if memo:
                in_sha = hashing.sha256_file(src)
                edit_sha = _edit_sha(file_edits)
                parts = ['file', in_sha, translator.version]
                if edit_sha:
                    parts.append(edit_sha)
                r = memo.run(
                    parts,
                    dst,
                    lambda: common.pretranslate_file(translator.tool, src, dst, record, edit_flags),
                )
            else:
                r = common.pretranslate_file(translator.tool, src, dst, record, edit_flags)
                in_sha = hashing.sha256_file(src) if any(s['status'] == 'translated' for s in r['slices']) else None
            return rel, dst, in_sha, r

        for rel, dst, in_sha, r in _in_order(args, translate, machos, 'files'):
            for s in r['slices']:
                if s['status'] == 'fallback':
                    fallbacks += 1
                    print(f'{args.role}: fallback /{rel}: {s.get("why", "unknown")}', file=sys.stderr)
            translated = [s for s in r['slices'] if s['status'] == 'translated']
            if not translated:
                if '/' + str(rel) in edits_by_path:
                    raise SystemExit(f'{args.role}: edited binary /{rel} was not translated')
                dst.unlink(missing_ok=True)
                continue
            manifest['files'].append(
                {
                    'path': '/' + str(rel),
                    'file': os.path.relpath(dst, out),
                    'sha256_in': in_sha,
                    'sha256_out': hashing.sha256_file(dst),
                    'cdhash': [s['cdhash_out'] for s in translated],
                }
            )
            for s in translated:
                pairs.append((s['cdhash_in'], s['cdhash_out']))
                if s['cdhash_in'] not in apple:
                    no_category += 1
                flags, cat = apple.get(s['cdhash_in'], (0, 0))
                trust.append((bytes.fromhex(s['cdhash_out']), flags, cat))

        _write_text_both(
            out / f'{args.role}.cdhash-pairs',
            args.cdhash_pairs_out,
            ''.join(f'{a} {b}\n' for a, b in pairs),
        )
        if args.role == 'system_cryptex':
            _translate_caches(args, work, pairs + external_pairs, trust, apple, manifest)

        _write_text_both(
            out / f'{args.role}.manifest.json',
            args.manifest_out,
            json.dumps(manifest, indent=1),
        )
        _write_bytes_both(
            out / f'{args.role}.trustcache',
            args.trustcache_out,
            trust_module(trust),
        )
    if fallbacks:
        print(f'{args.role}: WARNING {fallbacks} slices fell back to load-time translation', file=sys.stderr)
    if no_category:
        print(
            f"{args.role}: WARNING {no_category} binaries not in Apple's trust caches (trust category 0)",
            file=sys.stderr,
        )
    print(f'{args.role}: {len(manifest["files"])} files translated, {len(trust)} trust entries')


def _translate_caches(
    args: argparse.Namespace,
    work: Path,
    pairs: list[tuple[str, str]],
    trust: list[tuple[bytes, int, int]],
    apple: dict[str, tuple[int, int]],
    manifest: dict,
) -> None:
    listed = []
    for directory in common.CACHES:
        if (args.volume / directory / 'dyld_shared_cache_arm64e').is_file():
            for cdhash, original in _translate_cache(args, work, args.volume / directory, pairs, manifest):
                listed.append(cdhash)
                if original:
                    trust.append((cdhash, *apple.get(original, (0, 0))))
    if listed:
        _write_bytes_both(args.out / 'a64x-cache-pretranslated.bin', args.cache_list_out, b''.join(listed))
    elif args.cache_list_out is not None:
        args.cache_list_out.parent.mkdir(parents=True, exist_ok=True)
        args.cache_list_out.write_bytes(b'')


def _plan_cache(
    args: argparse.Namespace,
    main_cache: Path,
    plan: Path,
    memo: Memo | None,
    version: str,
    *,
    is_main: bool,
) -> None:
    splices = args.splices if is_main else None
    bolt_profile = args.bolt_profile if is_main else None
    opt_kb = args.opt_kb if is_main else 0

    def make_plan() -> dict:
        plan_args = ['plan']
        if splices:
            plan_args += ['-p', str(splices)]
        if bolt_profile:
            plan_args += ['-B', str(bolt_profile)]
        if opt_kb:
            plan_args += ['-O', str(opt_kb)]
        plan_args += ['-o', str(plan), str(main_cache)]
        common.run_tool(args.tool, *plan_args)
        return {}

    _report(args, 'planning the dyld shared cache')
    if memo:
        parts: list[str | None] = ['plan', common.key_sha256(main_cache), version]
        if splices:
            parts.append(common.key_sha256(splices))
        if bolt_profile:
            h = common.key_sha256(bolt_profile)
            parts.append(f'bolt={h}' if h is not None else None)
        if opt_kb:
            parts.append(f'opt={opt_kb}')
        memo.run(parts, plan, make_plan)
    else:
        make_plan()


def _translate_cache(
    args: argparse.Namespace, work: Path, cache: Path, pairs: list[tuple[str, str]], manifest: dict
) -> list[tuple[bytes, str | None]]:
    """Translate one cache directory's files: (new cdhash, the original's, None if unchanged) for each."""
    out = args.out
    memo, version = (Memo(args.memo) if args.memo else None), common.tool_version(args.tool)
    main_cache = cache / 'dyld_shared_cache_arm64e'
    cache_suffix = common.CACHES[str(cache.relative_to(args.volume))]
    plan = out / f'{args.role}{cache_suffix}.a64xplan'
    _plan_cache(args, main_cache, plan, memo, version, is_main=cache_suffix == '')
    pairs_file = work / 'cache_pairs.txt'
    pairs_file.write_text(''.join(f'{a} {b}\n' for a, b in pairs))
    sources = common.cache_sources(cache)

    def apply(src: Path) -> tuple[Path, Path, str, str, str]:
        dst = out / 'files' / src.relative_to(args.volume)
        dst.parent.mkdir(parents=True, exist_ok=True)
        sha_in = hashing.sha256_file(src)

        def run() -> dict:
            line = common.run_tool(args.tool, 'dsc-apply', '-c', str(pairs_file), str(plan), str(src), str(dst))
            return {'cdhash': line.split()[0]}

        if memo:
            cdhash = memo.run(
                ['dsc', sha_in, common.key_sha256(plan), common.key_sha256(pairs_file), version], dst, run
            )['cdhash']
        else:
            cdhash = run()['cdhash']
        return src, dst, cdhash, sha_in, hashing.sha256_file(dst)

    cdhashes = []
    for src, dst, cdhash, sha_in, sha_out in _in_order(args, apply, sources, 'dyld cache files'):
        if sha_out == sha_in:
            cdhashes.append((bytes.fromhex(cdhash), None))
            dst.unlink()
            continue
        manifest['files'].append(
            {
                'path': '/' + str(dst.relative_to(out / 'files')),
                'file': os.path.relpath(dst, out),
                'sha256_in': sha_in,
                'sha256_out': sha_out,
                'cdhash': [cdhash],
            }
        )
        cdhashes.append((bytes.fromhex(cdhash), common.cache_cdhash_in(src)))
    return cdhashes


def _in_order[T, R](args: argparse.Namespace, work: Callable[[T], R], items: list[T], unit: str) -> list[R]:
    """Run work(item) for every item on every core, each its own arm64e process; return the results in items' order.

    The arm64e tool is single-threaded, and each item writes only its own outputs, so they run side by side; folding
    the results in the given order keeps the manifest, trust module and cdhash lists byte for byte the serial run's.
    """
    results: dict[int, R] = {}
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 1) as pool:
        pending = {pool.submit(work, item): i for i, item in enumerate(items)}
        _report(args, f'0/{len(items)} {unit}')
        for future in concurrent.futures.as_completed(pending):
            results[pending[future]] = future.result()
            _report(args, f'{len(results)}/{len(items)} {unit}')
    return [results[i] for i in range(len(items))]


if __name__ == '__main__':
    sys.exit(main())
