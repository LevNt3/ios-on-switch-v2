"""Per-frame hitch dissector over flight-recorder (.rec / .ktrace) dumps.

Links every slow or missed-deadline display frame across UIKit UpdateCycle (0x2b8701e8), CA commit (0x31ca0004),
backboardd render-server (0x31ca0008), compositor render (0x31ca000c), GPU PTIMER jobs, flip, and latch, then
attributes the exact frame window to on-CPU stacks + CPI, off-CPU blocks (syscall/fault/I/O/turnstile/waker),
preemptions, clock ramps, SD wire time, and background core contention.
"""

from __future__ import annotations

import json
import os
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from pathlib import Path

from tools.perf import dumps, ktrace, ringclocks, ringframes, symbols, timeline
from tools.perf.compositor import DRIVER, RENDER, WORKER
from tools.perf.source import TICK_HZ

FRAME_MS = 1000.0 / 60.0
DEFAULT_MIN_MS = 24.0
DEFAULT_STALL_MS = 16.0
ON_TIME_TARGET_MARGIN_MS = 8.0  # 0x31ca002c target sits ~2.1 ms before vsync; >= 8 ms means >= 1 missed vsync
MIN_BLOCK_MS = 0.4
IDLE_WAIT_CAUSES = frozenset(
    {
        'sleep',
        'mach_msg2',
        'mach_msg',
        'mach_msg_overwrite',
        'kevent',
        'kevent64',
        'kevent_id',
        'kevent_qos',
        'workq_kernreturn',
        'bsdthread_ctl',
    }
)


def _ms(ticks: float) -> float:
    return ticks * 1000.0 / TICK_HZ


@dataclass(frozen=True)
class AnalyzeOptions:
    min_ms: float = DEFAULT_MIN_MS
    stall_ms: float = DEFAULT_STALL_MS
    top: int = 12
    chronological: bool = False
    include_low_cadence: bool = False
    as_json: bool = False


@dataclass
class StackEntry:
    leaf: str
    chain: str
    samples: int
    instructions: int
    cycles: int

    @property
    def cpi(self) -> float:
        return self.cycles / self.instructions if self.instructions else 0.0


@dataclass
class ThreadBreakdown:
    role: str
    tid: int
    who: str
    activity: timeline.ThreadActivity
    samples: int = 0
    instructions: int = 0
    cycles: int = 0
    top_stacks: list[StackEntry] = field(default_factory=list)

    @property
    def cpi(self) -> float:
        return self.cycles / self.instructions if self.instructions else 0.0


@dataclass
class Hitch:
    kind: str  # 'frame' or 'stall'
    cause: str
    window_lo: int
    window_hi: int
    trigger_ts: int
    swap_id: int = 0
    latch_gap_ms: float = 0.0
    late_ms: float = 0.0
    missed_vsyncs: int = 0
    dropped_flip: bool = False
    uikit_ms: float = 0.0
    uikit_who: str = ''
    commit_ms: float = 0.0
    server_recv_ms: float = 0.0
    render_ms: float = 0.0
    gpu_ms: float = 0.0
    gpu_jobs: int = 0
    gpu_detail: str = ''
    present_ms: float = 0.0
    flip_from_render_ms: float = 0.0
    latch_from_render_ms: float = 0.0
    threads: list[ThreadBreakdown] = field(default_factory=list)
    clocks_text: str = ''
    clock_changes: list[str] = field(default_factory=list)
    other_cores: list[tuple[str, float]] = field(default_factory=list)
    sd_text: str = ''
    pagein_kib: int = 0
    gpu_waits: int = 0
    room_waits: int = 0

    @property
    def severity_ms(self) -> float:
        if self.kind == 'stall':
            return _ms(self.window_hi - self.window_lo)
        return max(self.latch_gap_ms, self.missed_vsyncs * FRAME_MS, self.render_ms + self.gpu_ms)


