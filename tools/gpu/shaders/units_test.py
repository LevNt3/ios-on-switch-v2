"""Tests for semantic domain routing, Starlark/Python parity, minimal stores, and zero dropped lines."""

import hashlib
import importlib.util
import json
import os
import re
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.gpu.shaders import plan, units

_PACK_DIR = Path(importlib.util.find_spec('drivers.TegraGM20BMetal.pack.make_pack').origin).parent
sys.path.insert(0, str(_PACK_DIR))
sys.path.insert(0, str(_PACK_DIR / 'ca'))
sys.path.insert(0, str(_PACK_DIR / 'rb'))
import caset  # noqa: E402
import caspec  # noqa: E402
import directbucket  # noqa: E402
import directlink  # noqa: E402
import make_pack  # noqa: E402
import packfile  # noqa: E402
import rbspec  # noqa: E402

PACK_SPEC = units.DomainSpec.from_json(Path(os.environ['PACK_DOMAINS_SPEC']))
SEED_SPEC = units.DomainSpec.from_json(Path(os.environ['SEED_DOMAINS_SPEC']))
STARLARK_PARITY = json.loads(Path(os.environ['DOMAINS_PARITY']).read_text())

_FETCH_TAG_RE = re.compile(r' (?:rung|free)=\S+')
_TIER_TAG_RE = re.compile(r' tier=1(?= )')


def _blob(data: bytes) -> bytes:
    return struct.pack('<I', len(data)) + data


def _empty_program() -> bytes:
    return _blob(b'') * 4 + struct.pack('<I', 0)


def _drec(key: str, regs: dict[int, int] | None = None) -> bytes:
    pipeline = struct.pack('<Q', packfile.fnv(key.encode())) + bytes(directlink.PIPELINE_BYTES - 8)
    reg_bytes = b''.join(struct.pack('<II', m, v) for m, v in (regs or {}).items())
    return (
        b'DREC'
        + struct.pack('<I', 0)
        + _blob(key.encode())
        + _blob(b'')
        + _blob(pipeline)
        + _blob(key.encode())
        + _blob(reg_bytes)
        + _empty_program()
        + _empty_program()
        + _blob(b'')
        + struct.pack('<I', 0)
        + struct.pack('<I', 0)
        + _blob(b'')
        + _blob(b'')
        + struct.pack('<I', 0)
        + _blob(b'') * 3
        + struct.pack('<I', 0)
        + _blob(b'') * 3
    )


def _dfky(fast: int, key: str, tier: int) -> bytes:
    return b'DFKY' + _blob(struct.pack('<QQQ', fast, packfile.fnv(key.encode()), tier))


def _drfl(key: str, data: bytes) -> bytes:
    return b'DRFL' + struct.pack('<I', 0) + _blob(key.encode()) + _blob(data)


def _route_pack_group(group: str, line: str) -> str:
    override: str | None = None if group == 'other' else group
    if override is None:
        base = units.line_domain(line, PACK_SPEC)
        if base == 'quartzcore':
            override = 'quartzcore_hot'
        elif base == 'renderbox':
            override = 'renderbox_hot'
    return units.route_line(line, PACK_SPEC, units.pack_subkey(line), domain_override=override)


def _split_snapshot(
    qc_digest: str, qc_json: Path, ca_prefs: Path, corpus_lines: list[str], names: list[str]
) -> tuple[dict[str, str], dict[str, list[str]]]:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        corpus = root / 'corpus.log'
        corpus.write_text(''.join(corpus_lines))
        work = root / 'work'
        work.mkdir()
        with mock.patch.object(make_pack, '_qc_tables_path', return_value=(qc_digest, qc_json)):
            groups = make_pack.ca_corpus_groups(root / 'qc.metallib', corpus, work, names, ca_prefs)
        dirs = make_pack.split_unit_groups(groups, work, PACK_SPEC.unit_names, _route_pack_group)
        hashes = {d.name: hashlib.sha256((d / 'corpus.log').read_bytes()).hexdigest() for d in dirs}
        texts = {d.name: (d / 'corpus.log').read_text().splitlines() for d in dirs}
        return hashes, texts


