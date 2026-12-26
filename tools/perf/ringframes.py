"""The compositor's frames in a flight-recorder ring: each swap with its GPU jobs and its timeline points.

The display's frame timeline (drivers/TegraDisplayFlip/SwitchFrameTimeline.h) and the GPU's job ring
(drivers/TegraGM20B/SwitchGpuJobRing.h) are tracepoints in the same ring. A frame is one swap of the render server: the
compositor's submissions kicked since the swap before it, each with its time on the GPU, then the swap's present (the
GPU's copy or plane hand-off), the GPU's completion of it, window A's flip and latch, and its frame ticket once it was
on screen.

The GPU stamps its jobs in PTIMER units, not mach time. The ring places them by the interrupt pass that saw each job
end: the smallest gap between a job's end stamp and that pass is taken as the clocks' offset, so a GPU time is late by
at most that pass's own latency.
"""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass, field

from tools.perf import ktrace
from tools.perf.source import TICK_HZ

SHOWN = 12  # the frames a dossier lists, newest last


@dataclass
class Frame:
    swap: int  # mach time of the render server's swap
    tid: int
    ticket: int
    swap_id: int  # Core Animation's swap ID (FrameUpdate's swap_id)
    jobs: list[ktrace.Submission] = field(default_factory=list)
    vsync: int = 0
    present: int = 0
    gpu_sequence: int = 0
    present_done: int = 0
    flip: int = 0
    latch: int = 0
    shown: int = 0


def gpu_offset_ns(subs: list[ktrace.Submission]) -> float | None:
    """Return mach ns less GPU ns: the least gap from a job's end stamp to the pass that saw it end."""
    gaps = [s.ts * 1e9 / TICK_HZ - s.end / ktrace.PTIMER_PER_NS for s in subs if s.end]
    return min(gaps) if gaps else None


def gpu_ticks(ptimer: int, offset_ns: float) -> int:
    return int((ptimer / ktrace.PTIMER_PER_NS + offset_ns) * TICK_HZ / 1e9)


def _first(
    events: list[ktrace.Event], debugid: int, after: int, match: Callable[[ktrace.Event], bool] | None = None
) -> ktrace.Event | None:
    for e in events:
        if e.id == debugid and e.ts >= after and (match is None or match(e)):
            return e
    return None


def frames(events: list[ktrace.Event]) -> list[Frame]:
    """Return the ring's swaps in order, each with its compositor submissions and its points."""
    out = [Frame(e.ts, e.tid, e.args[0], e.args[1] & 0xFFFFFFFF) for e in events if e.id == ktrace.SWAP]
    if not out:
        return out
    subs = sorted((s for s in ktrace.submissions(events) if s.compositor and s.kicked), key=lambda s: s.kicked)
    before = 0
    i = 0
    for f in out:
        while i < len(subs) and subs[i].kicked <= f.swap:
            if subs[i].kicked > before:
                f.jobs.append(subs[i])
            i += 1
        before = f.swap
    points = [e for e in events if e.id in ktrace.FRAME_POINTS]
    prev_flip = 0
    for n, f in enumerate(out):
        start = f.jobs[0].kicked if f.jobs else f.swap
        vsyncs = [e.ts for e in points if e.id == ktrace.VSYNC and e.ts <= start]
        f.vsync = vsyncs[-1] if vsyncs else 0
        until = out[n + 1].swap if n + 1 < len(out) else None
        present = _first(points, ktrace.PRESENT, f.swap, lambda e, f=f: _same(e.args[1], e.args[2], f))
        if present is not None and not (until is not None and present.ts > until and not f.ticket):
            f.present, f.gpu_sequence = present.ts, present.args[0]
            done = _first(points, ktrace.PRESENT_DONE, present.ts, lambda e, f=f: e.args[0] == f.gpu_sequence)
            f.present_done = done.ts if done else 0
            anchor = present.ts
            flip_limit = None
        else:
            anchor = f.swap
            flip_limit = until
        shown = _first(points, ktrace.FRAME_TICKET, anchor, lambda e, f=f: _same(e.args[0], e.args[1], f))
        if shown is not None and (until is None or f.ticket or shown.ts <= until):
            f.shown = shown.ts
        flip_bound = f.shown if f.shown else flip_limit
        flip_after = max(anchor, prev_flip + 1) if prev_flip else anchor
        flip = _first(
            points,
            ktrace.FLIP,
            flip_after,
            (lambda e, hi=flip_bound: e.ts <= hi) if flip_bound is not None else None,
        )
        f.flip = flip.ts if flip else 0
        if f.flip:
            prev_flip = f.flip
            surf = flip.args[0]
            next_flip = _first(points, ktrace.FLIP, f.flip + 1)
            latch = _first(points, ktrace.LATCH, f.flip)
            if (
                latch is not None
                and (next_flip is None or latch.ts < next_flip.ts)
                and (not surf or not latch.args[0] or latch.args[0] == surf)
                and (not f.shown or latch.ts <= f.shown)
            ):
                f.latch = latch.ts
    return out


