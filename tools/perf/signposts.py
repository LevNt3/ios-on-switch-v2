"""Apple's stall signposts per window: the app's update cycle and commit beside the compositor's render and GPU spans.

UIKit's UpdateSequence (UpdateCycle.Stalls) and Core Animation's Commit (Transaction.Stalls) are events stamped at
their end, with their start in the message's begin_time. Core Animation's FrameUpdate (IOMFBServer.Stalls) is one event
per stalled frame: base_mct is the frame's start, FrameRender and FrameGPUExecute pack each stage's start and end as
32-bit tick offsets from it (start << 32 | end), and FrameLifetimeInterval's low word is the frame's whole life. args2's
low word is the refresh period in ticks. Its bits 32-47 count something that tracks pass_cost at about 700 a unit and
reads 105-118 in Control Center; the report takes it as the frame's render passes, an inference. The signpost's ID
packs update_seed and swap_id; its low word is taken as the swap ID the display's swap tracepoint carries, also an
inference until one capture shows both.

These categories fire only for stalled frames and slow commits, so every row describes the slow ones.
"""

from __future__ import annotations

import re
import struct
from collections import Counter, defaultdict
from dataclasses import dataclass
from datetime import datetime, timedelta

from tools.perf.recfile import quantile
from tools.perf.source import Rec, ms
from tools.perf.windows import Window

FIELD = re.compile(r'(\w+)=(0x[0-9a-fA-F]+|-?\d+)')
BEGIN = re.compile(r'begin_time#_##_#(\d+)##')
CONTRIBUTORS = re.compile(r"contributors='([0-9A-Fa-f ]*)'")
APP_ROWS = (('UpdateSequence', 'UpdateCycle.Stalls', 'update cycle'), ('Commit', 'Transaction.Stalls', 'commit'))
BURST_GAP = timedelta(seconds=2)
BURST_MIN = 5  # stalls a burst needs to get its own rows
TOP_APPS = 6


@dataclass(frozen=True)
class FrameStall:
    time: datetime
    swap_id: int
    life: int  # ticks, from base_mct
    render: tuple[int, int]  # ticks from base_mct; (0, 0): not reported
    gpu: tuple[int, int]
    passes: int
    cost: int
    period: int  # ticks
    contributors: tuple[int, ...]  # the pids whose layers the frame drew


@dataclass(frozen=True)
class AppSpan:
    time: datetime
    proc: str
    kind: str
    ticks: int


def _fields(msg: str) -> dict[str, int]:
    return {k: int(v, 0) for k, v in FIELD.findall(msg)}


def _pair(packed: int) -> tuple[int, int]:
    return packed >> 32, packed & 0xFFFFFFFF


def _contributors(msg: str) -> tuple[int, ...]:
    m = CONTRIBUTORS.search(msg)
    if not m:
        return ()
    raw = bytes.fromhex(m[1].replace(' ', ''))
    return tuple(struct.unpack_from('<I', raw, i)[0] for i in range(0, len(raw) - 15, 16))


def frame_stalls(recs: list[Rec]) -> list[FrameStall]:
    out = []
    for r in recs:
        if r.name != 'FrameUpdate' or r.category != 'IOMFBServer.Stalls':
            continue
        f = _fields(r.msg)
        args2 = f.get('args2', 0)
        out.append(
            FrameStall(
                r.time,
                r.ident & 0xFFFFFFFF,
                f.get('FrameLifetimeInterval', 0) & 0xFFFFFFFF,
                _pair(f.get('FrameRender', 0)),
                _pair(f.get('FrameGPUExecute', 0)),
                (args2 >> 32) & 0xFFFF,
                f.get('pass_cost', 0),
                args2 & 0xFFFFFFFF,
                _contributors(r.msg),
            )
        )
    return out


def app_spans(recs: list[Rec]) -> list[AppSpan]:
    out = []
    for r in recs:
        for name, category, kind in APP_ROWS:
            if r.name == name and r.category == category and (m := BEGIN.search(r.msg)) and r.mach >= int(m[1]):
                out.append(AppSpan(r.time, r.proc, kind, r.mach - int(m[1])))
    return out


