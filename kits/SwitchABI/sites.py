"""A kind's declared instruction sites in Apple's kexts (kinds/<kind>/sites/<bundle>.json), checked and applied.

A table names one kext of one IPSW kind and its sites: the address, the word Apple's kexts have there, the word the
prelink writes instead and why. Every original word is checked before anything is written, so a kernelcache other
than the one the table was read from fails the build at the first site that differs, by name. A table for another
kind is refused.
"""

import json
from collections.abc import Callable, Iterable
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class Site:
    bundle: str
    at: int
    original: int
    replacement: int | None
    why: str
    branch_to: str | None = None


def encode_branch(pc: int, target: int) -> int:
    """Encode an unconditional ARM64 B instruction from pc to target."""
    diff = target - pc
    if diff & 3 or not -(1 << 27) <= diff < (1 << 27):
        raise SystemExit(f'branch from {pc:#x} to {target:#x} out of +/-128 MiB B range ({diff:#x})')
    return 0x14000000 | ((diff >> 2) & 0x3FFFFFF)


def load(path: str | Path, kind: str) -> list[Site]:
    table = json.loads(Path(path).read_text())
    if table['kind'] != kind:
        raise SystemExit(f'{path}: sites for {table["kind"]}, not {kind}')
    out = []
    for s in table['sites']:
        has_to, has_branch = 'to' in s, 'branch_to' in s
        if has_to == has_branch:
            raise SystemExit(f'{path} {s["at"]}: site must set exactly one of "to" or "branch_to"')
        replacement = int(s['to'], 16) if has_to else None
        branch_to = s['branch_to'] if has_branch else None
        if branch_to is not None and (not isinstance(branch_to, str) or not branch_to.startswith('_')):
            raise SystemExit(f'{path} {s["at"]}: invalid branch_to symbol {branch_to!r}')
        out.append(Site(table['bundle'], int(s['at'], 16), int(s['from'], 16), replacement, s['why'], branch_to))
    return out


def load_all(paths: Iterable[str | Path], kind: str) -> list[Site]:
    sites = [site for path in paths for site in load(path, kind)]
    seen = set()
    for site in sites:
        if site.at in seen:
            raise SystemExit(f'{site.at:#x}: declared twice')
        seen.add(site.at)
    return sites


def apply(sites: list[Site], read: Callable[[int], int], write: Callable[[int, int], None]) -> None:
    """Check every site's original word, then write every replacement."""
    for site in sites:
        if site.replacement is None:
            raise SystemExit(f'{site.bundle} {site.at:#x}: branch_to site cannot be applied as a static word')
        found = read(site.at)
        if found != site.original:
            raise SystemExit(
                f'{site.bundle} {site.at:#x}: {found:08x} where the table has {site.original:08x} ({site.why})'
            )
    for site in sites:
        write(site.at, site.replacement)


def record(sites: list[Site], slide: int) -> list[dict[str, str]]:
    """Describe the sites written, for the prelink report: Apple's address and the prelinked kernel's."""
    out = []
    for site in sites:
        row = {
            'bundle': site.bundle,
            'at': f'{site.at:#x}',
            'va': f'{(site.at + slide) & ((1 << 64) - 1):#x}',
            'from': f'{site.original:08x}',
        }
        if site.branch_to is not None:
            row['branch_to'] = site.branch_to
        else:
            row['to'] = f'{site.replacement:08x}'
        out.append(row)
    return out
