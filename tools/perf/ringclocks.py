"""The CPU, GPU and memory clocks and the wait windows SFI holds for across a flight-recorder window.

The drivers trace a clock only when it changes (kernel/switch/include/switch/recorder_clock.h): each event carries the
value before it, so the first event of a clock in the ring says what it was from the ring's start. A clock that never
changed in the ring stood all along at the value the capture's header names (cpu_khz, gpu_khz, emc_khz, sfi). Zero is a
value no driver reported yet.
"""

from __future__ import annotations

from tools.perf import ktrace
from tools.perf.source import TICK_HZ

HEADER_KEYS = ('cpu_khz', 'gpu_khz', 'emc_khz', 'sfi')
# kernel/switch/include/switch/wait_windows.h: the SFI clock's value is the mask of windows it holds for
WAIT_WINDOWS = ('boot', 'launch', 'touch')
WAIT_RECORDED = 8  # SWITCH_WAIT_RECORDED: set with any window; without it a value is an older kernel's 1 for "on"
# The shell and the render server: waited on in every window
WAITED = ('SpringBoard', 'backboardd')


def _value(clock: int, value: int) -> str:
    if clock == 3:
        if value and not value & WAIT_RECORDED:
            return 'on (old format: a kernel from before the wait windows)'
        return '+'.join(name for bit, name in enumerate(WAIT_WINDOWS) if value >> bit & 1) or 'off'
    return f'{value / 1000:g} MHz' if value else '?'


def changes(events: list[ktrace.Event]) -> list[tuple[int, int, int, int]]:
    """Return each clock change in the ring: (time, clock, value, value before)."""
    return [
        (e.ts, e.args[0], e.args[1], e.args[2])
        for e in events
        if e.id == ktrace.CLOCK and e.args[0] < len(ktrace.CLOCKS)
    ]


def state_at(moves: list[tuple[int, int, int, int]], head: dict[str, str], t: int) -> list[int | None]:
    """Return each clock's value at mach time t.

    That is the last change before t, else the value before the first change after it, else the header's value.
    """
    out: list[int | None] = []
    for clock, key in enumerate(HEADER_KEYS):
        mine = [m for m in moves if m[1] == clock]
        before = [m for m in mine if m[0] <= t]
        if before:
            out.append(before[-1][2])
        elif mine:
            out.append(mine[0][3])
        elif key in head:
            try:
                out.append(int(head[key]))
            except ValueError:
                out.append(None)
        else:
            out.append(None)
    return out


def _thread(threads: dict[int, tuple[int, str, str]], tid: int) -> str:
    pid, proc, name = threads.get(tid, (0, '?', ''))
    return f'{proc}[{pid}]' + (f' {name}' if name else '') + f' ({tid})'


def _ranked(counts: dict) -> list:
    return sorted(counts.items(), key=lambda kv: -kv[1])


def _parks(
    ring: ktrace.Ring, threads: dict[int, tuple[int, str, str]], lo: int, hi: int
) -> tuple[dict[str, int], dict[str, int], dict[tuple[int, str], int]]:
    """Return SFI's parks in the window counted by class, by process and by thread with its class."""
    by_class: dict[str, int] = {}
    by_proc: dict[str, int] = {}
    by_thread: dict[tuple[int, str], int] = {}
    for e in ring.events:
        if e.id != ktrace.SFI_DEFER or not lo < e.ts <= hi:
            continue
        name = ktrace.SFI_CLASSES.get(e.args[1], f'class {e.args[1]:#x}')
        proc = threads.get(e.args[0], (0, '?', ''))[1]
        by_class[name] = by_class.get(name, 0) + 1
        by_proc[proc] = by_proc.get(proc, 0) + 1
        by_thread[e.args[0], name] = by_thread.get((e.args[0], name), 0) + 1
    return by_class, by_proc, by_thread


def held_lines(
    ring: ktrace.Ring, threads: dict[int, tuple[int, str, str]], head: dict[str, str], lo: int, hi: int
) -> list[str]:
    """Return what SFI parked in the window: by class, by process, and the threads parked most, each with its tid.

    A park lasts to the class's on-timer (kernel/switch/include/switch/sfi_overlay.h): 10 ms for the default classes,
    13 for utility, 16 for background. A stall of one of those lengths in something the user waits on is a parked
    thread on its path, and the thread list names the candidates. The shell and the render server are never to be
    parked, so their count is always given, and it is `unknown` when the stackshot names none of the parked threads
    or not all of them: a thread that exited before the stackshot, or a capture with no stackshot, has no process.
    A window SFI held for with no park in it is said so: a recorder whose filter lacks SFI's subclass looks the same
    as a hold that parked nobody.
    """
    by_class, by_proc, by_thread = _parks(ring, threads, lo, hi)
    if not by_class:
        moves = changes(ring.events)
        held = bool(state_at(moves, head, lo)[3]) or any(c == 3 and v for t, c, v, _ in moves if lo < t <= hi)
        return ['SFI held for a wait window here and the ring has no park in it'] if held else []

    def named(rows: list) -> str:
        return ', '.join(f'{_thread(threads, tid)} {name} {n}' for (tid, name), n in rows[:8])

    def of(rows: list, what: str = '') -> str:
        return f' (of {len(rows)}{what})' if len(rows) > 8 else ''

    procs, parked = _ranked(by_proc), _ranked(by_thread)
    waited = [row for row in parked if threads.get(row[0][0], (0, '', ''))[1] in WAITED]
    unnamed = sum(n for (tid, _), n in parked if tid not in threads)
    if waited:
        theirs = named(waited) + ': the wait windows must never park these'
    elif unnamed:
        theirs = f'unknown: the stackshot names no process for {unnamed} of the {sum(by_class.values())} parks'
    else:
        theirs = 'none'
    return [
        'SFI parks in the window (a park lasts 10 ms for default, 13 for utility, 16 for background): '
        + ', '.join(f'{name} {n}' for name, n in _ranked(by_class))
        + '; most parked: '
        + ', '.join(f'{proc} {n}' for proc, n in procs[:8])
        + of(procs, ' processes'),
        'SFI parked threads: ' + named(parked) + of(parked),
        'SFI parks of SpringBoard and backboardd: ' + theirs,
    ]


def lines(ring: ktrace.Ring, head: dict[str, str], lo: int, hi: int) -> list[str]:
    """Return the clocks at the window's start and each change inside it, in ms before hi."""
    moves = changes(ring.events)
    if not moves and not any(k in head for k in HEADER_KEYS):
        return ['clocks: not recorded (a kernel built before the recorder traced them)']
    start = state_at(moves, head, lo)
    text = ', '.join(
        f'{name} {_value(c, v) if v is not None else "?"}'
        for c, (name, v) in enumerate(zip(ktrace.CLOCKS, start, strict=True))
    )
    inside = [m for m in moves if lo < m[0] <= hi]
    out = [f'clocks at the window start: {text}' + ('' if inside else '; no change in the window')]
    if inside:
        out.append(
            'clock changes (ms before the trigger): '
            + ', '.join(
                f'{ktrace.CLOCKS[c]} {_value(c, v)} {(t - hi) * 1000 / TICK_HZ:+.1f}' for t, c, v, _ in inside[-24:]
            )
            + (f' (the last 24 of {len(inside)})' if len(inside) > 24 else '')
        )
    return out
