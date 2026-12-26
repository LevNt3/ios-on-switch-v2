#!/usr/bin/env python3
"""Copy a pretranslated delta's pinned carried updates into the boot package's updates directory."""

import argparse
import json
import os
import sys
from pathlib import Path

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(os.path.abspath(__file__)).parents[2]))

from tools.install import host, pretranslate, translate_log


def make_updates(args: argparse.Namespace, log: host.Log) -> None:
    pinned = json.loads(Path(args.pinned).read_text())
    manifest = Path(args.manifest) if args.manifest else None
    pretranslate.carried_updates(Path(args.delta), args.role, pinned, Path(args.out), manifest=manifest)
    log(f'{args.role}: {len(pinned)} updates carried')


def add_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument('--delta', required=True)
    parser.add_argument('--role', required=True, choices=('os',))
    parser.add_argument('--pinned', required=True, help='ipsw/pretranslated/<kind>/<role>.updates.json')
    parser.add_argument('--manifest', help='optional manifest path (default: <delta>/<role>.manifest.json)')
    parser.add_argument('--out', required=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_arguments(parser)
    args = parser.parse_args(argv)
    return translate_log.run_logged(lambda log: make_updates(args, log))


if __name__ == '__main__':
    sys.exit(main())
