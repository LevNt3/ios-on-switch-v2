"""translate_tree's memo and its dyld caches.

A memo filled by one run gives the next run the same tree without translating, and any changed key input misses. The
SystemOS cryptex's run translates DriverKit's dyld cache beside the main one.
"""

import hashlib
import importlib.util
import json
import math
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

DRIVER = Path(__file__).with_name('translate_tree.py')
EDITS_24B119 = Path(__file__).with_name('edits_24B119.json')
SPEC = importlib.util.spec_from_file_location('translate_tree', DRIVER)
translate_tree = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(translate_tree)

MACHO = b'\xcf\xfa\xed\xfe'
FAKE_TOOL = """#!{python}
import hashlib, json, sys
from pathlib import Path
with open(sys.argv[0] + '.calls', 'a') as calls:
    calls.write(' '.join(sys.argv[1:]) + '\\n')
if sys.argv[1] == 'pretranslate':
    args = sys.argv[2:]
    report, edits = None, []
    i = 0
    while i < len(args) and args[i].startswith('-'):
        if args[i] == '-r':
            report = args[i + 1]
            i += 2
        elif args[i] == '-e':
            edits.append(args[i + 1])
            i += 2
        else:
            sys.exit(2)
    src, out = Path(args[i]), Path(args[i + 1])
    raw = src.read_bytes()
    if b'FALLBACK' in raw:
        Path(report).write_text(json.dumps(dict(slices=[dict(status='fallback', why='synthetic fallback')])))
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
    slice = dict(status='translated', cdhash_in=hashlib.sha1(raw).hexdigest(),
                 cdhash_out=hashlib.sha1(out.read_bytes()).hexdigest())
    Path(report).write_text(json.dumps(dict(slices=[slice])))
elif sys.argv[1] == 'plan':
    args = sys.argv[2:]
    out_plan, splices, bolt_profile, opt_kb = None, None, None, None
    i = 0
    while i < len(args) and args[i].startswith('-'):
        if args[i] == '-o':
            out_plan = Path(args[i + 1])
            i += 2
        elif args[i] == '-p':
            splices = Path(args[i + 1])
            i += 2
        elif args[i] == '-B':
            bolt_profile = Path(args[i + 1])
            i += 2
        elif args[i] == '-O':
            opt_kb = args[i + 1]
            i += 2
        else:
            sys.exit(2)
    cache_sha = hashlib.sha1(Path(args[i]).read_bytes()).hexdigest().encode()
    extra = b'+' + hashlib.sha1(splices.read_bytes()).hexdigest().encode() if splices else b''
    if bolt_profile:
        extra += b'+bolt=' + hashlib.sha1(bolt_profile.read_bytes()).hexdigest().encode()
    if opt_kb:
        extra += b'+opt=' + opt_kb.encode()
    out_plan.write_bytes(b'plan of ' + cache_sha + extra)
elif sys.argv[1] == 'dsc-apply':
    pairs, plan, src, out = (Path(a) for a in sys.argv[3:7])
    out.write_bytes(b'translated ' + src.read_bytes() + plan.read_bytes() + pairs.read_bytes())
    print(hashlib.sha1(out.read_bytes()).hexdigest(), 'pages 1')
"""


def tree(root: Path) -> dict[str, str]:
    return {
        str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
        for p in sorted(root.rglob('*'))
        if p.is_file() and '.work' not in p.parts
    }


