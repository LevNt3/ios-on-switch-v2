"""Verify lz4_shard matches `lz4 -12 -B6 --no-frame-crc` bit for bit across block shapes."""

import random
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from python.runfiles import runfiles


class Lz4ShardTest(unittest.TestCase):
    def test_empty_shard_produces_no_outputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            in_dir, out_dir = Path(tmp) / 'in', Path(tmp) / 'out'
            in_dir.mkdir()
            out_dir.mkdir()
            subprocess.run([LZ4_SHARD, str(in_dir), str(out_dir)], check=True)
            self.assertEqual(list(out_dir.iterdir()), [])

    def test_matches_lz4_cli_bit_for_bit(self):
        rng = random.Random(2026)
        samples = {
            '00000000': bytes(4096),
            '00001000': (b'switch-kernel-window-' * 200)[:4096],
            '00002000': rng.randbytes(4096),  # incompressible -> stored block
            '00010000': bytes([i & 0xFF for i in range(65536)]) + rng.randbytes(65536),
            '00100000': (b'\x00' * 1024 + rng.randbytes(1024)) * 512,  # full 1 MiB block
        }
        with tempfile.TemporaryDirectory() as tmp:
            in_dir, out_dir, real_dir = Path(tmp) / 'in', Path(tmp) / 'out', Path(tmp) / 'real'
            in_dir.mkdir()
            out_dir.mkdir()
            real_dir.mkdir()
            for name, data in samples.items():
                target = real_dir / name
                target.write_bytes(data)
                # Stage via symlink as Bazel's sandbox does.
                (in_dir / name).symlink_to(target)
            subprocess.run([LZ4_SHARD, str(in_dir), str(out_dir)], check=True)
            self.assertEqual(sorted(p.name for p in out_dir.iterdir()), sorted(f'{n}.lz4' for n in samples))
            for name, data in samples.items():
                expected = subprocess.run(
                    [LZ4_CLI, '-12', '-B6', '--no-frame-crc', '-c', '-q'],
                    input=data,
                    capture_output=True,
                    check=True,
                ).stdout
                actual = (out_dir / f'{name}.lz4').read_bytes()
                self.assertEqual(actual, expected, f'mismatch on {name}')


if __name__ == '__main__':
    found = runfiles.Create()
    LZ4_CLI, LZ4_SHARD = [found.Rlocation(a) or a for a in sys.argv[1:]]
    unittest.main(argv=sys.argv[:1])