class UnitsTest(unittest.TestCase):
    def test_starlark_and_python_classify_root_paths_identically(self):
        self.assertGreater(len(STARLARK_PARITY), 30)
        for path, starlark_domain in STARLARK_PARITY.items():
            with self.subTest(path=path):
                self.assertEqual(units.classify_root_path(path, PACK_SPEC), starlark_domain)
                self.assertEqual(units.classify_root_path(path, SEED_SPEC), starlark_domain)

    def test_renderbox_and_icon_rendering_share_renderbox_domain(self):
        line = (
            'R ok=1 label=custom_effect samples=1 topo=0 ds=260/260 c0=550:15:1:1:5:0:1:5:0'
            ' | v custom_effect_vertex lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | f custom_effect_fragment lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | fp clampToEdges_v1 lib=/System/Library/PrivateFrameworks/IconRendering.framework/default.metallib | '
        )
        pack_unit = units.route_line(line, PACK_SPEC, units.pack_subkey(line))
        seed_unit = units.route_line(line, SEED_SPEC, plan._program(line))
        self.assertTrue(pack_unit.startswith('rb_'), pack_unit)
        self.assertTrue(seed_unit.startswith('rb_'), seed_unit)

    def test_cross_domain_line_routes_to_cross_lib_fallback(self):
        line = (
            'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0'
            ' | v v0 lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | f f0 lib=/System/Library/Frameworks/PencilKit.framework/default.metallib | '
        )
        self.assertEqual(units.route_line(line, PACK_SPEC, units.pack_subkey(line)), 'cross_lib')
        self.assertEqual(units.route_line(line, SEED_SPEC, plan._program(line)), 'cross_lib')

    def test_pack_layout_orders_hot_and_manifest_before_closure_with_padded_names(self):
        self.assertEqual(PACK_SPEC.domain_units['quartzcore_hot'], tuple(f'ca_hot_{i:02d}' for i in range(4)))
        self.assertEqual(PACK_SPEC.domain_units['quartzcore_manifest'], ('ca_manifest_00', 'ca_manifest_01'))
        self.assertEqual(PACK_SPEC.domain_units['quartzcore'], tuple(f'ca_{i:03d}' for i in range(128)))
        self.assertEqual(PACK_SPEC.domain_units['renderbox_hot'], ('rb_hot_00', 'rb_hot_01'))
        self.assertEqual(PACK_SPEC.domain_units['renderbox'], tuple(f'rb_{i:02d}' for i in range(32)))
        order = {name: i for i, name in enumerate(PACK_SPEC.unit_names)}
        self.assertLess(order['ca_hot_03'], order['ca_manifest_00'])
        self.assertLess(order['ca_manifest_01'], order['ca_000'])
        self.assertLess(order['rb_hot_01'], order['rb_00'])

    def test_verify_routing_rejects_cross_domain_leakage_and_own_unit(self):
        rb_line = (
            'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0'
            ' | v v0 lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | f f0 lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib | '
        )
        ca_line = (
            'R ok=1 label=com.apple.coreanimation.X samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0 | v v0 | f f0 | '
        )
        for qc_unit in ('ca_hot_00', 'ca_manifest_00', 'ca_000'):
            units.verify_routing(ca_line, qc_unit, PACK_SPEC)
            with self.assertRaises(ValueError):
                units.verify_routing(rb_line, qc_unit, PACK_SPEC)
        for rb_unit in ('rb_hot_00', 'rb_00'):
            units.verify_routing(rb_line, rb_unit, PACK_SPEC)
            with self.assertRaises(ValueError):
                units.verify_routing(ca_line, rb_unit, PACK_SPEC)
        with self.assertRaises(ValueError):
            units.verify_routing(ca_line, 'own', PACK_SPEC)
        with self.assertRaises(ValueError):
            units.verify_routing(rb_line, 'qc_00', SEED_SPEC)
        units.verify_routing(rb_line, 'cross_lib', PACK_SPEC)

    def test_real_corpus_archives_and_app_states_route_with_zero_cross_lib_and_zero_drops(self):
        lines: list[str] = []
        for raw in Path(os.environ['CORPUS_LOG']).read_text().splitlines():
            if raw and raw[0] in 'SRCD':
                lines.append(raw)
        for app_path in os.environ['APP_STATES'].split():
            for raw in Path(app_path).read_text().splitlines():
                if raw.strip():
                    lines.append(raw)
        for arch_path in os.environ['ARCHIVES'].split():
            for row in Path(arch_path).read_text().splitlines():
                parts = row.split('\t')
                if len(parts) >= 5 and parts[3] == 'device':
                    lines.append(parts[4])
        self.assertGreater(len(lines), 5000)

        for spec in (PACK_SPEC, SEED_SPEC):
            routed = 0
            for line in lines:
                subkey = units.pack_subkey(line) if spec.kind == 'pack' else plan._program(line)
                unit = units.route_line(line, spec, subkey)
                self.assertIn(unit, spec.unit_to_domain)
                self.assertNotEqual(unit, 'cross_lib', f'unexpected cross_lib in {spec.kind}: {line[:160]}')
                self.assertNotEqual(unit, 'own')
                routed += 1
            self.assertEqual(routed, len(lines))

    def test_scan_domains_produces_minimal_per_domain_stores_and_reuses_inventory_sha256(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = base / 'root'
            overlay = base / 'apps'
            qc_path = root / 'System/Library/Frameworks/QuartzCore.framework/default.metallib'
            rb_path = root / 'System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            gess_path = root / 'System/Library/PrivateFrameworks/GESS.framework/mlx.metallib'
            app_path = overlay / 'Applications/SwitchHWTest.app/default.metallib'
            dev_path = base / 'dev.metallib'
            emb_path = base / 'emb.metallib'
            for p, payload in [
                (qc_path, b'qc-bytes'),
                (rb_path, b'rb-bytes'),
                (gess_path, b'gess-bytes'),
                (app_path, b'app-bytes'),
                (dev_path, b'dev-bytes'),
                (emb_path, b'emb-bytes'),
            ]:
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(payload)

            inv_shas = {
                'System/Library/Frameworks/QuartzCore.framework/default.metallib': '1' * 64,
                'System/Library/PrivateFrameworks/RenderBox.framework/default.metallib': '2' * 64,
                'System/Library/PrivateFrameworks/GESS.framework/mlx.metallib': '3' * 64,
            }
            with mock.patch.object(plan, 'functions', return_value=[]):
                _, stores, root_sha_to_domain, device_shas, emb_shas, app_paths = plan.scan_domains(
                    root, [overlay], [dev_path], [emb_path], SEED_SPEC, inventory_shas=inv_shas
                )
            self.assertEqual(stores['quartzcore'], {'1' * 64: str(qc_path)})
            self.assertEqual(stores['renderbox'], {'2' * 64: str(rb_path)})
            self.assertEqual(stores['gess_mlx'], {'3' * 64: str(gess_path)})
            dev_sha = hashlib.sha256(b'dev-bytes').hexdigest()
            app_sha = hashlib.sha256(b'app-bytes').hexdigest()
            emb_sha = hashlib.sha256(b'emb-bytes').hexdigest()
            self.assertEqual(stores['device_data'], {dev_sha: str(dev_path)})
            self.assertEqual(stores['apps'], {app_sha: str(app_path)})
            self.assertEqual(stores['embedded'], {emb_sha: str(emb_path)})
            self.assertEqual(len(stores['cross_lib']), 6)
            self.assertEqual(root_sha_to_domain['2' * 64], 'renderbox')
            self.assertEqual(device_shas, {dev_sha})
            self.assertEqual(emb_shas, {emb_sha})
            self.assertEqual(app_paths, {'/Applications/SwitchHWTest.app/default.metallib'})

    def test_empty_pack_unit_fast_skips_and_directlink_reads_empty_records_bin(self):
        ca_line = (
            'R ok=1 label=com.apple.coreanimation.X samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0'
            ' | v std_vert | f fixed_frag | \n'
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            corpus = root / 'corpus.log'
            corpus.write_text(ca_line)
            dirs = make_pack.split_units(
                corpus,
                root / 'work',
                PACK_SPEC.unit_names,
                lambda line: units.route_line(line, PACK_SPEC, units.pack_subkey(line)),
            )
            self.assertEqual(len(dirs), len(PACK_SPEC.unit_names))
            non_empty = [d for d in dirs if (d / 'corpus.log').read_text().strip()]
            self.assertEqual(len(non_empty), 1)
            self.assertTrue(non_empty[0].name.startswith('ca_'))

            empty_dir = next(d for d in dirs if d.name == 'gess_mlx')
            self.assertFalse(directbucket.has_state_lines(empty_dir / 'corpus.log'))
            with mock.patch.object(
                directbucket.subprocess, 'run', side_effect=AssertionError('should skip directpack')
            ):
                msg = directbucket.bucket(root, empty_dir, root / 'qc.metallib', {}, is_own=False)
            self.assertIn('empty unit', msg)
            records_bin = empty_dir / 'records.bin'
            self.assertEqual(records_bin.read_bytes(), b'')
            self.assertEqual(directlink.read_records(str(records_bin)), ([], [], {}, []))

    def test_ca_and_renderbox_hot_harvesting_isolates_manifest_and_closure_units(self):
        qc_json = Path(os.environ['QC_24B119_JSON']).resolve()
        rb_json = Path(os.environ['RB_24B119_JSON']).resolve()
        qc_digest = json.loads(rb_json.read_text())['quartzcore_metallib_sha256']
        ca_prefs = Path(os.environ['CA_PREFS']).resolve()
        ca_names = Path(os.environ['CA_NAMES_24B119']).read_text().split()
        raw_corpus = [
            make_pack.OS_BUILD.sub('', line, count=1)
            for line in Path(os.environ['CORPUS_LOG']).read_text().splitlines(keepends=True)
            if make_pack.drawn_here(line, '24B119')
        ]

        def snapshot(corpus_lines: list[str], names: list[str]) -> tuple[dict[str, str], dict[str, list[str]]]:
            return _split_snapshot(qc_digest, qc_json, ca_prefs, corpus_lines, names)

        base_hashes, base_texts = snapshot(raw_corpus, ca_names)

        tables = caspec.Tables(str(qc_json))
        hot_ca_keys = {
            make_pack.state_key(line)
            for name, lines in base_texts.items()
            if name.startswith(('ca_hot_', 'ca_manifest_'))
            for line in lines
        }
        with tempfile.TemporaryDirectory() as tmp:
            base_corpus = Path(tmp) / 'corpus.log'
            base_corpus.write_text(''.join(raw_corpus))
            named = caset.corpus_names(str(base_corpus), tables) + [n for n in ca_names if caset.makes(tables, n)]
        closure_names = dict(caset.label_groups(tables, named, False)['quartzcore'])['closure']
        ca_name = next(
            n
            for n in closure_names
            if caspec.decode(tables, n).fragB != tables.none_blend
            and make_pack.state_key(caspec.state_line(tables, n)) not in hot_ca_keys
        )
        ca_harvested = caspec.state_line(tables, ca_name) + '\n'

        after_ca_corpus, _ = snapshot([*raw_corpus, ca_harvested], ca_names)
        changed = [u for u in PACK_SPEC.unit_names if after_ca_corpus[u] != base_hashes[u]]
        self.assertEqual(len(changed), 1, changed)
        self.assertTrue(changed[0].startswith('ca_hot_'), changed)

        after_ca_names, _ = snapshot(raw_corpus, [*ca_names, ca_name])
        changed = [u for u in PACK_SPEC.unit_names if after_ca_names[u] != base_hashes[u]]
        self.assertEqual(len(changed), 1, changed)
        self.assertTrue(changed[0].startswith('ca_hot_'), changed)

        # Take the last hot_rb entry so moving it to harvested changes its position in rb_hot_*.
        corpus_rb_keys = {make_pack.state_key(line) for line in raw_corpus if rbspec.renderbox_line(line)}
        rb_hot_closure_line = [
            line
            for name in ('rb_hot_00', 'rb_hot_01')
            for line in base_texts[name]
            if rbspec.renderbox_line(line) and make_pack.state_key(line) not in corpus_rb_keys
        ][-1]
        rb_harvested = _FETCH_TAG_RE.sub('', _TIER_TAG_RE.sub('', rb_hot_closure_line)) + '\n'
        after_rb_hot, _ = snapshot([*raw_corpus, rb_harvested], ca_names)
        changed = [u for u in PACK_SPEC.unit_names if after_rb_hot[u] != base_hashes[u]]
        self.assertEqual(len(changed), 1, changed)
        self.assertTrue(changed[0].startswith('rb_hot_'), changed)

        rb_hot_keys = {make_pack.state_key(line) for name in ('rb_hot_00', 'rb_hot_01') for line in base_texts[name]}
        rb_cold_closure_line = next(
            line
            for name in PACK_SPEC.domain_units['renderbox']
            for line in base_texts[name]
            if rbspec.renderbox_line(line) and make_pack.state_key(line) not in (corpus_rb_keys | rb_hot_keys)
        )
        rb_cold_harvested = _FETCH_TAG_RE.sub('', _TIER_TAG_RE.sub('', rb_cold_closure_line)) + '\n'
        after_rb_cold, _ = snapshot([*raw_corpus, rb_cold_harvested], ca_names)
        changed = [u for u in PACK_SPEC.unit_names if after_rb_cold[u] != base_hashes[u]]
        self.assertTrue(changed)
        self.assertTrue(all(u.startswith('rb_hot_') for u in changed), changed)

    def test_directlink_deduplicates_hot_and_closure_units_and_keeps_tier_zero(self):
        ca_shared = 'samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0  | v v_ca  | f f_ca_shared'
        ca_cold = 'samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0  | v v_ca  | f f_ca_cold'
        rb_shared = 'samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0  | v v_rb  | f f_rb_shared  | l RenderBox'
        rb_cold = 'samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0  | v v_rb  | f f_rb_cold  | l RenderBox'

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            buckets: dict[str, bytes] = {
                'ca_hot_00': (
                    _drec(ca_shared, {0x100: 1}) + _dfky(101, ca_shared, 0) + _drfl(ca_shared, b'ca_hot_refl')
                ),
                'ca_000': (
                    _drec(ca_shared, {0x100: 2})
                    + _dfky(101, ca_shared, 1)
                    + _drfl(ca_shared, b'ca_cold_refl')
                    + _drec(ca_cold, {0x100: 3})
                    + _dfky(102, ca_cold, 1)
                    + _drfl(ca_cold, b'ca_only_cold')
                ),
                'rb_hot_00': (
                    _drec(rb_shared, {0x100: 4}) + _dfky(201, rb_shared, 0) + _drfl(rb_shared, b'rb_hot_refl')
                ),
                'rb_00': (
                    _drec(rb_shared, {0x100: 5})
                    + _dfky(201, rb_shared, 1)
                    + _drfl(rb_shared, b'rb_cold_refl')
                    + _drec(rb_cold, {0x100: 6})
                    + _dfky(202, rb_cold, 1)
                    + _drfl(rb_cold, b'rb_only_cold')
                ),
            }
            ordered_dirs = []
            for name in PACK_SPEC.unit_names:
                if name in buckets:
                    d = root / name
                    d.mkdir()
                    (d / 'records.bin').write_bytes(buckets[name])
                    ordered_dirs.append(str(d))

            states, refused = directlink.gather(ordered_dirs, {})
            self.assertEqual(refused, [])
            by_key = {rec['key']: rec for rec in states}
            self.assertEqual(set(by_key), {ca_shared, ca_cold, rb_shared, rb_cold})
            self.assertEqual(by_key[ca_shared]['regs'], {0x100: 1})
            self.assertEqual(by_key[rb_shared]['regs'], {0x100: 4})

            fast_lines = [
                row for d in ordered_dirs for row in directlink.read_records(os.path.join(d, 'records.bin'))[3]
            ]
            _, tiers = directlink.fast_keys(fast_lines)
            directlink.set_tiers(states, tiers)
            self.assertEqual(by_key[ca_shared]['tier'], 0)
            self.assertEqual(by_key[rb_shared]['tier'], 0)
            self.assertEqual(by_key[ca_cold]['tier'], 1)
            self.assertEqual(by_key[rb_cold]['tier'], 1)

            report: list[str] = []
            reflections = directlink.read_reflections(ordered_dirs, report)
            self.assertEqual(reflections[(False, packfile.fnv(ca_shared.encode()))], b'ca_hot_refl')
            self.assertEqual(reflections[(False, packfile.fnv(rb_shared.encode()))], b'rb_hot_refl')
            self.assertEqual(reflections[(False, packfile.fnv(ca_cold.encode()))], b'ca_only_cold')
            self.assertEqual(reflections[(False, packfile.fnv(rb_cold.encode()))], b'rb_only_cold')


if __name__ == '__main__':
    unittest.main()