@dataclass
class _RingCtx:
    idx: timeline.RingIndex
    names: dumps.Names
    head: dict[str, str]
    syms: symbols.Symbols | None
    sc_by_tid: dict[int, list[timeline.SyscallSpan]]
    moves: list[tuple[int, int, int, int]]
    served: list[ktrace.SdServed]
    flushes: list[ktrace.SdFlush]
    gpu_waits: list[ktrace.GpuWait]
    room_waits: list[ktrace.RoomWait]
    trig_ts: int
    render_tid: int
    worker_tid: int

    def ensure_syscalls(self, tid: int) -> None:
        if tid and tid not in self.sc_by_tid:
            self.sc_by_tid.update(timeline.syscalls(self.idx.events, {tid}))

    def thread_breakdown(self, role: str, tid: int, lo: int, hi: int) -> ThreadBreakdown:
        self.ensure_syscalls(tid)
        act = timeline.analyze_thread(self.idx, tid, lo, hi, self.sc_by_tid)
        nsamp, inst, cyc, top_stacks = _symbolize_samples(self, tid, lo, hi)
        return ThreadBreakdown(role, tid, self.names.who(tid), act, nsamp, inst, cyc, top_stacks)


def _symbolize_samples(ctx: _RingCtx, tid: int, lo: int, hi: int) -> tuple[int, int, int, list[StackEntry]]:
    mine = [cs for cs in ctx.idx.cpi_samples_of.get(tid, ()) if lo <= cs.sample.ts <= hi]
    chosen = [cs for cs in mine if not cs.sample.kernel] or mine
    if not chosen:
        return 0, 0, 0, []
    total_i = sum(cs.instructions for cs in chosen)
    total_c = sum(cs.cycles for cs in chosen)
    grouped: dict[tuple[str, str], list[int]] = defaultdict(lambda: [0, 0, 0])
    for cs in chosen:
        frames = (
            [ctx.syms.kernel_addr(pc) if ctx.syms else f'k 0x{pc:x}' for pc in cs.sample.frames[:4]]
            if cs.sample.kernel
            else [ctx.names.where(tid, pc, {}, ctx.syms) for pc in cs.sample.frames[:4]]
        )
        bucket = grouped[(frames[0], ' < '.join(frames))]
        bucket[0] += 1
        bucket[1] += cs.instructions
        bucket[2] += cs.cycles
    ranked = sorted(grouped.items(), key=lambda kv: (-kv[1][0], -kv[1][2]))[:4]
    return len(chosen), total_i, total_c, [StackEntry(leaf, ch, n, i, c) for (leaf, ch), (n, i, c) in ranked]


def _clock_context(ctx: _RingCtx, lo: int, hi: int) -> tuple[str, list[str], bool]:
    labels = []
    for c, (cname, val) in enumerate(zip(ktrace.CLOCKS, ringclocks.state_at(ctx.moves, ctx.head, lo), strict=True)):
        if val is None:
            continue
        if c == 3:
            text = (
                '+'.join(w for bit, w in enumerate(ringclocks.WAIT_WINDOWS) if val >> bit & 1)
                if val & ringclocks.WAIT_RECORDED
                else ('on' if val else 'off')
            )
            labels.append(f'SFI {text or "off"}')
        else:
            labels.append(f'{cname} {val / 1000:g} MHz' if val else f'{cname} ?')
    changes: list[str] = []
    ramped = False
    for t, c, val, prev in [m for m in ctx.moves if lo < m[0] <= hi][:8]:
        ramped = ramped or (c in (0, 1) and bool(prev) and val > prev)
        unit = f'{val / 1000:g} MHz' if c < 3 else f'0x{val:x}'
        changes.append(f'{ktrace.CLOCKS[c]}->{unit} (+{_ms(t - lo):.1f}ms)')
    return ', '.join(labels), changes, ramped


def _other_cores(ctx: _RingCtx, exclude_tids: set[int], lo: int, hi: int) -> list[tuple[str, float]]:
    min_ticks = int(TICK_HZ * 1.0 / 1000)
    busy = []
    for tid, stretches in ctx.idx.runs.items():
        if not tid or tid in exclude_tids:
            continue
        _, proc, tname = ctx.names.thread.get(tid, (0, '', ''))
        if proc == 'kernel_task' and tname.startswith('idle'):
            continue
        if (ticks := ktrace.on_core(stretches, lo, hi)) >= min_ticks:
            busy.append((ctx.names.who(tid), _ms(ticks)))
    busy.sort(key=lambda kv: -kv[1])
    return busy[:4]


