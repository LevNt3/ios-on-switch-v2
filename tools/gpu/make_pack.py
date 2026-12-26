#!/usr/bin/env python3
"""Make the driver's pipeline pack (drivers/TegraGM20BMetal/pack/make_pack.py) beside the seed.

One action per step (gpu/seed/tools.bzl seed_tools builds, gpu/seed/defs.bzl seed_pipeline_pack runs the rest):

    make_pack.py build --xcode-env F --translate <darwin translation .a> --compile <switch_compile.o>
                     --metal-abi <MetalABI.h> --context-header <SwitchGM20BContext.h> --generator <pack/make_pack.py>
                     --tree <tree> --out <dir>
        the generator's host tools (directpack and native-seed over the translation and the stage compile, the mock
        GM20B, the driver's own.metallib) into <dir>, with the context init nvdec ran (context.log)
    make_pack.py corpus --corpus corpus.log --build <IPSW build> [--archives <build>.tsv]
                      [--app-states <build>.log] --out <file> --report <file>
        the corpus lines directpack makes (pack/directpack.mm: Core Animation's render states, without lib=, and
        every other library's the runtime looks up in the pack, framework_line), so an edit to any other line leaves
        the run's input as it was; with the render states Apple's archives declare for the
        device (precompile/archives/<build>.tsv) whose functions are one framework's default.metallib, and our own
        apps' states the pack holds (precompile/app-states/<build>.log, app_line). Every such line
        names the OS builds it is a state of (os=<build>[,<build>...] in its head): one of other builds is left out and
        counted in <report>, which the link puts at the end of the pack's report, but for a Core Animation line, kept
        with its tag for its name; one naming none fails the step. A state of two-plane YCbCr attachments is taken as
        the one the runtime makes for it (stand_in)
    make_pack.py split --generator <make_pack.py> --qc default.metallib --corpus <file> [--ca-names <file>]
                     [--ca-preferences <tools/gpu/stage_format.py>]
                     --out <bucket corpus>...
        the states of each of the generator's buckets, with the Core Animation states a device's logs named
        (precompile/ca-names/<build>.txt)
    make_pack.py link --generator <make_pack.py> --out <dir> [--corpus-report <file>] [--archives <build>.tsv]
                    <bucket dir>...
        the pack made from the buckets' records, unstamped: <out>/pack.bin and report.txt, with the archive
        inventory's per-archive declared states (pack/archives.py)
    make_pack.py stamp --generator <make_pack.py> --pack <pack.bin> --manifest <MANIFEST.json> --out <dir>
        <out>/pack.bin with the tools' stack key in its header

Each bucket is its own step and tool (probe.py). Only the stamp reads the stack key, which every raw/ source changes:
a raw runtime edit reruns the stamp alone (but for the direct compile's own sources, which the tools build from), and a
bucket runs again only when its states, the tools (directpack holds the stage compile) or QuartzCore's library change.
No step but build runs a compiler, so the image builder runs them with the release's prebuilt tools.
"""

import argparse
import re
import sys
from pathlib import Path

from tools.gpu.compute_corpus import (
    amx_compute_dispatch_lines,
    archive_compute_facts_lines,
    quartzcore_compute_dispatch_lines,
    ui_compute_facts_lines,
)

