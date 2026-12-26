"""The dyld caches' read-only data stays in the shared region's nested pmap: the function-variant fill, judged per boot.

The shared region pager stores each pinned cache's function-variant slots (kernel/switch/include/switch/fvariant.h),
so dyld never remaps the cache's __DATA_CONST and __AUTH_CONST in a process. On a debug kernel, XNU logs "triggered
unnest" for a range below the region's lowest writable mapping, which is where those mappings lie. The region logs
`SwitchFvariant: cache <uuid>` once when it maps a pinned cache. With `SWITCH_DIAG_FVARIANT`, the pager also logs
`filled N ... in 0x<address>` for each slot page it pages in, giving the region's slide; in default debug builds those
per-page fill lines are compiled out and unnests are checked across the full possible slide window.

Single-twig (<= 2 MiB) COW unnests in the main cache's __DATA_CONST (e.g. libobjc dlopen __objc_protorefs) are allowed;
multi-twig / vm_protect / __AUTH_CONST unnests and any DriverKit read-only data unnest fail. A boot that never mapped
the cache (no dext started, for the DriverKit one) or a release kernel says nothing. An `os_log_error` about an
unpinned cache fails in any build.
"""

from dataclasses import dataclass

from tools.devicerun.rules import FAIL, NO_DATA, PASS, REPORT, Check, Result

OWNER = 'fix-unnest'
KERNEL = 'kernel'
FVARIANT_SOURCE = 'kernel/switch/vm/fvariant.c'
UNNEST_SOURCE = 'kernel/xnu-12377.121.6/bsd/vm/vm_unix.c'
MAX_SLIDE = 0x20000000
TWIG_SIZE = 0x200000


@dataclass(frozen=True)
class Cache:
    name: str
    uuid: str  # the first four bytes, as SwitchFvariant prints them
    slot_pages: tuple[int, ...]  # unslid
    const: tuple[int, int]  # unslid read-only data range the region logs unnests in
    # Unslid __DATA_CONST subrange where <= TWIG_SIZE COW unnests (libobjc dlopen __objc_protorefs) are benign.
    allow_single_twig_const: tuple[int, int] | None = None


# 24B119 (kernel/switch/include/switch/fvariant_24B119.h): the main cache's .25.dylddata __DATA_CONST and __AUTH_CONST,
# and the DriverKit cache's __DATA_CONST, __AUTH_CONST and data up to its first writable mapping.
CACHES = (
    Cache(
        'main',
        'a2dca908',
        (0x1ED9E8000, 0x2758D0000),
        (0x1E00E4000, 0x1E8F70000),
        allow_single_twig_const=(0x1E00E4000, 0x1E1F58000),
    ),
    Cache('driverkit', '7f89cbd0', (0x183800000,), (0x181690000, 0x18377C000)),
)

SHARED_CACHE = [
    Check(
        'cache.fvariant',
        OWNER,
        'SwitchFvariant: ',
        REPORT,
        process=KERNEL,
        regex=r'SwitchFvariant: (?:cache (?P<cache>[0-9a-f]{8})(?P<rest>.*)|filled (?P<filled>\d+) function-variant '
        r'slots in 0x(?P<page>[0-9a-f]+))',
        show=('cache', 'filled'),
        source=FVARIANT_SOURCE,
    ),
    Check(
        'cache.unnest',
        OWNER,
        'triggered unnest of range',
        REPORT,
        process=KERNEL,
        regex=r'(?P<who>\S+)\[(?P<pid>\d+)\] triggered unnest of range 0x(?P<start>[0-9a-f]+)->0x(?P<end>[0-9a-f]+)',
        show=('who',),
        source=UNNEST_SOURCE,
    ),
]


def nested_check(cache: Cache) -> Check:
    lo, hi = cache.const
    return Check(
        f'cache.nested.{cache.name}',
        OWNER,
        'SwitchFvariant: ',
        'count == 0',
        source=FVARIANT_SOURCE,
        note=f'each boot that maps cache {cache.uuid}: no multi-twig or __AUTH_CONST unnest of {lo:#x}..{hi:#x} '
        f'(+ slide); when SWITCH_DIAG_FVARIANT logs fills, slot page '
        f'{", ".join(hex(p) for p in cache.slot_pages)} must also fill',
    )