def _sd_context(ctx: _RingCtx, lo: int, hi: int) -> tuple[str, int]:
    in_s = [s for s in ctx.served if lo <= s.ts <= hi]
    in_f = [f for f in ctx.flushes if f.end >= lo and f.start <= hi]
    in_io = [io for io in ctx.idx.disk_ios if io.paging and io.ts >= lo and io.ts - io.duration <= hi]
    parts = []
    if in_s:
        parts.append(f'{len(in_s)} ops ({sum(s.wire_us for s in in_s) / 1000.0:.1f}ms wire)')
    if in_f:
        parts.append(f'{len(in_f)} flushes ({sum(_ms(f.end - f.start) for f in in_f):.1f}ms)')
    pagein_kib = sum(io.nbytes for io in in_io) // 1024
    if pagein_kib:
        parts.append(f'{pagein_kib} KiB page-in')
    return ', '.join(parts), pagein_kib


def _classify_missed_vsync(h: Hitch, render_bd: ThreadBreakdown | None, ramped: bool) -> str:
    ren_cpu = _ms(render_bd.activity.on_cpu_ticks) if render_bd else h.render_ms
    ren_blk = _ms(render_bd.activity.blocked_ticks) if render_bd else 0.0
    ren_pre = _ms(render_bd.activity.preempted_ticks) if render_bd else 0.0
    cause = 'dvfs-ramp' if ramped else 'late-vsync'
    if h.room_waits:
        cause = 'gpu-ring-full'
    elif h.gpu_waits and h.gpu_ms >= 6.0:
        cause = 'gpu-wait'
    elif (h.gpu_ms >= 9.0 or h.present_ms >= 9.0) and h.gpu_ms >= ren_cpu:
        cause = 'dvfs-ramp' if ramped and h.gpu_ms >= 10.0 else 'gpu-bound'
    elif ren_pre >= 4.0 and ren_pre >= ren_cpu:
        cause = 'compositor-preempted'
    elif ren_blk >= 4.0 and ren_blk > ren_cpu:
        cause = 'compositor-blocked'
    elif h.render_ms >= 7.0:
        cause = 'compositor+gpu' if h.gpu_ms >= 6.0 else 'compositor-cpu'
    return cause


def _classify_app_gap(h: Hitch, app_bd: ThreadBreakdown | None, app_window_ms: float) -> str:
    if app_bd is None:
        return 'low-cadence'
    act = app_bd.activity
    cpu_ms, pre_ms = _ms(act.on_cpu_ticks), _ms(act.preempted_ticks)
    pagein_ms = sum(_ms(b.ticks) for b in act.blocks if b.cause.startswith(('vm-fault:page-in', 'disk-')))
    non_idle_blk = sum(_ms(b.ticks) for b in act.blocks if b.cause not in IDLE_WAIT_CAUSES)
    if act.sfi_parks:
        cause = 'app-sfi-parked'
    elif pre_ms >= 4.0 and pre_ms >= cpu_ms:
        cause = 'app-preempted'
    elif pagein_ms >= 4.0:
        cause = 'app-pagein-io'
    elif max(h.uikit_ms, h.commit_ms) >= 8.0 or (cpu_ms >= 8.0 and cpu_ms >= non_idle_blk):
        cause = 'app-cpu' if cpu_ms >= non_idle_blk else 'app-blocked'
    elif non_idle_blk >= 6.0:
        cause = 'app-blocked'
    elif h.latch_gap_ms >= DEFAULT_MIN_MS and (cpu_ms + pre_ms + non_idle_blk) < max(6.0, app_window_ms * 0.25):
        cause = 'low-cadence'
    else:
        cause = 'app-cpu' if cpu_ms >= 5.0 else 'app-blocked'
    return cause


def _match_render(renders: list[timeline.CaRender], f: ringframes.Frame) -> timeline.CaRender | None:
    return next((r for r in renders if r.swap_id and r.swap_id == f.swap_id), None) or next(
        (r for r in renders if r.start <= f.swap <= r.end), None
    )