PROBE_LABEL = ' label=com.apple.coreanimation.'
LIBRARY = re.compile(r' lib=\S+')
DATA_LIBRARY = re.compile(r' lib=data:([0-9a-f]{64})(?= |$)')
INSTALLED_APP = re.compile(r'/private/var/containers/Bundle/Application/[0-9A-Fa-f-]+/([^/\s]+\.app/)')
# A function a state links (" | <vl|vp|fl|fp> <function> lib=<library> ..."), which any library may hold
LINKED_LIBRARY = re.compile(r'( \| [vf][lp] \S+) lib=\S+')
FRAMEWORK_LIBRARY = re.compile(r' lib=/System/Library/(?:Private)?Frameworks/(\w+)\.framework/default\.metallib')
# A bundle's library or a framework's resource library (VideoProcessors' *.bundle, AppleCVAPhoto's Resources/): the
# runtime keys its states by their functions' AIR
OS_LIBRARY = re.compile(r' lib=/System/Library/\S+?\.(?:bundle|framework/Resources)/\S+\.metallib')
EXTENSION_LIBRARY = re.compile(
    r' lib=(?:/System/Library/ExtensionKit/Extensions/[^/\s]+\.appex/default'
    r'|/private/var/staged_system_apps/[^/\s]+\.app/Extensions/[^/\s]+\.appex/default)\.metallib'
)
QUARTZCORE = '/QuartzCore.framework/'
STAGE_LIBRARY = re.compile(r' \| [vf] \S+( lib=\S+)')
# A state of no fragment function (TegraGM20BMetalStates.mm packs it from its vertex function's library alone)
NO_FRAGMENT = re.compile(r' \| f - ')
# Our own apps' libraries (SwitchHWTest's): the runtime keys their states by their functions' AIR, as a bundle's; the
# pack holds only those precompile/app-states names, since a test of a state made at its creation must find none
APP_LIBRARY = re.compile(r' lib=/Applications/Switch\w*\.app/default\.metallib')
# The OS builds a line is a state of, in its head: an R line's (before " | v ") or a D line's
OS_BUILD = re.compile(r' os=(\S+)')
# A colour attachment of an R line's head: its index, MTLPixelFormat, and every field after the format (write mask,
# blending, the RGB source and destination factors and operation, the alpha ones)
COLOR_FIELDS = re.compile(r' c(\d)=(\d+):(\d+(?::\d+){7})(?= |$)')
# ycbcr_store.h: the formats whose attachments TegraGM20BMetalYcbcrTargets.mm standInTargetState takes
# (ycbcrRenderedFormat: two-plane YCbCr, and R10Unorm_PACKED and RG10Unorm_PACKED), and those of them it renders into
# the RGBA32Float stand-in (ycbcrTargetRefusal, kYcbcrTargetStandIn)
YCBCR_TARGETS = frozenset(range(500, 549)) - {542} | {588, 589}
YCBCR_TEN_BIT = frozenset(range(504, 511)) | frozenset(range(524, 531)) | frozenset(range(543, 549))
YCBCR_RENDERED = frozenset(
    {500, 502, 503, 505, 506, 507, 508, 509, 510, 520, 522, 523, 525, 526, 527, 528, 529, 530}
    | {540, 541, 543, 544, 545, 546, 547, 548, 588, 589}
)
YCBCR_STAND_IN = 125
YCBCR_TEN_BIT_STAND_IN = 115
# ycbcrStandInFormat: the packed planes' R32Float and RG32Float, of their fragments' one or two components
STAND_INS = {588: 55, 589: 105}
# format_standin.h formatStandIn: the formats the GM20B renders none of that a stand-in of another
# format renders, and those of them that hold alpha (formatHoldsAlpha); not the extended-range ones (550 to 555), whose
# states are the descriptor's own, which the translator lowers onto their stand-in
FORMAT_STAND_INS = {11: 71, 31: 71, 41: 125, 42: 125, 44: 125, 84: 70, 85: 71, 93: 115}
HOLDS_ALPHA = frozenset({41, 42, 44, 84, 85})
# standin_blend.h alphaOneFactor: MTLBlendFactorDestinationAlpha, OneMinusDestinationAlpha and
# SourceAlphaSaturated where the destination alpha is 1, of a colour blend and of an alpha blend
ALPHA_ONE_RGB = {8: 1, 9: 0, 10: 0}
ALPHA_ONE_ALPHA = {8: 1, 9: 0, 10: 1}


