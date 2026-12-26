"""Tests for compact zstd execution log decoding in cache_check.py."""

import tempfile
import unittest
from pathlib import Path

from tools.repro import cache_check


def _varint(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def _field_varint(field: int, value: int) -> bytes:
    return _varint((field << 3) | 0) + _varint(value)


def _field_bytes(field: int, data: bytes) -> bytes:
    return _varint((field << 3) | 2) + _varint(len(data)) + data


def _zstd_raw_frame(payload: bytes) -> bytes:
    """Wrap payload in a valid single-block uncompressed zstd frame (unknown content size)."""
    # Magic + Frame_Header_Descriptor=0x00 (unknown content size, Window_Descriptor follows) + Window_Descriptor=0x00.
    header = b'\x28\xb5\x2f\xfd\x00\x00'
    block_hdr = (len(payload) << 3) | 1
    return header + block_hdr.to_bytes(3, 'little') + payload


class CompactExecLogTest(unittest.TestCase):
    def test_parses_files_directories_and_spawns(self):
        entries = [
            _field_varint(1, 10) + _field_bytes(3, _field_bytes(1, b'bazel-out/bin/a.o')),
            _field_varint(1, 11) + _field_bytes(4, _field_bytes(1, b'bazel-out/bin/pkg')),
            _field_bytes(
                7,
                _field_bytes(6, _field_varint(5, 10))
                + _field_bytes(8, b'CppCompile')
                + _field_bytes(11, b'remote cache hit')
                + _field_varint(12, 1),
            ),
            _field_bytes(
                7,
                _field_bytes(6, _field_varint(5, 11))
                + _field_bytes(6, _field_bytes(4, b'bazel-out/bin/missing'))
                + _field_bytes(8, b'BootPackage')
                + _field_bytes(11, b'darwin-sandbox')
                + _field_varint(12, 0),
            ),
        ]
        stream = b''.join(_varint(len(e)) + e for e in entries)
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / 'exec.zst'
            log.write_bytes(_zstd_raw_frame(stream))
            parsed = list(cache_check.spawns(log))
        self.assertEqual(
            parsed,
            [
                {
                    'mnemonic': 'CppCompile',
                    'runner': 'remote cache hit',
                    'cache_hit': True,
                    'outputs': ['bazel-out/bin/a.o'],
                },
                {
                    'mnemonic': 'BootPackage',
                    'runner': 'darwin-sandbox',
                    'cache_hit': False,
                    'outputs': ['bazel-out/bin/pkg', 'bazel-out/bin/missing'],
                },
            ],
        )


if __name__ == '__main__':
    unittest.main()
