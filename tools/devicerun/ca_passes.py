"""Core Animation's passes: what each pass of a compositor frame was for, from QuartzCore's own per-pass log.

Ask a debug build's compositor for the log (it stays on for a quarter of a second):

  idevicenotificationproxy -u <udid> post com.brunostjohn.switch.debug.ca-passes.backboardd

pull the log archive over USB (tools/devicerun/README.md), then on the Mac:

  python3 -m tools.devicerun.ca_passes <absolute .logarchive> [--frames]

QuartzCore writes one line for each destination it prepares (CA::OGL::Context::prepare_destination_). Its FrameUpdate
signpost counts that as a pass only when the bind starts an encoder: not for a memoryless surface, which is an
attachment of the encoder already open, not for the surface already bound, and not for a COALESCED compute pass. The
report follows the same rule, so a frame has more lines than passes. A line carries the reasons the destination is
offscreen (shadow, backdrop-copy, filter, mask, group, SDF, ...), a group's reasons, the surface's size and whether
it is memoryless. Sizes are in 16-pixel blocks, the unit of the signpost's pass_cost before its format factor.

QuartzCore logs the line as a private string, so the driver reads it in the process and logs it again as
"SwitchMetal: ca-pass <number> <ns> <line>" once the window has closed (TegraGM20BMetalPassLog.mm): the times are the
driver's, taken as each line was written. Switching the log on makes the render server redraw the whole display once,
so the first frame of a capture is the switch's own: on a still screen, later frames are what the screen costs.

The line's shape is read from 24B119's format strings, not from a captured line: lines the pattern does not match are
counted and the first few printed, so a wrong pattern shows.

While a capture is open the driver adds lines of its own among them (ca_pass_log.h): each mipmapped texture a kernel
may store as it is made, with its format and level count, and each dispatch over one, with the formats of the texture
it reads and of the pyramid it stores. The report prints them as two small tables: what Core Animation's compute
variable blur was handed.
It also adds a line at each raw submission of a command buffer: how many textures and buffers the process has made
that no submission has named yet (they wait in the driver's fresh queue for their first contents), and how many of
them this submission named. Any process with the driver can be asked (the notification's last part is its name), so
the report says, by process, whether anything waited while it drew.

A backdrop's capture is a pass with the reason backdrop-copy, whose line has the size of the surface the capture is
drawn into and nothing of what it reads. The rectangle captured, the surface and the backdrop's scale are in another
of QuartzCore's logs, CA_PRINT_BACKDROPS (CA::OGL::capture_backdrop: "backdrop 0x<id>; update ...; group ... size ...;
[x y; w x h]:" then "copying to surface [x y; w x h] scale <s>:"). That scale is the one Core Animation chooses its
capture's downsampling by: none at 0.5 or more, one step from 0.25, two below. Where a capture holds those lines the
report tables them and counts the captures in each band; where it holds none it lists the capture passes by size and
says the scale is not in the log.
"""

import argparse
import re
import statistics
import sys
from collections import Counter
from collections.abc import Iterable
from dataclasses import dataclass, field

from tools.devicerun import devicerun

PREDICATE = 'subsystem == "com.brunostjohn.switch.TegraGM20BMetal" AND eventMessage BEGINSWITH "SwitchMetal: ca-pass"'
KEPT = re.compile(r'^SwitchMetal: ca-pass (?P<number>\d+) (?P<ns>\d+) (?P<line>.*)$', re.DOTALL)
OFF = re.compile(r'^SwitchMetal: ca-passes off: (?P<lines>\d+) lines, (?P<dropped>\d+) dropped')
FACT_TEXTURE = re.compile(
    r'^\[switch\] texture format (?P<format>\d+) levels (?P<levels>\d+) size (?P<size>\d+x\d+) '
    r'usage (?P<usage>0x[0-9a-f]+)$'
)
FACT_FRESH = re.compile(r'^\[switch\] fresh waiting (?P<waiting>\d+) named (?P<named>\d+)$')
FACT_DISPATCH = re.compile(
    r'^\[switch\] dispatch (?P<kernel>\S+) source format (?P<source>\d+) levels (?P<source_levels>\d+) '
    r'into format (?P<format>\d+) levels (?P<levels>\d+)$'
)
BACKDROP = re.compile(
    r'^backdrop 0x[0-9a-fA-F]+; update -?\d+; group \S+ "(?P<group>[^"]*)" size \d+; '
    r'\[-?\d+ -?\d+; (?P<w>\d+) x (?P<h>\d+)\]:\s+'
    r'copying to surface \[-?\d+ -?\d+; (?P<sw>\d+) x (?P<sh>\d+)\] scale (?P<scale>[-+.\deE]+):'
)
# What capture_backdrop says became of a capture it tried by compute
ROUTE = re.compile(r'^\s*-> (?P<route>compute [^\n]*?)\s*$')
# The backdrop's scale from which Core Animation's capture does not downsample, and from which it downsamples once
BANDS = ((0.5, '0.5 or more'), (0.25, '0.25 to under 0.5'), (0.0, 'under 0.25'))
HEAD = re.compile(r'^\[(?P<render>\d+)\]\[(?P<kind>RENDER|COMPUTE)(?P<coalesced> COALESCED)?\](?P<rest>.*)$', re.DOTALL)
FLAGS = re.compile(r' \((?P<which>offscreen|group)-flags \[(?P<names>[^\]]*)\]\)')
SIZE = re.compile(
    r' s:\[(?P<w>\d+) x (?P<h>\d+) \([^)]*\)\] b:\[(?P<bw>\d+) x (?P<bh>\d+) \([^)]*\)\] '
    r'need-clear:(?P<clear>\d+)(?P<memoryless>, memoryless)?, id:(?P<id>\S+)\s*$'
)
FRAMEBUFFER = re.compile(r' s:framebuffer\s*$')
LAYER = re.compile(r'^ \((?P<layer>0x[0-9a-fA-F]+|\(nil\))\)')
# Lines of one frame come within its render span; a compositor frame starts a display period or more after the last
FRAME_GAP_NS = 5_000_000
BLOCK = 16


