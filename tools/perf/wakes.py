"""How the scheduler and the idle states treated the frame's threads in a flight recorder ring.

A wake is a thread made runnable and the context switch that put it on a core. The time between them is the scheduler's
and the core's: a wake onto an idle core pays that core's exit from its idle state, one onto a busy core waits for a
preemption. A core in WFI takes the wake's interrupt in under ten microseconds. One that takes 25 or more was either
inside an interrupt handler already, which the ring shows, or coming back from power-down (C7), which only a recorder
kernel's own event says outright (IDLE_EXIT); without it the second reading is an inference.
"""

from __future__ import annotations

import bisect
from collections import Counter, defaultdict
from dataclasses import dataclass, field

from tools.perf import ktrace
from tools.perf.source import TICK_HZ

BACKBOARDD = 'backboardd'
FRAME_THREADS = (
    'com.apple.coreanimation.display.primary',
    'com.brunostjohn.switch.gm20b.submit',
    'com.brunostjohn.switch.gm20b.completion',
)
FOREGROUND_PRI = 47  # BASEPRI_FOREGROUND: a focal app's user-interactive threads
PREEMPTED = 0x7  # AST_PREEMPT | AST_QUANTUM | AST_URGENT in a switch's reason
SLOW_IPI = int(TICK_HZ * 25 / 1e6)  # a core in WFI takes a wake's interrupt well inside this
IDLE_ENDS = (
    ('ended by an interrupt', ''),
    ('ended by their timer', 'the core was back after it'),
    ('the firmware returned from at once', 'the request took'),
)


def us(ticks: float) -> float:
    return ticks * 1e6 / TICK_HZ


def centile(values: list[float], share: float) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * share))] if ordered else 0.0


@dataclass(frozen=True)
class Wake:
    tid: int
    made: int
    on: int
    cpu: int
    waker_cpu: int
    idle_for: int  # how long the core had been idle when the thread was made runnable, -1: it was busy
    interrupt: int  # when that core next took an interrupt, 0: not before the switch
    in_handler: bool = False  # that core was inside an interrupt handler when the thread was made runnable


@dataclass
class Thread:
    """One thread's stretches on a core in a window, and how each ended and began."""

    stretches: int = 0
    on_core: int = 0
    pris: Counter = field(default_factory=Counter)
    preempted_by: Counter = field(default_factory=Counter)
    requeued: list[float] = field(default_factory=list)  # preempted to back on a core
    moved: int = 0
    last_cpu: int = -1


def idle_spans(events: list[ktrace.Event]) -> dict[int, list[tuple[int, int]]]:
    """Return each core's idle periods (start, end), from the scheduler's MACH_IDLE pairs."""
    began: dict[int, int] = {}
    out: dict[int, list[tuple[int, int]]] = defaultdict(list)
    for e in events:
        if e.id != ktrace.MACH_IDLE:
            continue
        if e.func == ktrace.FUNC_START:
            began[e.cpu] = e.ts
        elif e.func == ktrace.FUNC_END and e.cpu in began:
            out[e.cpu].append((began.pop(e.cpu), e.ts))
    for cpu, ts in began.items():
        out[cpu].append((ts, events[-1].ts))
    return out


def _idle_for(spans: list[tuple[int, int]], starts: list[int], ts: int) -> int:
    i = bisect.bisect_right(starts, ts) - 1
    return ts - spans[i][0] if i >= 0 and spans[i][0] <= ts < spans[i][1] else -1


def wakes(events: list[ktrace.Event], lo: int, hi: int) -> list[Wake]:
    """Return every wake in [lo, hi] that reached a core, with the state of the core it reached."""
    spans = idle_spans(events)
    starts = {cpu: [a for a, _ in s] for cpu, s in spans.items()}
    interrupts: dict[int, list[int]] = defaultdict(list)
    ended: dict[int, list[int]] = defaultdict(list)
    pending: dict[int, tuple[int, int]] = {}
    out = []
    for e in events:
        if e.id == ktrace.INTERRUPT and e.func == ktrace.FUNC_START:
            interrupts[e.cpu].append(e.ts)
        elif e.id == ktrace.INTERRUPT and e.func == ktrace.FUNC_END:
            ended[e.cpu].append(e.ts)
        elif e.id == ktrace.MACH_MAKE_RUNNABLE and lo <= e.ts <= hi:
            pending.setdefault(e.args[0], (e.ts, e.cpu))
        elif e.id in ktrace.SWITCHES and e.args[1] in pending:
            made, waker_cpu = pending.pop(e.args[1])
            out.append((e.args[1], made, e.ts, e.cpu, waker_cpu))
    done = []
    for tid, made, on, cpu, waker_cpu in out:
        taken = interrupts[cpu]
        k = bisect.bisect_left(taken, made)
        interrupt = taken[k] if k < len(taken) and taken[k] <= on else 0
        idle_for = _idle_for(spans.get(cpu, []), starts.get(cpu, []), made)
        began = taken[k - 1] if k else 0
        in_handler = bool(began) and bisect.bisect_right(ended[cpu], made) == bisect.bisect_right(ended[cpu], began)
        done.append(Wake(tid, made, on, cpu, waker_cpu, idle_for, interrupt, in_handler))
    return done