def framework_line(line: str) -> bool:
    """Whether the runtime looks the line's state up in the pack (TegraGM20BMetalStates.mm pipelineFor).

    A vertex and a fragment function (or a vertex function and none) of one framework's default.metallib, and every
    function it links a framework
    library's: under its framework; or of one bundle or framework resource library (OS_LIBRARY), linking none: under
    its functions' AIR (TegraGM20BMetalRenderKey.h). Not QuartzCore's, whose states the pack makes from their names
    (make_pack.py ca_states).
    """
    stages = STAGE_LIBRARY.findall(line)
    frameworks = {m.group(1) for lib in stages if (m := FRAMEWORK_LIBRARY.fullmatch(lib))}
    linked = [lib for lib in LIBRARY.findall(line) if lib not in stages]
    if len(stages) != (1 if NO_FRAGMENT.search(line) else 2) or len(set(stages)) != 1:
        return False
    if not frameworks:
        return not LINKED_LIBRARY.search(line) and bool(OS_LIBRARY.fullmatch(stages[0])) and QUARTZCORE not in stages[0]
    return frameworks != {'QuartzCore'} and all(FRAMEWORK_LIBRARY.fullmatch(lib) for lib in linked)


def app_line(line: str) -> bool:
    """Whether an R line's vertex and fragment functions are one of our own apps' library's, linking nothing."""
    stages = STAGE_LIBRARY.findall(line)
    return (
        line.startswith('R ok=1 ')
        and len(stages) == 2
        and len(set(stages)) == 1
        and bool(APP_LIBRARY.fullmatch(stages[0]))
        and not LINKED_LIBRARY.search(line)
    )


def relocate_library(line: str) -> str:
    """Map an installed system app container UUID path to its crawled staged_system_apps path."""
    return INSTALLED_APP.sub(r'/private/var/staged_system_apps/\1', line)


def extension_line(line: str) -> bool:
    """Whether an R line's functions are one system appex's default.metallib, linking nothing."""
    stages = STAGE_LIBRARY.findall(line)
    return (
        len(stages) == (1 if NO_FRAGMENT.search(line) else 2)
        and len(set(stages)) == 1
        and bool(EXTENSION_LIBRARY.fullmatch(stages[0]))
        and not LINKED_LIBRARY.search(line)
    )


def filter_staged_data(
    lines: list[str], data_dirs: list[str] | str | None, data_files: list[str]
) -> tuple[list[str], int]:
    """Drop lines referencing lib=data:<sha> when no <sha>.metallib is staged in data_dirs or data_files."""
    available = {Path(p).stem for p in data_files if p.endswith('.metallib')}
    dirs = [data_dirs] if isinstance(data_dirs, str) else list(data_dirs or ())
    for data_dir in dirs:
        directory = Path(data_dir)
        if directory.is_dir():
            available.update(p.stem for p in directory.glob('*.metallib'))
    kept, dropped = [], 0
    for line in lines:
        shas = DATA_LIBRARY.findall(line)
        if shas and not all(sha in available for sha in shas):
            dropped += 1
            continue
        kept.append(line)
    return kept, dropped


def probe_lines(corpus: str) -> list[str]:
    """Return the corpus lines directpack.mm makes, as it reads them (a D line keeps its libraries).

    Not a dispatch shape of our own apps' kernels: their tests ask for kernels no pack holds (gpu.gm20b.archive_miss,
    gpu.gm20b.kernel_direct), and the probe's root holds their library.
    """
    out = []
    for raw in corpus.split('\n'):
        line = relocate_library(raw)
        if line.startswith('R ') and ' ok=1 ' in line:
            if framework_line(line) or extension_line(line):
                out.append(line)
            elif PROBE_LABEL in line:
                out.append(LIBRARY.sub('', line))
        elif line.startswith('D ok=1 ') and not APP_LIBRARY.search(line):
            out.append(line)
    return out


def alpha_one(fields: str) -> str:
    """Give a colour attachment's key fields after its format as a destination alpha of 1 reads them.

    The fields are its mask, blending, the RGB factors and operation, then the alpha ones; its factors of the
    destination alpha become the constants they come to (alphaOneFactor).
    """
    f = fields.split(':')
    for k, table in ((2, ALPHA_ONE_RGB), (3, ALPHA_ONE_RGB), (5, ALPHA_ONE_ALPHA), (6, ALPHA_ONE_ALPHA)):
        f[k] = str(table.get(int(f[k]), int(f[k])))
    return ':'.join(f)


