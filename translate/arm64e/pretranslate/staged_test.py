"""End-to-end equivalence tests for the staged Bazel pretranslate pipeline vs standalone translate_tree."""

import dataclasses
import hashlib
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tools.install import delta, pretranslate
from tools.trustcache.trustcache import trust_module
from translate.arm64e.pretranslate import common

DRIVER = Path(__file__).with_name('translate_tree.py')
MACHO = b'\xcf\xfa\xed\xfe'
MAIN_CACHE = 'System/Library/Caches/com.apple.dyld'
DRIVERKIT_CACHE = 'System/DriverKit/System/Library/dyld'

FAKE_TOOL = """#!{python}
import hashlib, json, struct, sys
from pathlib import Path
with open(sys.argv[0] + '.calls', 'a') as calls:
    calls.write(' '.join(sys.argv[1:]) + '\\n')
cmd = sys.argv[1]
if cmd == 'pretranslate':
    args = sys.argv[2:]
    report, edits = None, []
    i = 0
    while i < len(args) and args[i].startswith('-'):
        if args[i] == '-r':
            report = args[i + 1]; i += 2
        elif args[i] == '-e':
            edits.append(args[i + 1]); i += 2
        else:
            sys.exit(2)
    src, out = Path(args[i]), Path(args[i + 1])
    raw = src.read_bytes()
    if b'FALLBACK' in raw:
        Path(report).write_text(json.dumps(dict(slices=[dict(status='fallback', why='synthetic fallback')])))
        sys.exit(0)
    if b'UNCHANGED' in raw and not edits:
        out.write_bytes(raw)
        unchanged = dict(status='unchanged', cdhash_in=hashlib.sha1(raw).hexdigest())
        Path(report).write_text(json.dumps(dict(slices=[unchanged])))
        sys.exit(0)
    buf = bytearray(raw)
    for spec in edits:
        off_s, stock_h, at_s, patched_h = spec.split(':')
        off, at = int(off_s, 0), int(at_s, 0)
        stock, patched = bytes.fromhex(stock_h), bytes.fromhex(patched_h)
        if bytes(buf[off : off + len(stock)]) != stock:
            sys.exit(1)
        if patched:
            buf[off + at : off + at + len(patched)] = patched
    out.write_bytes(b'translated {salt} ' + bytes(buf))
    if b'FAT2' in raw:
        slices = [
            dict(status='translated', cdhash_in=hashlib.sha1(raw + b'0').hexdigest(),
                 cdhash_out=hashlib.sha1(out.read_bytes() + b'0').hexdigest()),
            dict(status='translated', cdhash_in=hashlib.sha1(raw + b'1').hexdigest(),
                 cdhash_out=hashlib.sha1(out.read_bytes() + b'1').hexdigest()),
        ]
    else:
        slices = [dict(status='translated', cdhash_in=hashlib.sha1(raw).hexdigest(),
                       cdhash_out=hashlib.sha1(out.read_bytes()).hexdigest())]
    Path(report).write_text(json.dumps(dict(slices=slices)))
elif cmd == 'plan':
    args = sys.argv[2:]
    out_plan, splices, bolt_profile, opt_kb = None, None, None, None
    i = 0
    while i < len(args) and args[i].startswith('-'):
        if args[i] == '-o':
            out_plan = Path(args[i + 1]); i += 2
        elif args[i] == '-p':
            splices = Path(args[i + 1]); i += 2
        elif args[i] == '-B':
            bolt_profile = Path(args[i + 1]); i += 2
        elif args[i] == '-O':
            opt_kb = args[i + 1]; i += 2
        else:
            sys.exit(2)
    main_path = Path(args[i])
    data = main_path.read_bytes()
    off, count = struct.unpack_from('<II', data, 0x188)
    h = hashlib.sha1(data)
    for k in range(count):
        suffix = data[off + 56 * k + 24 : off + 56 * k + 56].split(b'\\0')[0].decode()
        h.update(main_path.with_name(main_path.name + suffix).read_bytes())
    extra = b'+' + hashlib.sha1(splices.read_bytes()).hexdigest().encode() if splices else b''
    if bolt_profile:
        extra += b'+bolt=' + hashlib.sha1(bolt_profile.read_bytes()).hexdigest().encode()
    if opt_kb:
        extra += b'+opt=' + opt_kb.encode()
    out_plan.write_bytes(b'plan of ' + h.hexdigest().encode() + extra)
elif cmd == 'dsc-apply':
    pairs, plan, src, out = (Path(a) for a in sys.argv[3:7])
    raw = src.read_bytes()
    out.write_bytes(raw if b'KEEP_SAME' in raw else b'translated ' + raw + plan.read_bytes() + pairs.read_bytes())
    print(hashlib.sha1(out.read_bytes()).hexdigest(), 'pages 1')
else:
    sys.exit(2)
"""


