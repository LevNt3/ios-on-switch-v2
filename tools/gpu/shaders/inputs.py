"""Extract application metallibs and build tiny overlay trees for shader crawl inputs."""

import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import zipfile
from pathlib import Path, PurePosixPath

from tools.gpu.shaders.metallib import functions


def put_library(root: Path, relative: str, data: bytes) -> dict:
    path = PurePosixPath(relative)
    if path.is_absolute() or '..' in path.parts:
        raise ValueError(f'invalid library path: {relative}')
    found = functions(data)
    if not found:
        raise ValueError(f'no Metal functions in {relative}')
    target = root / path
    if target.exists() and target.read_bytes() != data:
        raise ValueError(f'conflicting library inputs at {relative}')
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
    return {'path': relative, 'sha256': hashlib.sha256(data).hexdigest(), 'functions': len(found)}


def application(archive: Path, out: Path, major: str) -> dict:
    with zipfile.ZipFile(archive) as bundle:
        roots = [
            name.removesuffix('/Info.plist')
            for name in bundle.namelist()
            if re.fullmatch(r'Payload/[^/]+\.app/Info\.plist', name)
        ]
        if len(roots) != 1:
            raise ValueError(f'{archive.name}: expected one application')
        prefix = roots[0]
        info = plistlib.loads(bundle.read(prefix + '/Info.plist'))
        minimum = str(info.get('MinimumOSVersion', ''))
        if minimum.split('.', maxsplit=1)[0] != major or info.get('CFBundleSupportedPlatforms') != ['iPhoneOS']:
            raise ValueError(f'{archive.name}: expected iPhoneOS {major}, got {minimum}')
        entries = []
        for name in sorted(bundle.namelist()):
            if name.startswith(prefix + '/') and name.endswith('.metallib'):
                device = 'Applications/' + prefix.split('/', 1)[1] + name[len(prefix) :]
                entries.append(put_library(out, 'root/' + device, bundle.read(name)))
        if not entries:
            raise ValueError(f'{archive.name}: no application Metal library')
        return {
            'bundle': info['CFBundleIdentifier'],
            'minimumOs': minimum,
            'libraries': entries,
        }


def embedded(source: Path, out: Path) -> dict:
    if source.suffix == '.metallib':
        data = source.read_bytes()
    else:
        text = source.read_text()
        array = text[text.index('{') : text.rindex('}')]
        data = bytes(int(value, 16) for value in re.findall(r'0x([0-9a-fA-F]{2})\b', array))
    digest = hashlib.sha256(data).hexdigest()
    return put_library(out, 'data/' + digest + '.metallib', data)


def extract_app(archive: Path, out: Path, major: str) -> dict:
    """Extract only .metallib files and minimal bundle metadata from an .ipa into `out`."""
    meta = application(archive, out, major)
    (out / 'meta.json').write_text(json.dumps(meta, indent=2, sort_keys=True) + '\n')
    return meta


def merge_extracted_apps(extracted: list[Path], out: Path, inventory: Path | None = None) -> dict:
    """Assemble an app-only overlay directory (`root/Applications/...`) from extracted app dirs."""
    crawled: dict[str, str] = {}
    if inventory and inventory.is_file():
        data = json.loads(inventory.read_text())
        crawled = {'root/' + entry['where']: entry['sha256'] for entry in data.get('libraries', [])}
    (out / 'root').mkdir(parents=True, exist_ok=True)
    apps = []
    for directory in extracted:
        meta = json.loads((directory / 'meta.json').read_text())
        for entry in meta['libraries']:
            rel = entry['path']
            content = (directory / rel).read_bytes()
            if rel in crawled and crawled[rel] != entry['sha256']:
                raise ValueError(f'conflicting library inputs at {rel}')
            put_library(out, rel, content)
        apps.append(meta)
    return {'applications': apps, 'embedded': []}


def build_embedded_overlay(sources: list[Path], out: Path) -> dict:
    """Assemble an embedded-only overlay directory (`data/<sha256>.metallib`) from `.h` or `.metallib` inputs."""
    (out / 'data').mkdir(parents=True, exist_ok=True)
    return {'applications': [], 'embedded': [embedded(src, out) for src in sources]}


def copy_tree(source: Path, out: Path) -> None:
    """Copy the files under `source` into `out`, their bytes alone."""
    for root, _, files in os.walk(source, followlinks=True):
        target = out / Path(root).relative_to(source)
        target.mkdir(parents=True, exist_ok=True)
        for name in files:
            shutil.copyfile(Path(root) / name, target / name)


def prepare(crawl: Path, applications: list[Path], headers: list[Path], major: str, out: Path) -> dict:
    if not (crawl / 'root').is_dir() or not (crawl / 'data').is_dir():
        raise ValueError('shader crawl must contain root/ and data/')
    copy_tree(crawl, out)
    return {
        'applications': [application(archive, out, major) for archive in applications],
        'embedded': [embedded(header, out) for header in headers],
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    steps = parser.add_subparsers(dest='step')

    ex = steps.add_parser('extract-app')
    ex.add_argument('--ipa', type=Path, required=True)
    ex.add_argument('--ios-major', required=True)
    ex.add_argument('--out', type=Path, required=True)

    apps = steps.add_parser('apps-overlay')
    apps.add_argument('--extracted', type=Path, action='append', default=[])
    apps.add_argument('--inventory', type=Path)
    apps.add_argument('--ipsw', required=True)
    apps.add_argument('--out', type=Path, required=True)
    apps.add_argument('--report', type=Path, required=True)

    emb = steps.add_parser('embedded-overlay')
    emb.add_argument('--embedded', type=Path, action='append', default=[])
    emb.add_argument('--ipsw', required=True)
    emb.add_argument('--out', type=Path, required=True)
    emb.add_argument('--report', type=Path, required=True)

    args = parser.parse_args()
    if args.step == 'extract-app':
        extract_app(args.ipa, args.out, args.ios_major)
    elif args.step == 'apps-overlay':
        report = merge_extracted_apps(args.extracted, args.out, args.inventory)
        report['ipsw'] = args.ipsw
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    elif args.step == 'embedded-overlay':
        report = build_embedded_overlay(args.embedded, args.out)
        report['ipsw'] = args.ipsw
        args.report.write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    else:
        parser.error('expected one of extract-app, apps-overlay, embedded-overlay')


if __name__ == '__main__':
    main()
