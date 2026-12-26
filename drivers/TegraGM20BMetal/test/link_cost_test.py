#!/usr/bin/env python3
"""The pack's link step stays linear in programs and states (pack/packfile.py place_graphics, pack/mkpack.py
lay_out_programs) and hashes each program once (pack/directlink.py program_id): the closed Core Animation set makes
the link place well over 100,000 programs and name them over a million times.

Each case does at 40,000 what a link does: a scan of every placed record per new program took about 14 s here at
this size and grows with its square; a probe takes milliseconds. The ceiling leaves a remote worker 20 times the
linear time and is far below the quadratic one.
"""

import json
import os
import re
import struct
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'pack'))
import directlink  # noqa: E402
import mkpack  # noqa: E402
import packfile  # noqa: E402
import segments  # noqa: E402

COUNT = 40_000
CEILING_S = 3.0
VARIANT_NAME_RE = re.compile(r'( \| cubic [^|]*?)?( \| tests=\d+)?( \| xrs=\d+)?( \| wtex=[\d:,]+)?$')


def program(i: int) -> dict:
    return {'image': bytes(80) + i.to_bytes(8, 'little'), 'data': b'', 'cbufs': []}


class PlaceGraphics(unittest.TestCase):
    def test_placing_many_programs_is_linear(self):
        programs = {f'{i:016x}': program(i) for i in range(COUNT)}
        heap, prog_index, prog_recs = bytearray(), {}, []
        start = time.monotonic()
        for pid in programs:
            packfile.place_graphics(pid, programs, heap, prog_index, prog_recs)
        took = time.monotonic() - start
        self.assertEqual(len(prog_recs), COUNT)
        self.assertLess(took, CEILING_S, f'{COUNT} programs placed in {took:.1f} s')

    def test_a_program_of_a_placed_storage_shares_the_first_records_slot(self):
        programs = {
            'a': program(1),
            'b': dict(program(2), storage_id='a'),
            'c': dict(program(3), storage_id='a'),
        }
        heap, prog_index, prog_recs = bytearray(), {}, []
        for pid in ('a', 'b', 'c'):
            packfile.place_graphics(pid, programs, heap, prog_index, prog_recs)
        self.assertEqual([r['id'] for r in prog_recs], ['a', 'b', 'c'])
        self.assertEqual({r['heap_offset'] for r in prog_recs}, {0})
        self.assertEqual(len(heap), prog_recs[0]['bytes'])


