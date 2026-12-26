import argparse
import hashlib
import io
import json
import posixpath
import struct
import tarfile
import tempfile
from pathlib import Path

from bootstrap import packages
from bootstrap.launchctl.package import adapt_launchctl
from bootstrap.signing import check_signature, sign, sign_bundle
from tools.common import macho
from tools.install_policy.installd import DYLIB_COMMANDS

SILEO_VERSION = '2.5.1+switch5'
ELLEKIT_VERSION = '1:0+git1017a0d.switch2'


def metadata(text: str, fields: dict) -> bytes:
    lines = text.strip().splitlines()
    for name, value in fields.items():
        matches = [i for i, line in enumerate(lines) if line.startswith(name + ':')]
        if len(matches) > 1:
            raise ValueError('duplicate control field')
        if matches:
            lines[matches[0]] = f'{name}: {value}'
        else:
            lines.append(f'{name}: {value}')
    return ('\n'.join(lines) + '\n').encode()


def read_control(deb: Path) -> dict:
    members = packages.read_deb(deb)
    control = [data for name, data in members.items() if name.startswith('control.tar')]
    if len(control) != 1:
        raise ValueError('Debian package needs one control archive')
    with tarfile.open(fileobj=io.BytesIO(control[0])) as archive:
        return packages.read_tar(archive, strip_prefix=False)


def adapt_sileo_control(control: dict) -> None:
    for name in ('postinst', 'prerm'):
        data = control[name][1].decode()
        data = data.replace('#!/bin/sh', '#!/var/jb/bin/sh')
        data = data.replace('sourcesDir="/etc/apt/', 'sourcesDir="/var/jb/etc/apt/')
        data = data.replace('/usr/lib/libblackjack.dylib', '/var/jb/usr/lib/libblackjack.dylib')
        data = data.replace('uicache -p /Applications/', '/var/jb/usr/bin/uicache -p /var/jb/Applications/')
        data = data.replace(
            'if [ -z "${SILEO}" ]; then /var/jb/usr/bin/uicache',
            'if [ "${SWITCH_BOOTSTRAP_UPDATE:-0}" != 1 ] && [ -z "${SILEO}" ]; then /var/jb/usr/bin/uicache',
        )
        packages.add_file(control, name, data.encode(), 0o755)


def adapt_prep(entries: dict) -> None:
    member, data = entries['prep_bootstrap.sh']
    shebang = b'#!/var/jb/bin/sh\n'
    if not data.startswith(shebang):
        raise ValueError('pinned bootstrap preparation interpreter changed')
    packages.add_file(entries, 'prep_bootstrap.sh', shebang + b'set -e\n' + data[len(shebang) :], member.mode)


def package_sidefiles(entries: dict, package: str) -> dict:
    prefix = f'Library/dpkg/info/{package}.'
    return {
        name.removeprefix(prefix): entry
        for name, entry in entries.items()
        if name.startswith(prefix) and name.removeprefix(prefix) not in ('list', 'md5sums', 'control')
    }


def tree(root: Path, destination: str) -> dict:
    entries = {}
    for path in sorted(root.rglob('*')):
        name = destination + '/' + path.relative_to(root).as_posix()
        if path.is_symlink():
            packages.add_link(entries, name, str(path.readlink()))
        elif path.is_file():
            packages.add_file(entries, name, path.read_bytes(), path.stat().st_mode & 0o777)
        elif path.is_dir():
            member = tarfile.TarInfo(name)
            member.type, member.mode = tarfile.DIRTYPE, 0o755
            entries[name] = member, b''
    return entries


def command_text(data: bytes, offset: int, length: int) -> str:
    cursor = struct.unpack_from('<I', data, offset + 8)[0]
    if not 12 <= cursor < length:
        raise ValueError('Mach-O path is outside its load command')
    raw = data[offset + cursor : offset + length]
    if b'\0' not in raw:
        raise ValueError('unterminated Mach-O path')
    return raw.split(b'\0', 1)[0].decode()


def rootless_library_exists(entries: dict, path: str) -> bool:
    if not path.startswith('/var/jb/'):
        return False
    relative = path.removeprefix('/var/jb/')
    for _ in range(32):
        entry = entries.get(relative)
        if entry is None:
            return False
        if entry[0].isfile():
            return True
        if not entry[0].issym():
            return False
        target = entry[0].linkname
        relative = (
            target.removeprefix('/var/jb/')
            if target.startswith('/var/jb/')
            else posixpath.normpath(posixpath.join(posixpath.dirname(relative), target))
        )
    raise ValueError('cyclic bootstrap library symlink')


