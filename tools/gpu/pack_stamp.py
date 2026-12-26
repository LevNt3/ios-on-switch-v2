#!/usr/bin/env python3
"""Stamp a linked pack.bin with the tools' stack key via APFS clonefile + 8-byte in-place patch."""

import argparse
import importlib.util
import json
import shutil
import struct
import sys
from pathlib import Path

from tools.gpu import clone

_PACK_DIR = Path(importlib.util.find_spec('drivers.TegraGM20BMetal.pack.packfile').origin).parent
sys.path.insert(0, str(_PACK_DIR))
import packfile  # noqa: E402


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pack', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()

    stack = json.loads(args.manifest.read_text())['stack']
    out = args.out
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    target = out / 'pack.bin'
    clone.clone_file(args.pack, target)
    target.chmod(0o644)
    with open(target, 'r+b') as f:
        f.seek(8 + 16 + 8 * 2 * packfile.SECTIONS)
        f.write(struct.pack('<Q', int(stack, 16)))
    print(f'raw pack: stack {stack}')


if __name__ == '__main__':
    main()