def threads(events: list[ktrace.Event], lo: int, hi: int) -> dict[int, Thread]:
    """Return each thread's time on a core in [lo, hi]: its priority, who preempted it and how long it then waited."""
    on: dict[int, tuple[int, int]] = {}
    off_at: dict[int, int] = {}
    out: dict[int, Thread] = defaultdict(Thread)
    for e in events:
        if e.id not in ktrace.SWITCHES or not lo <= e.ts <= hi:
            continue
        old, since = on.get(e.cpu, (e.tid, lo))
        new = e.args[1]
        t = out[old]
        t.stretches += 1
        t.on_core += e.ts - since
        if e.args[0] & PREEMPTED:
            t.preempted_by[new] += 1
            off_at[old] = e.ts
        n = out[new]
        n.pris[e.args[3]] += 1
        if new in off_at:
            n.requeued.append(us(e.ts - off_at.pop(new)))
        n.moved += n.last_cpu not in {-1, e.cpu}
        n.last_cpu = e.cpu
        on[e.cpu] = (new, e.ts)
    return out


def frame_threads(named: dict[int, tuple[int, str, str]], seen: dict[int, Thread]) -> list[int]:
    """Return the render server's frame threads, then the busiest thread that ran at a focal app's priority."""
    out = [
        tid
        for name in FRAME_THREADS
        for tid, (_, proc, thread) in named.items()
        if proc == BACKBOARDD and thread == name and tid in seen
    ]
    focal = [
        (t.on_core, tid)
        for tid, t in seen.items()
        if t.pris.get(FOREGROUND_PRI) and named.get(tid, (0, BACKBOARDD, ''))[1] not in {BACKBOARDD, 'kernel_task'}
    ]
    return out + ([max(focal)[1]] if focal else [])


def _who(named: dict[int, tuple[int, str, str]], tid: int) -> str:
    pid, proc, thread = named.get(tid, (0, '?', ''))
    return f'{proc}[{pid}]' + (f' {thread.rsplit(".", 1)[-1]}' if thread else '') + f' ({tid})'


def _waits(label: str, values: list[float]) -> str:
    if not values:
        return f'{label} never'
    return (
        f'{label} {len(values)}x: p50 {centile(values, 0.5):.0f}, p99 {centile(values, 0.99):.0f}, '
        f'max {max(values):.0f} us'
    )


def thread_lines(
    named: dict[int, tuple[int, str, str]], tid: int, t: Thread, woken: list[Wake], window: int
) -> list[str]:
    """Return one thread's scheduling: priority, time on a core, waits for one, preemptions and core changes."""
    pri = ', '.join(f'{p} ({c}x)' for p, c in t.pris.most_common(2))
    by = ', '.join(f'{_who(named, w)} {c}' for w, c in t.preempted_by.most_common(3))
    returns = max(1, t.stretches - 1)
    return [
        (
            f'{_who(named, tid)}: priority {pri or "?"}; on a core {us(t.on_core) / 1000:.1f} ms '
            f'({t.on_core * 100 / max(1, window):.0f}%) in {t.stretches} stretches; '
            f'another core on {t.moved * 100 // returns}% of its returns'
        ),
        '  waited for a core: '
        + _waits('woken onto an idle one', [us(w.on - w.made) for w in woken if w.idle_for >= 0])
        + '; '
        + _waits('onto a busy one', [us(w.on - w.made) for w in woken if w.idle_for < 0])
        + '; '
        + _waits('after a preemption', t.requeued)
        + (f' (by {by})' if by else ''),
    ]


def idle_lines(events: list[ktrace.Event], found: list[Wake], lo: int, hi: int) -> list[str]:
    """Return what a wake onto an idle core cost: the interrupt's delay, and each power-down's end if recorded."""
    remote = [w for w in found if w.idle_for >= 0 and w.interrupt and w.cpu != w.waker_cpu]
    taken = [us(w.interrupt - w.made) for w in remote]
    late = [w for w in remote if w.interrupt - w.made >= SLOW_IPI]
    slow = sorted(us(w.interrupt - w.made) for w in late)
    handling = sum(w.in_handler for w in late)
    out = []
    if taken:
        out.append(
            f'wakes sent to an idle core: {len(taken)}; it took the interrupt p50 {centile(taken, 0.5):.0f}, '
            f'p99 {centile(taken, 0.99):.0f}, max {max(taken):.0f} us after; {len(slow)} of them '
            f'{us(SLOW_IPI):.0f} us or more'
            + (
                f' (p50 {centile(slow, 0.5):.0f} us), {handling} with the core inside an interrupt handler; '
                'the rest read as a core back from power-down'
                if slow
                else ''
            )
        )
    exits = [e for e in events if e.id == ktrace.IDLE_EXIT and lo <= e.ts <= hi]
    for kind, (name, cost) in enumerate(IDLE_ENDS):
        took = [us(e.args[3]) for e in exits if e.args[0] == kind]
        if took and cost:
            out.append(f'power-downs {name}: {len(took)}; {cost} p50 {centile(took, 0.5):.0f}, max {max(took):.0f} us')
        elif took:
            out.append(f'power-downs {name}: {len(took)}')
    return out


def lines(ring: ktrace.Ring, named: dict[int, tuple[int, str, str]], lo: int, hi: int) -> list[str]:
    """Return the scheduling of the frame's threads in [lo, hi] and the cost of the idle states."""
    seen = threads(ring.events, lo, hi)
    found = wakes(ring.events, lo, hi)
    picked = frame_threads(named, seen)
    if not picked:
        return []
    out = ['scheduling of the frame threads:']
    for tid in picked:
        out += ['  ' + s for s in thread_lines(named, tid, seen[tid], [w for w in found if w.tid == tid], hi - lo)]
    return out + ['  ' + s for s in idle_lines(ring.events, found, lo, hi)]