class ProgramIds(unittest.TestCase):
    def test_a_programs_id_is_its_fnv_and_hashed_once_however_often_it_is_asked(self):
        program = {'image': bytes(range(256)) * 16, 'data': b'\1' * 256, 'cbufs': [1, 2]}
        named = program['image'] + program['data'] + bytes(program['cbufs'])
        self.assertEqual(directlink.program_id(program), f'{packfile.fnv(named):x}')
        start = time.monotonic()
        for _ in range(COUNT // 2):
            directlink.program_id(program)
        took = time.monotonic() - start
        self.assertLess(took, CEILING_S, f'{COUNT // 2} ids of one 4.4 KB program in {took:.1f} s')


class LayOutPrograms(unittest.TestCase):
    def test_programs_are_laid_out_once_in_first_use_order_in_linear_time(self):
        programs = {f'{i:016x}': program(i) for i in range(COUNT)}
        ids = list(programs)
        simple = [{'records': [{'prog': {1: (ids[0],), 5: (ids[i],)}}]} for i in range(COUNT)]
        start = time.monotonic()
        heap, prog_index, prog_recs = mkpack.lay_out_programs(simple, programs, [])
        took = time.monotonic() - start
        self.assertEqual([r['id'] for r in prog_recs], ids)
        self.assertLess(took, CEILING_S, f'{COUNT} states laid out in {took:.1f} s')


class PackSerialisation(unittest.TestCase):
    def test_variant_name_matches_regex_and_stays_constant_time(self):
        cases = [
            '',
            'samples=1 | v foo | f bar',
            'samples=1 | v foo | f bar | cubic 0:1 2:3',
            'samples=1 | v foo | f bar | tests=12',
            'samples=1 | v foo | f bar | xrs=3',
            'samples=1 | v foo | f bar | wtex=0:80,1:115',
            'samples=1 | v foo | f bar | cubic a b | tests=1 | xrs=2 | wtex=0:80',
            'samples=1 | v foo | f bar | cubic a b | xrs=2',
            'samples=1 | v foo | f bar | tests=1 | wtex=0:80',
            'samples=1 | v foo | f bar | xrs=2 | tests=1',
            'samples=1 | v foo | f bar | wtex=',
            'samples=1 | v foo | f bar | xrs=',
            'samples=1 | v foo | f bar | tests=',
            'samples=1 | v foo | f bar | cubic ',
            'samples=1 | v foo | f bar | cubic a|b',
            'samples=1 | v foo | f bar | cubic a|b | tests=7',
            'samples=1 | v foo | f bar | tests=\u00b2',
            'samples=1 | v foo | f bar | wtex=0:80,abc',
            'samples=1 | v foo | f bar | l CoreImage | wtex=0:80',
        ]
        for key in cases:
            self.assertEqual(packfile.variant_name(key), VARIANT_NAME_RE.search(key).group(0), key)
        long_key = 'samples=1 | v a ' + ' '.join(f'fc_c{i}:49:{i:02x}' for i in range(60)) + ' | f b | tests=3'
        start = time.monotonic()
        for _ in range(COUNT):
            self.assertEqual(packfile.variant_name(long_key), ' | tests=3')
        took = time.monotonic() - start
        self.assertLess(took, CEILING_S, f'{COUNT} variant_name calls took {took:.2f} s')

    def test_write_json_matches_stdlib_json_dump_byte_for_byte(self):
        class Custom:
            def __str__(self) -> str:
                return 'custom"line\nval'

        pipes = [
            {
                'key': f'samples=1 | v a | f b_{i}\n"\\',
                'blob': [(0x1200, i), (0x1204, i + 1)],
                'empty_list': [],
                'empty_dict': {},
                'mixed': [True, False, None, 1.5, 'a"b\\c\n\u2603', b'\x00\xab', bytearray(b'\xff'), Custom()],
            }
            for i in range(600)
        ]
        pack = packfile.Pack(
            pipes=pipes,
            programs=[{'id': 'abc', 'cbufs': [1, 3]}],
            constexpr_tsc=[[1, 2, 3, 4, 5, 6, 7, 8]],
            baseline={0x100: 1, 0x200: 2},
            init=[(0, 0x100, 1, 0)],
            heap=bytearray(16),
            kernels=[],
            splits=[],
        )
        varying = [0x1200, 0x1204]
        corpus = packfile.fnv(''.join(sorted(r['key'] for r in pack.pipes)).encode())
        js = {
            'version': packfile.VERSION,
            'corpus_hash': f'{corpus:x}',
            'programs': pack.programs,
            'pipelines': pack.pipes,
            'constexpr_tsc': pack.constexpr_tsc,
            'baseline': {f'{m:x}': v for m, v in sorted(pack.baseline.items())},
            'varying': [f'{m:x}' for m in varying],
            'init_methods': len(pack.init),
            'kernels': pack.kernels,
            'splits': pack.splits,
        }
        want = json.dumps(js, indent=1, default=packfile._json_default)
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, 'pack.json')
            packfile.write_json(path, pack, varying)
            with open(path) as f:
                self.assertEqual(f.read(), want)

    def test_pack_bytes_and_write_json_stay_fast(self):
        n = 4_000
        long_consts = ' '.join(f'fc_k{i:02d}:49:{i:02x}' for i in range(40))
        programs = [
            {
                'id': f'{i:016x}',
                'storage_id': f'{i:016x}',
                'name': f'{i:016x}',
                'heap_offset': i * 256,
                'program': i * 256 + 0x30,
                'bytes': 256,
                'code': 160,
                'cbufs': [1, 3],
                'data_offset': 0,
                'data_bytes': 0,
                'gprs': 16,
                'bound_textures': 1,
                'far_ubos': [],
                'facts': 0,
            }
            for i in range(512)
        ]
        pipes = [
            {
                'index': i,
                'tier': 0 if i < 500 else 1,
                'key': f'samples=1 c0=80:15:0:1:0:0:1:0:0 | v fv {long_consts} | f ff {long_consts} {i}',
                'form': '',
                'vs': i % 512,
                'fs': (i * 3) % 512,
                'blob': [(0x1200 + 4 * k, i + k) for k in range(12)],
                'restore': [],
                'tess': [0, 0],
                'push': [(0x704, i)],
                'set_size': 256,
                'entries': [{'off': 0, 'kind': 'ubo', 'stage': 'v', 'slot': 0, 'ssbo': False, 'window': 256}],
                'vbs': [{'stream': 0, 'slot': 0, 'stride': 48}],
                'fetch': False,
                'written_format': [80] + [0] * 15,
                'variants': [],
            }
            for i in range(n)
        ]
        pipes.sort(key=lambda r: (r['tier'], packfile.key_hash(r)))
        pack = packfile.Pack(pipes, programs, [], {0x100: 1}, [], bytearray(256), [])
        start = time.monotonic()
        data, _blob = packfile.pack_bytes(pack)
        with tempfile.TemporaryDirectory() as td:
            path = os.path.join(td, 'pack.json')
            packfile.write_json(path, pack, [0x1200])
            with open(path) as f:
                written = f.read()
        took = time.monotonic() - start
        self.assertGreater(len(data), 0)
        self.assertIn('"corpus_hash":', written)
        self.assertLess(took, CEILING_S, f'{n} pipelines pack_bytes + write_json took {took:.2f} s')

    def test_split_registers_stays_fast_and_exact(self):
        post = {0: {0x0400 + 4 * k: k for k in range(80)}}
        simple = [
            {
                'targets': 3 if i % 2 else 7,
                'records': [
                    {
                        'regs': {0x0400 + 4 * k: (i if k == 3 else k + (1 if k == 5 else 0)) for k in range(80)}
                        | {0x1E40: (i % 2) + 1}
                    }
                ],
            }
            for i in range(COUNT // 4)
        ]
        start = time.monotonic()
        varying, baseline = mkpack.split_registers(simple, post)
        took = time.monotonic() - start
        self.assertEqual(varying, [0x040C])
        self.assertEqual(baseline, {0x0414: 6, 0x1E40: 1})
        self.assertLess(took, CEILING_S, f'split_registers took {took:.2f} s')

    def test_split_identities_evicts_replaced_program_ids(self):
        states = []
        for i in range(64):
            shared_fs = {'image': bytes(80) + b'\x01' * 64, 'data': b'', 'cbufs': [1], 'far_ubos': []}
            split_fs = {'image': bytes(80) + bytes([i]) * 64, 'data': b'', 'cbufs': [1], 'far_ubos': []}
            prologue = {'image': bytes(80) + bytes([i ^ 0x55]) * 64, 'data': b'', 'cbufs': [], 'far_ubos': []}
            states.append(
                {
                    'programs': [
                        {'image': bytes(80) + b'\x02' * 32, 'data': b'', 'cbufs': [], 'far_ubos': []},
                        shared_fs,
                    ],
                    'split': {'record': bytes([i]) * 16, 'programs': [split_fs, prologue]},
                }
            )
        pid_cache: dict[int, str] = {}
        directlink.split_identities(states, pid_cache)
        for rec in states:
            self.assertEqual(directlink._pid(rec['programs'][1], pid_cache), directlink.program_id(rec['programs'][1]))


class Tier0Segments(unittest.TestCase):
    def _make_prog(
        self,
        heap: bytearray,
        *,
        data_bytes: int = 0,
        slm_per_thread: int = 0,
        crs: int = 0,
        gprs: int = 16,
        bound_textures: int = 0,
    ) -> dict:
        off = len(heap)
        slot = bytearray(0x100 + data_bytes)
        # SPH at +0x30: word 1 = slm_per_thread (24-bit), word 3 = crs (24-bit)
        slot[0x34:0x38] = slm_per_thread.to_bytes(4, 'little')
        slot[0x3C:0x40] = crs.to_bytes(4, 'little')
        heap.extend(slot)
        cbufs = [1, 2] if data_bytes else [1, 3]
        return {
            'heap_offset': off,
            'program': off + 0x30,
            'bytes': len(slot),
            'data_offset': 0x100 if data_bytes else 0,
            'data_bytes': data_bytes,
            'cbufs': cbufs,
            'gprs': gprs,
            'bound_textures': bound_textures,
            'far_ubos': [],
            'facts': 0,
        }

    def test_build_tier0_segments_scales_linearly_and_preserves_tier1_offsets(self):
        heap = bytearray()
        programs = [
            self._make_prog(heap, data_bytes=0x100, slm_per_thread=64, crs=512),
            self._make_prog(heap, data_bytes=0, slm_per_thread=0, crs=0, bound_textures=2),
            self._make_prog(heap, data_bytes=0, slm_per_thread=32, crs=0),
        ]
        # Compute program with large QMD/SPH-like bytes outside graphics programs must not inflate tier0_slm_per_warp.
        comp_off = len(heap)
        comp_slot = bytearray(0x100)
        comp_slot[0x34:0x38] = (4096).to_bytes(4, 'little')
        heap.extend(comp_slot)
        programs.append(
            {
                'heap_offset': comp_off,
                'program': comp_off + 0x30,
                'bytes': len(comp_slot),
                'data_offset': 0,
                'data_bytes': 0,
                'cbufs': [1],
                'gprs': 0,
                'bound_textures': 0,
                'far_ubos': [],
                'facts': 0,
            }
        )
        tier0_progs = len(programs)
        # Pad tier 0 heap to TIER_ALIGN so tier-1 starts on a clean boundary; make segments overflow TIER_ALIGN to test delta > 0.
        heap.extend(bytes(packfile.TIER_ALIGN - len(heap)))
        tier0_heap_before = len(heap)
        tier1_marker = bytes((i * 13 + 7) & 0xFF for i in range(0x200))
        t1_off = len(heap)
        heap.extend(tier1_marker)
        programs.append(
            {
                'heap_offset': t1_off,
                'program': t1_off + 0x30,
                'bytes': len(tier1_marker),
                'data_offset': 0,
                'data_bytes': 0,
                'cbufs': [1],
                'gprs': 12,
                'bound_textures': 0,
                'far_ubos': [],
                'facts': 0,
            }
        )
        # Tier-1 program sharing a tier-0 storage_id keeps its tier-0 heap slot when tier 0 grows.
        shared_t0_off = programs[1]['heap_offset']
        programs.append(dict(programs[1]))
        shared_t1_idx = len(programs) - 1

        # 3,500 distinct tier-0 pipelines + duplicates so segments exceed 128 KiB and exercise delta > 0 and deduplication.
        n_tier0 = 3_500
        pipes = []
        for i in range(n_tier0):
            unique = i % 2500
            blob = [
                (0x1A00, 0x1111),
                (0x1200, unique),
                (0x1204, unique + 1),
                (0x1208, unique + 2),
                (0x120C, unique + 3),
            ]
            if i == 1:
                blob.append((0x0DC0, 1))  # PASS_WRITE_METHODS: SET_POLY_OFFSET_POINT
            pipes.append(
                {
                    'tier': 0,
                    'key': f'samples=1 c0=80:15:0:1:0:0:1:0:0 | v fv | f ff_{i}',
                    'vs': 0 if i % 2 == 0 else 2,
                    'fs': 1,
                    'blob': blob,
                    'entries': [],
                    'push': [],
                    'vbs': [],
                    'set_size': 0,
                    'fetch': False,
                    'variants': [{'stage': 1, 'assume': 1, 'program': 2}] if i == 0 else [],
                }
            )
        pipes.append(
            {
                'tier': 1,
                'key': 'samples=1 c0=80:15:0:1:0:0:1:0:0 | v fv_cold | f ff_cold',
                'vs': tier0_progs,
                'fs': tier0_progs,
                'blob': [(0x1A00, 0x1111)],
                'entries': [],
                'push': [],
                'vbs': [],
                'set_size': 0,
                'fetch': False,
            }
        )
        pipes.sort(key=lambda r: (r['tier'], packfile.key_hash(r)))
        pack = packfile.Pack(
            pipes=pipes,
            programs=programs,
            constexpr_tsc=[],
            baseline={0x1A00: 0x1111},
            init=[],
            heap=heap,
            kernels=[],
            tier0_programs=tier0_progs,
            tier0_heap=tier0_heap_before,
        )

        start = time.monotonic()
        segments.build_tier0_segments(pack)
        data, _blob = packfile.pack_bytes(pack)
        took = time.monotonic() - start

        self.assertLess(took, CEILING_S, f'{n_tier0} tier-0 segments + pack_bytes took {took:.2f} s')
        self.assertGreater(len(data), 0)
        self.assertEqual(pack.tier0_slm_per_warp, 64 * 32 + 512)
        self.assertGreater(pack.tier0_heap, tier0_heap_before)
        self.assertEqual(pack.tier0_heap % packfile.TIER_ALIGN, 0)
        delta = pack.tier0_heap - tier0_heap_before
        self.assertEqual(programs[tier0_progs]['heap_offset'], t1_off + delta)
        self.assertEqual(programs[tier0_progs]['program'], t1_off + delta + 0x30)
        self.assertEqual(programs[shared_t1_idx]['heap_offset'], shared_t0_off)
        self.assertEqual(programs[shared_t1_idx]['program'], shared_t0_off + 0x30)
        self.assertEqual(bytes(pack.heap[t1_off + delta : t1_off + delta + len(tier1_marker)]), tier1_marker)

        pipe_count, combo_count, words_at, words_bytes = segments._SEGMENT_TABLE.unpack_from(pack.segments, 0)
        self.assertEqual(pipe_count, n_tier0)
        self.assertEqual(combo_count, 1)
        distinct_offsets = set()
        reselect_seen = False
        not_kept_seen = False
        kept_seen = False
        for i in range(pipe_count):
            off, words, flags = segments._SEGMENT_ENTRY.unpack_from(
                pack.segments, segments._SEGMENT_TABLE.size + segments._SEGMENT_ENTRY.size * i
            )
            self.assertGreater(words, segments.SEGMENT_BIND_WORDS)
            self.assertTrue(words_at <= off and off + words * 4 <= words_at + words_bytes)
            self.assertEqual(off & 15, 0)
            self.assertLessEqual(off + words * 4, pack.tier0_heap)
            distinct_offsets.add(off)
            reselect_seen |= bool(flags & segments.FLAG_RESELECT_ROOT)
            if flags & segments.FLAG_KEPT_ACROSS_PASSES:
                kept_seen = True
            else:
                not_kept_seen = True
        self.assertLess(len(distinct_offsets), n_tier0)
        self.assertTrue(reselect_seen)
        self.assertTrue(kept_seen)
        self.assertTrue(not_kept_seen)


class PackFastParity(unittest.TestCase):
    def test_native_helper_loaded_and_fnv_matches_python(self):
        self.assertIsNotNone(packfile._PACK_FAST, 'libpack_fast shared library did not load in runfiles')
        self.assertIsNotNone(directlink._REG_SCAN_C)
        self.assertIsNotNone(directlink._REG_LOOKUP_C)
        samples = [
            b'',
            b'\x00',
            b'\x00abc\x00def\x00',
            bytes(range(256)) * 37,
            bytearray(b'\x00\x01\xff' * 100),
            memoryview(b'0123456789abcdef')[2:11],
            memoryview(bytearray(b'hello\x00world'))[1:-1],
        ]
        for seed in (0xCBF29CE484222325, 0, 0x123456789ABCDEF0, 0xFFFFFFFFFFFFFFFF):
            for s in samples:
                self.assertEqual(packfile.fnv(s, seed), packfile._fnv_py(bytes(s), seed))

        prog = {
            'image': bytes(80) + b'\x00\x11\x22\x33' * 64,
            'data': b'\x00\xff' * 32,
            'cbufs': [1, 2, 3, 5],
            'identity': b'\x00id\x00',
            'far_ubos': [0, 32, 48],
        }
        c_hash = packfile.program_hash(prog)
        c_pid = directlink.program_id(prog)
        saved = (packfile._FNV_C, packfile._FNV2_C, packfile._FNV5_C)
        try:
            packfile._FNV_C = packfile._FNV2_C = packfile._FNV5_C = None
            packfile._PROGRAM_HASHES.clear()
            directlink.PROGRAM_IDS.clear()
            self.assertEqual(c_hash, packfile.program_hash(prog))
            self.assertEqual(c_pid, directlink.program_id(prog))
        finally:
            packfile._FNV_C, packfile._FNV2_C, packfile._FNV5_C = saved

    def test_direct_register_scan_matches_mkpack_split_registers(self):
        post = {0: {0x0400: 1, 0x0404: 2, 0x0408: 3, 0x040C: 4, 0x1A00: 0x1111, 0x1E20: 7, 0x1C00: 0x0030}}
        context = {0x0400: 1, 0x0404: 9, 0x040C: 4, 0x1A00: 0x1111, 0x1E20: 7, 0x1C00: 0x0030}
        norm_ctx = {m: (0 if mkpack.disabled_stream(m, v) else v) for m, v in context.items()}
        vs0 = {'image': bytes(80) + b'vs0', 'data': b'', 'cbufs': [1]}
        fs0 = {'image': bytes(80) + b'fs0', 'data': b'', 'cbufs': [1]}
        fs1 = {'image': bytes(80) + b'fs1', 'data': b'', 'cbufs': [1]}
        empty_fs = {'image': b'', 'data': b'', 'cbufs': []}

        def make_state(key: str, pairs: list[tuple[int, int]], progs: list[dict]) -> dict:
            raw = b''.join(struct.pack('<II', m, v) for m, v in pairs)
            return {
                'key': key,
                'form': '',
                'targets': mkpack.targets(key),
                'regs_bin': raw,
                'regs': dict(pairs),
                'programs': progs,
            }

        states = [
            make_state(
                'samples=1 c0=80:15:0:1:0:0:1:0:0 | v a | f b0',
                [(0x0400, 10), (0x0400, 1), (0x0404, 2), (0x0410, 5), (0x1E20, 99), (0x1C00, 0x1030), (0x0100, 77)],
                [vs0, fs0],
            ),
            make_state(
                'samples=1 c0=80:15:0:1:0:0:1:0:0 c1=80:15:0:1:0:0:1:0:0 | v a | f b1',
                [(0x0404, 2), (0x0410, 6), (0x1E20, 42), (0x1C00, 0x0040)],
                [vs0, fs1],
            ),
            make_state(
                'samples=1 | v a | f b2',
                [(0x0404, 2), (0x0410, 5), (0x1A00, 0x2222)],
                [vs0, empty_fs],
            ),
        ]
        probes = [directlink.probe_of(rec, i, context) for i, rec in enumerate(states)]
        want = mkpack.split_registers(probes, post)
        got_c = directlink._split_direct_registers(states, norm_ctx, post, {}, {})
        got_py = directlink._split_direct_registers_py(states, norm_ctx, post, {}, {})
        self.assertEqual(got_c, want)
        self.assertEqual(got_py, want)

        # Out-of-range method triggers graceful fallback to Python and still matches mkpack.
        states_wide = list(states) + [
            make_state('samples=1 c0=80:15:0:1:0:0:1:0:0 | v a | f b3', [(0x4100, 123), (0x0404, 2)], [vs0, fs0])
        ]
        want_wide = mkpack.split_registers([directlink.probe_of(rec, i, context) for i, rec in enumerate(states_wide)], post)
        self.assertEqual(directlink._split_direct_registers(states_wide, norm_ctx, post, {}, {}), want_wide)

    def test_link_buckets_c_and_python_fallback_are_byte_for_byte_identical(self):
        def w_blob(out: bytearray, data: bytes) -> None:
            out += struct.pack('<I', len(data)) + data

        def w_words(out: bytearray, words: list[int]) -> None:
            w_blob(out, struct.pack(f'<{len(words)}I', *words) if words else b'')

        def w_prog(out: bytearray, body: bytes, data: bytes = b'', cbufs: bytes = b'\x01\x03') -> None:
            w_blob(out, (bytes(80) + body) if body else b'')
            w_blob(out, data)
            w_blob(out, cbufs)
            w_blob(out, b'')
            out += struct.pack('<I', 16 | (1 << 8))

        with tempfile.TemporaryDirectory() as td:
            b0 = os.path.join(td, 'b0')
            os.makedirs(b0)
            with open(os.path.join(b0, 'context.log'), 'w') as f:
                f.write('I 0 0400 00000001 0\nI 0 0404 00000002 0\n')
                f.write('S regs 0 0400=00000001 0404=00000002 1a00=00001111 1c00=00001030\n')
                f.write('S regs 1 0400=00000001\n')
            buf = bytearray()
            keys = [
                'samples=1 c0=80:15:0:1:0:0:1:0:0 a0=30:0:0:48:1:1 | v v0 | f f0',
                'samples=1 c0=80:15:0:1:0:0:1:0:0 | v v0 | f f1 | tests=1',
                'samples=1 | v v0 | f f2',
            ]
            for i, key in enumerate(keys):
                base = key.split(' | tests=', 1)[0]
                sh = packfile.fnv(base.encode())
                buf += b'DFKY'
                w_blob(buf, struct.pack('<QQQ', sh ^ 0x55, sh, i % 2))
                buf += b'DRFL' + struct.pack('<I', 0)
                w_blob(buf, base.encode())
                w_blob(buf, f'RFL_{i}'.encode())
                entries = [
                    {'off': 16 * k, 'kind': 'ubo', 'stage': 'f', 'slot': k % 8, 'ssbo': False, 'window': 256}
                    for k in range(34 if i == 0 else 2)
                ]
                rec = {
                    'key': key,
                    'vs': 0,
                    'fs': 0,
                    'blob': [],
                    'set_size': 16 * len(entries),
                    'entries': entries,
                    'push': [(0x704, i + 1)],
                    'vbs': [{'stream': 0, 'slot': 0, 'stride': 48}] if i == 0 else [],
                    'fetch': False,
                    'form': '',
                    'storage_mask': 1 if i == 1 else 0,
                    'raster_ordered': i == 1,
                    'bound_entries': (1 << len(entries)) - 1,
                    'memory_entries': (1 << len(entries)) - 1,
                }
                pipe_raw = packfile.pipeline_bytes(rec, 0, 0, far_at=0)
                far_w = packfile.far_words(rec)
                buf += b'DREC' + struct.pack('<I', 0)
                w_blob(buf, key.encode())
                w_blob(buf, b'')
                w_blob(buf, pipe_raw)
                w_blob(buf, key.split(' | ', 1)[0].encode())
                reg_pairs = [(0x0400, i + 10), (0x0400, i + 20), (0x1C00, 0x1030 if i == 0 else 0x0040)]
                w_words(buf, [w for pair in reg_pairs for w in pair])
                w_prog(buf, b'vs_code')
                w_prog(buf, b'' if i == 2 else f'fs_{i}'.encode(), b'\xaa\xbb' if i == 0 else b'')
                w_blob(buf, b'')  # samplers
                buf += struct.pack('<II', 0, 0)  # split, variants
                w_blob(buf, b'')  # iterated
                w_words(buf, [])  # spill
                buf += struct.pack('<I', 0)  # bound mask
                w_words(buf, [])
                w_words(buf, [])
                w_words(buf, [])
                buf += struct.pack('<I', 0)  # tess
                w_words(buf, [0x1200, i + 1] if i == 0 else [])  # extras
                w_words(buf, [0x0404, 2] if i == 1 else [])  # restore
                w_words(buf, far_w)
            with open(os.path.join(b0, 'records.bin'), 'wb') as f:
                f.write(buf)

            out_c = os.path.join(td, 'out_c')
            out_py = os.path.join(td, 'out_py')
            directlink.link_buckets(out_c, [b0])
            saved = (
                packfile._FNV_C,
                packfile._FNV2_C,
                packfile._FNV5_C,
                packfile._JSON_C_ENCODER,
                directlink._REG_SCAN_C,
                directlink._REG_LOOKUP_C,
            )
            try:
                packfile._FNV_C = packfile._FNV2_C = packfile._FNV5_C = None
                packfile._JSON_C_ENCODER = None
                directlink._REG_SCAN_C = directlink._REG_LOOKUP_C = None
                directlink.link_buckets(out_py, [b0])
            finally:
                (
                    packfile._FNV_C,
                    packfile._FNV2_C,
                    packfile._FNV5_C,
                    packfile._JSON_C_ENCODER,
                    directlink._REG_SCAN_C,
                    directlink._REG_LOOKUP_C,
                ) = saved

            for name in ('pack.bin', 'pack.json', 'layouts.txt', 'programs.bin', 'report.txt'):
                with open(os.path.join(out_c, name), 'rb') as fc, open(os.path.join(out_py, name), 'rb') as fp:
                    self.assertEqual(fc.read(), fp.read(), f'{name} differed between C fast path and Python fallback')


if __name__ == '__main__':
    unittest.main()