def dependency_present(entries: dict, dependency: str, rpaths: list[str]) -> bool:
    if dependency in ('/usr/lib/libellekit.dylib', '/usr/local/lib/libellekit.dylib'):
        return False
    if dependency.startswith(('/System/Library/', '/usr/lib/')):
        return True
    if dependency.startswith('@rpath/'):
        return any(rootless_library_exists(entries, path + '/' + dependency.removeprefix('@rpath/')) for path in rpaths)
    return rootless_library_exists(entries, dependency)


def validate_linkage(entries: dict) -> None:
    critical = {
        'Applications/Sileo.app/Sileo': None,
        'usr/lib/libellekit.dylib': '/var/jb/usr/lib/libellekit.dylib',
        'usr/lib/ellekit/libinjector.dylib': '/var/jb/usr/lib/ellekit/libinjector.dylib',
        'usr/lib/ellekit/MobileSafety.dylib': '/var/jb/usr/lib/ellekit/MobileSafety.dylib',
    }
    for name, install_name in critical.items():
        data = entries[name][1]
        image = macho.macho(data)
        paths = [
            (command, command_text(data, offset, length))
            for command, offset, length in image['commands']
            if command in (*DYLIB_COMMANDS, 0xD, 0x8000001C)
        ]
        if install_name and [path for command, path in paths if command == 0xD] != [install_name]:
            raise ValueError(f'{name}: wrong rootless install name')
        rpaths = [path for command, path in paths if command == 0x8000001C]
        for command, dependency in paths:
            if command in DYLIB_COMMANDS and not dependency_present(entries, dependency, rpaths):
                raise ValueError(f'{name}: unresolved bootstrap dependency {dependency}')


def validate_executables(entries: dict) -> None:
    """Every bootstrap executable needs platform-application so Sandbox allows non-launchd parents to spawn it."""
    for name, (member, data) in entries.items():
        if not member.isfile() or len(data) < 32 or data[:4] not in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
            continue
        image = macho.macho(data)
        if image['kind'] == macho.MH_EXECUTE:
            try:
                check_signature(data, image, require_platform_application=True)
            except ValueError as error:
                raise ValueError(f'{name}: {error}') from error


def control_package(package: str, version: str, text: str = '') -> dict:
    result = {}
    packages.add_file(
        result,
        'control',
        metadata(
            text,
            {
                'Package': package,
                'Version': version,
                'Architecture': 'iphoneos-arm64',
                'Maintainer': 'Switch',
                'Description': 'Switch bootstrap integration',
            },
        ),
    )
    return result


def build_base(base: Path, sources: Path, zstd_lib: Path, out_tar: Path, out_provenance: Path) -> None:
    provenance = base_provenance(argparse.Namespace(base=base, sources=sources))
    entries = packages.read_bootstrap(base, zstd_lib)
    adapt_prep(entries)
    for required in ('Library/dpkg/status', 'bin/sh', '.procursus_strapped'):
        if required not in entries:
            raise ValueError('incomplete Procursus bootstrap')
    with tempfile.TemporaryDirectory(prefix='switch-bootstrap-base-', dir=out_tar.parent) as temporary:
        sign(entries, Path(temporary))
    out_tar.write_bytes(packages.tar_bytes(entries))
    out_provenance.write_text(json.dumps(provenance, sort_keys=True, indent=2) + '\n')


def build_sileo_deb(sileo_deb: Path, sileo_built: Path, out: Path) -> None:
    with tempfile.TemporaryDirectory(prefix='switch-bootstrap-sileo-', dir=out.parent) as temporary:
        work = Path(temporary)
        app = sign_bundle(sileo_built / 'Sileo.app', work / 'Sileo.app', sileo_built / 'Sileo.entitlements')
        sileo = tree(app, 'var/jb/Applications/Sileo.app')
    packages.add_file(sileo, 'var/jb/usr/share/doc/Sileo/LICENSE', (sileo_built / 'Sileo.LICENSE').read_bytes())
    sileo.update(tree(sileo_built / 'licenses', 'var/jb/usr/share/doc/Sileo/dependencies'))
    control = read_control(sileo_deb)
    packages.add_file(control, 'control', metadata(control['control'][1].decode(), {'Version': SILEO_VERSION}))
    adapt_sileo_control(control)
    packages.ensure_directories(sileo, boundary=packages.PREFIX)
    packages.write_deb(out, control, sileo)