def stand_in(line: str) -> str:
    """Give the line of the state the runtime makes for a render state of attachments it renders through a stand-in.

    TegraGM20BMetalYcbcrTargets.mm standInTargetState makes it with each such attachment's format the stand-in's: a
    two-plane YCbCr attachment's (codes, converted, sRGB or packed, 8- or 10-bit, or a packed 10-bit plane; one of a
    format no target texture is made of too, whose state draws no pass), blended, channel-masked or not, and a format
    the GM20B renders none of (FORMAT_STAND_INS); the blend factors of the destination alpha of a format that holds none
    become the constants they come to (gm20bAlphaOneBlend). The archives' declared keys stay the app's
    (pack/archives.py).
    """
    head, bar, tail = line.partition(' | ')
    targets = [m for m in COLOR_FIELDS.finditer(head) if int(m[2]) in YCBCR_TARGETS | FORMAT_STAND_INS.keys()]
    if not targets:
        return line
    for m in reversed(targets):
        fmt = int(m[2])
        if fmt in FORMAT_STAND_INS:
            fields = FORMAT_STAND_INS[fmt], m[3] if fmt in HOLDS_ALPHA else alpha_one(m[3])
        else:
            default_stand_in = YCBCR_TEN_BIT_STAND_IN if fmt in YCBCR_TEN_BIT else YCBCR_STAND_IN
            fields = STAND_INS.get(fmt, default_stand_in), alpha_one(m[3])
        head = head[: m.start(2)] + f'{fields[0]}:{fields[1]}' + head[m.end(3) :]
    return head + bar + tail


def stand_in_lines(lines: list[str]) -> list[str]:
    """Give `lines` through stand_in, a line it maps left out where an earlier line is already that state's.

    The archives declare one state for each of a pass's code formats (VideoStabilizationV2's fragmentBlur into
    RGB8_420_2P, RGB10_420_2P and RGB10_420_2P_PACKED), which the stand-in makes one state.
    """
    out, seen = [], set()
    for line in lines:
        mapped = stand_in(line)
        if mapped == line or mapped not in seen:
            out.append(mapped)
            seen.add(mapped)
    return out


def app_states(text: str) -> list[str]:
    """Return an app-states file's lines, each an app_line; exit naming the first that is not one."""
    lines = [line.rstrip() + ' ' for line in text.splitlines() if line.strip()]
    for line in lines:
        if not app_line(line):
            sys.exit(f"not one of our own apps' render states, linking nothing: {line[:300]}")
    return lines


def own_build(lines: list[str], build: str) -> tuple[list[str], list[str]]:
    """Give the lines a pack for IPSW `build` takes, without their os= tag, and the report's lines.

    A line tagged with other builds only is theirs: its encodings (RenderBox's c1 format, QuartzCore's constant sets)
    are not this one's, so it is left out; but a Core Animation render line of theirs is kept, tag and all, for its
    name, which names a state this build's QuartzCore makes too (the generator makes it from the name with this IPSW's
    tables, pack/make_pack.py ca_states). A compute line (C, D) names a kernel, not a state a name makes: another
    build's is left out like any other line (21H461's QuartzCore has no compute_sum_luma). A line with no tag names no
    build, and none is guessed for it: the step fails (precompile/harvest.py and tools/gpu/logharvest.py tag what they
    add).
    """
    taken, named, other, untagged = [], [], {}, []
    for line in lines:
        tag = OS_BUILD.search(line.split(' | ', 1)[0])
        if tag is None:
            untagged.append(line)
            continue
        builds = tag[1].split(',')
        if build in builds:
            taken.append(OS_BUILD.sub('', line, count=1))
            continue
        if line.startswith('R ') and PROBE_LABEL in line:
            named.append(line)
        for b in builds:
            other[b] = other.get(b, 0) + 1
    if untagged:
        sys.exit(f'{len(untagged)} corpus lines name no OS build (os=), the first: {untagged[0][:300]}')
    builds = ', '.join(f'{b} {n}' for b, n in sorted(other.items())) or 'none'
    left = len(lines) - len(taken)
    report = (
        f'corpus for {build}: {len(taken)} lines taken; {left} of other builds left out ({builds}), of them '
        f'{len(named)} Core Animation lines kept for their names'
    )
    return taken + named, [report]


