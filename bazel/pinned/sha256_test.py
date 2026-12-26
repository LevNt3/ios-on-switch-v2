"""Verify every checked-in pinned file matches bazel/pinned/SHA256SUMS and no file goes unlisted."""

import hashlib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def parse_sums(path: Path) -> list[tuple[str, str]]:
    pins: list[tuple[str, str]] = []
    for raw in path.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        digest, sep, name = line.partition('  ')
        if not sep or len(digest) != 64 or not name:
            raise ValueError(f'not a shasum -a 256 line: {raw!r}')
        pins.append((digest, name))
    return pins


class PinnedSha256Test(unittest.TestCase):
    def test_all_pinned_files_match_sha256sums_and_none_unlisted(self) -> None:
        pins = parse_sums(ROOT / 'SHA256SUMS')
        self.assertTrue(pins, 'SHA256SUMS must not be empty')
        listed = {name for _, name in pins}
        for digest, name in pins:
            path = ROOT / name
            self.assertTrue(path.is_file(), f'missing pinned file: {name}')
            with path.open('rb') as f:
                actual = hashlib.file_digest(f, 'sha256').hexdigest()
            self.assertEqual(actual, digest, f'sha256 mismatch for {name}')
        dirs = sorted({name.split('/')[0] for name in listed})
        unlisted = sorted(
            str(p.relative_to(ROOT))
            for d in dirs
            for p in (ROOT / d).rglob('*')
            if p.is_file() and p.name != '.DS_Store' and str(p.relative_to(ROOT)) not in listed
        )
        self.assertEqual(unlisted, [], f'SHA256SUMS lists no sha256 for {unlisted}')


if __name__ == '__main__':
    unittest.main()
