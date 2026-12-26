"""Core Animation's release-buffer contract in a recorder ring: whether the display's notifications reach it in time.

With SupportRelbufInfoCb published, Core Animation's display timer fires 500 us before its vsync time T, and
IOMFBDisplay::wait_for_relbuf_info(T) blocks the render thread in a condition wait until T unless the newest
release-buffer notification's time plus 750 us is past T. Its vsync callback then traces 0x31ca0000 (serial, T,
interval); relbuf_info_callback traces 0x31ca02b0 (swap ID, time1, time2) on Core Animation's frame-info thread. The
display traces RELBUF (swap ID, time, IOReturn, the call's ticks) for each notification it hands the family's type 7
list. Without
the key Core Animation's timer fires at T and it never waits, and the report says the contract is not offered.
"""

from __future__ import annotations

from collections import Counter

from tools.perf import ktrace
from tools.perf.compositor import RENDER
from tools.perf.source import TICK_HZ, Rec

CA_VSYNC = 0x31CA0000
CA_RELBUF = 0x31CA02B0
CVWAIT = ktrace.code(4, 0x0C, 305)  # psynch_cvwait
FRESH = int(TICK_HZ * 750 / 1_000_000)
NEAR = int(TICK_HZ * 200 / 1_000_000)  # the condition wait ends this close before the vsync callback's trace
DROPPED = 'IOMFB: dropped release buffer info'  # IOMobileGraphicsFamily's IOLog for each send that failed
FIRST = 'SwitchDisplay: first release-buffer info'


def _us(ticks: float) -> float:
    return ticks * 1e6 / TICK_HZ


def _middle(values: list[int], share: float = 0.5) -> float:
    ordered = sorted(values)
    return _us(ordered[min(len(ordered) - 1, int(len(ordered) * share))]) if ordered else 0.0


def blocks(events: list[ktrace.Event], render: int) -> list[tuple[int, int, int]]:
    """Return each vsync callback (its trace, its T) with the render thread's condition wait that ended just before it
    (0: none)."""
    waits, opened = [], 0
    for e in events:
        if e.tid != render:
            continue
        if e.id == CVWAIT and e.func == ktrace.FUNC_START:
            opened = e.ts
        elif e.id == CVWAIT and e.func == ktrace.FUNC_END and opened:
            waits.append((opened, e.ts))
            opened = 0
    out, at = [], 0
    for e in events:
        if e.id != CA_VSYNC or e.tid != render:
            continue
        while at < len(waits) and waits[at][1] < e.ts - NEAR:
            at += 1
        hit = waits[at] if at < len(waits) and waits[at][1] <= e.ts else None
        out.append((e.ts, e.args[1], hit[1] - hit[0] if hit else 0))
    return out


def lines(ring: ktrace.Ring, thread: dict[int, tuple[int, str, str]], lo: int, hi: int) -> list[str]:
    """Return whether release-buffer notifications were sent and heard in [lo, hi], and what the render thread paid."""
    render = next((t for t, (_, proc, name) in thread.items() if proc == 'backboardd' and name == RENDER), 0)
    seen = [e for e in ring.events if lo <= e.ts <= hi]
    sent = [e for e in seen if e.id == ktrace.RELBUF]
    heard = [e for e in seen if e.id == CA_RELBUF]
    if not render and not sent and not heard:
        return []
    vsyncs = blocks(seen, render) if render else []
    blocked = [b for _, _, b in vsyncs if b]
    after = f'p50 {_middle([at - t for at, t, _ in vsyncs]):.0f} us after its vsync time'
    if vsyncs and not sent and not heard and not blocked:
        return [
            f'release-buffer info: not offered; Core Animation never waits for it, and its vsync callback runs {after} '
            f'({len(vsyncs)} frames)'
        ]
    failed = sum(1 for e in sent if e.args[2])
    out = [
        f'release-buffer info: the display sent {len(sent)} ({failed} failed), Core Animation heard {len(heard)}, '
        f'over {len(vsyncs)} vsync callbacks, each {after} (negative: before)'
    ]
    if calls := [e.args[3] for e in sent if e.args[3]]:
        out.append(
            f'release-buffer info: each send took p50 {_middle(calls):.1f} us, worst {_us(max(calls)):.1f} us '
            "(the family's sender, under the display's gate)"
        )
    if vsyncs:
        out.append(
            f'release-buffer info: the render thread waited for it before {len(blocked)} of {len(vsyncs)} frames, '
            f'p50 {_middle(blocked):.0f} us, p90 {_middle(blocked, 0.9):.0f} us'
            if blocked
            else f'release-buffer info: the render thread never waited for it in {len(vsyncs)} frames'
        )
    if heard and vsyncs:
        margins, stale, k = [], 0, 0
        for at, t, _ in vsyncs:
            while k < len(heard) and heard[k].ts <= at:
                k += 1
            newest = heard[k - 1].args[1] if k else 0
            if newest and newest + FRESH > t:
                margins.append(newest + FRESH - t)
            else:
                stale += 1
        out.append(
            f'release-buffer info: the newest one heard was fresh at {len(margins)} vsync callbacks, '
            f'{_middle(margins):.0f} us inside the 750 us limit (p50); stale or missing at {stale}'
        )
    return out


def log_lines(recs: list[Rec]) -> list[str]:
    """Return what the boot's log says of release-buffer info: the display's first send and the family's drops."""
    first = next((r for r in recs if r.msg.startswith(FIRST)), None)
    drops = [r for r in recs if r.msg.startswith(DROPPED)]
    if not first and not drops:
        return []
    out = [f'{first.time:%H:%M:%S} {first.msg}' if first else 'no first-send line (not a debug 24B119 kernel)']
    if not drops:
        return [*out, 'the family logged no dropped release-buffer info']
    per_second = Counter(r.time.replace(microsecond=0) for r in drops)
    busiest, most = per_second.most_common(1)[0]
    return [
        *out,
        f'the family dropped {len(drops)} ({drops[0].time:%H:%M:%S} to {drops[-1].time:%H:%M:%S}), at most {most} in '
        f'one second ({busiest:%H:%M:%S}); a drop a frame is the family logging on the hot path',
    ]
