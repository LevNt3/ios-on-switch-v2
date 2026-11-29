"""Write SwitchSeedPack directories matching kits/SwitchSeedPack/SwitchSeedPackWriter.h."""

import argparse
import os
import struct
from pathlib import Path

MAGIC = b'SWSEEDPK'
VERSION = 1
MIN_NAME_BYTES = 4
MAX_NAME_BYTES = 64
MAX_PREFIX_BITS = 24
IDENTITY_BYTES = 32
PAGE_BYTES = 16384
BUCKET_BYTES = 12 << 20
TIERS = 2
ALIGNMENT = 8
ENTRIES_PER_RUN = 4


def _alignment_of(length: int) -> int:
    return PAGE_BYTES if length and length % PAGE_BYTES == 0 else ALIGNMENT


def _prefix_bits(entry_count: int) -> int:
    bits = 0
    while bits < MAX_PREFIX_BITS and (1 << bits) <= entry_count // ENTRIES_PER_RUN:
        bits += 1
    return bits


def _be32(name: bytes) -> int:
    return int.from_bytes(name[:4], 'big')


def _replace_file(path: Path, data: bytes) -> None:
    tmp = path.with_name(path.name + '.tmp')
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_CLOEXEC, 0o644)
    try:
        os.fchmod(fd, 0o644)
        view = memoryview(data)
        written = 0
        while written < len(view):
            written += os.write(fd, view[written:])
    except BaseException:
        os.close(fd)
        tmp.unlink(missing_ok=True)
        raise
    os.close(fd)
    os.replace(tmp, path)


def write_seed_pack(
    directory: Path,
    name_bytes: int,
    identity: bytes,
    entries: list[tuple[int, bytes, Path]],
    bucket_bytes: int = BUCKET_BYTES,
) -> None:
    """Write `<directory>/index` and `<directory>/packs/<NNN>` for `(tier, name_bytes, path)` entries."""
    if not bucket_bytes:
        raise ValueError('no bucket size')
    if len(identity) != IDENTITY_BYTES:
        raise ValueError(f'bad identity length: {len(identity)}')
    if name_bytes < MIN_NAME_BYTES or name_bytes > MAX_NAME_BYTES:
        raise ValueError(f'bad name_bytes: {name_bytes}')

    sorted_entries = sorted(entries, key=lambda item: item[1])
    lengths: list[int] = []
    tier_bytes = [0] * TIERS
    prev_name: bytes | None = None

    for tier, name, src in sorted_entries:
        if len(name) != name_bytes or not 0 <= tier < TIERS or name == prev_name:
            raise ValueError('a misnamed, duplicate or untiered entry')
        prev_name = name
        if not src.is_file():
            raise ValueError(f'unreadable: {src}')
        size = src.stat().st_size
        if size > 0xFFFFFFFF:
            raise ValueError(f'an entry past 4 GiB: {src}')
        lengths.append(size)
        tier_bytes[tier] += ((size + _alignment_of(size) - 1) // ALIGNMENT) * ALIGNMENT

    tier_packs = [0] * TIERS
    tier_first = [0] * TIERS
    packs = 0
    for tier in range(TIERS):
        tier_packs[tier] = (tier_bytes[tier] + bucket_bytes - 1) // bucket_bytes
        tier_first[tier] = packs
        packs += tier_packs[tier]

    members: list[list[int]] = [[] for _ in range(packs)]
    placed_pack = [0] * len(sorted_entries)
    placed_offset = [0] * len(sorted_entries)
    for i, (tier, name, _) in enumerate(sorted_entries):
        pack = tier_first[tier] + ((_be32(name) * tier_packs[tier]) >> 32)
        placed_pack[i] = pack
        members[pack].append(i)

    directory.mkdir(parents=True, exist_ok=True)
    packs_dir = directory / 'packs'
    packs_dir.mkdir(exist_ok=True)
    os.chmod(directory, 0o755)
    os.chmod(packs_dir, 0o755)

    bits = _prefix_bits(len(sorted_entries))
    index = bytearray(MAGIC)
    index += struct.pack('<6I', VERSION, name_bytes, len(sorted_entries), packs, tier_packs[0], bits)
    index += identity

    for number in range(packs):
        pack_buf = bytearray()
        for i in members[number]:
            data = sorted_entries[i][2].read_bytes()
            if len(data) != lengths[i]:
                raise ValueError(f'unreadable: {sorted_entries[i][2]}')
            align = _alignment_of(len(data))
            pad = (-len(pack_buf)) % align
            if pad:
                pack_buf += b'\x00' * pad
            if len(pack_buf) + len(data) > 0xFFFFFFFF:
                raise ValueError('a pack past 4 GiB')
            placed_offset[i] = len(pack_buf)
            pack_buf += data
            tail_pad = (-len(pack_buf)) % ALIGNMENT
            if tail_pad:
                pack_buf += b'\x00' * tail_pad
        _replace_file(packs_dir / f'{number:03d}', pack_buf)
        index += struct.pack('<Q', len(pack_buf))

    stale = packs
    while True:
        candidate = packs_dir / f'{stale:03d}'
        if not candidate.exists() and not candidate.is_symlink():
            break
        candidate.unlink()
        stale += 1

    at = 0
    entry_count = len(sorted_entries)
    run_limit = 1 << bits
    for run in range(run_limit + 1):
        while bits and at < entry_count and (_be32(sorted_entries[at][1]) >> (32 - bits)) < run:
            at += 1
        index += struct.pack('<I', entry_count if run == run_limit else (at if bits else 0))

    for i, (_, name, _) in enumerate(sorted_entries):
        index += name
        index += struct.pack('<3I', placed_pack[i], placed_offset[i], lengths[i])

    _replace_file(directory / 'index', index)


def write_from_listing(directory: Path, name_bytes: int, identity_hex: str, listing: Path) -> None:
    """Parse `<tier>\\t<name_hex>\\t<path>` lines and write the packed seed."""
    identity = bytes.fromhex(identity_hex)
    if len(identity) != IDENTITY_BYTES or len(identity_hex) != IDENTITY_BYTES * 2:
        raise ValueError('seedpack: bad identity length')
    entries: list[tuple[int, bytes, Path]] = []
    for line in listing.read_text().splitlines():
        parts = line.split('\t')
        if len(parts) != 3 or parts[0] not in ('0', '1'):
            raise ValueError(f'seedpack: bad line: {line}')
        entries.append((int(parts[0]), bytes.fromhex(parts[1]), Path(parts[2])))
    write_seed_pack(directory, name_bytes, identity, entries)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('name_bytes', type=int)
    parser.add_argument('identity_hex')
    parser.add_argument('listing', type=Path)
    args = parser.parse_args()
    write_from_listing(args.directory, args.name_bytes, args.identity_hex, args.listing)


if __name__ == '__main__':
    main()
