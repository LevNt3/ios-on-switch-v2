#!/usr/bin/env python3
"""Split a pack corpus into semantic library unit corpora in-process (drivers/TegraGM20BMetal/pack/make_pack.py)."""

import argparse
import importlib.util
import os
import shutil
import sys
import tempfile
from pathlib import Path

from tools.gpu.shaders import units

_PACK_DIR = Path(importlib.util.find_spec('drivers.TegraGM20BMetal.pack.make_pack').origin).parent
sys.path.insert(0, str(_PACK_DIR))
import make_pack  # noqa: E402


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qc', type=Path, required=True)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--domains', type=Path, required=True)
    parser.add_argument('--ca-names', type=Path)
    parser.add_argument('--ca-preferences', type=Path)
    parser.add_argument('--embedded-data-dir', type=Path, action='append', default=[])
    parser.add_argument('--out', type=Path, nargs='+', required=True)
    args = parser.parse_args()

    spec = units.DomainSpec.from_json(args.domains)
    embedded_shas = frozenset(
        p.stem for d in args.embedded_data_dir if d.is_dir() for p in d.glob('*.metallib') if len(p.stem) == 64
    )
    names = args.ca_names.read_text().split() if args.ca_names else []
    preferences = args.ca_preferences.resolve() if args.ca_preferences else make_pack.STAGER
    with tempfile.TemporaryDirectory(prefix='_pack_split_', dir=Path.cwd()) as tmp:
        work = Path(tmp) / 'work'
        work.mkdir(parents=True)
        groups = make_pack.ca_corpus_groups(args.qc.resolve(), args.corpus.resolve(), work, names, preferences)

        def route(group: str, line: str) -> str:
            override: str | None = None if group == 'other' else group
            if override is None:
                base = units.line_domain(line, spec, embedded_shas=embedded_shas)
                if base == 'quartzcore':
                    override = 'quartzcore_hot'
                elif base == 'renderbox':
                    override = 'renderbox_hot'
            return units.route_line(
                line,
                spec,
                units.pack_subkey(line),
                embedded_shas=embedded_shas,
                domain_override=override,
            )

        made = make_pack.split_unit_groups(groups, work, spec.unit_names, route)
        if len(made) != len(args.out):
            sys.exit(f'the generator made {len(made)} units, the build declares {len(args.out)}')
        for bucket, out in zip(made, args.out, strict=True):
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(bucket / 'corpus.log', out)


if __name__ == '__main__':
    os.environ.setdefault('ZERO_AR_DATE', '1')
    main()
