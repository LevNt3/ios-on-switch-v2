#!/usr/bin/env python3
"""Mount one decrypted IPSW member read-only and extract its Mach-Os and dyld caches into deterministic shards."""

import argparse
import json
import os
import sys
from pathlib import Path

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(os.path.abspath(__file__)).parents[2]))

from translate.arm64e.pretranslate import extract_volume

from tools.install import disks, host, translate_log


def _volume(attachment: disks.Attachment, volume_uuid: str | None) -> str:
    if volume_uuid is None:
        if len(attachment.volumes) != 1:
            raise host.HostError(f'expected one APFS volume, got {attachment.volumes}')
        return attachment.volumes[0]
    for volume in attachment.volumes:
        if (host.disk_info(volume) or {}).get('VolumeUUID', '').upper() == volume_uuid.upper():
            return volume
    raise host.HostError(f'no volume {volume_uuid} among {attachment.volumes}')


def make_extract(args: argparse.Namespace, log: host.Log) -> None:
    volume_uuid = args.volume_uuid
    if args.role == 'os' and not volume_uuid:
        if not args.pins:
            raise host.HostError('os extract requires --volume-uuid or --pins')
        volume_uuid = json.loads(Path(args.pins).read_text())['volumes']['os_volume_uuid']
    with (
        disks.attached(Path(args.image), log, writable=False) as image,
        disks.mounted(_volume(image, volume_uuid), log, owners=False, read_only=True) as root,
    ):
        if not any(root.iterdir()):
            raise host.HostError(f'{args.role}: the volume mounted at {root} is empty')
        count = extract_volume.extract_volume(
            role=args.role,
            volume=root,
            macho_shards=extract_volume.parse_shards(args.macho_shard),
            macho_index=Path(args.macho_index),
            dsc=extract_volume.DscOutputs(
                dk_out=Path(args.dk_out) if args.dk_out else None,
                dsc_shards=extract_volume.parse_shards(args.dsc_shard),
                main_dsc_index=Path(args.main_dsc_index) if args.main_dsc_index else None,
            ),
        )
    log(f'{args.role}: {count} Mach-Os extracted')


def add_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument('--role', required=True, choices=('os', 'app_cryptex', 'system_cryptex'))
    parser.add_argument('--image', required=True)
    parser.add_argument('--volume-uuid', help='System volume UUID (os role)')
    parser.add_argument('--pins', help="optional IPSW pins JSON (fallback for os role's System volume UUID)")
    parser.add_argument('--macho-shard', action='append', required=True)
    parser.add_argument('--macho-index', required=True)
    parser.add_argument('--dk-out')
    parser.add_argument('--dsc-shard', action='append', default=[])
    parser.add_argument('--main-dsc-index')


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_arguments(parser)
    args = parser.parse_args(argv)

    def _run(log: host.Log) -> None:
        with disks.interrupts():
            make_extract(args, log)

    return translate_log.run_logged(_run)


if __name__ == '__main__':
    sys.exit(main())
