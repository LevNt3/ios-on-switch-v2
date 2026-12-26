#!/usr/bin/env python3
"""Link probed pack buckets into pack.bin and its reports in-process (directlink.py)."""

import argparse
import importlib.util
import os
import shutil
import sys
from pathlib import Path

_PACK_DIR = Path(importlib.util.find_spec('drivers.TegraGM20BMetal.pack.directlink').origin).parent
sys.path.insert(0, str(_PACK_DIR))
import directlink  # noqa: E402


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--pack-out', type=Path)
    parser.add_argument('--corpus-report', type=Path)
    parser.add_argument('--archives', type=Path)
    parser.add_argument('buckets', nargs='+')
    args = parser.parse_args()

    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    inventory = args.archives.read_text() if args.archives else ''
    report, phases = directlink.link_buckets(str(out), [str(Path(b).resolve()) for b in args.buckets], inventory)
    if args.pack_out:
        pack_out = args.pack_out.resolve()
        pack_out.parent.mkdir(parents=True, exist_ok=True)
        pack_out.unlink(missing_ok=True)
        try:
            os.link(out / 'pack.bin', pack_out)
        except OSError:
            shutil.copyfile(out / 'pack.bin', pack_out)
    if args.corpus_report:
        corpus = args.corpus_report.read_text()
        report_lines = [*report, *corpus.splitlines()]
        with open(out / 'report.txt', 'a') as f:
            f.write(corpus)
    else:
        report_lines = report
    skipped = [line for line in report_lines if line.startswith('  skipped')]
    print('\n'.join(line for line in report_lines if not line.startswith('  skipped')))
    print(f'{len(skipped)} states left out, each named in report.txt')
    print('link seconds: ' + ', '.join(f'{name} {s:.1f}' for name, s in phases.items()))


if __name__ == '__main__':
    main()
