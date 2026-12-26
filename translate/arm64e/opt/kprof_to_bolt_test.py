"""Unit tests for kprof_to_bolt (SwitchKprof user samples -> a64plan2 --bolt-profile)."""

from __future__ import annotations

import struct
import tempfile
import unittest
from pathlib import Path

from translate.arm64e.opt import kprof_to_bolt


def _build_synthetic_plan(dsc_base: int, hdr_va: int, entries: list[tuple[int, int, int, int]]) -> bytes:
    """Build a minimal valid A64XPLN1 binary plan containing a contiguous clonemap table."""
    raw = bytearray()
    raw += kprof_to_bolt.CLONEMAP_HDR.pack(kprof_to_bolt.CLONEMAP_MAGIC, len(entries), dsc_base, hdr_va)
    for clone_va, clone_nwords, orig_va, orig_nwords in entries:
        c_off = (clone_va - dsc_base) >> kprof_to_bolt.CLONEMAP_SHIFT
        o_off = (orig_va - dsc_base) >> kprof_to_bolt.CLONEMAP_SHIFT
        raw += struct.pack('<IIII', c_off, clone_nwords, o_off, orig_nwords)

    patches = sorted((hdr_va + off, struct.unpack_from('<I', raw, off)[0]) for off in range(0, len(raw), 4))

    pages: list[tuple[int, int, int]] = []
    for i, (va, _) in enumerate(patches):
        pva = va & ~4095
        if not pages or pages[-1][0] != pva:
            pages.append((pva, i, 1))
        else:
            prev_va, first, cnt = pages[-1]
            pages[-1] = (prev_va, first, cnt + 1)

    ranges_off = kprof_to_bolt.PLAN_HEADER.size
    pages_off = ranges_off
    words_off = pages_off + len(pages) * kprof_to_bolt.PLAN_PAGE.size
    total_size = words_off + len(patches) * kprof_to_bolt.PLAN_WORD.size

    out = bytearray()
    out += kprof_to_bolt.PLAN_HEADER.pack(
        kprof_to_bolt.PLAN_MAGIC, b'\x00' * 16, 0, len(pages), ranges_off, pages_off, words_off, total_size
    )
    for pva, first, cnt in pages:
        out += kprof_to_bolt.PLAN_PAGE.pack(pva, first, cnt)
    for va, word in patches:
        out += kprof_to_bolt.PLAN_WORD.pack((va & 4095) // 4, 0, word)
    return bytes(out)


class KprofToBoltTest(unittest.TestCase):
    def test_plan_clonemap_decode_and_bucket_remap(self):
        with tempfile.TemporaryDirectory() as tmp:
            plan_path = Path(tmp) / 'test.a64xplan'
            dsc_base = 0x180000000
            hdr_va = 0x2CF400FC0  # intentionally straddles a 4 KiB page boundary
            plan_path.write_bytes(
                _build_synthetic_plan(
                    dsc_base,
                    hdr_va,
                    [
                        (0x187FE0000, 16, 0x180405240, 20),  # full 64B bucket [0x187fe0000, +64)
                        (0x187FE0040, 4, 0x180608D04, 8),  # first 16B of bucket 0x187fe0040
                        (0x187FE0050, 12, 0x180549094, 16),  # last 48B of bucket 0x187fe0040
                    ],
                )
            )
            entries = kprof_to_bolt.load_plan_clonemap(plan_path)
            self.assertEqual(len(entries), 3)
            c_starts = [e.clone_lo for e in entries]

            self.assertEqual(kprof_to_bolt.remap_bucket(0x187FE0000, 100, entries, c_starts), [(0x180405240, 100)])
            split = dict(kprof_to_bolt.remap_bucket(0x187FE0040, 100, entries, c_starts))
            self.assertEqual(split, {0x180608D04: 25, 0x180549094: 75})
            self.assertEqual(kprof_to_bolt.remap_bucket(0x180405240, 50, entries, c_starts), [])

    def test_dedup_clonemap_and_image_gap_filtering(self):
        clonemap = [kprof_to_bolt.ClonemapEntry(0x187FE0000, 0x187FE0080, 0x180405240, 128)]
        images = [kprof_to_bolt.ImageRange(0x180400000, 0x180500000, 'libobjc.A.dylib')]

        line_a = (
            '2026-12-06 13:06:04.604577+0000  localhost kernel.development[0]: '
            'SwitchKprof user 1/4: SpringBoard[30] 100 (main 100, worker 0): '
            'main: dsc 187fe0000 30, dsc 180405240 20, dsc 18ffdb000 10, main+ 1000 5, other 0;'
        )
        line_b = (
            '2026-12-06 13:06:14.604577+0000  localhost kernel.development[0]: '
            'SwitchKprof user 1/4: backboardd[69] 50 (main 50, worker 0): '
            'main: dsc 180405240 15, dsc 180410000 1, other 0;'
        )

        result = kprof_to_bolt.convert_sources(
            [
                ([line_a], clonemap),
                ([line_a, line_b], []),  # line_a duplicates mapped line_a and must not double-count
            ],
            image_ranges=images,
            min_weight=2,
        )
        self.assertEqual(result.lines_seen, 3)
        self.assertEqual(result.lines_deduped, 1)
        self.assertEqual(result.remapped_samples, 30)
        self.assertEqual(result.direct_samples, 36)
        self.assertEqual(result.dropped_gap_samples, 10)
        self.assertEqual(result.dropped_min_weight, 1)
        self.assertEqual(dict(result.nodes), {0x180405240: 30})
        self.assertEqual(dict(result.buckets), {0x180405240: 35})

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'profile.txt'
            kprof_to_bolt.write_bolt_profile(out, result, header_notes=['unit-test'])
            text = out.read_text()
            self.assertIn('0x180405240 30\n', text)
            self.assertIn('B 0x180405240 35\n', text)


if __name__ == '__main__':
    unittest.main()