def build_ellekit_deb(built: Path, out: Path) -> None:
    ellekit = {}
    for name, destination in (
        ('libellekit.dylib', 'usr/lib/libellekit.dylib'),
        ('libinjector.dylib', 'usr/lib/ellekit/libinjector.dylib'),
        ('MobileSafety.dylib', 'usr/lib/ellekit/MobileSafety.dylib'),
    ):
        packages.add_file(ellekit, 'var/jb/' + destination, (built / name).read_bytes())
    for name, target in (
        ('usr/lib/TweakLoader.dylib', '/var/jb/usr/lib/ellekit/libinjector.dylib'),
        ('usr/lib/TweakInject.dylib', '/var/jb/usr/lib/ellekit/libinjector.dylib'),
        ('usr/lib/libsubstrate.dylib', '/var/jb/usr/lib/libellekit.dylib'),
        ('usr/lib/libhooker.dylib', '/var/jb/usr/lib/libellekit.dylib'),
        ('usr/lib/libblackjack.dylib', '/var/jb/usr/lib/libellekit.dylib'),
        ('Library/MobileSubstrate/DynamicLibraries', '/var/jb/usr/lib/TweakInject'),
        ('Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate', '/var/jb/usr/lib/libellekit.dylib'),
    ):
        packages.add_link(ellekit, 'var/jb/' + name, target)
    for name in ('usr/lib/TweakInject', 'Library/LaunchDaemons'):
        directory = tarfile.TarInfo('var/jb/' + name)
        directory.type, directory.mode = tarfile.DIRTYPE, 0o755
        ellekit[directory.name] = directory, b''
    for name in ('ElleKit.LICENSE', 'ElleKit.Logger.swift'):
        packages.add_file(ellekit, 'var/jb/usr/share/doc/ellekit/' + name, (built / name).read_bytes())
    control = control_package(
        'ellekit',
        ELLEKIT_VERSION,
        'Provides: mobilesubstrate (= 99), org.coolstar.libhooker (= 1.6.9)\n'
        'Conflicts: com.ex.substitute, org.coolstar.libhooker, science.xnu.substitute, '
        'mobilesubstrate, com.saurik.substrate.safemode\n'
        'Replaces: com.ex.libsubstitute, org.coolstar.libhooker, mobilesubstrate\n',
    )
    packages.add_file(
        control,
        'postinst',
        b'#!/var/jb/bin/sh\n'
        b'set -- ${SILEO:-${CYDIA:-}}\n'
        b'if [ "$#" -eq 2 ] && [ "$2" = 1 ]; then\n'
        b'  case "$1" in ""|*[!0-9]*) exit 0;; esac\n'
        b'  echo finish:usreboot >&"$1"\nfi\n',
        0o755,
    )
    with tempfile.TemporaryDirectory(prefix='switch-bootstrap-ellekit-', dir=out.parent) as temporary:
        sign(ellekit, Path(temporary))
    packages.ensure_directories(ellekit, boundary=packages.PREFIX)
    packages.write_deb(out, control, ellekit)


