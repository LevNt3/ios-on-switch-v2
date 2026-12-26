"""Split the seed's work into semantic library units: the corpus's lines and, past depth `corpus`, derive.py's lines.

usage: plan.py --corpus <resolved corpus.log> --root <library root> [--overlay-root <dir>]...
               [--data-dir <dir>]... [--embedded-data-dir <dir>]... [--data <sha256>.metallib]...
               --qc <metallib> --qc-sha256 <pin> --depth <depth> --buckets <dir>
               --domains <domains.json> --store-dir <dir> --report <plan.json>
               [--inventory <inventory.json>] [--input-report <json>]...

Every line goes to the semantic library domain owning its referenced libraries (and sub-unit by its program stages),
so each compile action stages ONLY its own library domain and its own minimal store-<domain>.json.
"""

import argparse
import hashlib
import json
import re
import sys
from collections import Counter
from collections.abc import Mapping, Set
from pathlib import Path

from tools.gpu.shaders import derive, units
from tools.gpu.shaders.journal import kernel_links, parse_kernel, parse_render, parse_specialization
from tools.gpu.shaders.metallib import Function, functions

DEPTHS = ('corpus', 'wide', 'deep')
DERIVED = '# derived'
OS_BUILD = re.compile(r' os=(\S+)')
DATA_LIBRARY = re.compile(r'lib=data:([0-9a-f]{64})(?= |$)')


def _inventory_shas(path: Path | None) -> dict[str, str]:
    if path is None or not path.is_file():
        return {}
    text = path.read_text().strip()
    if not text:
        return {}
    data = json.loads(text)
    return {
        entry['where']: entry['sha256'] for entry in data.get('libraries', []) if 'where' in entry and 'sha256' in entry
    }


def scan_domains(
    root: Path,
    overlay_roots: list[Path],
    base_data: list[Path],
    embedded_data: list[Path],
    spec: units.DomainSpec,
    inventory_shas: Mapping[str, str] | None = None,
) -> tuple[
    dict[str, list[Function]],
    dict[str, dict[str, str]],
    dict[str, str],
    set[str],
    set[str],
    set[str],
]:
    """Scan crawled root, overlays, base data, and embedded data once; produce minimal per-domain stores."""
    index: dict[str, list[Function]] = {}
    stores: dict[str, dict[str, str]] = {d: {} for d in spec.domain_units}
    root_sha_to_domain: dict[str, str] = {}
    device_data_shas: set[str] = set()
    embedded_shas: set[str] = set()
    app_paths: set[str] = set()
    inv = inventory_shas or {}

    for path in sorted(p for p in root.rglob('*') if p.is_file()):
        where = path.relative_to(root).as_posix()
        rel = '/' + where
        content = path.read_bytes()
        digest = inv.get(where) or hashlib.sha256(content).hexdigest()
        domain = units.classify_root_path(rel, spec)
        if domain not in stores:
            domain = 'cross_lib'
        stores[domain][digest] = str(path)
        root_sha_to_domain.setdefault(digest, domain)
        found = functions(content)
        if found:
            index[rel] = found

    for path in base_data:
        content = path.read_bytes()
        digest = hashlib.sha256(content).hexdigest()
        device_data_shas.add(digest)
        stores['device_data'][digest] = str(path)
        found = functions(content)
        if found:
            index['data:' + digest] = found

    for overlay in overlay_roots:
        if not overlay.is_dir():
            continue
        for path in sorted(p for p in overlay.rglob('*') if p.is_file()):
            rel = '/' + path.relative_to(overlay).as_posix()
            content = path.read_bytes()
            digest = hashlib.sha256(content).hexdigest()
            app_paths.add(rel)
            domain = 'apps' if 'apps' in stores else 'cross_lib'
            stores[domain][digest] = str(path)
            root_sha_to_domain[digest] = domain
            found = functions(content)
            if found:
                index[rel] = found

    for path in embedded_data:
        content = path.read_bytes()
        digest = hashlib.sha256(content).hexdigest()
        embedded_shas.add(digest)
        domain = 'embedded' if 'embedded' in stores else 'cross_lib'
        stores[domain][digest] = str(path)
        found = functions(content)
        if found:
            index['data:' + digest] = found

    if 'cross_lib' in stores:
        merged: dict[str, str] = {}
        for domain, mapping in stores.items():
            if domain != 'cross_lib':
                merged.update(mapping)
        stores['cross_lib'] = merged

    return index, stores, root_sha_to_domain, device_data_shas, embedded_shas, app_paths


def filter_corpus(
    corpus: list[str],
    *,
    build: str | None = None,
    staged_data_shas: Set[str] | None = None,
) -> tuple[list[str], int, int]:
    """Drop corpus lines tagged for other OS builds or referencing unstaged lib=data:<sha> libraries."""
    kept: list[str] = []
    other_builds = 0
    unstaged_data = 0
    for line in corpus:
        if build is not None:
            tag = OS_BUILD.search(line.split(' | ', 1)[0])
            if tag is not None and build not in tag[1].split(','):
                other_builds += 1
                continue
        if staged_data_shas is not None:
            shas = DATA_LIBRARY.findall(line)
            if shas and not all(sha in staged_data_shas for sha in shas):
                unstaged_data += 1
                continue
        kept.append(line)
    return kept, other_builds, unstaged_data


def lines_for(depth: str, corpus: list[str], index: dict[str, list[Function]]) -> dict[str, list[str]]:
    """Return the lines of each tier the depth takes."""
    tiers = {'corpus': [line for line in corpus if line[:2] in ('S ', 'R ', 'C ', 'D ')]}
    if depth == 'corpus':
        return tiers
    renders = [r for r in map(parse_render, corpus) if r]
    tiers['kernels'] = derive.kernels(index, [line for line in corpus if not line.startswith('D ')])
    tiers['targets'] = [r.text() for r in derive.targets(renders)]
    if depth == 'deep':
        tiers['neighbours'] = [r.text() for r in derive.neighbours(renders)]
    return tiers