def _pick_app_thread(
    ctx: _RingCtx,
    fi: timeline.CaFrameInfo | None,
    lo: int,
    hi: int,
) -> tuple[int, timeline.UiUpdate | None, timeline.CaCommit | None]:
    ui_m = cm_m = None
    if fi and fi.model_time:
        uis = [u for u in ctx.idx.ca.uikit_updates if u.model_time == fi.model_time and u.start <= hi]
        cms = [c for c in ctx.idx.ca.commits if c.model_time == fi.model_time and c.start <= hi]
        ui_m = max(uis, key=lambda u: u.end - u.start, default=None)
        cm_m = max(cms, key=lambda c: c.end - c.start, default=None)
    if ui_m is None:
        ui_m = max(
            (u for u in ctx.idx.ca.uikit_updates if u.end >= lo and u.start <= hi),
            key=lambda u: u.end - u.start,
            default=None,
        )
    if cm_m is None:
        cm_m = max(
            (c for c in ctx.idx.ca.commits if c.end >= lo and c.start <= hi),
            key=lambda c: c.end - c.start,
            default=None,
        )
    if ui_m is not None or cm_m is not None:
        return (ui_m.tid if ui_m else cm_m.tid), ui_m, cm_m  # type: ignore[union-attr]
    best = max(
        (
            (ktrace.on_core(s, lo, hi), tid)
            for tid, s in ctx.idx.runs.items()
            if (proc := ctx.names.thread.get(tid, (0, '', ''))[1]) and proc not in {'backboardd', 'kernel_task'}
        ),
        default=(0, 0),
    )
    return (best[1] if best[0] else 0), None, None


def _dissect_frame(
    ctx: _RingCtx,
    f: ringframes.Frame,
    prev_latched: ringframes.Frame | None,
    prev_swap: ringframes.Frame | None,
    opts: AnalyzeOptions,
) -> Hitch | None:
    fi = ctx.idx.ca.frame_info.get(f.swap_id)
    latch_gap_ms = _ms(f.latch - prev_latched.latch) if (f.latch and prev_latched and prev_latched.latch) else 0.0
    swap_gap_ms = _ms(f.swap - prev_swap.swap) if prev_swap else 0.0
    late_ms = _ms(fi.actual_latch - fi.target_time) if (fi and fi.actual_latch and fi.target_time) else 0.0
    missed_vsync = late_ms >= ON_TIME_TARGET_MARGIN_MS
    dropped_flip = bool(f.flip and not f.latch and f.present)
    if not (
        latch_gap_ms >= opts.min_ms or missed_vsync or dropped_flip or (not f.latch and swap_gap_ms >= opts.min_ms)
    ):
        return None

    ren = _match_render(ctx.idx.ca.renders, f)
    r_start = ren.start if ren else (f.jobs[0].kicked if f.jobs else f.swap)
    r_end = ren.end if ren else f.swap
    win_lo = (
        prev_latched.latch
        if (prev_latched and prev_latched.latch < r_start)
        else max(ctx.idx.first_ts, r_start - int(TICK_HZ * 0.05))
    )
    win_hi = max(f.latch or f.flip or f.present_done or r_end, r_end)
    app_hi = r_start if r_start > win_lo else win_hi
    app_tid, ui_m, cm_m = _pick_app_thread(ctx, fi, win_lo, app_hi)
    win_lo = min(win_lo, ui_m.start if ui_m else win_lo, cm_m.start if cm_m else win_lo)

    threads_out: list[ThreadBreakdown] = []
    app_bd = None
    if app_tid:
        app_end = min(win_hi, max(cm_m.end if cm_m else 0, ui_m.end if ui_m else 0, app_hi))
        app_bd = ctx.thread_breakdown('app', app_tid, win_lo, app_end)
        threads_out.append(app_bd)
    ren_bd = (
        ctx.thread_breakdown('compositor', ren.tid if ren else ctx.render_tid, r_start, r_end)
        if ((ren.tid if ren else ctx.render_tid) and r_end > r_start)
        else None
    )
    if ren_bd:
        threads_out.append(ren_bd)
    if ctx.worker_tid and r_end > r_start:
        wk_hi = max(r_end, f.present_done or r_end)
        if _ms(ktrace.on_core(ctx.idx.runs.get(ctx.worker_tid, []), r_start, wk_hi)) >= 2.0:
            threads_out.append(ctx.thread_breakdown('submit-worker', ctx.worker_tid, r_start, wk_hi))

    clocks_text, clock_changes, ramped = _clock_context(ctx, win_lo, win_hi)
    sd_text, pagein_kib = _sd_context(ctx, win_lo, win_hi)
    gpu_detail = ', '.join(
        f'ch {j.channel} #{f"{j.first}-{j.last}" if j.first != j.last else j.last} {j.ms:.1f}ms' for j in f.jobs
    )
    srv_ms = (
        sum(_ms(s.end - s.start) for s in ctx.idx.ca.server_recvs if s.tx_seq == cm_m.tx_seq and s.start <= r_start)
        if cm_m
        else 0.0
    )
    h = Hitch(
        kind='frame',
        cause='',
        window_lo=win_lo,
        window_hi=win_hi,
        trigger_ts=ctx.trig_ts,
        swap_id=f.swap_id,
        latch_gap_ms=latch_gap_ms or swap_gap_ms,
        late_ms=late_ms,
        missed_vsyncs=max(1, round((late_ms - 2.1) / FRAME_MS)) if missed_vsync else 0,
        dropped_flip=dropped_flip,
        uikit_ms=_ms(ui_m.end - ui_m.start) if ui_m else 0.0,
        uikit_who=ctx.names.who(ui_m.tid) if ui_m else '',
        commit_ms=_ms(cm_m.end - cm_m.start) if cm_m else 0.0,
        server_recv_ms=srv_ms,
        render_ms=_ms(r_end - r_start) if r_end > r_start else 0.0,
        gpu_ms=sum(j.ms for j in f.jobs),
        gpu_jobs=len(f.jobs),
        gpu_detail=gpu_detail,
        present_ms=_ms(f.present_done - f.present) if (f.present and f.present_done >= f.present) else 0.0,
        flip_from_render_ms=_ms(f.flip - r_start) if (f.flip and f.flip >= r_start) else 0.0,
        latch_from_render_ms=_ms(f.latch - r_start) if (f.latch and f.latch >= r_start) else 0.0,
        threads=threads_out,
        clocks_text=clocks_text,
        clock_changes=clock_changes,
        other_cores=_other_cores(ctx, {tb.tid for tb in threads_out}, win_lo, win_hi),
        sd_text=sd_text,
        pagein_kib=pagein_kib,
        gpu_waits=sum(1 for w in ctx.gpu_waits if win_lo <= w.ts <= win_hi),
        room_waits=sum(1 for w in ctx.room_waits if w.end >= win_lo and w.start <= win_hi),
    )
    h.cause = (
        _classify_missed_vsync(h, ren_bd, ramped)
        if (missed_vsync or dropped_flip)
        else _classify_app_gap(h, app_bd, _ms(app_hi - win_lo))
    )
    return h if (opts.include_low_cadence or h.cause != 'low-cadence') else None


