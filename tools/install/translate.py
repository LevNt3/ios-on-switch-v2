#!/usr/bin/env python3
"""iOS 27's translated parts, made by Bazel actions as the user (install/translated.bzl).

Subcommands live in lean per-stage binaries (translate_extract, translate_updates, translate_cryptex) so
unrelated APFS/cryptex edits never invalidate the 7.7 GB volume extraction cache; this CLI dispatches all three.
"""

import argparse
import os
import sys
from pathlib import Path

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(os.path.abspath(__file__)).parents[2]))

from tools.install import disks, host, translate_cryptex, translate_extract, translate_log, translate_updates


def arguments(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    translate_extract.add_arguments(commands.add_parser('extract'))
    translate_cryptex.add_arguments(commands.add_parser('cryptex'))
    translate_updates.add_arguments(commands.add_parser('updates'))
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = arguments(argv)
    dispatch = {
        'extract': translate_extract.make_extract,
        'cryptex': translate_cryptex.make_cryptex,
        'updates': translate_updates.make_updates,
    }

    def _run(log: host.Log) -> None:
        with disks.interrupts():
            dispatch[args.command](args, log)

    return translate_log.run_logged(_run)


if __name__ == '__main__':
    sys.exit(main())
