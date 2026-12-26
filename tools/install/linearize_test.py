"""Unit tests for tools/install/linearize.py and linearize_fs.py."""

import contextlib
import io
import os
import shutil
import struct
import tempfile
import unittest
import uuid
from pathlib import Path

from tools.install import linearize, linearize_fs as lfs, overlay_index, pretranslate

ROOT_UUID = uuid.UUID('04769D26-1A2B-4C3D-8E4F-5A6B7C8D9E0F')
DATA_UUID = uuid.UUID('D1B1D053-D0A6-496C-8625-A947A3DA863E')
UF_HIDDEN = 0x8000


class FakeFsOps(linearize.FsOps):
    """Inode-keyed APFS mock that tracks preallocations, extents, flags, clones, and xattrs on real temp files."""

    def __init__(self, *, read_only: bool = False, sealed: bool = False) -> None:
        self.read_only = read_only
        self.sealed = sealed
        self.alloc_cursor = 4096
        self.extents_by_ino: dict[int, list[linearize.Extent]] = {}
        self.flags_by_ino: dict[int, int] = {}
        self.disk_bytes_by_ino: dict[int, int] = {}
        self.xattrs_by_ino: dict[int, dict[str, bytes]] = {}
        self.decmpfs_by_ino: dict[int, linearize.DecmpfsHeader] = {}
        self.clone_inos: set[int] = set()
        self.prealloc_log: list[tuple[int, int]] = []

    def is_read_only(self, root: Path) -> bool:
        del root
        return self.read_only or self.sealed

    def is_sealed(self, root: Path) -> bool:
        del root
        return self.sealed

    def stat_meta(self, path: Path) -> tuple[os.stat_result, int, int]:
        info = os.lstat(path)
        flags = self.flags_by_ino.get(info.st_ino, 0)
        disk_bytes = self.disk_bytes_by_ino.get(info.st_ino, info.st_size)
        return info, flags, disk_bytes

    def is_clone(self, path: Path) -> bool:
        return os.lstat(path).st_ino in self.clone_inos

    def preallocate(self, fd: int, length: int) -> bool:
        aligned = ((length + 4095) // 4096) * 4096
        ino = os.fstat(fd).st_ino
        self.extents_by_ino[ino] = [linearize.Extent(0, self.alloc_cursor, aligned)]
        self.disk_bytes_by_ino[ino] = aligned
        self.prealloc_log.append((ino, aligned))
        self.alloc_cursor += aligned
        return True

    def file_extents(self, path: Path, size: int) -> list[linearize.Extent]:
        del size
        return list(self.extents_by_ino.get(os.lstat(path).st_ino, []))

    def list_xattrs(self, path: Path) -> list[str]:
        return sorted(self.xattrs_by_ino.get(os.lstat(path).st_ino, {}))

    def get_xattr(self, path: Path, name: str, *, show_compression: bool = False) -> bytes | None:
        del show_compression
        return self.xattrs_by_ino.get(os.lstat(path).st_ino, {}).get(name)

    def set_xattr(self, path: Path, name: str, value: bytes) -> None:
        self.xattrs_by_ino.setdefault(os.lstat(path).st_ino, {})[name] = value

    def get_decmpfs_header(self, path: Path) -> linearize.DecmpfsHeader | None:
        return self.decmpfs_by_ino.get(os.lstat(path).st_ino)

    def set_flags(self, path: Path, flags: int) -> None:
        self.flags_by_ino[os.lstat(path).st_ino] = flags


def make_trace(
    runs: list[linearize.PrefetchRun],
    images: tuple[linearize.ImageKey, linearize.ImageKey] | None = None,
) -> linearize.PrefetchTrace:
    default_imgs = (
        linearize.ImageKey(100 << 20, 10, 1700000000, 1),
        linearize.ImageKey(50 << 20, 20, 1700000000, 2),
    )
    unique_files = len({(r.volume, r.file_id) for r in runs})
    return linearize.PrefetchTrace(3, images or default_imgs, ROOT_UUID, DATA_UUID, unique_files, tuple(runs))


def make_file(root: Path, rel: str, data: bytes, mode: int = 0o644) -> Path:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    path.chmod(mode)
    return path


class PrefetchTraceTest(unittest.TestCase):
    def test_round_trip_matches_kernel_swchpf03_layout(self):
        self.assertEqual(lfs.PREFETCH_HEADER_STRUCT.size, 128)
        self.assertEqual(lfs.PREFETCH_RUN_STRUCT.size, 40)
        runs = [
            linearize.PrefetchRun(101, 65536, 1700000100, 500, 0, 16, 1, linearize.VOL_SYSTEM_CRYPTEX),
            linearize.PrefetchRun(202, 131072, 1700000200, 600, 4, 32, 2, linearize.VOL_ROOT),
            linearize.PrefetchRun(303, 16384, 1700000300, 700, 0, 4, 3, linearize.VOL_DATA),
        ]
        trace = make_trace(runs)
        raw = linearize.encode_prefetch_trace(trace)
        self.assertEqual(len(raw), 128 + 3 * 40)
        self.assertEqual(raw[:8], b'SWCHPF03')
        self.assertEqual(struct.unpack_from('<II', raw, 8), (3, 128))
        self.assertEqual(raw[80:96], ROOT_UUID.bytes)
        self.assertEqual(raw[96:112], DATA_UUID.bytes)
        self.assertEqual(struct.unpack_from('<IIQ', raw, 112), (3, 3, 0))
        self.assertEqual(linearize.parse_prefetch_trace(raw), trace)

    def test_load_from_disk_and_missing_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            trace_path = Path(tmp) / '141-10410-227.dmg.boot-prefetch'
            trace = make_trace([linearize.PrefetchRun(42, 4096, 1, 2, 0, 1, 1, linearize.VOL_DATA)])
            trace_path.write_bytes(linearize.encode_prefetch_trace(trace))
            self.assertEqual(linearize.load_prefetch_trace(trace_path), trace)
            with self.assertRaises(linearize.LinearizeError):
                linearize.load_prefetch_trace(Path(tmp) / 'absent.boot-prefetch')

    def test_refuses_v2_short_torn_and_invalid_runs(self):
        valid = bytearray(
            linearize.encode_prefetch_trace(
                make_trace([linearize.PrefetchRun(7, 8192, 1, 0, 0, 2, 1, linearize.VOL_DATA)])
            )
        )
        for bad, pattern in (
            (b'SWCHPF02' + bytes(120), 'SWCHPF02'),
            (bytes(64), 'too short'),
            (b'BADMAGIC' + bytes(120), 'not an SWCHPF03'),
            (bytes(valid[:-4]), 'torn'),
        ):
            with self.assertRaisesRegex(linearize.LinearizeError, pattern):
                linearize.parse_prefetch_trace(bad)
        bad_ver = bytearray(valid)
        struct.pack_into('<I', bad_ver, 8, 99)
        with self.assertRaisesRegex(linearize.LinearizeError, 'version'):
            linearize.parse_prefetch_trace(bytes(bad_ver))
        bad_vol = bytearray(valid)
        bad_vol[-1] = 4
        with self.assertRaisesRegex(linearize.LinearizeError, 'invalid prefetch run'):
            linearize.parse_prefetch_trace(bytes(bad_vol))
        bad_pages = bytearray(valid)
        struct.pack_into('<H', bad_pages, 128 + 36, 129)
        with self.assertRaisesRegex(linearize.LinearizeError, 'invalid prefetch run'):
            linearize.parse_prefetch_trace(bytes(bad_pages))


class DecmpfsPolicyTest(unittest.TestCase):
    def test_parse_decmpfs_header_valid_and_invalid(self):
        raw = struct.pack('<IIQ', lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_ZLIB_RSRC, 65536) + b'tail'
        self.assertEqual(
            linearize.parse_decmpfs_header(raw),
            linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_ZLIB_RSRC, 65536),
        )
        self.assertIsNone(linearize.parse_decmpfs_header(b'short'))
        self.assertIsNone(linearize.parse_decmpfs_header(struct.pack('<IIQ', 0x12345678, 3, 4096)))

    def test_selective_zlib_pre_decompression_policy(self):
        cfg = linearize.LinearizeConfig()
        z3_small = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_ZLIB_XATTR, 16 << 10)
        z4_edge = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_ZLIB_RSRC, 256 << 10)
        z4_large = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_ZLIB_RSRC, (256 << 10) + 1)
        lzfse = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_LZFSE_XATTR, 16 << 10)
        lzvn = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_LZVN_RSRC, 16 << 10)
        inline_raw = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, lfs.CMP_TYPE_INLINE_RAW, 1024)
        dataless = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, 0x80000001, 4096)

        self.assertTrue(linearize.should_decompress_decmpfs(z3_small, 0, cfg))
        self.assertTrue(linearize.should_decompress_decmpfs(z4_edge, 64 << 10, cfg))
        self.assertFalse(linearize.should_decompress_decmpfs(z4_large, 64 << 10, cfg))
        self.assertFalse(linearize.should_decompress_decmpfs(lzfse, 4096, cfg))
        self.assertFalse(linearize.should_decompress_decmpfs(lzvn, 4096, cfg))
        self.assertFalse(linearize.should_decompress_decmpfs(inline_raw, 0, cfg))
        self.assertFalse(linearize.should_decompress_decmpfs(dataless, 0, cfg))
        no_decmp = linearize.LinearizeConfig(decompress_zlib=False)
        self.assertFalse(linearize.should_decompress_decmpfs(z3_small, 0, no_decmp))

        slow_timing = linearize.SdTimingModel(read_us_per_kib=30.0, zlib_inflate_us_per_kib=10.0)
        slow_cfg = linearize.LinearizeConfig(timing=slow_timing)
        self.assertFalse(linearize.should_decompress_decmpfs(z3_small, 0, slow_cfg))