def _collect_stalls(ctx: _RingCtx, covered: list[tuple[int, int]], stall_ms: float) -> list[Hitch]:
    stall_ticks = int(TICK_HZ * stall_ms / 1000.0)
    raw = [('uikit-update', u.tid, u.start, u.end) for u in ctx.idx.ca.uikit_updates if u.end - u.start >= stall_ticks]
    raw.extend(('ca-commit', c.tid, c.start, c.end) for c in ctx.idx.ca.commits if c.end - c.start >= stall_ticks)
    if ctx.head.get('reason') == 'hang' and ctx.head.get('tid', '').isdigit():
        val_ms = min(500, max(50, int(ctx.head.get('value', '100') or '100')))
        raw.append(
            (
                'hang-trigger',
                int(ctx.head['tid']),
                max(ctx.idx.first_ts, ctx.trig_ts - int(TICK_HZ * val_ms / 1000.0)),
                ctx.trig_ts,
            )
        )
    out: list[Hitch] = []
    for label, tid, slo, shi in raw:
        if any(a <= slo and shi <= b for a, b in covered):
            continue
        bd = ctx.thread_breakdown(label, tid, slo, shi)
        act = bd.activity
        pagein_ms = sum(_ms(b.ticks) for b in act.blocks if b.cause.startswith(('vm-fault:page-in', 'disk-')))
        if act.sfi_parks:
            cause = 'app-sfi-parked'
        elif pagein_ms >= 4.0:
            cause = 'app-pagein-io'
        elif _ms(act.preempted_ticks) >= max(4.0, _ms(act.on_cpu_ticks)):
            cause = 'app-preempted'
        else:
            cause = 'app-blocked' if _ms(act.blocked_ticks) > _ms(act.on_cpu_ticks) else 'app-cpu'
        clocks_text, clock_changes, _ = _clock_context(ctx, slo, shi)
        sd_text, pagein_kib = _sd_context(ctx, slo, shi)
        out.append(
            Hitch(
                kind='stall',
                cause=cause,
                window_lo=slo,
                window_hi=shi,
                trigger_ts=ctx.trig_ts,
                uikit_ms=_ms(shi - slo) if label == 'uikit-update' else 0.0,
                uikit_who=ctx.names.who(tid),
                commit_ms=_ms(shi - slo) if label == 'ca-commit' else 0.0,
                threads=[bd],
                clocks_text=clocks_text,
                clock_changes=clock_changes,
                other_cores=_other_cores(ctx, {tid}, slo, shi),
                sd_text=sd_text,
                pagein_kib=pagein_kib,
            )
        )
        covered.append((slo, shi))
    return out