def merge_payload(args: argparse.Namespace) -> None:
    provenance = json.loads(args.base_provenance.read_text())
    entries = packages.read_base_tar(args.base_tar)
    managed_paths = {
        'uikittools': ('uikittools.deb', args.uikittools_deb),
        'launchctl': ('launchctl.deb', args.launchctl_deb),
        'org.coolstar.sileo': ('sileo.deb', args.sileo_deb),
        'ellekit': ('ellekit.deb', args.ellekit_deb),
    }
    for expected_pkg, (filename, path) in managed_paths.items():
        control, files = packages.read_gz_deb(path)
        if packages.register_package(entries, control, files) != expected_pkg:
            raise ValueError(f'{filename}: not the {expected_pkg} package')
    development = None
    dev_paths: dict[str, tuple[str, Path]] = {}
    if args.development:
        development = json.loads(args.development.read_text())
        provided = {}
        for spec in args.development_deb:
            name, _, path_str = spec.partition('=')
            provided[name] = Path(path_str).resolve()
        for name, item in development['packages'].items():
            if name not in provided:
                raise ValueError(f'missing development deb for {name}')
            deb_path = provided[name]
            control, files = packages.read_gz_deb(deb_path)
            if packages.register_package(entries, control, files) != name:
                raise ValueError(f'{item["file"]}: not the {name} package')
            packages.add_file(entries, 'usr/share/Switch/bootstrap-packages/' + item['file'], deb_path.read_bytes())
            dev_paths[name] = (item['file'], deb_path)
    for filename, path in (
        ('sileo.deb', args.sileo_deb),
        ('ellekit.deb', args.ellekit_deb),
        ('uikittools.deb', args.uikittools_deb),
        ('launchctl.deb', args.launchctl_deb),
    ):
        packages.add_file(entries, 'usr/share/Switch/bootstrap-packages/' + filename, path.read_bytes())
    packages.add_file(entries, '.switch_strapped', b'1\n')
    packages.add_file(entries, '.switch-bootstrap-ready', b'1\n')
    refresh_checksums(entries)
    packages.ensure_directories(entries)
    validate_linkage(entries)
    validate_executables(entries)
    tar_data = packages.tar_bytes(entries)
    args.out.write_bytes(tar_data)
    ordered = (
        ('org.coolstar.sileo', 'sileo.deb', args.sileo_deb),
        ('ellekit', 'ellekit.deb', args.ellekit_deb),
        ('uikittools', 'uikittools.deb', args.uikittools_deb),
        ('launchctl', 'launchctl.deb', args.launchctl_deb),
        *((name, *dev_paths[name]) for name in sorted(dev_paths)),
    )
    managed = _managed_manifest_entries(ordered)
    generation = hashlib.sha256(
        b'Switch bootstrap migration v1\n' + json.dumps(managed, sort_keys=True, separators=(',', ':')).encode('ascii')
    ).hexdigest()
    details = {
        'schema_version': 1,
        'archive_sha256': hashlib.sha256(tar_data).hexdigest(),
        'sileo_executable_sha256': hashlib.sha256(entries['Applications/Sileo.app/Sileo'][1]).hexdigest(),
        'managed_packages': managed,
        'managed_generation': generation,
        'holds': [
            'org.coolstar.sileo',
            'ellekit',
            'uikittools',
            'launchctl',
            *sorted((development or {'packages': {}})['packages']),
        ],
        'license_notices': {'depictionkit': 'Pinned upstream README lists its license as TBD; LICENSE.md is absent.'},
        'sources': json.loads(args.sources.read_text()),
        'base': provenance,
    }
    if development:
        details['ssh'] = development['ssh']
    args.manifest.write_text(json.dumps(details, sort_keys=True, indent=2) + '\n')


def _managed_manifest_entries(items: tuple[tuple[str, str, Path], ...]) -> dict:
    result = {}
    for package, filename, path in items:
        text = read_control(path)['control'][1].decode()
        names = [line[9:] for line in text.splitlines() if line.startswith('Package: ')]
        versions = [line[9:] for line in text.splitlines() if line.startswith('Version: ')]
        if names != [package] or len(versions) != 1 or not versions[0]:
            raise ValueError(f'{filename}: invalid managed package identity')
        with path.open('rb') as stream:
            digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        result[package] = {'file': filename, 'sha256': digest, 'size': path.stat().st_size, 'version': versions[0]}
    return result


def managed_package_manifest(directory: Path, development: Path | None = None, record: dict | None = None) -> dict:
    """Return every image's four managed packages followed by a development image's packages."""
    every = (
        ('org.coolstar.sileo', 'sileo.deb', directory / 'sileo.deb'),
        ('ellekit', 'ellekit.deb', directory / 'ellekit.deb'),
        ('uikittools', 'uikittools.deb', directory / 'uikittools.deb'),
        ('launchctl', 'launchctl.deb', directory / 'launchctl.deb'),
    )
    added = tuple(
        (name, item['file'], development / item['file'])
        for name, item in sorted((record or {'packages': {}})['packages'].items())
    )
    return _managed_manifest_entries(every + added)


def base_provenance(args: argparse.Namespace) -> dict:
    digest = hashlib.sha256(args.base.read_bytes()).hexdigest()
    pin = next(item for item in json.loads(args.sources.read_text())['files'] if item['name'] == 'procursus_bootstrap')
    if digest != pin['sha256']:
        raise ValueError('Procursus bootstrap does not match the pinned release')
    return {'kind': 'official-prebuilt', 'archive_sha256': digest, 'url': pin['url'], 'cfver': '1900'}