class OrderingAndLocalityTest(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix='linearize-order-'))
        self.addCleanup(shutil.rmtree, self.root)

    def test_default_hot_boot_priority_order(self):
        files = [
            'mobile/Media/photo.jpg',
            'Switch/pretranslated/usr/libexec/cold_helper',
            'Applications/Preferences.app/Preferences',
            'Switch/pretranslated/System/Library/CoreServices/SpringBoard.app/SpringBoard',
            'System/Library/Frameworks/SwiftUI.framework/SwiftUI',
            'System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore',
            'System/Library/PrivateFrameworks/FrontBoard.framework/FrontBoard',
            'usr/libexec/runningboardd',
            'usr/libexec/backboardd',
            'ngpu/addons/TegraGM20BMetal.seed/shared/index',
            'ngpu/addons/TegraGM20BMetal.pack',
            'ngpu/addons/TegraGM20BMetal.bundle/TegraGM20BMetal',
            'System/Library/Frameworks/QuartzCore.framework/QuartzCore',
            'System/Library/Frameworks/CoreFoundation.framework/CoreFoundation',
            'Switch/pretranslated/sbin/launchd',
            'System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e',
        ]
        for rel in files:
            make_file(self.root, rel, b'x' * 4096)
        cfg = linearize.LinearizeConfig()
        hot = [p.relative_to(self.root).as_posix() for p in linearize.plan_order(self.root, (), cfg)]
        self.assertNotIn('mobile/Media/photo.jpg', hot)
        expected = [
            'System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e',
            'Switch/pretranslated/sbin/launchd',
            'System/Library/Frameworks/CoreFoundation.framework/CoreFoundation',
            'System/Library/Frameworks/QuartzCore.framework/QuartzCore',
            'ngpu/addons/TegraGM20BMetal.bundle/TegraGM20BMetal',
            'ngpu/addons/TegraGM20BMetal.pack',
            'ngpu/addons/TegraGM20BMetal.seed/shared/index',
            'usr/libexec/backboardd',
            'usr/libexec/runningboardd',
            'System/Library/PrivateFrameworks/FrontBoard.framework/FrontBoard',
            'System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore',
            'System/Library/Frameworks/SwiftUI.framework/SwiftUI',
            'Switch/pretranslated/System/Library/CoreServices/SpringBoard.app/SpringBoard',
            'Applications/Preferences.app/Preferences',
            'Switch/pretranslated/usr/libexec/cold_helper',
        ]
        self.assertEqual(hot, expected)
        all_files = [
            p.relative_to(self.root).as_posix()
            for p in linearize.plan_order(self.root, (), linearize.LinearizeConfig(hot_only=False))
        ]
        self.assertEqual(all_files[-1], 'mobile/Media/photo.jpg')

    def test_traces_precede_default_and_resolve_root_inodes_via_overlay_index(self):
        first = make_file(self.root, 'mobile/Library/Caches/first.db', b'1' * 4096)
        second = make_file(self.root, 'Switch/pretranslated/usr/libexec/tool', b'2' * 4096)
        user_hot = make_file(self.root, 'mobile/Library/Caches/user.db', b'3' * 4096)
        idx_path = self.root / pretranslate.OVERLAY_INDEX
        tree_dirs = sorted(
            os.lstat(d).st_ino
            for d in (
                self.root / pretranslate.OVERLAY,
                self.root / pretranslate.OVERLAY / 'usr',
                self.root / pretranslate.OVERLAY / 'usr/libexec',
            )
        )
        sys_ino = 90001
        idx_entries = [('/usr/libexec/tool', sys_ino, os.lstat(second).st_ino, b'\x11' * 20)]
        idx_path.write_bytes(overlay_index.encode(idx_entries, tree_dirs))

        boot_trace = make_trace(
            [
                linearize.PrefetchRun(os.lstat(first).st_ino, 4096, 0, 0, 0, 1, 5, linearize.VOL_DATA),
                linearize.PrefetchRun(sys_ino, 4096, 0, 0, 0, 1, 2, linearize.VOL_ROOT),
            ]
        )
        user_trace = make_trace(
            [
                linearize.PrefetchRun(os.lstat(user_hot).st_ino, 4096, 0, 0, 0, 1, 1, linearize.VOL_DATA),
                linearize.PrefetchRun(os.lstat(first).st_ino, 4096, 0, 0, 0, 1, 1, linearize.VOL_DATA),
            ]
        )
        ordered = [
            p.relative_to(self.root).as_posix()
            for p in linearize.plan_order(self.root, (boot_trace, user_trace), linearize.LinearizeConfig())
        ]
        self.assertEqual(
            ordered[:3],
            [
                'Switch/pretranslated/usr/libexec/tool',
                'mobile/Library/Caches/first.db',
                'mobile/Library/Caches/user.db',
            ],
        )

    def test_preboot_cryptex_ordering_uses_header_image_keys(self):
        app_cx = make_file(self.root, 'Switch-Staging/141-08824-244.dmg', b'A' * 4096)
        sys_cx = make_file(self.root, 'Switch-Staging/141-10410-227.dmg', b'S' * 4096)
        imgs = (
            linearize.ImageKey(4096, os.lstat(sys_cx).st_ino, 0, 0),
            linearize.ImageKey(4096, os.lstat(app_cx).st_ino, 0, 0),
        )
        trace = make_trace([linearize.PrefetchRun(1, 4096, 0, 0, 0, 1, 1, linearize.VOL_DATA)], images=imgs)
        ordered = [
            p.relative_to(self.root).as_posix()
            for p in linearize.plan_order(self.root, (trace,), linearize.LinearizeConfig())
        ]
        self.assertEqual(ordered, ['Switch-Staging/141-10410-227.dmg', 'Switch-Staging/141-08824-244.dmg'])

    def test_locality_metrics_and_sd_timing_model(self):
        timing = linearize.SdTimingModel(seek_ms=0.58, read_us_per_kib=5.5, au_bytes=32 << 20, merge_gap_bytes=32 << 10)
        frag_samples = [
            (
                [
                    linearize.Extent(0, (64 << 20) - 4096, 8192),  # crosses 64 MiB AU boundary
                    linearize.Extent(8192, 16 << 20, 8192),  # backward seek
                ],
                0.0,
            ),
            ([linearize.Extent(0, (16 << 20) + 16384, 8192)], 1000.0),  # 8 KiB forward gap (<= 32 KiB: no seek)
            ([linearize.Extent(0, 128 << 20, 8192)], 0.0),  # large forward jump (> 32 KiB: seek)
        ]
        metrics = linearize.compute_locality(frag_samples, timing)
        self.assertEqual(metrics.files_measured, 3)
        self.assertEqual(metrics.total_extents, 4)
        self.assertEqual(metrics.fragmented_files, 1)
        self.assertEqual(metrics.total_bytes, 32768)
        self.assertEqual(metrics.discontinuities, 2)
        self.assertEqual(metrics.backward_seeks, 1)
        self.assertEqual(metrics.au_crossings, 1)
        self.assertEqual(metrics.au_spans, 4)
        self.assertEqual(metrics.lba_span_bytes, (128 << 20) + 8192 - (16 << 20))
        self.assertAlmostEqual(metrics.estimated_seek_ms, 2 * 0.58)
        self.assertAlmostEqual(metrics.estimated_transfer_ms, 32.0 * 5.5 / 1000.0)
        self.assertAlmostEqual(metrics.estimated_inflate_ms, 1.0)