def analyze_ring(
    ring: ktrace.Ring,
    names: dumps.Names,
    head: dict[str, str],
    syms: symbols.Symbols | None = None,
    *,
    options: AnalyzeOptions | None = None,
) -> list[Hitch]:
    """Dissect every slow/missed-deadline display frame and standalone app/compositor stall in a ring."""
    events = ring.events
    if not events:
        return []
    opts = options or AnalyzeOptions()
    idx = timeline.build_index(events)
    trig = ktrace.trigger(events)
    trig_ts = int(head.get('at', '0') or '0') if head.get('at') else (trig[0] if trig else events[-1].ts)
    render_tid = next((t for t, (_, proc, nm) in names.thread.items() if proc == 'backboardd' and nm == RENDER), 0)
    worker_tid = next((t for t, (_, proc, nm) in names.thread.items() if proc == 'backboardd' and nm == WORKER), 0)
    tids = {t for t in (render_tid, worker_tid) if t} | {
        t for t, (_, proc, nm) in names.thread.items() if proc == 'backboardd' and nm.startswith(DRIVER)
    }
    tids.update(x.tid for seq in (idx.ca.uikit_updates, idx.ca.commits, idx.ca.renders) for x in seq)
    if head.get('tid', '').isdigit():
        tids.add(int(head['tid']))
    ctx = _RingCtx(
        idx=idx,
        names=names,
        head=head,
        syms=syms,
        sc_by_tid=timeline.syscalls(events, tids) if tids else {},
        moves=ringclocks.changes(events),
        served=ktrace.sd_served(events),
        flushes=ktrace.sd_flushes(events),
        gpu_waits=ktrace.gpu_waits(events),
        room_waits=ktrace.room_waits(events),
        trig_ts=trig_ts,
        render_tid=render_tid,
        worker_tid=worker_tid,
    )
    hitches: list[Hitch] = []
    covered: list[tuple[int, int]] = []
    prev_latched = prev_swap = None
    for f in ringframes.frames(events):
        if (h := _dissect_frame(ctx, f, prev_latched, prev_swap, opts)) is not None:
            hitches.append(h)
            covered.append((h.window_lo, h.window_hi))
        if f.latch:
            prev_latched = f
        prev_swap = f
    hitches.extend(_collect_stalls(ctx, covered, opts.stall_ms))
    return hitches


def _format_block(b: timeline.OffCpuBlock, names: dumps.Names) -> str:
    dur = _ms(b.ticks)
    if b.kind == 'preempted':
        return f'{dur:.1f}ms preempted by {names.who(b.preempted_by) if b.preempted_by else "?"}'
    if b.kind == 'sfi-parked':
        return f'{dur:.1f}ms {b.cause}'
    parts = [f'{dur:.1f}ms {b.cause}']
    if b.detail:
        parts.append(f'({b.detail})')
    if b.inheritor_tid:
        parts.append(f'behind {names.who(b.inheritor_tid)}')
    if b.waker_tid:
        wait = f' +{_ms(b.wake_wait_ticks):.1f}ms q' if _ms(b.wake_wait_ticks) >= 0.2 else ''
        parts.append(f'woken by {names.who(b.waker_tid)}{wait}')
    return ' '.join(parts)