def archive_lines(inventory: str) -> list[str]:
    """Return the render states an archive inventory (corpus/tools/archives/declared.py) has the pack make.

    Those declared for the device's GPU families that the runtime looks up in the pack (framework_line: a
    framework's default.metallib's, or a bundle's by its functions' AIR);
    QuartzCore's archive is its offline compilation manifest (pack/ca/caset.py's manifest tier). They keep lib=,
    which the probe loads them from.
    """
    out = []
    for row in inventory.splitlines():
        kind, _owner, _source, family, line = row.split('\t')
        if kind == 'render' and family == 'device' and framework_line(line):
            out.append(line)
    return out


BACKDROP_CAPTURE_KERNEL = ' | k backdrop_capture_compute_tile_lph '
BACKDROP_CAPTURE_LINEAR_SAMPLER = ' smp=0:1:1:0:0:0:0:0:7f7fffff:1:0:0:1:0'
BACKDROP_CAPTURE_REGIONS = ('edge=0,0,0 threads=0', 'edge=1,1,0 threads=1')
BACKDROP_CAPTURE_TEX = {
    'sdr': (
        ('80:2:1:1:02030405', '80:2:1:1:02030405'),
        ('81:2:1:1:02030405', '81:2:1:1:02030405'),
        ('80:2:1:1:02030405', '115:2:1:1:02030405'),
    ),
    'xr': (
        ('550:2:1:1:02030405:xr2p', '550:2:1:1:02030405:xr2p'),
        ('550:2:1:1:02030405:xr2p', '115:2:1:1:02030405'),
        ('115:2:1:1:02030405', '550:2:1:1:02030405:xr2p'),
        ('115:2:1:1:02030405', '115:2:1:1:02030405'),
    ),
    'unbounded': (
        ('115:2:1:1:02030405', '115:2:1:1:02030405'),
        ('550:2:1:1:02030405:xr2p', '115:2:1:1:02030405'),
        ('80:2:1:1:02030405', '115:2:1:1:02030405'),
    ),
}


BACKDROP_CAPTURE_FLAGS = (
    'fc_backdrop_downsample',
    'fc_backdrop_edge_clear',
    'fc_single_quad_backdrop',
)


def _sdr_backdrop_state(state: str) -> str:
    for flag in ('fc_extended_range', 'fc_unbounded_range', 'fc_has_edr_factor', 'fc_has_gamma_luts'):
        state = state.replace(f'{flag}:53:01', f'{flag}:53:00')
    return state


def _backdrop_flag_closure(state: str) -> list[str]:
    expanded = [state]
    for flag in BACKDROP_CAPTURE_FLAGS:
        if f'{flag}:53:00' not in state and f'{flag}:53:01' not in state:
            continue
        expanded = [
            variant.replace(f'{flag}:53:00', f'{flag}:53:{bit}').replace(f'{flag}:53:01', f'{flag}:53:{bit}')
            for variant in expanded
            for bit in ('00', '01')
        ]
    return expanded


def _backdrop_capture_states(inventory: str) -> list[str]:
    states: list[str] = []
    seen: set[str] = set()
    for row in inventory.splitlines():
        kind, _owner, _source, family, line = row.split('\t')
        if kind != 'compute' or family != 'device' or BACKDROP_CAPTURE_KERNEL not in line:
            continue
        _, found, tail = line.partition(' form=')
        if not found:
            continue
        state = 'form=' + tail.rstrip()
        if state not in seen:
            seen.add(state)
            states.append(state)
    # 24B119's archive covers P3/XR/unbounded backdrop states and omits SDR states (notably blend=03 Bsov, where
    # Kbd_TimgBsovA2Xh_Isrc causes a 330 ms runtime compile stall). Fill the SDR (downsample, edge_clear, single_quad)
    # closure for every archived backdrop blend mode on non-XR displays.
    for state in list(states):
        for sdr in _backdrop_flag_closure(_sdr_backdrop_state(state)):
            if sdr not in seen:
                seen.add(sdr)
                states.append(sdr)
    return states