def slide_of(cache: Cache, line: dict) -> int | None:
    """Return the slide a fill line gives for `cache`, or None when the page is none of its slot pages."""
    if not line.get('page'):
        return None
    page = int(line['page'], 16)
    for slot in cache.slot_pages:
        if 0 <= page - slot <= MAX_SLIDE and (page - slot) % 0x4000 == 0:
            return page - slot
    return None


def _is_benign_cow(cache: Cache, start: int, end: int, slides: list[int]) -> bool:
    if cache.allow_single_twig_const is None or end <= start or end - start > TWIG_SIZE:
        return False
    dlo, dhi = cache.allow_single_twig_const
    if slides:
        return all(start < dhi + s and end > dlo + s for s in slides)
    return start < dhi + MAX_SLIDE and end > dlo


def boot_verdict(cache: Cache, fvariant: list[dict], unnests: list[dict]) -> tuple[str, str]:
    """Return one boot's verdict and observed text for `cache`; NO_DATA when the boot never mapped it."""
    if not any(line.get('cache') == cache.uuid and 'pager fills' in (line.get('rest') or '') for line in fvariant):
        return NO_DATA, 'not mapped'
    slides = sorted({s for line in fvariant if (s := slide_of(cache, line)) is not None})
    any_filled = any(line.get('filled') for line in fvariant)
    if not slides and any_filled:
        return FAIL, 'mapped, but the pager filled none of its slot pages'
    lo, hi = cache.const
    if slides:
        inside = [
            u for u in unnests if any(int(u['start'], 16) < hi + s and int(u['end'], 16) > lo + s for s in slides)
        ]
        prefix = f'slide {slides[0]:#x}'
    else:
        inside = [u for u in unnests if int(u['start'], 16) < hi + MAX_SLIDE and int(u['end'], 16) > lo]
        prefix = 'mapped, fill log off'
    bad = [u for u in inside if not _is_benign_cow(cache, int(u['start'], 16), int(u['end'], 16), slides)]
    if bad:
        named = ', '.join(f'{u["who"]}[{u["pid"]}] {u["start"]}->{u["end"]}' for u in bad[:4])
        return FAIL, f'{prefix}: {len(bad)} unnests of its read-only data: {named}'
    benign = len(inside)
    if benign:
        detail = (
            f'filled, {benign} single-twig COW unnest(s) allowed'
            if slides
            else f'{benign} single-twig COW unnest(s) allowed'
        )
        return PASS, f'{prefix}: {detail}'
    detail = 'filled, no unnest of its read-only data' if slides else 'no unnest of its read-only data'
    return PASS, f'{prefix}: {detail}'


def cache_rows(by_check: dict[str, Result]) -> list[Result]:
    """Return one row per pinned cache, judging every boot of the pull, and one for an unpinned cache's error."""

    def lines(name: str) -> list[dict]:
        return by_check[name].matches if name in by_check else []

    fvariant, unnests = lines('cache.fvariant'), lines('cache.unnest')
    boots = sorted({line['boot'] for line in fvariant + unnests})
    rows = []
    for cache in CACHES:
        check = nested_check(cache)
        verdicts = []
        for boot in boots:
            verdict, observed = boot_verdict(
                cache, [f for f in fvariant if f['boot'] == boot], [u for u in unnests if u['boot'] == boot]
            )
            if verdict != NO_DATA:
                verdicts.append((verdict, f'boot {boot[:8]} {observed}'))
        if not verdicts:
            rows.append(Result(check, NO_DATA, 'no boot mapped it (or a release kernel)'))
            continue
        failed = [v for v in verdicts if v[0] == FAIL]
        shown = failed or verdicts
        rows.append(Result(check, FAIL if failed else PASS, '; '.join(observed for _, observed in shown)))
    unpinned = [f for f in fvariant if f.get('cache') and 'pins none' in (f.get('rest') or '')]
    unpinned_check = Check(
        'cache.unpinned',
        OWNER,
        'SwitchFvariant: ',
        'count == 0',
        source=FVARIANT_SOURCE,
        note='a cache with function-variant slots this kernel pins none for (logged in release too)',
    )
    observed = ', '.join(sorted({f'cache {f["cache"]}' for f in unpinned})) or 'none'
    rows.append(Result(unpinned_check, FAIL if unpinned else PASS, observed, unpinned))
    return rows