def _format_frame_header(rank: int, h: Hitch) -> list[str]:
    at_ms = _ms(h.window_hi - h.trigger_ts)
    if h.kind != 'frame':
        return [
            f'\nSTALL #{rank} [{h.cause}] {h.threads[0].role} {_ms(h.window_hi - h.window_lo):.1f}ms at {at_ms:+.1f}ms'
        ]
    late = (
        f' missed={h.missed_vsyncs} vsyncs (actual-target {h.late_ms:+.1f}ms)'
        if h.missed_vsyncs
        else (' dropped-flip' if h.dropped_flip else f' actual-target {h.late_ms:+.1f}ms')
    )
    lines = [f'\nHITCH #{rank} [{h.cause}] swap={h.swap_id} gap={h.latch_gap_ms:.1f}ms{late} at {at_ms:+.1f}ms']
    stages = [
        text
        for cond, text in (
            (h.uikit_ms, f'UIKit {h.uikit_ms:.1f}ms'),
            (h.commit_ms, f'commit {h.commit_ms:.1f}ms'),
            (h.server_recv_ms >= 0.1, f'recv {h.server_recv_ms:.1f}ms'),
            (h.render_ms, f'render {h.render_ms:.1f}ms'),
            (
                h.gpu_jobs or h.present_ms,
                (f'GPU {h.gpu_ms:.1f}ms ({h.gpu_jobs} jobs)' if h.gpu_jobs else f'present {h.present_ms:.1f}ms')
                + (f' / present {h.present_ms:.1f}ms' if (h.present_ms and h.gpu_jobs) else ''),
            ),
            (h.flip_from_render_ms, f'flip +{h.flip_from_render_ms:.1f}ms'),
            (h.latch_from_render_ms, f'latch +{h.latch_from_render_ms:.1f}ms'),
        )
        if cond
    ]
    if stages:
        lines.append('  pipeline: ' + ' -> '.join(stages))
    if h.gpu_detail:
        extra = [
            t for c, t in ((h.gpu_waits, f'{h.gpu_waits} gpu-waits'), (h.room_waits, f'{h.room_waits} ring-full')) if c
        ]
        lines.append('  gpu jobs: ' + h.gpu_detail + (f' [{", ".join(extra)}]' if extra else ''))
    return lines


def _format_thread(tb: ThreadBreakdown, names: dumps.Names) -> list[str]:
    act = tb.activity
    cpi_str = (
        f' | CPI {tb.cpi:.2f} ({tb.instructions / 1e6:.1f}M inst, {tb.samples}s)'
        if tb.instructions
        else (f' | {tb.samples} samples' if tb.samples else '')
    )
    out = [
        f'  {tb.role} {tb.who}: CPU {_ms(act.on_cpu_ticks):.1f}ms, '
        f'blocked {_ms(act.blocked_ticks):.1f}ms, preempted {_ms(act.preempted_ticks):.1f}ms'
        + (f', wake-q {_ms(act.runnable_wait_ticks):.1f}ms' if _ms(act.runnable_wait_ticks) >= 0.3 else '')
        + (f', SFI {act.sfi_parks}x' if act.sfi_parks else '')
        + cpi_str
    ]
    if big := sorted((b for b in act.blocks if _ms(b.ticks) >= MIN_BLOCK_MS), key=lambda b: -b.ticks)[:4]:
        out.append('    off-cpu: ' + '; '.join(_format_block(b, names) for b in big))
    if tb.top_stacks:
        out.append(
            '    stacks: '
            + ' | '.join(
                f'{se.samples}x{f" CPI {se.cpi:.1f}" if se.instructions else ""} {se.chain}' for se in tb.top_stacks[:3]
            )
        )
    return out