def _backdrop_capture_pairs(state: str) -> tuple[tuple[str, str], ...]:
    if 'fc_extended_range:53:01' in state:
        return BACKDROP_CAPTURE_TEX['xr']
    if 'fc_unbounded_range:53:01' in state:
        return BACKDROP_CAPTURE_TEX['unbounded']
    return BACKDROP_CAPTURE_TEX['sdr']


def archive_backdrop_capture_lines(inventory: str) -> list[str]:
    """Return QuartzCore's archive backdrop-capture compute states as D lines over their matched surface formats."""
    return [
        f'D ok=1 tg=32,32,1 {region} ib=32,32 tex=0:{src},1:{dst}{smp} | {state}'
        for state in _backdrop_capture_states(inventory)
        for src, dst in _backdrop_capture_pairs(state)
        for smp in (('',) if 'fc_backdrop_downsample:53:01' in state else ('', BACKDROP_CAPTURE_LINEAR_SAMPLER))
        for region in BACKDROP_CAPTURE_REGIONS
    ]


def _append_unique(lines: list[str], seen: set[str], extra: list[str], report: list[str], label: str) -> None:
    added = [line for line in extra if line not in seen]
    lines += added
    seen.update(added)
    if added:
        report.append(f'{label}: {len(added)} lines')


def run_corpus(args: argparse.Namespace) -> None:
    lines, report = own_build(probe_lines(Path(args.corpus).read_text()), args.build)
    all_data_dirs = [*args.data_dir, *args.embedded_data_dir]
    if all_data_dirs or args.data:
        lines, unstaged = filter_staged_data(lines, all_data_dirs, args.data)
        if unstaged:
            report.append(f'device-data lines without a staged library left out: {unstaged}')
    archive_text = Path(args.archives).read_text() if args.archives else ''
    if archive_text:
        harvested = set(lines)
        # no device named them: states of tier 1 (pack/make_pack.py cold_line), unless a harvested line is theirs
        lines += [
            line.replace(' samples=', ' tier=1 samples=', 1)
            for line in archive_lines(archive_text)
            if line not in harvested
        ]
        _append_unique(
            lines, harvested, archive_backdrop_capture_lines(archive_text), report, 'archive backdrop capture kernels'
        )
    seen = set(lines)
    if archive_text and args.root:
        _append_unique(
            lines, seen, archive_compute_facts_lines(archive_text, Path(args.root)), report, 'archive compute facts'
        )
    if args.root:
        _append_unique(lines, seen, ui_compute_facts_lines(Path(args.root)), report, 'ui/mps compute facts')
    if args.build == '24B119':
        _append_unique(lines, seen, quartzcore_compute_dispatch_lines(), report, 'quartzcore compute dispatches')
        for data_dir in args.embedded_data_dir or args.data_dir:
            _append_unique(
                lines, seen, amx_compute_dispatch_lines(Path(data_dir)), report, 'amx compute dispatches'
            )
    lines = stand_in_lines(lines)
    if args.app_states:
        own = app_states(Path(args.app_states).read_text())
        lines += own
        report.append(f"our own apps' states: {len(own)} lines ({Path(args.app_states).name})")
    Path(args.out).write_text(''.join(line + '\n' for line in lines))
    Path(args.report).write_text(''.join(line + '\n' for line in report))
    print('\n'.join(report))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    steps = parser.add_subparsers(dest='step', required=True)
    corpus = steps.add_parser('corpus')
    for name in ('corpus', 'out'):
        corpus.add_argument('--' + name, required=True)
    corpus.add_argument('--archives')
    corpus.add_argument('--app-states')
    corpus.add_argument('--root')
    corpus.add_argument('--data-dir', action='append', default=[])
    corpus.add_argument('--embedded-data-dir', action='append', default=[])
    corpus.add_argument('--data', action='append', default=[])
    corpus.add_argument('--build', required=True)
    corpus.add_argument('--report', required=True)
    args = parser.parse_args()
    run_corpus(args)


if __name__ == '__main__':
    main()
