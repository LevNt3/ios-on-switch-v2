"""Unit tests for //tools/cache:gc."""

import base64
import os
import tempfile
import unittest
from pathlib import Path

from tools.cache import gc


class GcTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.ws = self.root / 'ws'
        self.ws.mkdir()
        self.repo_cache = self.root / 'repo_cache'
        self.user_root = self.root / 'bazel_user_root'
        self.user_root.mkdir()

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_prunes_orphaned_output_bases_and_unreferenced_cache_entries(self) -> None:
        live_ws = self.root / 'live_ws'
        live_ws.mkdir()
        dead_ws = self.root / 'dead_ws'

        live_ob = self.user_root / ('a' * 32)
        (live_ob / 'external').mkdir(parents=True)
        (live_ob / 'DO_NOT_BUILD_HERE').write_text(str(live_ws) + '\n')

        dead_ob = self.user_root / ('b' * 32)
        dead_ob.mkdir()
        (dead_ob / 'DO_NOT_BUILD_HERE').write_text(str(dead_ws) + '\n')
        (dead_ob / 'blob.bin').write_bytes(b'x' * 1024)

        active_content = self.repo_cache / 'contents' / ('1' * 64) / 'uuid-active'
        active_content.mkdir(parents=True)
        (active_content / 'tool').write_bytes(b'1' * 512)
        (live_ob / 'external' / '+repo').symlink_to(active_content)

        stale_content = self.repo_cache / 'contents' / ('2' * 64) / 'uuid-stale'
        stale_content.mkdir(parents=True)
        (stale_content / 'old').write_bytes(b'2' * 2048)

        live_sha = 'c' * 64
        sri_sha = 'a1' * 32
        dead_sha = 'd' * 64
        sri_b64 = base64.b64encode(bytes.fromhex(sri_sha)).decode()
        (self.ws / 'MODULE.bazel').write_text(f'sha256 = "{live_sha}"\n')
        (self.ws / 'MODULE.bazel.lock').write_text(f'{{"integrity": "sha256-{sri_b64}"}}\n')

        for sha, payload in ((live_sha, b'L' * 400), (sri_sha, b'S' * 400), (dead_sha, b'D' * 800)):
            d = self.repo_cache / 'content_addressable' / 'sha256' / sha
            d.mkdir(parents=True)
            (d / 'file').write_bytes(payload)

        now = 10_000_000.0
        old = now - 20 * 86400
        for p in (
            stale_content,
            stale_content / 'old',
            self.repo_cache / 'content_addressable' / 'sha256' / dead_sha / 'file',
        ):
            os.utime(p, (old, old))

        plan = gc.build_plan(
            self.ws,
            self.repo_cache,
            self.user_root,
            min_age_hours=24.0,
            cas_min_age_days=14.0,
            prune_ipsw_raw=False,
            stop_idle_servers=False,
            now=now,
        )
        cats = {(c.category, c.path) for c in plan.candidates}
        self.assertIn(('orphaned_output_base', dead_ob), cats)
        self.assertIn(('stale_repo_contents', stale_content.parent), cats)
        self.assertIn(('unreferenced_download', self.repo_cache / 'content_addressable' / 'sha256' / dead_sha), cats)
        self.assertNotIn(('stale_repo_contents', active_content.parent), cats)
        self.assertNotIn(('unreferenced_download', self.repo_cache / 'content_addressable' / 'sha256' / live_sha), cats)
        self.assertNotIn(('unreferenced_download', self.repo_cache / 'content_addressable' / 'sha256' / sri_sha), cats)
        self.assertNotIn(('orphaned_output_base', live_ob), cats)

        gc.apply_plan(plan)
        self.assertFalse(dead_ob.exists())
        self.assertFalse(stale_content.parent.exists())
        self.assertFalse((self.repo_cache / 'content_addressable' / 'sha256' / dead_sha).exists())
        self.assertTrue(live_ob.exists())
        self.assertTrue(active_content.exists())
        self.assertTrue((self.repo_cache / 'content_addressable' / 'sha256' / live_sha).exists())
        self.assertTrue((self.repo_cache / 'content_addressable' / 'sha256' / sri_sha).exists())

    def test_respects_min_age_for_recent_unreferenced_blobs(self) -> None:
        dead_sha = 'e' * 64
        d = self.repo_cache / 'content_addressable' / 'sha256' / dead_sha
        d.mkdir(parents=True)
        f = d / 'file'
        f.write_bytes(b'recent')
        now = f.stat().st_mtime + 60.0

        plan = gc.build_plan(
            self.ws,
            self.repo_cache,
            self.user_root,
            min_age_hours=24.0,
            cas_min_age_days=14.0,
            prune_ipsw_raw=False,
            stop_idle_servers=False,
            now=now,
        )
        self.assertEqual(plan.candidates, [])


if __name__ == '__main__':
    unittest.main()