def format_hitches(
    label: str,
    hitches: list[Hitch],
    names: dumps.Names,
    *,
    top: int = 12,
    chronological: bool = False,
) -> str:
    """Render a compact, high-signal per-frame hitch diagnosis report."""
    if not hitches:
        return f'# {label}: no hitches found\n'
    summary = ', '.join(f'{k} {v}' for k, v in Counter(h.cause for h in hitches).most_common())
    out = [f'# {label}: {len(hitches)} hitches ({summary})']
    ordered = sorted(hitches, key=lambda h: h.window_lo if chronological else -h.severity_ms)
    for rank, h in enumerate(ordered[:top], 1):
        out.extend(_format_frame_header(rank, h))
        for tb in h.threads:
            out.extend(_format_thread(tb, names))
        sys_parts = [
            text
            for cond, text in (
                (h.clocks_text, h.clocks_text),
                (h.clock_changes, 'ramps: ' + ', '.join(h.clock_changes)),
                (h.other_cores, 'other cores: ' + ', '.join(f'{w} {m:.1f}ms' for w, m in h.other_cores)),
                (h.sd_text, 'SD: ' + h.sd_text),
            )
            if cond
        ]
        if sys_parts:
            out.append('  system: ' + ' | '.join(sys_parts))
    return '\n'.join(out) + '\n'


def to_json_dict(label: str, hitches: list[Hitch], names: dumps.Names) -> dict:
    return {
        'source': label,
        'total_hitches': len(hitches),
        'by_cause': dict(Counter(h.cause for h in hitches)),
        'hitches': [
            {
                'kind': h.kind,
                'cause': h.cause,
                'swap_id': h.swap_id,
                'latch_gap_ms': round(h.latch_gap_ms, 2),
                'late_ms': round(h.late_ms, 2),
                'missed_vsyncs': h.missed_vsyncs,
                'uikit_ms': round(h.uikit_ms, 2),
                'commit_ms': round(h.commit_ms, 2),
                'render_ms': round(h.render_ms, 2),
                'gpu_ms': round(h.gpu_ms, 2),
                'threads': [
                    {
                        'role': tb.role,
                        'who': tb.who,
                        'cpu_ms': round(_ms(tb.activity.on_cpu_ticks), 2),
                        'blocked_ms': round(_ms(tb.activity.blocked_ticks), 2),
                        'preempted_ms': round(_ms(tb.activity.preempted_ticks), 2),
                        'cpi': round(tb.cpi, 2),
                        'samples': tb.samples,
                        'off_cpu': [
                            _format_block(b, names)
                            for b in sorted(tb.activity.blocks, key=lambda x: -x.ticks)[:4]
                            if _ms(b.ticks) >= MIN_BLOCK_MS
                        ],
                        'stacks': [
                            {'samples': s.samples, 'cpi': round(s.cpi, 2), 'chain': s.chain} for s in tb.top_stacks[:3]
                        ],
                    }
                    for tb in h.threads
                ],
                'clocks': h.clocks_text,
                'other_cores': [{'who': w, 'ms': round(m, 2)} for w, m in h.other_cores],
                'sd': h.sd_text,
            }
            for h in sorted(hitches, key=lambda x: -x.severity_ms)
        ],
    }


def analyze_path(
    target: str,
    kcdata_py: str | None,
    syms: symbols.Symbols | None,
    *,
    options: AnalyzeOptions | None = None,
) -> str:
    """Analyze a single .rec/.ktrace dump or a directory of dumps."""
    opts = options or AnalyzeOptions()
    p = Path(target)
    pairs = (
        [(str(p), str(p) if p.suffix == '.rec' else str(p.with_suffix('.kcdata')))]
        if p.is_file()
        else dumps.find(target)
    )
    if not pairs:
        return f'no recorder dumps found in {target}\n'
    out_parts: list[str] = []
    json_items: list[dict] = []
    for ring_path, shot_path in pairs:
        try:
            ring, names, dump = dumps.load(ring_path, shot_path, kcdata_py)
        except (ValueError, OSError) as exc:
            out_parts.append(f'# {os.path.basename(ring_path)}: unreadable ({exc})\n')
            continue
        head = dump.head if dump else {}
        if syms is not None:
            with syms.kernel_of(head.get('kernel', '')):
                hs = analyze_ring(ring, names, head, syms, options=opts)
        else:
            hs = analyze_ring(ring, names, head, None, options=opts)
        label = os.path.basename(ring_path)
        if opts.as_json:
            json_items.append(to_json_dict(label, hs, names))
        else:
            out_parts.append(format_hitches(label, hs, names, top=opts.top, chronological=opts.chronological))
    if opts.as_json:
        return json.dumps(json_items if len(json_items) != 1 else json_items[0], indent=2) + '\n'
    return '\n'.join(out_parts)