def passes_by_swap(recs: list[Rec]) -> dict[int, int]:
    """Return each stalled frame's render passes (inferred) by its swap ID (inferred), for the recorder's frames."""
    return {f.swap_id: f.passes for f in frame_stalls(recs) if f.swap_id}


def bursts(frames: list[FrameStall]) -> list[Window]:
    """Return runs of stalled frames less than BURST_GAP apart, as windows: a scene's stalls without a mark for it."""
    out: list[Window] = []
    start = last = None
    count = 0
    for f in frames:
        if last is not None and f.time - last >= BURST_GAP:
            out.append(Window('burst', f'{count} stalls', start, last))
            start, count = None, 0
        start = start or f.time
        last = f.time
        count += 1
    if start is not None and last is not None:
        out.append(Window('burst', f'{count} stalls', start, last))
    return out


def _spread(values: list[float], digits: int = 1) -> str:
    return f'p50 {quantile(values, 0.5):.{digits}f} p90 {quantile(values, 0.9):.{digits}f} max {max(values):.{digits}f}'


def window_lines(w: Window, frames: list[FrameStall], apps: list[AppSpan], names: dict[int, str]) -> list[str]:
    mine = [f for f in frames if w.holds(f.time)]
    spans = [a for a in apps if w.holds(a.time)]
    if not mine and not spans:
        return []
    head = f'{w.kind} {w.name} {w.start:%H:%M:%S}-{w.end:%H:%M:%S} ({w.ms / 1000:.1f} s): {len(mine)} stalled frames'
    out = [head]
    rendered = [f for f in mine if f.render[1]]
    if rendered:
        period = Counter(f.period for f in mine).most_common(1)[0][0]
        gpu = [f for f in rendered if f.gpu[1]]
        slow = [f for f in gpu if period and f.gpu[1] - f.render[0] > period]
        out.append(
            '  compositor (ms): wait before render '
            + _spread([ms(f.render[0]) for f in rendered])
            + '; render span '
            + _spread([ms(f.render[1] - f.render[0]) for f in rendered])
            + (
                '; GPU span '
                + _spread([ms(f.gpu[1] - f.gpu[0]) for f in gpu])
                + f'; render start to GPU end over a period in {len(slow)} of {len(gpu)}'
                if gpu
                else ''
            )
            + '; passes (inferred) '
            + _spread([float(f.passes) for f in rendered], 0)
        )
    by: dict[tuple[str, str], list[float]] = defaultdict(list)
    for a in spans:
        by[(a.proc, a.kind)].append(ms(a.ticks))
    for (proc, kind), values in sorted(by.items(), key=lambda kv: -sum(kv[1]))[:TOP_APPS]:
        out.append(f'  {proc} {kind}: {len(values)}, ms ' + _spread(values))
    drawn = Counter(names.get(pid, str(pid)) for f in mine for pid in f.contributors)
    if drawn:
        out.append('  layers from: ' + ', '.join(f'{k} {v}' for k, v in drawn.most_common(TOP_APPS)))
    return out


def section(recs: list[Rec], windows: list[Window]) -> list[str]:
    frames = frame_stalls(recs)
    apps = app_spans(recs)
    out = ['', "## Stalled frames by window (Apple's signposts)"]
    if not frames and not apps:
        return [*out, 'no FrameUpdate, UpdateSequence or Commit stall signposts in the archive']
    names = {r.pid: r.proc for r in recs if r.pid}
    runs = bursts(frames)
    shown = [w for w in runs if sum(1 for f in frames if w.holds(f.time)) >= BURST_MIN]
    for w in [*shown, *windows]:
        out += window_lines(w, frames, apps, names)
    if len(shown) < len(runs):
        out.append(f'bursts of under {BURST_MIN} stalled frames, not listed: {len(runs) - len(shown)}')
    return out