def _same(ticket: int, swap_id: int, f: Frame) -> bool:
    return ticket == f.ticket if f.ticket else (swap_id & 0xFFFFFFFF) == f.swap_id


def _ms(ticks: int) -> float:
    return ticks * 1000 / TICK_HZ


def _at(t: int, origin: int) -> str:
    return f'{_ms(t - origin):+.1f}' if t else '-'


def describe(f: Frame, offset_ns: float | None, passes: dict[int, int], trigger: int) -> str:
    jobs = []
    for s in f.jobs:
        seqnos = f'{s.first}-{s.last}' if s.last != s.first else f'{s.last}'
        ran = (
            f'ran {_at(gpu_ticks(s.start, offset_ns), f.swap)}..{_at(gpu_ticks(s.end, offset_ns), f.swap)}'
            if offset_ns is not None
            else 'ran'
        )
        jobs.append(f'ch {s.channel} #{seqnos} kicked {_at(s.kicked, f.swap)} {ran} ({s.ms:.2f} ms)')
    gpu_ms = sum(s.ms for s in f.jobs)
    n = passes.get(f.swap_id)
    return (
        f'swap {f.swap_id} at {_ms(f.swap - trigger):+.1f} ms: vsync {_at(f.vsync, f.swap)}; '
        f'{len(f.jobs)} GPU jobs, {gpu_ms:.2f} ms'
        + (f', {n} passes (FrameUpdate)' if n is not None else '')
        + (': ' + ', '.join(jobs) if jobs else '')
        + f'; present {_at(f.present, f.swap)}, done {_at(f.present_done, f.swap)}, flip {_at(f.flip, f.swap)}, '
        f'latch {_at(f.latch, f.swap)}, on screen {_at(f.shown, f.swap)}'
    )


def lines(ring: ktrace.Ring, lo: int, hi: int, trigger: int, passes: dict[int, int] | None = None) -> list[str]:
    """Return the frames swapped in [lo, hi], newest last: swaps in ms from the trigger, points from their swap."""
    events = ring.events
    if not any(e.id in ktrace.FRAME_POINTS or e.id == ktrace.GPU_JOB for e in events):
        return ['frames: the ring holds no frame timeline or GPU job tracepoints (a kernel built without them)']
    all_frames = frames(events)
    inside = [f for f in all_frames if lo <= f.swap <= hi]
    if not inside:
        return [f'frames: none swapped in the window ({len(all_frames)} in the ring)']
    offset = gpu_offset_ns(ktrace.submissions(events))
    shown = inside[-SHOWN:]
    out = [
        f'frames: {len(inside)} swapped in the window, the last {len(shown)} below (swaps in ms from the trigger, the '
        "rest from each frame's swap; GPU times "
        + ('placed by the interrupt pass that saw them end)' if offset is not None else 'not placed: no job ended)')
    ]
    out += ['  ' + describe(f, offset, passes or {}, trigger) for f in shown]
    return out
