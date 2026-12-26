"""Cycles per instruction from a flight recorder ring: kperf's thread instruction and cycle counts on each sample.

A recorder kernel samples with SAMPLER_TH_INSCYC (kernel/switch/recorder/sample.c), so each sample of a running thread
logs PERF_TI_INSCYCDATA: the thread's cumulative instructions and cycles from recount (CONFIG_PERVASIVE_CPI), then the
same two for performance cores. A thread's counts over a window are its last reading in the window less its first, so
a window needs two samples of it. Rings recorded before the sampler had it carry no such events and get no lines.
"""

from __future__ import annotations

from collections import defaultdict
from dataclasses import dataclass

from tools.perf import ktrace
from tools.perf.compositor import RENDER

PROCESSES = 3  # the busiest processes whose main thread gets a line
KERNEL = 'kernel_task'


@dataclass(frozen=True)
class Reading:
    ts: int
    instructions: int
    cycles: int


@dataclass(frozen=True)
class Counts:
    instructions: int
    cycles: int
    samples: int

    @property
    def cpi(self) -> float:
        return self.cycles / self.instructions if self.instructions else 0.0


def readings(events: list[ktrace.Event]) -> dict[int, list[Reading]]:
    """Each thread's counter readings, oldest first."""
    out: dict[int, list[Reading]] = defaultdict(list)
    for e in events:
        if e.id == ktrace.PERF_TI_INSCYC:
            out[e.tid].append(Reading(e.ts, e.args[0], e.args[1]))
    return out


def counts(thread: list[Reading], lo: int, hi: int) -> Counts | None:
    """Return a thread's instructions and cycles between its first and last reading in [lo, hi], or None."""
    inside = [r for r in thread if lo <= r.ts <= hi]
    if len(inside) < 2:
        return None
    first, last = inside[0], inside[-1]
    if last.instructions < first.instructions or last.cycles < first.cycles:
        return None
    return Counts(last.instructions - first.instructions, last.cycles - first.cycles, len(inside))


def _chosen(events: list[ktrace.Event], threads: dict[int, tuple[int, str, str]], lo: int, hi: int) -> list[int]:
    """Return the render thread, then the main thread (lowest thread id) of each busiest process in the window."""
    busy: dict[int, int] = defaultdict(int)
    first_tid: dict[int, int] = {}
    for tid, stretches in ktrace.runs(events).items():
        pid, proc, _ = threads.get(tid, (0, '', ''))
        if not proc or proc == KERNEL:
            continue
        busy[pid] += ktrace.on_core(stretches, lo, hi)
    for tid, (pid, _, _) in threads.items():
        first_tid[pid] = min(tid, first_tid.get(pid, tid))
    out = [tid for tid, (_, _, name) in threads.items() if name == RENDER]
    out += [first_tid[pid] for pid in sorted(busy, key=lambda p: -busy[p])[:PROCESSES] if pid in first_tid]
    return list(dict.fromkeys(out))


def lines(ring: ktrace.Ring, threads: dict[int, tuple[int, str, str]], lo: int, hi: int) -> list[str]:
    """One line of counts and cycles per instruction per chosen thread over [lo, hi]; none for a ring without them."""
    by_thread = readings(ring.events)
    if not by_thread:
        return []
    parts = []
    for tid in _chosen(ring.events, threads, lo, hi):
        c = counts(by_thread.get(tid, []), lo, hi)
        if c is None:
            continue
        _, proc, name = threads.get(tid, (0, '?', ''))
        who = f'{proc} {name}' if name == RENDER else f'{proc} main'
        if c.instructions == 0:
            parts.append(f'{who} NO INSTRUCTIONS COUNTED over {c.cycles / 1e6:.1f} M cycles ({c.samples} samples)')
        else:
            parts.append(f'{who} {c.cpi:.2f} ({c.instructions / 1e6:.1f} M instructions, {c.samples} samples)')
    if not parts:
        return ['cycles per instruction: no thread sampled twice in the window']
    return ['cycles per instruction: ' + '; '.join(parts)]