def _der_tlv(tag: int, body: bytes) -> bytes:
    n = len(body)
    if n < 0x80:
        length = bytes([n])
    else:
        b = n.to_bytes((n.bit_length() + 7) // 8, 'big')
        length = bytes([0x80 | len(b)]) + b
    return bytes([tag]) + length + body


def fake_im4p_trustcache(entries: list[tuple[bytes, int, int]]) -> bytes:
    payload = trust_module(entries)
    inner = _der_tlv(0x16, b'IM4P') + _der_tlv(0x16, b'trst') + _der_tlv(0x16, b'test') + _der_tlv(0x04, payload)
    return _der_tlv(0x30, inner)


def fake_cache_file(tag: bytes, suffixes: list[str] = ()) -> bytes:
    sub_off = 0x190
    sig_off = max(0x300, sub_off + 56 * len(suffixes) + 16)
    data = bytearray(sig_off + 0x40)
    data[:16] = b'dyld_v1  arm64e\0'
    struct.pack_into('<QQ', data, 0x28, sig_off, 0x40)
    struct.pack_into('<II', data, 0x188, sub_off, len(suffixes))
    for i, suffix in enumerate(suffixes):
        enc = suffix.encode()
        data[sub_off + 56 * i + 24 : sub_off + 56 * i + 24 + len(enc)] = enc
    cd_body = b'\xfa\xde\x0c\x02' + struct.pack('>I', 12 + len(tag)) + b'\x00\x00\x00\x00' + tag
    data[sig_off : sig_off + len(cd_body)] = cd_body
    return bytes(data) + tag


def fake_cache_cdhash_in(raw: bytes) -> bytes:
    sig_off, _ = struct.unpack_from('<QQ', raw, 0x28)
    cd = raw.index(b'\xfa\xde\x0c\x02', sig_off)
    length = struct.unpack_from('>I', raw, cd + 4)[0]
    return hashlib.sha256(raw[cd : cd + length]).digest()[:20]


def run_driver(*args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run([sys.executable, str(DRIVER), *args], check=check, capture_output=True, text=True)


def sandbox_mirror(src_dir: Path, dst_dir: Path) -> Path:
    """Mirror a TreeArtifact directory with symlinked leaf files, as Bazel's darwin-sandbox stages inputs."""
    dst_dir.mkdir(parents=True, exist_ok=True)
    for src in sorted(src_dir.rglob('*')):
        dst = dst_dir / src.relative_to(src_dir)
        if src.is_dir():
            dst.mkdir(parents=True, exist_ok=True)
        else:
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.symlink_to(src.resolve())
    return dst_dir


@dataclasses.dataclass(frozen=True)
class StagedJob:
    role: str
    volume: Path
    out_dir: Path
    work: Path
    macho_tool: Path
    dsc_tool: Path | None = None
    num_macho_shards: int = 1
    num_dsc_shards: int = 16
    edits: Path | None = None
    apple_trustcaches: tuple[Path, ...] = ()
    external_pairs: tuple[Path, ...] = ()
    splices: Path | None = None
    bolt_profile: Path | None = None
    opt_kb: int = 0


def _run_edit_stages(job: StagedJob, sb_macho: list[tuple[str, Path]], macho_index: Path) -> tuple[Path, Path, Path]:
    sandbox = job.work / 'sandbox'
    edit_paths = job.work / 'edits/edit_paths.json'
    run_driver('edit-keys', '--edits', str(job.edits), '--out', str(edit_paths))
    edited_src = job.work / 'edits/src'
    pick_args = [
        'pick-edits',
        '--role',
        job.role,
        '--edit-paths',
        str(edit_paths),
        '--macho-index',
        str(macho_index),
        '--out-dir',
        str(edited_src),
    ]
    for name, d in sb_macho:
        pick_args += ['--macho-shard', f'{name}={d}']
    run_driver(*pick_args)
    sb_edited = sandbox_mirror(edited_src, sandbox / 'edits/src')
    edited_report = job.work / 'reports/edited.json'
    edited_manifest = job.work / 'reports/edited.manifest.json'
    run_driver(
        'macho-shard',
        '--role',
        job.role,
        '--tool',
        str(job.macho_tool),
        '--src-dir',
        str(sb_edited),
        '--out-dir',
        str(job.out_dir / 'edited'),
        '--shard-name',
        'edited',
        '--edits',
        str(job.edits),
        '--report',
        str(edited_report),
        '--manifest-out',
        str(edited_manifest),
    )
    return edit_paths, edited_report, edited_manifest


def _run_dsc_stages(
    job: StagedJob,
    macho_reports: list[Path],
    extract_dk: Path,
    extract_dsc: list[tuple[str, Path]],
    main_dsc_index: Path,
) -> tuple[list[Path], Path, Path]:
    tool = job.dsc_tool or job.macho_tool
    all_pairs = job.work / 'pairs/all_pairs.txt'
    pairs_args = ['pairs', '--out', str(all_pairs)]
    for r in macho_reports:
        pairs_args += ['--macho-report', str(r)]
    for p in job.external_pairs:
        pairs_args += ['--cdhash-pairs', str(p)]
    run_driver(*pairs_args)

    sandbox = job.work / 'sandbox'
    sb_dk = sandbox_mirror(extract_dk, sandbox / 'extract/dk')
    sb_dsc = [(name, sandbox_mirror(d, sandbox / 'extract' / name)) for name, d in extract_dsc]
    dk_plan = job.work / 'plans/system_cryptex.driverkit.a64xplan'
    run_driver('dsc-plan', '--tool', str(tool), '--cache-dir', str(sb_dk), '--out', str(dk_plan))
    dk_report = job.work / 'reports/dk.json'
    run_driver(
        'dsc-apply',
        '--tool',
        str(tool),
        '--src-dir',
        str(sb_dk),
        '--index-name',
        'index.json',
        '--plan',
        str(dk_plan),
        '--pairs',
        str(all_pairs),
        '--out-dir',
        str(job.out_dir / 'dk'),
        '--shard-name',
        'dk',
        '--report',
        str(dk_report),
    )

    main_plan = job.work / 'plans/system_cryptex.a64xplan'
    plan_args = ['dsc-plan', '--tool', str(tool), '--main-dsc-index', str(main_dsc_index), '--out', str(main_plan)]
    for name, d in sb_dsc:
        plan_args += ['--dsc-shard', f'{name}={d}']
    if job.splices:
        plan_args += ['--splices', str(job.splices)]
    if job.bolt_profile:
        plan_args += ['--bolt-profile', str(job.bolt_profile)]
    if job.opt_kb:
        plan_args += ['--opt-kb', str(job.opt_kb)]
    run_driver(*plan_args)

    dsc_reports: list[Path] = []
    for name, d in sb_dsc:
        report = job.work / f'reports/{name}.json'
        dsc_reports.append(report)
        run_driver(
            'dsc-apply',
            '--tool',
            str(tool),
            '--src-dir',
            str(d),
            '--index-name',
            'shard_index.json',
            '--plan',
            str(main_plan),
            '--pairs',
            str(all_pairs),
            '--out-dir',
            str(job.out_dir / name),
            '--shard-name',
            name,
            '--report',
            str(report),
        )
    dsc_reports.append(dk_report)
    return dsc_reports, dk_plan, main_plan


def _run_reduce_stage(
    job: StagedJob, macho_reports: list[Path], edited_report: Path | None, dsc_reports: list[Path]
) -> None:
    reduce_args = [
        'reduce',
        '--role',
        job.role,
        '--manifest-out',
        str(job.out_dir / f'{job.role}.manifest.json'),
        '--trustcache-out',
        str(job.out_dir / f'{job.role}.trustcache'),
        '--cdhash-pairs-out',
        str(job.out_dir / f'{job.role}.cdhash-pairs'),
    ]
    if job.role == 'system_cryptex':
        reduce_args += ['--cache-list-out', str(job.out_dir / 'a64x-cache-pretranslated.bin')]
    for r in macho_reports:
        reduce_args += ['--macho-report', str(r)]
    if edited_report is not None:
        reduce_args += ['--edited-report', str(edited_report)]
    for r in dsc_reports:
        reduce_args += ['--dsc-report', str(r)]
    for tc in job.apple_trustcaches:
        reduce_args += ['--apple-trustcache', str(tc)]
    run_driver(*reduce_args)


def run_staged_role(job: StagedJob) -> dict[str, Path]:
    sandbox = job.work / 'sandbox'
    extract_macho = [(f'm{i:02d}', job.work / f'extract/m{i:02d}') for i in range(job.num_macho_shards)]
    macho_index = job.work / 'extract/macho_index.json'
    extract_dk = job.work / 'extract/dk'
    main_dsc_index = job.work / 'extract/main_dsc_index.json'
    extract_dsc = [(f'dsc{i:02d}', job.work / f'extract/dsc{i:02d}') for i in range(job.num_dsc_shards)]

    extract_args = [
        'extract-volume',
        '--role',
        job.role,
        '--volume',
        str(job.volume),
        '--macho-index',
        str(macho_index),
    ]
    for name, d in extract_macho:
        extract_args += ['--macho-shard', f'{name}={d}']
    if job.role == 'system_cryptex':
        extract_args += ['--dk-out', str(extract_dk), '--main-dsc-index', str(main_dsc_index)]
        for name, d in extract_dsc:
            extract_args += ['--dsc-shard', f'{name}={d}']
    run_driver(*extract_args)

    sb_macho = [(name, sandbox_mirror(d, sandbox / 'extract' / name)) for name, d in extract_macho]
    macho_reports = []
    for name, src_dir in sb_macho:
        report = job.work / f'reports/{name}.json'
        macho_reports.append(report)
        run_driver(
            'macho-shard',
            '--role',
            job.role,
            '--tool',
            str(job.macho_tool),
            '--src-dir',
            str(src_dir),
            '--out-dir',
            str(job.out_dir / name),
            '--shard-name',
            name,
            '--report',
            str(report),
        )

    artifacts: dict[str, Path] = {'macho_index': macho_index}
    edited_report: Path | None = None
    if job.edits is not None:
        edit_paths, edited_report, edited_manifest = _run_edit_stages(job, sb_macho, macho_index)
        artifacts['edit_paths'] = edit_paths
        artifacts['edited_manifest'] = edited_manifest

    dsc_reports: list[Path] = []
    if job.role == 'system_cryptex':
        dsc_reports, dk_plan, main_plan = _run_dsc_stages(job, macho_reports, extract_dk, extract_dsc, main_dsc_index)
        artifacts['dk_plan'] = dk_plan
        artifacts['main_plan'] = main_plan

    _run_reduce_stage(job, macho_reports, edited_report, dsc_reports)
    return artifacts


def _strip_file(entries: list[dict]) -> list[dict]:
    return [{k: v for k, v in e.items() if k != 'file'} for e in entries]


class StagedEquivalenceTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def make_tool(self, name: str = 'arm64e', salt: str = 'one') -> Path:
        tool = self.dir / name
        tool.write_text(FAKE_TOOL.format(python=sys.executable, salt=salt))
        tool.chmod(0o755)
        return tool

    def _assert_delta_equivalent(self, mono_dir: Path, staged_dir: Path, role: str) -> None:
        self.assertEqual(
            (mono_dir / f'{role}.trustcache').read_bytes(),
            (staged_dir / f'{role}.trustcache').read_bytes(),
        )
        self.assertEqual(
            (mono_dir / f'{role}.cdhash-pairs').read_text(),
            (staged_dir / f'{role}.cdhash-pairs').read_text(),
        )
        if (mono_dir / 'a64x-cache-pretranslated.bin').is_file():
            self.assertEqual(
                (mono_dir / 'a64x-cache-pretranslated.bin').read_bytes(),
                (staged_dir / 'a64x-cache-pretranslated.bin').read_bytes(),
            )
        mono_manifest = json.loads((mono_dir / f'{role}.manifest.json').read_text())
        staged_manifest = json.loads((staged_dir / f'{role}.manifest.json').read_text())
        self.assertEqual(mono_manifest['role'], staged_manifest['role'])
        self.assertEqual(mono_manifest['translator'], staged_manifest['translator'])
        self.assertEqual(_strip_file(mono_manifest['files']), _strip_file(staged_manifest['files']))
        for me, se in zip(
            delta.load(mono_dir / f'{role}.manifest.json'),
            delta.load(staged_dir / f'{role}.manifest.json'),
            strict=True,
        ):
            self.assertNotIn('..', Path(se['file']).parts)
            self.assertEqual(me['path'], se['path'])
            self.assertEqual(me['source'].read_bytes(), se['source'].read_bytes())

    def test_os_role_staged_matches_standalone_and_updates_work(self) -> None:
        volume = self.dir / 'os_vol'
        stock_patch = b'\x13\x00\x80\xd2\x55\x7e\x91\xd2'
        patched_v1 = b'\x15\x20\x80\xd2\x15\x04\xa2\xf2'
        patched_v2 = b'\x15\x22\x80\xd2\x15\x04\xa2\xf2'
        files = {
            'usr/bin/a-dash': MACHO + b'dash-before-slash-in-ascii',
            'usr/bin/a/inside': MACHO + b'component-order-test',
            'usr/bin/fat': MACHO + b'FAT2-payload',
            'usr/bin/fallback': MACHO + b'FALLBACK',
            'usr/bin/unchanged': MACHO + b'UNCHANGED',
            'usr/bin/plain-text': b'not a macho',
            'usr/libexec/locationd': MACHO + stock_patch,
            'System/Library/PrivateFrameworks/TCC.framework/Support/tccd': MACHO + b'UNCHANGED' + stock_patch,
        }
        for i in range(20):
            files[f'usr/lib/lib{i:02d}.dylib'] = MACHO + f'lib-{i:02d}'.encode()
        for rel, content in files.items():
            p = volume / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(content)
        (volume / 'usr/bin/link').symlink_to('a-dash')

        edits_path = self.dir / 'edits.json'
        edits_path.write_text(
            json.dumps(
                {
                    'files': {
                        '/usr/libexec/locationd': [
                            {'fileoff': '0x4', 'stock': stock_patch.hex(), 'at': 0, 'patched': patched_v1.hex()}
                        ],
                        '/System/Library/PrivateFrameworks/TCC.framework/Support/tccd': [
                            {
                                'fileoff': hex(4 + len(b'UNCHANGED')),
                                'stock': stock_patch.hex(),
                                'at': 0,
                                'patched': patched_v1.hex(),
                            }
                        ],
                    }
                }
            )
        )
        apple_tc = self.dir / 'static.im4p'
        apple_tc.write_bytes(
            fake_im4p_trustcache(
                [
                    (hashlib.sha1(files['usr/libexec/locationd']).digest(), 1, 7),
                    (hashlib.sha1(files['usr/bin/a-dash']).digest(), 0, 3),
                ]
            )
        )
        tool = self.make_tool()
        mono_out, staged_out = self.dir / 'mono_os', self.dir / 'staged_os'
        run_driver(
            '--role',
            'os',
            '--tool',
            str(tool),
            '--volume',
            str(volume),
            '--out',
            str(mono_out),
            '--edits',
            str(edits_path),
            '--apple-trustcache',
            str(apple_tc),
        )
        arts = run_staged_role(
            StagedJob(
                role='os',
                volume=volume,
                out_dir=staged_out,
                work=self.dir / 'staged_os_work',
                macho_tool=tool,
                num_macho_shards=16,
                edits=edits_path,
                apple_trustcaches=(apple_tc,),
            )
        )
        self._assert_delta_equivalent(mono_out, staged_out, 'os')

        by_path = {e['path']: e for e in json.loads((staged_out / 'os.manifest.json').read_text())['files']}
        for edited_path in ('/usr/libexec/locationd', '/System/Library/PrivateFrameworks/TCC.framework/Support/tccd'):
            self.assertTrue(by_path[edited_path]['file'].startswith('edited/files/'))
        pinned = {
            p: by_path[p]['cdhash'][0]
            for p in ('/usr/libexec/locationd', '/System/Library/PrivateFrameworks/TCC.framework/Support/tccd')
        }
        updates_out = self.dir / 'updates_out'
        pretranslate.carried_updates(staged_out, 'os', pinned, updates_out, manifest=arts['edited_manifest'])
        self.assertEqual(
            (updates_out / 'usr/libexec/locationd').read_bytes(),
            (staged_out / by_path['/usr/libexec/locationd']['file']).read_bytes(),
        )
        self.assertEqual(json.loads((updates_out / pretranslate.UPDATES_LIST).read_text()), pinned)

        edits_v2 = self.dir / 'edits_v2.json'
        edits_v2.write_text(edits_path.read_text().replace(patched_v1.hex(), patched_v2.hex()))
        keys_v2 = self.dir / 'edit_paths_v2.json'
        run_driver('edit-keys', '--edits', str(edits_v2), '--out', str(keys_v2))
        self.assertEqual(arts['edit_paths'].read_bytes(), keys_v2.read_bytes())

    def test_system_cryptex_staged_matches_standalone_and_isolates_driverkit(self) -> None:
        volume = self.dir / 'sys_vol'
        (volume / 'usr/bin').mkdir(parents=True)
        for name in ('alpha', 'beta', 'gamma'):
            (volume / f'usr/bin/{name}').write_bytes(MACHO + name.encode())

        main_suffixes = [f'.{i:02d}' for i in range(1, 20)]
        main_dir = volume / MAIN_CACHE
        main_dir.mkdir(parents=True)
        main_bytes = fake_cache_file(b'main-00', main_suffixes)
        (main_dir / 'dyld_shared_cache_arm64e').write_bytes(main_bytes)
        trust_entries = [(fake_cache_cdhash_in(main_bytes), 0, 5)]
        for idx, suffix in enumerate(main_suffixes):
            raw = fake_cache_file(b'KEEP_SAME' if idx == 4 else f'main-{suffix}'.encode())
            (main_dir / f'dyld_shared_cache_arm64e{suffix}').write_bytes(raw)
            trust_entries.append((fake_cache_cdhash_in(raw), 0, 5))
        (main_dir / 'dyld_shared_cache_arm64e.symbols').write_bytes(b'ignore-symbols')
        (main_dir / 'dyld_shared_cache_arm64e.atlas').write_bytes(b'ignore-atlas')

        dk_suffixes = ['.01', '.02']
        dk_dir = volume / DRIVERKIT_CACHE
        dk_dir.mkdir(parents=True)
        dk_main = fake_cache_file(b'dk-00', dk_suffixes)
        (dk_dir / 'dyld_shared_cache_arm64e').write_bytes(dk_main)
        trust_entries.append((fake_cache_cdhash_in(dk_main), 1, 9))
        for suffix in dk_suffixes:
            raw = fake_cache_file(f'dk-{suffix}'.encode())
            (dk_dir / f'dyld_shared_cache_arm64e{suffix}').write_bytes(raw)
            trust_entries.append((fake_cache_cdhash_in(raw), 1, 9))
        (dk_dir / 'dyld_shared_cache_arm64e.symbols').write_bytes(b'ignore-dk-symbols')

        apple_tc = self.dir / 'sys.im4p'
        apple_tc.write_bytes(fake_im4p_trustcache(trust_entries))
        os_pairs = self.dir / 'os.cdhash-pairs'
        os_pairs.write_text('11' * 20 + ' ' + '22' * 20 + '\n')
        app_pairs = self.dir / 'app_cryptex.cdhash-pairs'
        app_pairs.write_text('33' * 20 + ' ' + '44' * 20 + '\n')
        splices = self.dir / 'splices.a64xsplice'
        splices.write_bytes(b'splice-bundle-v1')
        bolt = self.dir / 'bolt.txt'
        bolt.write_text('B 0x180000000 500\n')

        mono_tool, staged_tool = self.make_tool('arm64e_mono'), self.make_tool('arm64e_staged')
        mono_out, staged_out = self.dir / 'mono_sys', self.dir / 'staged_sys'
        run_driver(
            '--role',
            'system_cryptex',
            '--tool',
            str(mono_tool),
            '--volume',
            str(volume),
            '--out',
            str(mono_out),
            '--apple-trustcache',
            str(apple_tc),
            '--cdhash-pairs',
            str(os_pairs),
            '--cdhash-pairs',
            str(app_pairs),
            '--splices',
            str(splices),
            '--bolt-profile',
            str(bolt),
            '--opt-kb',
            '8192',
        )
        run_staged_role(
            StagedJob(
                role='system_cryptex',
                volume=volume,
                out_dir=staged_out,
                work=self.dir / 'staged_sys_work',
                macho_tool=staged_tool,
                dsc_tool=staged_tool,
                num_macho_shards=1,
                num_dsc_shards=16,
                apple_trustcaches=(apple_tc,),
                external_pairs=(os_pairs, app_pairs),
                splices=splices,
                bolt_profile=bolt,
                opt_kb=8192,
            )
        )
        self._assert_delta_equivalent(mono_out, staged_out, 'system_cryptex')

        plan_calls = [
            line for line in Path(str(staged_tool) + '.calls').read_text().splitlines() if line.startswith('plan ')
        ]
        self.assertEqual(len(plan_calls), 2)
        dk_call, main_call = plan_calls
        for flag in ('-p', '-B', '-O'):
            self.assertNotIn(flag, dk_call)
            self.assertIn(flag, main_call)

    def test_error_paths_empty_caches_and_dual_tools(self) -> None:
        volume = self.dir / 'empty_sys'
        (volume / 'usr/bin').mkdir(parents=True)
        (volume / 'usr/bin/only').write_bytes(MACHO + b'only')
        (volume / 'usr/bin/fb').write_bytes(MACHO + b'FALLBACK')

        macho_tool = self.make_tool('arm64e_macho', salt='m')
        dsc_tool = self.make_tool('arm64e_dsc', salt='d')
        out, work = self.dir / 'empty_out', self.dir / 'w'
        arts = run_staged_role(
            StagedJob(
                role='system_cryptex',
                volume=volume,
                out_dir=out,
                work=work,
                macho_tool=macho_tool,
                dsc_tool=dsc_tool,
                num_macho_shards=1,
                num_dsc_shards=2,
            )
        )
        self.assertEqual(arts['dk_plan'].read_bytes(), b'')
        self.assertEqual(arts['main_plan'].read_bytes(), b'')
        self.assertEqual((out / 'a64x-cache-pretranslated.bin').read_bytes(), b'')
        manifest = json.loads((out / 'system_cryptex.manifest.json').read_text())
        self.assertIn('+', manifest['translator'])
        self.assertEqual([e['path'] for e in manifest['files']], ['/usr/bin/only'])

        missing_paths = work / 'missing_paths.json'
        missing_paths.write_text(json.dumps({'paths': ['/usr/bin/nope']}))
        bad_pick = run_driver(
            'pick-edits',
            '--role',
            'os',
            '--edit-paths',
            str(missing_paths),
            '--macho-index',
            str(arts['macho_index']),
            '--macho-shard',
            f'm00={work / "extract/m00"}',
            '--out-dir',
            str(work / 'picked'),
            check=False,
        )
        self.assertNotEqual(bad_pick.returncode, 0)
        self.assertIn('/usr/bin/nope', bad_pick.stderr)

        fb_edits = work / 'fb_edits.json'
        fb_edits.write_text(
            json.dumps(
                {'files': {'/usr/bin/fb': [{'fileoff': '0x4', 'stock': b'FALLBACK'.hex(), 'at': 0, 'patched': ''}]}}
            )
        )
        bad_edit = run_driver(
            'macho-shard',
            '--role',
            'os',
            '--tool',
            str(macho_tool),
            '--src-dir',
            str(work / 'extract/m00'),
            '--out-dir',
            str(work / 'fb_out'),
            '--shard-name',
            'edited',
            '--edits',
            str(fb_edits),
            '--report',
            str(work / 'fb_rep.json'),
            check=False,
        )
        self.assertNotEqual(bad_edit.returncode, 0)
        self.assertIn('was not translated', bad_edit.stderr)

    def test_dsc_header_helpers_use_bounded_reads(self) -> None:
        sparse = self.dir / 'sparse_dsc'
        sub_off = 0x200
        sig_off = 64 << 20
        cd_body = b'\xfa\xde\x0c\x02' + struct.pack('>I', 16) + b'\x00\x00\x00\x00test'
        with open(sparse, 'wb') as f:
            f.write(b'dyld_v1  arm64e\0')
            f.seek(0x28)
            f.write(struct.pack('<QQ', sig_off, len(cd_body)))
            f.seek(0x188)
            f.write(struct.pack('<II', sub_off, 2))
            f.seek(sub_off + 24)
            f.write(b'.01\0')
            f.seek(sub_off + 56 + 24)
            f.write(b'.02\0')
            f.seek(sig_off)
            f.write(cd_body)
        self.assertEqual(common.subcache_suffixes(sparse), ['.01', '.02'])
        self.assertEqual(common.cache_cdhash_in(sparse), hashlib.sha256(cd_body).digest()[:20].hex())


if __name__ == '__main__':
    unittest.main()