class MemoRunTest(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.memo = translate_tree.Memo(self.dir / 'memo')
        self.produced = 0

    def produce(self, dst: Path, data: bytes) -> dict:
        self.produced += 1
        dst.write_bytes(data)
        return {'value': data.decode()}

    def test_a_kept_key_restores_the_output_without_producing(self):
        dst = self.dir / 'out'
        self.memo.run(['a', 'b'], dst, lambda: self.produce(dst, b'one'))
        dst.unlink()
        self.assertEqual(self.memo.run(['a', 'b'], dst, lambda: self.produce(dst, b'two')), {'value': 'one'})
        self.assertEqual((self.produced, dst.read_bytes()), (1, b'one'))

    def test_each_changed_part_misses(self):
        dst = self.dir / 'out'
        self.memo.run(['dsc', 'cache', 'plan', 'pairs', 'tool'], dst, lambda: self.produce(dst, b'x'))
        for i in range(5):
            parts = ['dsc', 'cache', 'plan', 'pairs', 'tool']
            parts[i] += '!'
            self.memo.run(parts, dst, lambda: self.produce(dst, b'x'))
        self.assertEqual(self.produced, 6)

    def test_an_unhashable_part_misses_and_keeps_nothing(self):
        dst = self.dir / 'out'
        self.memo.run(['a', None], dst, lambda: self.produce(dst, b'x'))
        self.memo.run(['a', None], dst, lambda: self.produce(dst, b'x'))
        self.assertEqual(self.produced, 2)
        self.assertFalse((self.dir / 'memo').exists())

    def test_a_corrupt_output_misses(self):
        dst = self.dir / 'out'
        self.memo.run(['a'], dst, lambda: self.produce(dst, b'good'))
        (out,) = (self.dir / 'memo').glob('*.out')
        out.write_bytes(b'bad')
        self.memo.run(['a'], dst, lambda: self.produce(dst, b'good'))
        self.assertEqual((self.produced, dst.read_bytes()), (2, b'good'))


def fake_cache(tag: bytes) -> bytes:
    """Make a dyld cache file as the driver reads one: no subcaches, a CodeDirectory at its signature offset."""
    data = bytearray(0x400)
    data[:16] = b'dyld_v1  arm64e\0'
    struct.pack_into('<QQ', data, 0x28, 0x300, 0x100)
    struct.pack_into('<II', data, 0x188, 0x190, 0)
    struct.pack_into('>4sI', data, 0x300, b'\xfa\xde\x0c\x02', 12)
    return bytes(data) + tag


MAIN_CACHE = 'System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e'
DRIVERKIT_CACHE = 'System/DriverKit/System/Library/dyld/dyld_shared_cache_arm64e'


class CachesTest(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.volume = self.dir / 'volume'
        for path, tag in ((MAIN_CACHE, b'main'), (DRIVERKIT_CACHE, b'driverkit')):
            (self.volume / path).parent.mkdir(parents=True)
            (self.volume / path).write_bytes(fake_cache(tag))
        (self.volume / (DRIVERKIT_CACHE + '.symbols')).write_bytes(b'symbols')
        self.tool = self.dir / 'arm64e'
        self.tool.write_text(FAKE_TOOL.format(python=sys.executable, salt='one'))
        self.tool.chmod(0o755)
        self.pairs = self.dir / 'os.cdhash-pairs'
        self.pairs.write_text('aa bb\n')

    def run_driver(
        self,
        role: str,
        *,
        out_name: str | None = None,
        memo: Path | None = None,
        extra: tuple[str, ...] = (),
    ) -> Path:
        out = self.dir / (out_name or role)
        command = [sys.executable, str(DRIVER), '--role', role, '--tool', str(self.tool), '--volume', str(self.volume)]
        command += ['--out', str(out), '--cdhash-pairs', str(self.pairs), *extra]
        if memo is not None:
            command += ['--memo', str(memo)]
        subprocess.run(command, check=True, capture_output=True)
        return out

    def plan_calls(self) -> list[str]:
        path = Path(str(self.tool) + '.calls')
        return [line for line in path.read_text().splitlines() if line.startswith('plan ')] if path.exists() else []

    def test_the_system_cryptex_translates_both_caches_each_with_its_plan(self):
        out = self.run_driver('system_cryptex')
        manifest = json.loads((out / 'system_cryptex.manifest.json').read_text())
        cdhash = {e['path']: e['cdhash'][0] for e in manifest['files']}
        self.assertEqual(sorted(cdhash), ['/' + DRIVERKIT_CACHE, '/' + MAIN_CACHE])
        listed = (out / 'a64x-cache-pretranslated.bin').read_bytes()
        self.assertEqual(listed, bytes.fromhex(cdhash['/' + MAIN_CACHE] + cdhash['/' + DRIVERKIT_CACHE]))
        main_plan = (out / 'system_cryptex.a64xplan').read_bytes()
        driverkit_plan = (out / 'system_cryptex.driverkit.a64xplan').read_bytes()
        self.assertNotEqual(main_plan, driverkit_plan)
        self.assertTrue((out / 'files' / DRIVERKIT_CACHE).read_bytes().endswith(driverkit_plan + b'aa bb\n'))
        self.assertFalse((out / 'files' / (DRIVERKIT_CACHE + '.symbols')).exists())
        module = (out / 'system_cryptex.trustcache').read_bytes()
        count = struct.unpack_from('<I', module, 20)[0]
        trusted = {module[24 + 24 * i : 44 + 24 * i].hex() for i in range(count)}
        self.assertEqual(trusted, set(cdhash.values()))

    def test_no_other_role_translates_a_cache(self):
        out = self.run_driver('os')
        self.assertEqual(json.loads((out / 'os.manifest.json').read_text())['files'], [])
        self.assertFalse((out / 'a64x-cache-pretranslated.bin').exists())

    def _assert_main_only_memo_bust(
        self, prefix: str, memo_name: str, extra1: tuple[str, ...], flag: str, flag_prefix: str, bump
    ):
        memo = self.dir / memo_name
        first = self.run_driver('system_cryptex', out_name=f'{prefix}-1', memo=memo, extra=extra1)
        calls = self.plan_calls()
        self.assertEqual(len(calls), 2)
        self.assertIn(flag, calls[0])
        self.assertNotIn(flag_prefix, calls[1])

        second = self.run_driver('system_cryptex', out_name=f'{prefix}-2', memo=memo, extra=extra1)
        self.assertEqual(len(self.plan_calls()), 2)
        self.assertEqual(tree(first), tree(second))

        extra2 = bump()
        third = self.run_driver('system_cryptex', out_name=f'{prefix}-3', memo=memo, extra=extra2)
        self.assertEqual(len(self.plan_calls()), 3)
        self.assertNotEqual(
            (first / 'system_cryptex.a64xplan').read_bytes(),
            (third / 'system_cryptex.a64xplan').read_bytes(),
        )
        self.assertEqual(
            (first / 'system_cryptex.driverkit.a64xplan').read_bytes(),
            (third / 'system_cryptex.driverkit.a64xplan').read_bytes(),
        )

    def test_splices_apply_only_to_main_cache_and_bust_its_plan_memo(self):
        splices = self.dir / 'bundle.a64xsplice'
        splices.write_bytes(b'splices-v1')
        extra = ('--splices', str(splices))
        self._assert_main_only_memo_bust(
            'spliced', 'memo', extra, f'-p {splices}', '-p', lambda: (splices.write_bytes(b'splices-v2'), extra)[1]
        )

    def test_opt_kb_applies_only_to_main_cache_and_busts_its_plan_memo(self):
        self._assert_main_only_memo_bust(
            'opt', 'memo-opt', ('--opt-kb', '8192'), '-O 8192', '-O', lambda: ('--opt-kb', '4096')
        )

    def test_bolt_profile_applies_only_to_main_cache_and_busts_its_plan_memo(self):
        profile = self.dir / 'bolt.txt'
        profile.write_text('B 0x180405240 100\n')
        extra = ('--bolt-profile', str(profile), '--opt-kb', '8192')
        self._assert_main_only_memo_bust(
            'bolt',
            'memo-bolt',
            extra,
            f'-B {profile}',
            '-B',
            lambda: (profile.write_text('B 0x180405240 200\n'), extra)[1],
        )


class WarmThenColdTest(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.volume = self.dir / 'volume'
        (self.volume / 'usr/bin').mkdir(parents=True)
        (self.volume / 'usr/bin/a').write_bytes(MACHO + b'a')
        (self.volume / 'usr/bin/b').write_bytes(MACHO + b'b')
        self.memo = self.dir / 'memo'
        self.tool = self.tool_with_salt('one')

    def tool_with_salt(self, salt: str) -> Path:
        tool = self.dir / f'arm64e-{salt}'
        tool.write_text(FAKE_TOOL.format(python=sys.executable, salt=salt))
        tool.chmod(0o755)
        return tool

    def run_driver(self, out: str, tool: Path) -> Path:
        out_dir = self.dir / out
        command = [sys.executable, str(DRIVER), '--role', 'os', '--tool', str(tool), '--volume', str(self.volume)]
        subprocess.run([*command, '--out', str(out_dir), '--memo', str(self.memo)], check=True, capture_output=True)
        return out_dir

    def calls(self, tool: Path) -> list[str]:
        path = Path(str(tool) + '.calls')
        return path.read_text().splitlines() if path.exists() else []

    def test_a_warm_memo_gives_the_cold_tree_without_translating(self):
        warm = self.run_driver('warm', self.tool)
        self.assertEqual(len(self.calls(self.tool)), 2)
        cold = self.run_driver('cold', self.tool)
        self.assertEqual(len(self.calls(self.tool)), 2)
        self.assertEqual(tree(warm), tree(cold))

    def test_progress_counts_the_files_only_when_asked(self):
        command = [sys.executable, str(DRIVER), '--role', 'os', '--tool', str(self.tool), '--volume', str(self.volume)]
        quiet = subprocess.run([*command, '--out', str(self.dir / 'quiet')], check=True, capture_output=True, text=True)
        told = subprocess.run(
            [*command, '--out', str(self.dir / 'told'), '--progress'], check=True, capture_output=True, text=True
        )
        self.assertNotIn('progress', quiet.stdout)
        self.assertEqual(
            [line for line in told.stdout.splitlines() if line.startswith('progress')],
            ['progress finding the Mach-O files', 'progress 0/2 files', 'progress 1/2 files', 'progress 2/2 files'],
        )

    def test_a_changed_input_is_translated_again(self):
        self.run_driver('warm', self.tool)
        (self.volume / 'usr/bin/a').write_bytes(MACHO + b'changed')
        self.run_driver('cold', self.tool)
        self.assertEqual(len(self.calls(self.tool)), 3)

    def test_another_translator_is_translated_again(self):
        self.run_driver('warm', self.tool)
        other = self.tool_with_salt('two')
        self.run_driver('cold', other)
        self.assertEqual(len(self.calls(other)), 2)

    def test_edits_patch_synthetic_file_preserve_original_cdhash_and_bust_memo(self):
        stock = b'\x13\x00\x80\xd2\x55\x7e\x91\xd2'
        patched = b'\x15\x20\x80\xd2\x15\x04\xa2\xf2'
        (self.volume / 'usr/bin/a').write_bytes(MACHO + stock)
        edits_file = self.dir / 'edits.json'
        edits_file.write_text(
            json.dumps(
                {'files': {'/usr/bin/a': [{'fileoff': '0x4', 'stock': stock.hex(), 'at': 0, 'patched': patched.hex()}]}}
            )
        )
        raw_cdhash = hashlib.sha1(MACHO + stock).hexdigest()

        base_out = self.run_driver('plain', self.tool)
        self.assertEqual(len(self.calls(self.tool)), 2)

        edited_out = self.dir / 'edited'
        cmd = [
            sys.executable,
            str(DRIVER),
            '--role',
            'os',
            '--tool',
            str(self.tool),
            '--volume',
            str(self.volume),
            '--out',
            str(edited_out),
            '--memo',
            str(self.memo),
            '--edits',
            str(edits_file),
        ]
        subprocess.run(cmd, check=True, capture_output=True)
        self.assertEqual(len(self.calls(self.tool)), 3)
        self.assertIn(patched, (edited_out / 'files/usr/bin/a').read_bytes())
        self.assertNotEqual((base_out / 'files/usr/bin/a').read_bytes(), (edited_out / 'files/usr/bin/a').read_bytes())
        pairs = dict(line.split() for line in (edited_out / 'os.cdhash-pairs').read_text().splitlines())
        self.assertIn(raw_cdhash, pairs)

        rerun_out = self.dir / 'edited-rerun'
        subprocess.run(
            [*cmd[:-4], '--out', str(rerun_out), '--memo', str(self.memo), '--edits', str(edits_file)],
            check=True,
            capture_output=True,
        )
        self.assertEqual(len(self.calls(self.tool)), 3)

        bad_edits = self.dir / 'missing.json'
        bad_edits.write_text(
            json.dumps(
                {'files': {'/usr/bin/missing': [{'fileoff': '0x4', 'stock': stock.hex(), 'at': 0, 'patched': ''}]}}
            )
        )
        bad = subprocess.run([*cmd[:-2], '--edits', str(bad_edits)], capture_output=True, text=True)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn('/usr/bin/missing', bad.stderr)

    def test_load_edits_rejects_whitespace_hex_negative_offset_and_canonicalizes_fileoff(self):
        canon = self.dir / 'canon.json'
        canon.write_text(
            json.dumps({'files': {'/usr/bin/a': [{'fileoff': 4, 'stock': '130080D2', 'at': 0, 'patched': ''}]}})
        )
        hex_form = self.dir / 'hex.json'
        hex_form.write_text(
            json.dumps({'files': {'/usr/bin/a': [{'fileoff': '0x04', 'stock': '130080d2', 'at': 0, 'patched': ''}]}})
        )
        e1 = translate_tree.load_edits(canon)
        e2 = translate_tree.load_edits(hex_form)
        self.assertEqual(e1, e2)
        self.assertEqual(e1['/usr/bin/a'][0]['fileoff'], '0x4')

        for bad_entry in (
            {'fileoff': '0x4', 'stock': '13 00 80 d2', 'at': 0, 'patched': ''},
            {'fileoff': '0x4', 'stock': '130080d2', 'at': 0, 'patched': '1f 20 03 d5'},
            {'fileoff': '-4', 'stock': '130080d2', 'at': 0, 'patched': ''},
        ):
            p = self.dir / 'bad.json'
            p.write_text(json.dumps({'files': {'/usr/bin/a': [bad_entry]}}))
            with self.assertRaises(ValueError):
                translate_tree.load_edits(p)

    def test_fallback_slices_are_reported_to_stderr(self):
        (self.volume / 'usr/bin/fb').write_bytes(MACHO + b'FALLBACK')
        out_dir = self.dir / 'fb_out'
        command = [sys.executable, str(DRIVER), '--role', 'os', '--tool', str(self.tool), '--volume', str(self.volume)]
        res = subprocess.run([*command, '--out', str(out_dir)], check=True, capture_output=True, text=True)
        self.assertIn('os: fallback /usr/bin/fb: synthetic fallback', res.stderr)
        self.assertIn('WARNING 1 slices fell back', res.stderr)
        self.assertFalse((out_dir / 'files/usr/bin/fb').exists())


class Locationd24B119EditTest(unittest.TestCase):
    @staticmethod
    def _run_case(entries: list[dict], patched: bool) -> tuple[int, int, int]:
        text: dict[int, int] = {}
        for entry in entries:
            base = int(entry['fileoff'], 0)
            buf = bytearray(bytes.fromhex(entry['stock']))
            if patched and entry['patched']:
                at = int(entry['at'])
                rep = bytes.fromhex(entry['patched'])
                buf[at : at + len(rep)] = rep
            for off in range(0, len(buf), 4):
                text[base + off] = struct.unpack_from('<I', buf, off)[0]
        pc, tail = 0x7F0A3C, 0x7F0F1C
        x19, x21 = 0, 0
        for _ in range(16):
            if pc == tail:
                break
            insn = text[pc]
            rd, hw, imm16 = insn & 0x1F, (insn >> 21) & 3, (insn >> 5) & 0xFFFF
            if (insn & 0x7F800000) == 0x52800000 and rd in (19, 21):
                if rd == 19:
                    x19 = imm16 << (16 * hw)
                else:
                    x21 = imm16 << (16 * hw)
            elif (insn & 0x7F800000) == 0x72800000 and rd in (19, 21):
                if rd == 19:
                    x19 = (x19 & ~(0xFFFF << (16 * hw))) | (imm16 << (16 * hw))
                else:
                    x21 = (x21 & ~(0xFFFF << (16 * hw))) | (imm16 << (16 * hw))
            elif (insn & 0xFC000000) == 0x14000000:
                imm26 = insn & 0x3FFFFFF
                if imm26 & 0x2000000:
                    imm26 -= 0x4000000
                pc += imm26 * 4
                continue
            else:
                raise AssertionError(f'unexpected instruction {insn:#x} at {pc:#x}')
            pc += 4
        return pc, x19, x21

    def test_24b119_locationd_edit_clears_exact_coprocessor_bits(self):
        # Bit 4, 6-axis device motion, stays: SwitchMotion publishes {0xff0c, 5}, as for CoreMotion's word in the cache.
        edits = translate_tree.load_edits(EDITS_24B119)
        self.assertIn('/usr/libexec/locationd', edits)
        entries = edits['/usr/libexec/locationd']
        end_stock, x19_stock, x21_stock = self._run_case(entries, patched=False)
        self.assertEqual((end_stock, x19_stock, x21_stock), (0x7F0F1C, 0, 0x0000001314618BF2))

        end_patched, x19_patched, x21_patched = self._run_case(entries, patched=True)
        self.assertEqual((end_patched, x19_patched), (0x7F0F1C, 0))
        self.assertEqual(x21_patched & ~0x0000001314618BF2, 0)
        cleared = 0
        for bit in (1, 5, 6, 7, 9, 11, 15, 16, 22, 26, 33, 36):
            cleared |= 1 << bit
        self.assertEqual(0x0000001314618BF2 & ~x21_patched, cleared)
        self.assertEqual(x21_patched, (1 << 4) | (1 << 8) | (1 << 21) | (1 << 28) | (1 << 32))


class Tccd24B119EditTest(unittest.TestCase):
    def test_24b119_tccd_edits_ceil_icon_filename_and_overlay_canvas_scale(self):
        edits = translate_tree.load_edits(EDITS_24B119)
        path = '/System/Library/PrivateFrameworks/TCC.framework/Support/tccd'
        self.assertIn(path, edits)
        entries = edits[path]
        expected = [
            ('0x4e6c0', 8, 0x1E780009, 0x1E680009),
            ('0x4f858', 8, 0x1E780108, 0x1E680108),
        ]
        self.assertEqual(len(entries), len(expected))
        for entry, (fileoff, at, stock_word, patched_word) in zip(entries, expected, strict=True):
            self.assertEqual(entry['fileoff'], fileoff)
            self.assertEqual(entry['at'], at)
            stock_bytes = bytes.fromhex(entry['stock'])
            patched_bytes = bytes.fromhex(entry['patched'])
            self.assertEqual(len(patched_bytes), 4)
            got_stock = struct.unpack_from('<I', stock_bytes, at)[0]
            got_patched = struct.unpack_from('<I', patched_bytes, 0)[0]
            self.assertEqual(got_stock, stock_word)
            self.assertEqual(got_patched, patched_word)
            # fcvtzs (rmode=3) -> fcvtps (rmode=1) changes only bits 20..16, keeping width and registers intact.
            self.assertEqual(got_stock & 0xFFE0FFFF, got_patched & 0xFFE0FFFF)
            self.assertEqual((got_stock >> 16) & 0x1F, 0x18)
            self.assertEqual((got_patched >> 16) & 0x1F, 0x08)

        # _createCGImageRefByOverlay:ontoImage: follows the conversion with mov w9, #0xf; orr w8, w9, w8, lsl #6.
        overlay_stock = bytes.fromhex(entries[1]['stock'])
        self.assertEqual(struct.unpack_from('<I', overlay_stock, 12)[0], 0x528001E9)
        self.assertEqual(struct.unpack_from('<I', overlay_stock, 16)[0], 0x2A081928)

        for scale, expected_int, expected_canvas in (
            (1.0, 1, 79),
            (1.25, 2, 143),
            (1.6, 2, 143),
            (2.0, 2, 143),
            (3.0, 3, 207),
        ):
            ceiled = math.ceil(scale)
            self.assertEqual(ceiled, expected_int)
            self.assertEqual((ceiled << 6) | 15, expected_canvas)


if __name__ == '__main__':
    unittest.main()
