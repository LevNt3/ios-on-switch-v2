"""The render server's swap submits in a recorder ring, split into the display driver's parts and the family's.

A kernel with the stage tracepoints (drivers/NativeMobileDisplay/SwitchSwapStage.h) writes START and END around the
whole submit (stage 1, our swap_submit filter), validateSwap (2), every kickSwapQueue (3), offerDirect (4: the direct
slot and the GPU backing's snapshot) and offerWithCompletionFlip (5: the scanout copy and the flip it arms). On the
submitting thread they nest: a kick or offer inside a submit is that submit's. The family's share is the
submit less our parts; the rest of the Mach trap around it (the 1844-byte swap message) is IPC and the user client.
"""

from __future__ import annotations

from dataclasses import dataclass, field

from tools.perf import ktrace
from tools.perf.compositor import RENDER
from tools.perf.source import TICK_HZ

STAGE = ktrace.code(6, 18, 0x3FA)
SUBMIT, VALIDATE, KICK, OFFER, FLIP = 1, 2, 3, 4, 5
SWAP_MESSAGE = 1844  # the swap's Mach message: kern_SwapEnd's selector 5 with its 0x6e0-byte structure


@dataclass
class Submit:
    start: int
    end: int
    trap: int = 0  # the Mach trap around it, 0: not in the ring
    parts: dict[int, int] = field(default_factory=dict)  # stage -> ticks inside this submit

    def ours(self) -> int:
        return self.parts.get(VALIDATE, 0) + self.parts.get(KICK, 0)


def _us(ticks: float) -> float:
    return ticks * 1e6 / TICK_HZ


def _middle(values: list[int], share: float = 0.5) -> float:
    ordered = sorted(values)
    return _us(ordered[min(len(ordered) - 1, int(len(ordered) * share))]) if ordered else 0.0


def submits(events: list[ktrace.Event], tid: int) -> list[Submit]:
    """Return the thread's submits with the ticks each of our stages took inside it (outermost of each kind only)."""
    out: list[Submit] = []
    open_at: dict[int, list[int]] = {}
    current: Submit | None = None
    trap_at = 0
    for e in events:
        if e.tid != tid:
            continue
        if (e.debugid >> 16) == ktrace.DBG_MACH_SC_PREFIX and ((e.debugid >> 2) & 0x3FFF) == 47:
            if e.func == ktrace.FUNC_START:
                trap_at = e.ts if _size(e) == SWAP_MESSAGE else 0
            elif e.func == ktrace.FUNC_END and trap_at and out and out[-1].start >= trap_at and not out[-1].trap:
                out[-1].trap = e.ts - trap_at
                trap_at = 0
            continue
        if e.id != STAGE:
            continue
        stage = e.args[0]
        if e.func == ktrace.FUNC_START:
            open_at.setdefault(stage, []).append(e.ts)
            if stage == SUBMIT and len(open_at[stage]) == 1:
                current = Submit(e.ts, 0)
        elif e.func == ktrace.FUNC_END and open_at.get(stage):
            began = open_at[stage].pop()
            if stage == SUBMIT and not open_at[stage] and current:
                current.end = e.ts
                out.append(current)
                current = None
            elif current and not open_at[stage]:
                current.parts[stage] = current.parts.get(stage, 0) + e.ts - began
    return out


def _size(e: ktrace.Event) -> int:
    return e.args[2] >> 32 & 0xFFFF if e.args[2] >> 32 else e.args[1] >> 32 & 0xFFFF


def lines(ring: ktrace.Ring, thread: dict[int, tuple[int, str, str]], lo: int, hi: int) -> list[str]:
    """Return the split of the render thread's swap submits that began in [lo, hi], or nothing without the stages."""
    render = next((t for t, (_, proc, name) in thread.items() if proc == 'backboardd' and name == RENDER), 0)
    if not render:
        return []
    seen = [s for s in submits(ring.events, render) if lo <= s.start <= hi]
    if not seen:
        return []
    total = [s.end - s.start for s in seen]
    family = [s.end - s.start - s.ours() for s in seen]
    trapped = [s for s in seen if s.trap]
    out = [
        f'swap submit: {len(seen)} on the render thread, p50 {_middle(total):.0f} us, '
        f'p90 {_middle(total, 0.9):.0f} us; '
        f'validateSwap p50 {_middle([s.parts.get(VALIDATE, 0) for s in seen]):.0f} us, kick p50 '
        f'{_middle([s.parts.get(KICK, 0) for s in seen]):.0f} us, the family p50 {_middle(family):.0f} us',
        f'swap submit: in the kick, offerDirect p50 {_middle([s.parts.get(OFFER, 0) for s in seen]):.0f} us, of which '
        f'the completion flip p50 {_middle([s.parts.get(FLIP, 0) for s in seen]):.0f} us; the rest of the offer is the '
        'direct slot and the GPU backing snapshot',
    ]
    if trapped:
        out.append(
            f'swap submit: the Mach trap around it p50 {_middle([s.trap for s in trapped]):.0f} us, of which IPC and '
            f'the user client p50 {_middle([s.trap - (s.end - s.start) for s in trapped]):.0f} us'
        )
    return out