class LinearizeVolumeTest(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(tempfile.mkdtemp(prefix='linearize-vol-'))
        self.addCleanup(shutil.rmtree, self.root)

    def test_linearizes_in_fault_order_preserving_metadata_and_reducing_seeks(self):
        ops = FakeFsOps()
        f1 = make_file(self.root, 'Switch/overlay/usr/lib/liba.dylib', b'A' * 16384, mode=0o755)
        f2 = make_file(self.root, 'Switch/overlay/usr/lib/libb.dylib', b'B' * 16384, mode=0o640)
        f3 = make_file(self.root, 'mobile/Library/Preferences/com.apple.springboard.plist', b'C' * 8192, mode=0o600)
        os.utime(f1, ns=(1700000001_000_000_000, 1700000002_000_000_000))
        ino1, ino2, ino3 = os.lstat(f1).st_ino, os.lstat(f2).st_ino, os.lstat(f3).st_ino
        ops.xattrs_by_ino[ino1] = {'com.apple.FinderInfo': b'finder-meta'}
        ops.flags_by_ino[ino1] = UF_HIDDEN
        ops.extents_by_ino[ino3] = [linearize.Extent(0, 200 << 20, 4096), linearize.Extent(4096, 150 << 20, 4096)]
        ops.extents_by_ino[ino1] = [linearize.Extent(0, 90 << 20, 8192), linearize.Extent(8192, 120 << 20, 8192)]
        ops.extents_by_ino[ino2] = [linearize.Extent(0, 10 << 20, 16384)]

        trace = make_trace(
            [
                linearize.PrefetchRun(ino3, 8192, 0, 0, 0, 2, 1, linearize.VOL_DATA),
                linearize.PrefetchRun(ino1, 16384, 0, 0, 0, 4, 2, linearize.VOL_DATA),
                linearize.PrefetchRun(ino2, 16384, 0, 0, 0, 4, 3, linearize.VOL_DATA),
            ]
        )
        report = linearize.linearize_volume(self.root, traces=(trace,), ops=ops)
        self.assertFalse(report.read_only)
        self.assertEqual(report.files_linearized, 3)
        self.assertEqual(
            report.ordered_paths,
            (
                'mobile/Library/Preferences/com.apple.springboard.plist',
                'Switch/overlay/usr/lib/liba.dylib',
                'Switch/overlay/usr/lib/libb.dylib',
            ),
        )
        self.assertEqual(report.before.total_extents, 5)
        self.assertEqual(report.after.total_extents, 3)
        self.assertEqual(report.after.fragmented_files, 0)
        self.assertEqual(report.after.discontinuities, 0)
        self.assertEqual(report.after.backward_seeks, 0)
        self.assertGreater(report.extents_reduced, 0)
        self.assertGreater(report.lba_span_reduced_bytes, 0)
        self.assertGreater(report.seek_time_saved_ms, 0.0)
        self.assertIn('est. saved', report.format_summary())

        self.assertEqual(f1.read_bytes(), b'A' * 16384)
        self.assertEqual(os.lstat(f1).st_mode & 0o7777, 0o755)
        self.assertEqual(os.lstat(f1).st_mtime_ns, 1700000002_000_000_000)
        self.assertEqual(ops.xattrs_by_ino[os.lstat(f1).st_ino], {'com.apple.FinderInfo': b'finder-meta'})
        self.assertEqual(ops.flags_by_ino[os.lstat(f1).st_ino], UF_HIDDEN)
        self.assertEqual(list(self.root.rglob(f'*{linearize.TMP_SUFFIX}')), [])

        phys_order = [ops.file_extents(p, p.stat().st_size)[0].phys_offset for p in (f3, f1, f2)]
        self.assertEqual(phys_order, sorted(phys_order))

    def test_selective_decmpfs_inflates_small_zlib_and_keeps_large_and_lzfse(self):
        ops = FakeFsOps()
        small_z4 = make_file(self.root, 'Switch/overlay/usr/lib/small.plist', b'S' * 16384)
        large_z4 = make_file(self.root, 'Switch/overlay/usr/lib/large.dat', b'L' * (300 << 10))
        small_lzfse = make_file(self.root, 'Switch/overlay/usr/lib/fast.dylib', b'F' * 16384)
        for path, cmp_type, on_disk in (
            (small_z4, lfs.CMP_TYPE_ZLIB_RSRC, 4096),
            (large_z4, lfs.CMP_TYPE_ZLIB_RSRC, 64 << 10),
            (small_lzfse, lfs.CMP_TYPE_LZFSE_XATTR, 4096),
        ):
            ino = os.lstat(path).st_ino
            ops.flags_by_ino[ino] = lfs.UF_COMPRESSED
            ops.disk_bytes_by_ino[ino] = on_disk
            ops.decmpfs_by_ino[ino] = linearize.DecmpfsHeader(lfs.DECMPFS_MAGIC, cmp_type, path.stat().st_size)
            ops.xattrs_by_ino[ino] = {
                'user.keep': b'yes',
                lfs.DECMPFS_XATTR: b'hdr',
                lfs.RESOURCE_FORK_XATTR: b'rsrc',
            }
        large_ino, lzfse_ino = os.lstat(large_z4).st_ino, os.lstat(small_lzfse).st_ino

        report = linearize.linearize_volume(self.root, ops=ops)
        self.assertEqual(report.files_linearized, 1)
        self.assertEqual(report.files_decompressed, 1)
        self.assertEqual(report.decompressed_bytes_added, 16384 - 4096)
        self.assertEqual(report.skipped_compressed, 2)
        self.assertEqual(os.lstat(large_z4).st_ino, large_ino)
        self.assertEqual(os.lstat(small_lzfse).st_ino, lzfse_ino)
        new_small_ino = os.lstat(small_z4).st_ino
        self.assertEqual(ops.flags_by_ino.get(new_small_ino, 0) & lfs.UF_COMPRESSED, 0)
        self.assertEqual(ops.xattrs_by_ino[new_small_ino], {'user.keep': b'yes'})
        self.assertLess(report.after.estimated_inflate_ms, report.before.estimated_inflate_ms)

    def test_preserves_hardlinks_symlinks_clones_and_protected_flags(self):
        ops = FakeFsOps()
        hl_a = make_file(self.root, 'Switch/overlay/usr/lib/hl_a', b'H' * 4096)
        hl_b = self.root / 'Switch/overlay/usr/lib/hl_b'
        os.link(hl_a, hl_b)
        sym = self.root / 'Switch/overlay/usr/lib/sym'
        sym.symlink_to('hl_a')
        cloned = make_file(self.root, 'Switch/overlay/usr/lib/clone', b'C' * 4096)
        immut = make_file(self.root, 'Switch/overlay/usr/lib/immut', b'I' * 4096)
        dataless = make_file(self.root, 'Switch/overlay/usr/lib/dataless', b'D' * 4096)

        hl_ino = os.lstat(hl_a).st_ino
        clone_ino, immut_ino, dataless_ino = os.lstat(cloned).st_ino, os.lstat(immut).st_ino, os.lstat(dataless).st_ino
        ops.clone_inos.add(clone_ino)
        ops.flags_by_ino[immut_ino] = lfs.SF_IMMUTABLE
        ops.flags_by_ino[dataless_ino] = lfs.SF_DATALESS

        report = linearize.linearize_volume(self.root, ops=ops)
        self.assertEqual(report.files_linearized, 0)
        self.assertEqual(report.skipped_hardlinks, 2)
        self.assertEqual(report.skipped_clones, 1)
        self.assertEqual(report.skipped_flags, 2)
        self.assertTrue(sym.is_symlink())
        self.assertEqual(os.lstat(hl_a).st_ino, hl_ino)
        self.assertEqual(os.lstat(hl_b).st_ino, hl_ino)
        self.assertEqual(os.lstat(cloned).st_ino, clone_ino)
        self.assertEqual(os.lstat(immut).st_ino, immut_ino)
        self.assertEqual(os.lstat(dataless).st_ino, dataless_ino)

    def test_skips_read_only_and_sealed_volumes_safely(self):
        target = make_file(self.root, 'Switch/overlay/usr/lib/libx.dylib', b'X' * 4096)
        orig_ino = os.lstat(target).st_ino
        for ops in (FakeFsOps(read_only=True), FakeFsOps(sealed=True)):
            report = linearize.linearize_volume(self.root, ops=ops)
            self.assertTrue(report.read_only)
            self.assertEqual(report.files_linearized, 0)
            self.assertEqual(os.lstat(target).st_ino, orig_ino)
            self.assertIn('skipped', report.format_summary())

    def test_updates_overlay_index_and_respects_immutable_index(self):
        ops = FakeFsOps()
        binary = make_file(self.root, 'Switch/pretranslated/sbin/launchd', b'L' * 8192, mode=0o755)
        old_ino = os.lstat(binary).st_ino
        tree = self.root / pretranslate.OVERLAY
        dirs = sorted(os.lstat(d).st_ino for d in (tree, tree / 'sbin'))
        idx_path = self.root / pretranslate.OVERLAY_INDEX
        cdhash = b'\xaa' * 20
        initial = [('/sbin/launchd', 500, old_ino, cdhash), ('/sbin/launchd_alt', 500, old_ino, cdhash)]
        idx_path.write_bytes(overlay_index.encode(initial, dirs))

        report = linearize.linearize_volume(self.root, ops=ops)
        new_ino = os.lstat(binary).st_ino
        self.assertNotEqual(new_ino, old_ino)
        self.assertEqual(report.index_entries_updated, 2)
        entries, out_dirs = overlay_index.decode(idx_path.read_bytes())
        self.assertEqual(out_dirs, dirs)
        expected = [('/sbin/launchd', 500, new_ino, cdhash), ('/sbin/launchd_alt', 500, new_ino, cdhash)]
        self.assertEqual(entries, expected)

        ops.flags_by_ino[os.lstat(idx_path).st_ino] = lfs.SF_IMMUTABLE
        pinned_report = linearize.linearize_volume(self.root, ops=ops)
        self.assertEqual(os.lstat(binary).st_ino, new_ino)
        self.assertEqual(pinned_report.files_linearized, 0)
        self.assertEqual(pinned_report.skipped_flags, 2)

    def test_preferred_paths_and_already_contiguous_skip(self):
        ops = FakeFsOps()
        sys_cx = make_file(self.root, 'Switch-Staging/141-10410-227.dmg', b'S' * 8192)
        app_cx = make_file(self.root, 'Switch-Staging/141-08824-244.dmg', b'A' * 8192)
        sys_ino, app_ino = os.lstat(sys_cx).st_ino, os.lstat(app_cx).st_ino
        ops.extents_by_ino[sys_ino] = [linearize.Extent(0, 1 << 20, 8192)]
        ops.extents_by_ino[app_ino] = [linearize.Extent(0, (1 << 20) + 12288, 8192)]
        cfg = linearize.LinearizeConfig(
            volume=linearize.VOL_SYSTEM_CRYPTEX,
            decompress_zlib=False,
            preferred_paths=('Switch-Staging/141-10410-227.dmg', 'Switch-Staging/141-08824-244.dmg'),
        )
        report = linearize.linearize_volume(self.root, config=cfg, ops=ops)
        self.assertEqual(report.ordered_paths, ('Switch-Staging/141-10410-227.dmg', 'Switch-Staging/141-08824-244.dmg'))
        self.assertEqual(report.skipped_reason, 'already contiguous in order')
        self.assertEqual(report.files_linearized, 0)
        self.assertEqual(os.lstat(sys_cx).st_ino, sys_ino)
        self.assertEqual(os.lstat(app_cx).st_ino, app_ino)

    def test_dry_run_and_cli_entry_point(self):
        ops = FakeFsOps()
        target = make_file(self.root, 'Switch/overlay/usr/lib/dry.dylib', b'Z' * 4096)
        orig_ino = os.lstat(target).st_ino
        report = linearize.linearize_volume(self.root, config=linearize.LinearizeConfig(dry_run=True), ops=ops)
        self.assertEqual(report.files_linearized, 1)
        self.assertEqual(os.lstat(target).st_ino, orig_ino)
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = linearize.main([str(self.root), '--dry-run'])
        self.assertEqual(rc, 0)
        self.assertIn('linearize:', buf.getvalue())


if __name__ == '__main__':
    unittest.main()
