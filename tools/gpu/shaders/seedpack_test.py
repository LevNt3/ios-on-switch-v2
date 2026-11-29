import struct
import tempfile
import unittest
from pathlib import Path

from tools.gpu.shaders import seedpack


class SeedPackTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.identity = bytes(range(seedpack.IDENTITY_BYTES))

    def _parse_index(self, data: bytes):
        self.assertEqual(data[:8], seedpack.MAGIC)
        version, name_bytes, entries, packs, observed_packs, bits = struct.unpack_from('<6I', data, 8)
        self.assertEqual(version, seedpack.VERSION)
        self.assertEqual(data[32:64], self.identity)
        pos = 64
        pack_sizes = list(struct.unpack_from(f'<{packs}Q', data, pos)) if packs else []
        pos += 8 * packs
        runs_count = (1 << bits) + 1
        runs = list(struct.unpack_from(f'<{runs_count}I', data, pos))
        pos += 4 * runs_count
        records = []
        for _ in range(entries):
            name = data[pos : pos + name_bytes]
            pos += name_bytes
            pack, offset, length = struct.unpack_from('<3I', data, pos)
            pos += 12
            records.append((name, pack, offset, length))
        self.assertEqual(pos, len(data))
        return {
            'name_bytes': name_bytes,
            'entries': entries,
            'packs': packs,
            'observed_packs': observed_packs,
            'bits': bits,
            'pack_sizes': pack_sizes,
            'runs': runs,
            'records': records,
        }

    def test_empty_seed(self):
        out = self.root / 'empty'
        seedpack.write_seed_pack(out, 8, self.identity, [])
        parsed = self._parse_index((out / 'index').read_bytes())
        self.assertEqual(parsed['entries'], 0)
        self.assertEqual(parsed['packs'], 0)
        self.assertEqual(parsed['observed_packs'], 0)
        self.assertEqual(parsed['bits'], 0)
        self.assertEqual(parsed['runs'], [0, 0])

    def test_single_entry_and_stale_pack_cleanup(self):
        out = self.root / 'single'
        (out / 'packs').mkdir(parents=True)
        (out / 'packs/001').write_bytes(b'stale')
        payload = b'validated native record'
        src = self.root / 'a.rec'
        src.write_bytes(payload)
        seedpack.write_seed_pack(out, 8, self.identity, [(0, bytes.fromhex('0000000000000010'), src)])
        self.assertFalse((out / 'packs/001').exists())
        parsed = self._parse_index((out / 'index').read_bytes())
        self.assertEqual(parsed['entries'], 1)
        self.assertEqual(parsed['packs'], 1)
        self.assertEqual(parsed['observed_packs'], 1)
        self.assertEqual(parsed['bits'], 0)
        pack_data = (out / 'packs/000').read_bytes()
        self.assertEqual(len(pack_data), parsed['pack_sizes'][0])
        self.assertEqual(len(pack_data) % seedpack.ALIGNMENT, 0)
        self.assertEqual(pack_data[: len(payload)], payload)

    def test_page_aligned_slot(self):
        out = self.root / 'slots'
        small = self.root / 'small.rec'
        slot = self.root / 'slot.bin'
        small.write_bytes(b'abc')
        slot.write_bytes(b'\x5a' * (seedpack.PAGE_BYTES * 2))
        seedpack.write_seed_pack(
            out,
            8,
            self.identity,
            [
                (0, bytes.fromhex('0000000000000001'), small),
                (0, bytes.fromhex('0000000000000002'), slot),
            ],
        )
        parsed = self._parse_index((out / 'index').read_bytes())
        _, pack1, off1, len1 = parsed['records'][1]
        self.assertEqual(pack1, 0)
        self.assertEqual(off1, seedpack.PAGE_BYTES)
        self.assertEqual(len1, seedpack.PAGE_BYTES * 2)
        pack_data = (out / 'packs/000').read_bytes()
        self.assertEqual(pack_data[off1 : off1 + len1], b'\x5a' * len1)

    def test_multi_tier_multi_pack_and_prefix_runs(self):
        out = self.root / 'multi'
        entries = []
        blobs = {}
        for i in range(16):
            tier = i % 2
            name = bytes([i * 16]) + i.to_bytes(7, 'big')
            p = self.root / f'e_{i}.bin'
            content = bytes([tier + 1, i]) * 300
            p.write_bytes(content)
            entries.append((tier, name, p))
            blobs[name] = content

        seedpack.write_seed_pack(out, 8, self.identity, entries, bucket_bytes=1024)
        parsed = self._parse_index((out / 'index').read_bytes())
        self.assertEqual(parsed['entries'], 16)
        self.assertGreater(parsed['observed_packs'], 1)
        self.assertGreater(parsed['packs'], parsed['observed_packs'])
        self.assertGreater(parsed['bits'], 0)

        bits = parsed['bits']
        runs = parsed['runs']
        pack_bytes = {i: (out / f'packs/{i:03d}').read_bytes() for i in range(parsed['packs'])}
        for idx, (name, pack, off, length) in enumerate(parsed['records']):
            self.assertEqual(pack_bytes[pack][off : off + length], blobs[name])
            prefix = int.from_bytes(name[:4], 'big') >> (32 - bits)
            self.assertLessEqual(runs[prefix], idx)
            self.assertLess(idx, runs[prefix + 1])

    def test_write_from_listing(self):
        out = self.root / 'listing_out'
        src = self.root / 'item.rec'
        src.write_bytes(b'hello')
        listing = self.root / 'list.txt'
        listing.write_text(f'0\t0000000000000010\t{src}\n')
        seedpack.write_from_listing(out, 8, self.identity.hex(), listing)
        parsed = self._parse_index((out / 'index').read_bytes())
        self.assertEqual(parsed['entries'], 1)


if __name__ == '__main__':
    unittest.main()