def refresh_checksums(entries: dict) -> None:
    for name, (_, data) in list(entries.items()):
        if not name.startswith('Library/dpkg/info/') or not name.endswith('.md5sums'):
            continue
        lines = []
        for line in data.decode().splitlines():
            checksum, path = line.split(maxsplit=1)
            relative = path.removeprefix('/').removeprefix('./').removeprefix('var/jb/')
            if relative in entries and entries[relative][0].isfile():
                checksum = hashlib.md5(entries[relative][1]).hexdigest()
            lines.append(checksum + '  ' + path)
        packages.add_file(entries, name, ('\n'.join(lines) + '\n').encode())


def adapt_uikittools(entries: dict, out: Path, uicache: Path, sbreload: Path) -> None:
    package = 'uikittools'
    status = entries['Library/dpkg/status'][1].decode()
    stanza = next(s for s in status.split('\n\n') if s.startswith('Package: uikittools\n'))
    control = package_sidefiles(entries, package)
    text = '\n'.join(line for line in stanza.splitlines() if not line.startswith('Status:')) + '\n'
    version = next(line[9:] for line in text.splitlines() if line.startswith('Version: '))
    packages.add_file(control, 'control', metadata(text, {'Version': version + '+switch4'}))
    files = {}
    for line in entries['Library/dpkg/info/uikittools.list'][1].decode().splitlines():
        name = line.partition(' -> ')[0]
        if name in ('/.', '/var', '/var/jb'):
            continue
        relative = name.removeprefix('/var/jb/').removeprefix('var/jb/')
        if relative not in entries:
            raise ValueError(f'pinned uikittools file is missing: {name}')
        files['var/jb/' + relative] = entries[relative]
    packages.add_file(files, 'var/jb/usr/bin/uicache', uicache.read_bytes(), 0o755)
    packages.add_file(files, 'var/jb/usr/bin/sbreload', sbreload.read_bytes(), 0o755)
    packages.register_package(entries, control, files)
    packages.write_deb(out, control, files)


def main() -> None:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest='step', required=True)

    p = sub.add_parser('base')
    for name in ('base', 'sources', 'zstd-lib', 'out-tar', 'out-provenance'):
        p.add_argument('--' + name, required=True, type=Path)

    p = sub.add_parser('sileo-deb')
    for name in ('sileo-deb', 'sileo-built', 'out'):
        p.add_argument('--' + name, required=True, type=Path)

    p = sub.add_parser('ellekit-deb')
    for name in ('built', 'out'):
        p.add_argument('--' + name, required=True, type=Path)

    p = sub.add_parser('uikittools-deb')
    for name in ('base-tar', 'uicache', 'sbreload', 'out'):
        p.add_argument('--' + name, required=True, type=Path)

    p = sub.add_parser('launchctl-deb')
    for name in ('base-tar', 'launchctl', 'launchctl-license', 'out'):
        p.add_argument('--' + name, required=True, type=Path)

    p = sub.add_parser('merge')
    for name in (
        'base-tar',
        'base-provenance',
        'sources',
        'sileo-deb',
        'ellekit-deb',
        'uikittools-deb',
        'launchctl-deb',
        'out',
        'manifest',
    ):
        p.add_argument('--' + name, required=True, type=Path)
    p.add_argument('--development', type=Path)
    p.add_argument('--development-deb', action='append', default=[])

    args = parser.parse_args()
    if args.step == 'base':
        build_base(
            args.base.resolve(),
            args.sources.resolve(),
            args.zstd_lib.resolve(),
            args.out_tar.resolve(),
            args.out_provenance.resolve(),
        )
    elif args.step == 'sileo-deb':
        build_sileo_deb(args.sileo_deb.resolve(), args.sileo_built.resolve(), args.out.resolve())
    elif args.step == 'ellekit-deb':
        build_ellekit_deb(args.built.resolve(), args.out.resolve())
    elif args.step == 'uikittools-deb':
        entries = packages.read_base_tar(args.base_tar.resolve())
        adapt_uikittools(entries, args.out.resolve(), args.uicache.resolve(), args.sbreload.resolve())
    elif args.step == 'launchctl-deb':
        entries = packages.read_base_tar(args.base_tar.resolve())
        adapt_launchctl(entries, args.out.resolve(), args.launchctl.resolve(), args.launchctl_license.resolve())
    else:
        for attr in (
            'base_tar',
            'base_provenance',
            'sources',
            'sileo_deb',
            'ellekit_deb',
            'uikittools_deb',
            'launchctl_deb',
            'out',
            'manifest',
            'development',
        ):
            val = getattr(args, attr)
            setattr(args, attr, val.resolve() if val else None)
        merge_payload(args)


if __name__ == '__main__':
    main()