@dataclass
class Pass:
    kind: str
    coalesced: bool
    framebuffer: bool
    name: str
    offscreen: tuple[str, ...]
    group: tuple[str, ...]
    width: int = 0
    height: int = 0
    memoryless: bool = False
    surface: str = 'framebuffer'  # the line's surface id
    counted: bool = True  # whether the signpost counts it (Frame.add)

    @property
    def blocks(self) -> int:
        return -(-self.width // BLOCK) * -(-self.height // BLOCK)

    @property
    def reason(self) -> str:
        """Return what Core Animation says the pass is for: its offscreen reasons, else the framebuffer or its name."""
        if self.framebuffer:
            return 'framebuffer'
        if self.offscreen:
            return '+'.join(self.offscreen)
        return f'({self.name})' if self.name else '(no reason given)'


@dataclass
class Frame:
    process: int
    render: int
    start: int
    passes: list[Pass] = field(default_factory=list)

    def add(self, one: Pass) -> None:
        """Take the frame's next line, counted as MetalContext::set_surface would answer true for it."""
        bound = next((p.surface for p in reversed(self.passes) if not p.memoryless), None)
        one.counted = not (one.coalesced or one.memoryless or one.surface == bound)
        self.passes.append(one)

    @property
    def counted(self) -> int:
        """Return the frame's passes as the FrameUpdate signpost counts them."""
        return sum(1 for p in self.passes if p.counted)


def _names(text: str) -> tuple[str, ...]:
    return tuple(n for n in re.split(r'[\s,|]+', text) if n)


def parse_line(message: str) -> Pass | None:
    """Return the pass a CADebug line describes, None for any other line."""
    head = HEAD.match(message.rstrip('\n'))
    if not head:
        return None
    rest = head['rest']
    flags = {m['which']: _names(m['names']) for m in FLAGS.finditer(rest)}
    size, framebuffer = SIZE.search(rest), FRAMEBUFFER.search(rest)
    if not size and not framebuffer:
        return None
    tail = min(m.start() for m in (size, framebuffer, FLAGS.search(rest)) if m)
    name = LAYER.sub('', rest[:tail]).strip()
    return Pass(
        kind=head['kind'],
        coalesced=bool(head['coalesced']),
        framebuffer=bool(framebuffer),
        name=name,
        offscreen=flags.get('offscreen', ()),
        group=flags.get('group', ()),
        width=int(size['w']) if size else 0,
        height=int(size['h']) if size else 0,
        memoryless=bool(size and size['memoryless']),
        surface=size['id'] if size else 'framebuffer',
    )


@dataclass
class Capture:
    frames: list[Frame] = field(default_factory=list)
    unparsed: list[str] = field(default_factory=list)
    kept: int = 0  # lines the driver says it kept, over every window
    dropped: int = 0  # lines it had no room for
    seen: int = 0
    # the driver's own lines: (format, levels) of each texture a kernel may store, and (kernel, source format, source
    # levels, format, levels) of each dispatch over one
    textures: Counter = field(default_factory=Counter)
    dispatches: Counter = field(default_factory=Counter)
    # by process, each raw submission's (waiting, named): what waited in the fresh queue and what it named of that
    fresh: dict[int, list[tuple[int, int]]] = field(default_factory=dict)
    # QuartzCore's backdrop lines: (group, rectangle's size, surface's size, scale) of each capture, and what it says
    # became of each it tried by compute
    backdrops: Counter = field(default_factory=Counter)
    routes: Counter = field(default_factory=Counter)

    @property
    def missing(self) -> int:
        """Return how many kept lines the archive lacks."""
        return max(0, self.kept - self.seen)


def parse(records: Iterable[dict]) -> Capture:
    """Return the frames the records' pass lines make, in order, with what the capture lost."""
    capture = Capture()
    open_frames: dict[int, tuple[Frame, int]] = {}
    for record in records:
        message = record.get('eventMessage', '')
        off = OFF.match(message)
        if off:
            capture.kept += int(off['lines'])
            capture.dropped += int(off['dropped'])
            open_frames.pop(record.get('processID', 0), None)
            continue
        kept = KEPT.match(message)
        if not kept:
            continue
        capture.seen += 1
        texture, dispatch = FACT_TEXTURE.match(kept['line']), FACT_DISPATCH.match(kept['line'])
        fresh = FACT_FRESH.match(kept['line'])
        if fresh:
            at = capture.fresh.setdefault(record.get('processID', 0), [])
            at.append((int(fresh['waiting']), int(fresh['named'])))
            continue
        if texture:
            capture.textures[(int(texture['format']), int(texture['levels']))] += 1
            continue
        if dispatch:
            key = (dispatch['kernel'], *(int(dispatch[k]) for k in ('source', 'source_levels', 'format', 'levels')))
            capture.dispatches[key] += 1
            continue
        backdrop, route = BACKDROP.match(kept['line']), ROUTE.match(kept['line'])
        if backdrop:
            sizes = tuple(int(backdrop[k]) for k in ('w', 'h', 'sw', 'sh'))
            capture.backdrops[(backdrop['group'], *sizes, float(backdrop['scale']))] += 1
            continue
        if route:
            capture.routes[route['route']] += 1
            continue
        one = parse_line(kept['line'])
        if one is None:
            capture.unparsed.append(kept['line'].strip())
            continue
        process, at = record.get('processID', 0), int(kept['ns'])
        render = int(HEAD.match(kept['line'])['render'])
        current = open_frames.get(process)
        if current is None or current[0].render != render or at - current[1] > FRAME_GAP_NS:
            current = (Frame(process, render, at), at)
            capture.frames.append(current[0])
        current[0].add(one)
        open_frames[process] = (current[0], at)
    return capture


def _median(values: list[int]) -> str:
    return f'{statistics.median(values):g}' if values else '-'


def frame_table(frame: Frame) -> str:
    rows = Counter()
    blocks = Counter()
    for p in frame.passes:
        how = 'memoryless' if p.memoryless else '' if p.counted else 'not counted'
        key = (p.reason, p.kind + (' coalesced' if p.coalesced else ''), how)
        rows[key] += 1
        blocks[key] += p.blocks
    lines = [f'frame {frame.render} pid {frame.process}: {frame.counted} passes ({len(frame.passes)} lines)']
    for key, n in sorted(rows.items(), key=lambda kv: -kv[1]):
        lines.append(f'  {n:4d}  {blocks[key]:7d} blocks  {key[0]}  [{" ".join(k for k in key[1:] if k)}]')
    return '\n'.join(lines)


def pyramid_tables(capture: Capture) -> list[str]:
    """Return the driver's own facts of the capture: the textures a kernel may store, and the dispatches over them."""
    out = []
    if capture.textures:
        out.append('mipmapped textures a kernel may store, as made (all frames):')
        out += [f'  {n:5d}  format {fmt} with {levels} levels' for (fmt, levels), n in sorted(capture.textures.items())]
    if capture.dispatches:
        out.append('dispatches over a mipmapped texture (all frames):')
        for (kernel, source, source_levels, fmt, levels), n in sorted(capture.dispatches.items()):
            read = f'format {source} with {source_levels} levels' if source else 'nothing'
            out.append(f'  {n:5d}  {kernel} reads {read}, stores format {fmt} with {levels} levels')
    return out


def fresh_table(capture: Capture) -> list[str]:
    """Return, by process, what waited in the fresh queue at its submissions and what they named of it."""
    out = []
    for process, submissions in sorted(capture.fresh.items()):
        waiting = [w for w, _ in submissions]
        naming = sum(1 for _, n in submissions if n)
        out.append(
            f'fresh queue, pid {process}: {len(submissions)} submissions; waiting after each: min {min(waiting)} '
            f'median {_median(waiting)} max {max(waiting)}; {naming} named a waiting object '
            f'({sum(n for _, n in submissions)} objects)'
        )
    return out


def band(scale: float) -> str:
    """Return the band of a backdrop's scale by what Core Animation's capture does at it."""
    return next(name for floor, name in BANDS if scale >= floor)


def backdrop_tables(capture: Capture) -> list[str]:
    """Return what the capture says of its backdrop captures: each one's rectangle, surface and scale, or its lack."""
    out = []
    if capture.backdrops:
        out.append("backdrop captures (QuartzCore's CA_PRINT_BACKDROPS lines, all frames):")
        for (group, w, h, sw, sh, scale), n in sorted(capture.backdrops.items(), key=lambda kv: (-kv[1], kv[0])):
            out.append(f'  {n:5d}  [{w} x {h}] copied to a surface of [{sw} x {sh}] at scale {scale:g}  "{group}"')
        bands = Counter()
        for (*_, scale), n in capture.backdrops.items():
            bands[band(scale)] += n
        out.append('backdrop captures by scale: ' + ', '.join(f'{name} {bands[name]}' for _, name in BANDS))
        if capture.routes:
            out.append('compute captures: ' + ', '.join(f'{r} {n}' for r, n in sorted(capture.routes.items())))
        return out
    sizes = Counter((p.width, p.height) for f in capture.frames for p in f.passes if 'backdrop-copy' in p.offscreen)
    if sizes:
        out.append(
            f'backdrop captures: {sum(sizes.values())} backdrop-copy passes, by the surface each is drawn into; no '
            "rectangle and no scale (the capture has none of CA_PRINT_BACKDROPS' lines):"
        )
        out += [f'  {n:5d}  [{w} x {h}]' for (w, h), n in sorted(sizes.items(), key=lambda kv: (-kv[1], kv[0]))]
    return out
def report(capture: Capture, each: bool) -> str:
    frames, unparsed = capture.frames, capture.unparsed
    out = [f'{len(frames)} frames, {sum(len(f.passes) for f in frames)} pass lines']
    if capture.dropped or capture.missing:
        out.append(f'incomplete: the driver dropped {capture.dropped} lines and the archive lacks {capture.missing}')
    if unparsed:
        out.append(f'{len(unparsed)} lines the pattern does not match, the first:')
        out += [f'  {line}' for line in unparsed[:5]]
    out += pyramid_tables(capture)
    out += fresh_table(capture)
    out += backdrop_tables(capture)
    if not frames:
        return '\n'.join(out)
    counted = [f.counted for f in frames]
    out.append(f'passes a frame: min {min(counted)} median {_median(counted)} max {max(counted)}')
    reasons = sorted({p.reason for f in frames for p in f.passes})
    per = {r: [sum(1 for p in f.passes if p.reason == r and p.counted) for f in frames] for r in reasons}
    area = {r: [sum(p.blocks for p in f.passes if p.reason == r) for f in frames] for r in reasons}
    out.append('counted passes by reason (median a frame, max, median blocks of every line with the reason):')
    for r in sorted(reasons, key=lambda r: -statistics.median(per[r])):
        out.append(f'  {_median(per[r]):>5} {max(per[r]):5d} {_median(area[r]):>8}  {r}')
    groups = Counter(' '.join(p.group) for f in frames for p in f.passes if p.group)
    if groups:
        out.append('group reasons (all frames):')
        out += [f'  {n:5d}  {g}' for g, n in groups.most_common()]
    names = Counter(p.name for f in frames for p in f.passes if p.name)
    if names:
        out.append('surface or layer names (all frames):')
        out += [f'  {n:5d}  {name}' for name, n in names.most_common(15)]
    compute = sum(1 for f in frames for p in f.passes if p.kind == 'COMPUTE')
    inside = [sum(1 for p in f.passes if p.memoryless) for f in frames]
    out.append(f'compute lines {compute}; memoryless (inside an open encoder) a frame: median {_median(inside)}')
    if each:
        out += [frame_table(f) for f in frames]
    return '\n'.join(out)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('archive', help='absolute path of the pulled .logarchive, or of an ndjson file with --ndjson')
    parser.add_argument('--ndjson', action='store_true', help='read `log show --style ndjson` output instead')
    parser.add_argument('--frames', action='store_true', help='print every frame, not only the summary')
    args = parser.parse_args(argv)
    records = (
        devicerun.read_ndjson(args.archive) if args.ndjson else devicerun.log_show(args.archive, PREDICATE, None, None)
    )
    capture = parse(records)
    print(report(capture, args.frames))
    return 0 if capture.frames or capture.fresh else 1


if __name__ == '__main__':
    sys.exit(main())
