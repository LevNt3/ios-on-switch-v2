"""The render server's frames in a flight recorder ring: when a frame's GPU work left, and what its thread did after.

A frame is the render thread's stretches on a core, joined where one began within GAP of the one before or where one
of the Metal driver's threads woke it: that block was a wait for the driver, not for the next vsync. A frame that waits
for the driver after its first submission is encoded after its commit. Submissions in more than one group mean more
than one commit in the frame, or a late frame that ran into the next: with no gap between them the ring cannot tell.
"""

from __future__ import annotations

from dataclasses import dataclass

from tools.perf import ktrace
from tools.perf.source import TICK_HZ

RENDER = 'com.apple.coreanimation.display.primary'
WORKER = 'com.brunostjohn.switch.gm20b.submit'
DRIVER = 'com.brunostjohn.switch.gm20b.'
GAP = int(TICK_HZ * 4 / 1000)
SHORTEST = int(TICK_HZ / 1000)  # a wake that renders nothing is no frame
APART = int(TICK_HZ * 2 / 1000)  # submissions further apart are of another commit


@dataclass(frozen=True)
class Frame:
    start: int
    end: int
    ran: int  # the render thread on a core
    waited: int  # blocked until a driver thread woke it
    first: int  # its first submission, 0: none
    submissions: int
    groups: int  # of submissions less than APART from the one before
    ran_after: int  # on a core from its first submission on
    worker_before: int  # the submit worker on a core before that submission, and from it to the next frame
    worker_after: int


def submissions(events: list[ktrace.Event], worker: int) -> tuple[list[int], bool]:
    """Return when the submit worker handed work to the kernel, and whether those are its SUBMIT events.

    A ring whose kernel logs no SUBMIT has its Mach message traps instead: its kernel calls, a promise among them.
    """
    kicked = [e.ts for e in events if e.id == ktrace.SUBMIT and e.tid == worker]
    if kicked:
        return kicked, True
    return [e.ts for e in events if e.id == ktrace.MACH_MSG2 and e.func == ktrace.FUNC_START and e.tid == worker], False


def frames(events: list[ktrace.Event], render: int, worker: int, driver: set[int]) -> list[Frame]:
    runs = ktrace.runs(events)
    wakes = [(e.ts, e.tid) for e in events if e.id == ktrace.MACH_MAKE_RUNNABLE and e.args[0] == render]
    groups: list[list[tuple[int, int]]] = []
    waits: list[int] = []
    at = 0
    for a, b, _ in sorted(s for s in runs.get(render, []) if s[1] > s[0]):
        end = groups[-1][-1][1] if groups else None
        waker = None
        while at < len(wakes) and wakes[at][0] <= a:
            if end is None or wakes[at][0] >= end:
                waker = wakes[at][1]
            at += 1
        if end is not None and (waker in driver or a - end < GAP):
            waits[-1] += a - end if waker in driver else 0
            groups[-1].append((a, b))
        else:
            groups.append([(a, b)])
            waits.append(0)
    kicked, _ = submissions(events, worker)
    worked = runs.get(worker, [])
    out = []
    for i, group in enumerate(groups):
        start, end = group[0][0], group[-1][1]
        following = groups[i + 1][0][0] if i + 1 < len(groups) else events[-1].ts
        mine = [ts for ts in kicked if start <= ts < following]
        first = mine[0] if mine else 0
        out.append(
            Frame(
                start,
                end,
                sum(b - a for a, b in group),
                waits[i],
                first,
                len(mine),
                sum(1 for k, ts in enumerate(mine) if not k or ts - mine[k - 1] >= APART),
                sum(max(0, b - max(a, first)) for a, b in group) if first else 0,
                ktrace.on_core(worked, start, first) if first else 0,
                ktrace.on_core(worked, first, following) if first else 0,
            )
        )
    return [f for f in out if f.ran >= SHORTEST]


def _ms(ticks: float) -> float:
    return ticks * 1000 / TICK_HZ


def _middle(values: list[int]) -> float:
    return _ms(sorted(values)[len(values) // 2]) if values else 0.0


def lines(ring: ktrace.Ring, thread: dict[int, tuple[int, str, str]], lo: int, hi: int) -> list[str]:
    """Return the render server's frames that began in [lo, hi], or nothing where the ring names no render thread."""
    render = next((t for t, (_, proc, name) in thread.items() if proc == 'backboardd' and name == RENDER), 0)
    worker = next((t for t, (_, proc, name) in thread.items() if proc == 'backboardd' and name == WORKER), 0)
    if not render or not worker:
        return []
    driver = {t for t, (_, proc, name) in thread.items() if proc == 'backboardd' and name.startswith(DRIVER)}
    seen = [f for f in frames(ring.events, render, worker, driver) if lo <= f.start <= hi]
    if not seen:
        return ['render server: no frame began in the window']
    what = 'GPU submission' if submissions(ring.events, worker)[1] else 'kernel call of the submit worker'
    out = [
        (
            f'render server: {len(seen)} frames; render thread on a core {_middle([f.ran for f in seen]):.1f} ms, '
            f'waiting for the driver {_middle([f.waited for f in seen]):.1f} ms (medians; longest wait '
            f'{_ms(max(f.waited for f in seen)):.1f} ms)'
        )
    ]
    if kicked := [f for f in seen if f.first]:
        out.append(
            f'render server: first {what} {_middle([f.first - f.start for f in kicked]):.1f} ms into its frame; '
            f'after it the render thread ran {_middle([f.ran_after for f in kicked]):.1f} ms and was off a core '
            f'{_middle([f.end - f.first - f.ran_after for f in kicked]):.1f} ms; submit worker on a core '
            f'{_middle([f.worker_before for f in kicked]):.1f} ms before it, '
            f'{_middle([f.worker_after for f in kicked]):.1f} ms after (medians of {len(kicked)}); '
            f'{sum(1 for f in kicked if f.groups > 1)} had submissions in more than one group'
        )
    return out