def _identity(line: str) -> tuple:
    if line.startswith('D '):
        return ('D', line)
    render = parse_render(line)
    if render:
        return ('R', *render.key())
    kernel = parse_kernel(line)
    if kernel:
        return ('C', *kernel, kernel_links(line))
    return ('S', parse_specialization(line))


def _program(line: str) -> str:
    render = parse_render(line)
    if render:
        return ' | '.join(
            [
                render.vertex.text(),
                render.fragment.text() if render.fragment else '-',
                *(tag + ' ' + stage.text() for tag, stage in render.linked),
            ]
        )
    kernel = parse_kernel(line)
    if kernel:
        return ' | '.join([kernel[1].text(), *(tag + ' ' + stage.text() for tag, stage in kernel_links(line))])
    stage = parse_specialization(line)
    return stage.text() if stage else line


def plan_units(
    tiers: dict[str, list[str]],
    spec: units.DomainSpec,
    *,
    embedded_shas: Set[str] = frozenset(),
    root_sha_to_domain: Mapping[str, str] | None = None,
    device_data_shas: Set[str] = frozenset(),
    app_paths: Set[str] = frozenset(),
) -> tuple[dict[str, list[str]], Counter]:
    """Route each distinct line once to its semantic domain & program sub-unit, verifying domain containment."""
    observed: dict[str, list[str]] = {u.name: [] for u in spec.units}
    derived: dict[str, list[str]] = {u.name: [] for u in spec.units}
    seen, kept = set(), Counter()
    for tier, lines in tiers.items():
        for line in lines:
            identity = _identity(line)
            if identity in seen:
                continue
            seen.add(identity)
            kept[tier, line[0]] += 1
            unit = units.route_line(
                line,
                spec,
                _program(line),
                embedded_shas=embedded_shas,
                root_sha_to_domain=root_sha_to_domain,
                device_data_shas=device_data_shas,
                app_paths=app_paths,
            )
            (observed if tier == 'corpus' else derived)[unit].append(line)
    return {u.name: [*observed[u.name], DERIVED, *derived[u.name]] for u in spec.units}, kept


def main() -> None:
    """Write per-unit logs, minimal per-domain store JSONs, and the plan's report."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--overlay-root', type=Path, action='append', default=[])
    parser.add_argument('--data', type=Path, action='append', default=[])
    parser.add_argument('--data-dir', type=Path, action='append', default=[])
    parser.add_argument('--embedded-data-dir', type=Path, action='append', default=[])
    parser.add_argument('--inventory', type=Path)
    parser.add_argument('--qc', type=Path, required=True)
    parser.add_argument('--qc-sha256', required=True)
    parser.add_argument('--build', help='IPSW build string (drops corpus lines tagged only for other OS builds)')
    parser.add_argument('--depth', choices=DEPTHS, required=True)
    parser.add_argument('--domains', type=Path, required=True)
    parser.add_argument('--buckets', type=Path, required=True)
    parser.add_argument('--store-dir', type=Path, required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--input-report', type=Path, action='append', default=[])
    args = parser.parse_args()

    if hashlib.sha256(args.qc.read_bytes()).hexdigest() != args.qc_sha256:
        sys.exit(f"{args.qc} is not the IPSW kind's QuartzCore default.metallib ({args.qc_sha256})")

    spec = units.DomainSpec.from_json(args.domains)
    inv_shas = _inventory_shas(args.inventory)
    base_data = args.data + sorted(p for d in args.data_dir if d.is_dir() for p in d.glob('*.metallib'))
    embedded_data = sorted(p for d in args.embedded_data_dir if d.is_dir() for p in d.glob('*.metallib'))
    index, stores, root_sha_to_domain, device_data_shas, embedded_shas, app_paths = scan_domains(
        args.root, args.overlay_root, base_data, embedded_data, spec, inventory_shas=inv_shas
    )
    raw_corpus = args.corpus.read_text().splitlines()
    staged_data_shas = device_data_shas | embedded_shas | set(root_sha_to_domain)
    corpus, other_builds, unstaged_data = filter_corpus(
        raw_corpus, build=args.build, staged_data_shas=staged_data_shas
    )
    planned, kept = plan_units(
        lines_for(args.depth, corpus, index),
        spec,
        embedded_shas=embedded_shas,
        root_sha_to_domain=root_sha_to_domain,
        device_data_shas=device_data_shas,
        app_paths=app_paths,
    )
    args.buckets.mkdir(parents=True, exist_ok=True)
    for unit_name, lines in planned.items():
        (args.buckets / f'{unit_name}.log').write_text(''.join(line + '\n' for line in lines))
    args.store_dir.mkdir(parents=True, exist_ok=True)
    for domain, mapping in stores.items():
        (args.store_dir / f'store-{domain}.json').write_text(json.dumps(mapping, indent=0, sort_keys=True) + '\n')
    report = {
        'depth': args.depth,
        'libraries': len(index),
        'kernels': sum(1 for fs in index.values() for f in fs if f.type == derive.KERNEL),
        'lines': {f'{tier}.{kind}': n for (tier, kind), n in sorted(kept.items())},
        'dropped': {'other_builds': other_builds, 'unstaged_data': unstaged_data},
        'units': {name: len(lines) - 1 for name, lines in planned.items()},
        'inputs': [json.loads(path.read_text()) for path in args.input_report],
    }
    args.report.write_text(json.dumps(report, indent=1) + '\n')
    print('plan:', json.dumps(report['lines']))


if __name__ == '__main__':
    main()
