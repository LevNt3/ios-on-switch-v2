#!/usr/bin/env python3
"""Rebuild and seal a translated cryptex image from its pretranslated delta and write its sha256 sidecar."""

import argparse
import json
import os
import sys
import uuid
from pathlib import Path

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(os.path.abspath(__file__)).parents[2]))

from tools.common import hashing
from tools.install import cryptex, delta, disks, host, translate_log


def make_cryptex(args: argparse.Namespace, log: host.Log) -> None:
    entries = delta.load(Path(args.delta) / f'{args.role}.manifest.json')
    out = Path(args.out)
    disks.sweep(out.parent, log)
    raw_uuid = args.volume_uuid
    if not raw_uuid:
        if not args.pins:
            raise host.HostError('cryptex requires --volume-uuid or --pins')
        raw_uuid = json.loads(Path(args.pins).read_text())['volumes'][args.role + '_uuid']
    volume_uuid = uuid.UUID(raw_uuid)
    cryptex.rebuild(cryptex.Job(args.image, entries, out, args.apfs_tool, args.role, volume_uuid), log)
    Path(args.sha256).write_text(hashing.sha256_file(out) + '\n')


def add_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument('--image', required=True)
    parser.add_argument('--delta', required=True)
    parser.add_argument('--role', required=True, choices=('app_cryptex', 'system_cryptex'))
    parser.add_argument('--volume-uuid', help='cryptex volume UUID (avoids depending on full ipsw.json)')
    parser.add_argument('--pins', help="optional IPSW pins JSON (fallback for cryptex's volume UUID)")
    parser.add_argument('--apfs-tool', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--sha256', required=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_arguments(parser)
    args = parser.parse_args(argv)

    def _run(log: host.Log) -> None:
        with disks.interrupts():
            make_cryptex(args, log)

    return translate_log.run_logged(_run)


if __name__ == '__main__':
    sys.exit(main())
