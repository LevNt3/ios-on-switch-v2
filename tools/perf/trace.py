"""Export a flight-recorder (.rec / .ktrace) dump as a Chrome Trace Event JSON (loadable in ui.perfetto.dev).

Emits synchronized microsecond tracks for:
  - CPU 0..N scheduling slices (non-idle threads),
  - Display pipeline frames (vsync -> swap -> present -> flip -> latch) + Frame Interval (ms) counter,
  - GPU PTIMER jobs per channel (aligned via ringframes.gpu_offset_ns) + GPU waits + ring-full waits,
  - SD card served operations and cache flushes + CPU/GPU/EMC MHz and SFI counters,
  - Active iOS process threads: UIKit UpdateCycle, CA DisplayLink/Commit/Render/ServerRecv, swap stages, VM faults,
    Disk I/O, slow syscalls/Mach traps, SFI parks, symbolized kperf stack + CPI instant markers, and wakeup flow arrows.
"""

from __future__ import annotations

import gzip
import json
import os
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

from tools.perf import dumps, ktrace, ringclocks, ringframes, swapstage, symbols, timeline
from tools.perf.compositor import RENDER
from tools.perf.source import TICK_HZ

PID_CPU = 1
PID_HW = 2
PID_PROC_OFFSET = 1000
DEFAULT_MIN_SYSCALL_US = 100.0
DEFAULT_WAKE_FLOW_US = 500.0
MAX_EXTRA_THREADS = 28

SWAP_STAGE_NAMES = {
    swapstage.SUBMIT: 'swap:submit',
    swapstage.VALIDATE: 'swap:validate',
    swapstage.KICK: 'swap:kick',
    swapstage.OFFER: 'swap:offerDirect',
    swapstage.FLIP: 'swap:completionFlip',
}


@dataclass(frozen=True)
class TraceOptions:
    before_ms: float | None = None
    after_ms: float | None = None
    min_syscall_us: float = DEFAULT_MIN_SYSCALL_US
    wake_flow_us: float = DEFAULT_WAKE_FLOW_US


@dataclass
class _EmitCtx:
    out: list[dict]
    idx: timeline.RingIndex
    names: dumps.Names
    syms: symbols.Symbols | None
    origin: int
    lo: int
    hi: int
    trig_pid: int
    opts: TraceOptions
    procs_emitted: set[int]
    tids_emitted: set[int]

    def ensure_thread(self, tid: int) -> int:
        real_pid, proc, tname = self.names.thread.get(tid, (0, '?', ''))
        ppid = PID_PROC_OFFSET + max(0, real_pid)
        if ppid not in self.procs_emitted:
            self.procs_emitted.add(ppid)
            self.out.append(_meta(ppid, 0, 'process_name', f'{proc}[{real_pid}]'))
            self.out.append(_meta(ppid, 0, 'process_sort_index', _proc_sort_index(proc, self.trig_pid, real_pid)))
        if tid not in self.tids_emitted:
            self.tids_emitted.add(tid)
            self.out.append(_meta(ppid, tid, 'thread_name', f'{tname} ({tid})' if tname else f'tid {tid}'))
        return ppid

    def add_slice(
        self, track: tuple[int, int], span: tuple[int, int], name: str, cat: str, args: dict | None = None
    ) -> None:
        ca, cb = max(span[0], self.lo), min(max(span[1], span[0] + 1), self.hi)
        if cb <= ca:
            return
        ev: dict = {
            'ph': 'X',
            'pid': track[0],
            'tid': track[1],
            'ts': _us(ca - self.origin),
            'dur': _us(cb - ca),
            'name': name,
            'cat': cat,
        }
        if args:
            ev['args'] = args
        self.out.append(ev)

    def add_instant(self, track: tuple[int, int], ts: int, name: str, cat: str, args: dict | None = None) -> None:
        ev: dict = {
            'ph': 'i',
            's': 't',
            'pid': track[0],
            'tid': track[1],
            'ts': _us(ts - self.origin),
            'name': name,
            'cat': cat,
        }
        if args:
            ev['args'] = args
        self.out.append(ev)


def _us(ticks: float) -> float:
    return round(ticks * 1e6 / TICK_HZ, 2)


def _meta(pid: int, tid: int, name: str, value: object) -> dict:
    key = 'sort_index' if name.endswith('sort_index') else 'name'
    return {'ph': 'M', 'pid': pid, 'tid': tid, 'name': name, 'args': {key: value}}


def _counter(pid: int, ts_us: float, name: str, values: dict[str, float | int]) -> dict:
    return {'ph': 'C', 'pid': pid, 'tid': 0, 'ts': ts_us, 'name': name, 'args': values}


def _select_window(events: list[ktrace.Event], head: dict[str, str], opts: TraceOptions) -> tuple[int, int]:
    first_ts, last_ts = events[0].ts, events[-1].ts
    if opts.before_ms is None and opts.after_ms is None:
        return first_ts, last_ts
    trig = ktrace.trigger(events)
    center = int(head.get('at', '0') or '0') if head.get('at') else (trig[0] if trig else last_ts)
    lo = max(first_ts, center - int(TICK_HZ * opts.before_ms / 1000.0)) if opts.before_ms is not None else first_ts
    hi = min(last_ts, center + int(TICK_HZ * opts.after_ms / 1000.0)) if opts.after_ms is not None else last_ts
    return lo, hi


def _proc_sort_index(proc: str, trig_pid: int, real_pid: int) -> int:
    if proc == 'backboardd':
        return 2
    if proc == 'SpringBoard':
        return 3
    if trig_pid and real_pid == trig_pid:
        return 4
    return 90 if proc == 'kernel_task' else 10 + (real_pid % 70)


def _select_threads(ctx: _EmitCtx, trig_tid: int) -> set[int]:
    keep: set[int] = {trig_tid} if trig_tid else set()
    for seq in (ctx.idx.ca.uikit_updates, ctx.idx.ca.commits, ctx.idx.ca.renders, ctx.idx.ca.server_recvs):
        keep.update(item.tid for item in seq if item.end >= ctx.lo and item.start <= ctx.hi)
    keep.update(
        tid
        for tid, (_, proc, tname) in ctx.names.thread.items()
        if proc == 'backboardd' and (tname == RENDER or 'gm20b' in tname)
    )
    busy = [
        (ticks, tid)
        for tid, stretches in ctx.idx.runs.items()
        if tid
        and tid not in keep
        and not (
            ctx.names.thread.get(tid, (0, '', ''))[1] == 'kernel_task'
            and ctx.names.thread.get(tid, (0, '', ''))[2].startswith('idle')
        )
        and (ticks := ktrace.on_core(stretches, ctx.lo, ctx.hi)) > 0
    ]
    busy.sort(reverse=True)
    keep.update(tid for _, tid in busy[:MAX_EXTRA_THREADS])
    return keep


def _emit_cpu_schedule(ctx: _EmitCtx) -> None:
    ctx.out.append(_meta(PID_CPU, 0, 'process_name', '01 CPU Schedule'))
    ctx.out.append(_meta(PID_CPU, 0, 'process_sort_index', 0))
    cpus_seen: set[int] = set()
    for tid, stretches in ctx.idx.runs.items():
        if not tid:
            continue
        pid, proc, tname = ctx.names.thread.get(tid, (0, '?', ''))
        if proc == 'kernel_task' and tname.startswith('idle'):
            continue
        label = f'{proc}[{pid}]' + (f' {tname.rsplit(".", 1)[-1]}' if tname else '')
        for a, b, cpu in stretches:
            if b > ctx.lo and a < ctx.hi:
                cpus_seen.add(cpu)
                ctx.add_slice((PID_CPU, cpu), (a, b), label, 'sched', {'tid': tid, 'pid': pid})
    for cpu in sorted(cpus_seen):
        ctx.out.append(_meta(PID_CPU, cpu, 'thread_name', f'CPU {cpu}'))
        ctx.out.append(_meta(PID_CPU, cpu, 'thread_sort_index', cpu))


def _emit_display_tracks(ctx: _EmitCtx) -> None:
    ctx.out.append(_meta(PID_HW, 1, 'thread_name', 'Display Frames'))
    ctx.out.append(_meta(PID_HW, 1, 'thread_sort_index', 1))
    ctx.out.append(_meta(PID_HW, 2, 'thread_name', 'Display Points'))
    ctx.out.append(_meta(PID_HW, 2, 'thread_sort_index', 2))
    prev_latch = 0
    for f in ringframes.frames(ctx.idx.events):
        start, end = f.vsync or f.swap, f.latch or f.flip or f.present_done or f.swap
        if end >= ctx.lo and start <= ctx.hi:
            fi = ctx.idx.ca.frame_info.get(f.swap_id)
            late_ms = round((fi.actual_latch - fi.target_time) * 1000 / TICK_HZ, 2) if (fi and fi.actual_latch) else 0.0
            gap_ms = round((f.latch - prev_latch) * 1000 / TICK_HZ, 2) if (f.latch and prev_latch) else 0.0
            args = {
                'swap_id': f.swap_id,
                'gpu_ms': round(sum(j.ms for j in f.jobs), 2),
                'jobs': len(f.jobs),
                'latch_gap_ms': gap_ms,
                'actual_minus_target_ms': late_ms,
            }
            ctx.add_slice(
                (PID_HW, 1), (start, end), f'Frame #{f.swap_id}' + (' LATE' if late_ms >= 8.0 else ''), 'display', args
            )
            if f.latch and prev_latch and ctx.lo <= f.latch <= ctx.hi:
                ctx.out.append(_counter(PID_HW, _us(f.latch - ctx.origin), 'Frame Interval (ms)', {'ms': gap_ms}))
        if f.latch:
            prev_latch = f.latch
    for e in ctx.idx.events:
        if ctx.lo <= e.ts <= ctx.hi and e.id in ktrace.FRAME_POINTS:
            ctx.add_instant(
                (PID_HW, 2),
                e.ts,
                ktrace.FRAME_POINTS[e.id],
                'display',
                {'arg0': hex(e.args[0]), 'arg1': hex(e.args[1])},
            )


def _emit_gpu_tracks(ctx: _EmitCtx) -> None:
    subs = ktrace.submissions(ctx.idx.events)
    offset_ns = ringframes.gpu_offset_ns(subs)
    gpu_channels: dict[int, str] = {}
    if offset_ns is not None:
        for s in subs:
            if not s.start or not s.end:
                continue
            sa, sb = ringframes.gpu_ticks(s.start, offset_ns), ringframes.gpu_ticks(s.end, offset_ns)
            if sb < ctx.lo or sa > ctx.hi:
                continue
            gpu_channels.setdefault(s.channel, ctx.names.who(s.tid).split(' (')[0])
            seq = f'#{s.first}-{s.last}' if s.first != s.last else f'#{s.last}'
            ctx.add_slice(
                (PID_HW, 10 + s.channel),
                (sa, sb),
                f'GPU {seq} ({s.ms:.2f}ms)',
                'gpu',
                {'channel': s.channel, 'compositor': s.compositor, 'submitter': ctx.names.who(s.tid)},
            )
    for ch, owner in sorted(gpu_channels.items()):
        ctx.out.append(_meta(PID_HW, 10 + ch, 'thread_name', f'GPU ch {ch} ({owner})'))
        ctx.out.append(_meta(PID_HW, 10 + ch, 'thread_sort_index', 10 + ch))
    for rw in ktrace.room_waits(ctx.idx.events):
        if rw.end >= ctx.lo and rw.start <= ctx.hi:
            ctx.add_slice((PID_HW, 10 + rw.channel), (rw.start, rw.end), f'GPU ring full ({rw.unfinished})', 'gpu')


def _emit_sd_and_clocks(ctx: _EmitCtx, head: dict[str, str]) -> None:
    sd_tid = 50
    sd_any = False
    for srv in ktrace.sd_served(ctx.idx.events):
        if ctx.lo <= srv.ts <= ctx.hi:
            sd_any = True
            start_us = max(0.0, _us(srv.ts - ctx.origin) - srv.wire_us)
            ctx.out.append(
                {
                    'ph': 'X',
                    'pid': PID_HW,
                    'tid': sd_tid,
                    'ts': start_us,
                    'dur': float(srv.wire_us),
                    'name': f'SD {"write" if srv.write else "read"} {srv.sectors // 2}KiB',
                    'cat': 'sd',
                    'args': {'lba': srv.lba, 'sectors': srv.sectors, 'owes': srv.owes},
                }
            )
    for fl in ktrace.sd_flushes(ctx.idx.events):
        if fl.end >= ctx.lo and fl.start <= ctx.hi:
            sd_any = True
            ctx.add_slice((PID_HW, sd_tid), (fl.start, fl.end), 'SD cache flush', 'sd')
    if sd_any:
        ctx.out.append(_meta(PID_HW, sd_tid, 'thread_name', 'SD Card'))
        ctx.out.append(_meta(PID_HW, sd_tid, 'thread_sort_index', 50))

    moves = ringclocks.changes(ctx.idx.events)
    for c, val in enumerate(ringclocks.state_at(moves, head, ctx.lo)):
        if val is not None:
            cname = f'{ktrace.CLOCKS[c]} MHz' if c < 3 else 'SFI Mask'
            ctx.out.append(_counter(PID_HW, _us(ctx.lo - ctx.origin), cname, {'value': val / 1000.0 if c < 3 else val}))
    for t, c, val, _ in moves:
        if ctx.lo < t <= ctx.hi:
            cname = f'{ktrace.CLOCKS[c]} MHz' if c < 3 else 'SFI Mask'
            ctx.out.append(_counter(PID_HW, _us(t - ctx.origin), cname, {'value': val / 1000.0 if c < 3 else val}))


def _emit_span_seq(
    ctx: _EmitCtx, items: list, keep_tids: set[int], label_fn: Callable[[object], tuple[str, dict | None]], cat: str
) -> None:
    for item in items:
        if item.tid in keep_tids and item.end >= ctx.lo and item.start <= ctx.hi:
            name, args = label_fn(item)
            ctx.add_slice((ctx.ensure_thread(item.tid), item.tid), (item.start, item.end), name, cat, args)


def _emit_ca_uikit_spans(ctx: _EmitCtx, keep_tids: set[int]) -> None:
    _emit_span_seq(
        ctx, ctx.idx.ca.uikit_updates, keep_tids, lambda u: ('UIKit UpdateCycle', {'model': hex(u.model_time)}), 'uikit'
    )
    _emit_span_seq(ctx, ctx.idx.ca.display_links, keep_tids, lambda _: ('CA DisplayLink', None), 'ca')
    _emit_span_seq(ctx, ctx.idx.ca.commits, keep_tids, lambda c: ('CA Commit', {'tx_seq': hex(c.tx_seq)}), 'ca')
    _emit_span_seq(ctx, ctx.idx.ca.ctx_commits, keep_tids, lambda c: ('CA ContextCommit', {'ctx': hex(c.ctx_id)}), 'ca')
    _emit_span_seq(ctx, ctx.idx.ca.server_recvs, keep_tids, lambda s: (f'CA ServerRecv pid={s.client_pid}', None), 'ca')
    _emit_span_seq(
        ctx,
        ctx.idx.ca.renders,
        keep_tids,
        lambda r: (f'CA Render swap={r.swap_id}' if r.swap_id else 'CA Render', None),
        'ca',
    )


def _emit_swap_stages(ctx: _EmitCtx, keep_tids: set[int]) -> None:
    open_stage: dict[tuple[int, int], int] = {}
    for e in ctx.idx.events:
        if e.id != swapstage.STAGE or e.tid not in keep_tids:
            continue
        key = (e.tid, e.args[0])
        if e.func == ktrace.FUNC_START:
            open_stage[key] = e.ts
        elif (
            e.func == ktrace.FUNC_END
            and (began := open_stage.pop(key, None)) is not None
            and e.ts >= ctx.lo
            and began <= ctx.hi
        ):
            name = SWAP_STAGE_NAMES.get(e.args[0], f'swap:stage{e.args[0]}')
            ctx.add_slice((ctx.ensure_thread(e.tid), e.tid), (began, e.ts), name, 'display')


def _emit_thread_kperf_and_wakes(
    ctx: _EmitCtx,
    ppid: int,
    tid: int,
    sc_by_tid: dict[int, list[timeline.SyscallSpan]],
    flow_id: int,
) -> int:
    for ts, cls_name in ctx.idx.sfi_of.get(tid, ()):
        if ctx.lo <= ts <= ctx.hi:
            ctx.add_instant((ppid, tid), ts, f'SFI park ({cls_name})', 'sfi')
    for cs in ctx.idx.cpi_samples_of.get(tid, ()):
        if not (ctx.lo <= cs.sample.ts <= ctx.hi):
            continue
        s = cs.sample
        frames = (
            [ctx.syms.kernel_addr(pc) if ctx.syms else f'k 0x{pc:x}' for pc in s.frames[:12]]
            if s.kernel
            else [ctx.names.where(tid, pc, {}, ctx.syms) for pc in s.frames[:12]]
        )
        cpi = round(cs.cycles / cs.instructions, 2) if cs.instructions else 0.0
        ctx.add_instant(
            (ppid, tid),
            s.ts,
            frames[0] if frames else 'sample',
            'kperf-k' if s.kernel else 'kperf-u',
            {'cpi': cpi, 'instructions': cs.instructions, 'cycles': cs.cycles, 'stack': frames},
        )
    min_flow_ticks = int(TICK_HZ * ctx.opts.wake_flow_us / 1e6)
    for blk in timeline.analyze_thread(ctx.idx, tid, ctx.lo, ctx.hi, sc_by_tid).blocks:
        wake_ts = blk.end - blk.wake_wait_ticks
        if blk.ticks >= min_flow_ticks and blk.waker_tid and wake_ts >= ctx.lo and blk.end <= ctx.hi:
            waker_ppid = ctx.ensure_thread(blk.waker_tid)
            ctx.out.append(
                {
                    'ph': 's',
                    'id': flow_id,
                    'pid': waker_ppid,
                    'tid': blk.waker_tid,
                    'ts': _us(wake_ts - ctx.origin),
                    'name': f'wake ({blk.cause})',
                    'cat': 'wake',
                }
            )
            ctx.out.append(
                {
                    'ph': 'f',
                    'bp': 'e',
                    'id': flow_id,
                    'pid': ppid,
                    'tid': tid,
                    'ts': _us(blk.end - ctx.origin),
                    'name': f'wake ({blk.cause})',
                    'cat': 'wake',
                }
            )
            flow_id += 1
    return flow_id


def _emit_one_thread_detail(
    ctx: _EmitCtx,
    tid: int,
    sc_by_tid: dict[int, list[timeline.SyscallSpan]],
    flow_id: int,
) -> int:
    ppid = ctx.ensure_thread(tid)
    min_sc_ticks = int(TICK_HZ * ctx.opts.min_syscall_us / 1e6)
    for sc in sc_by_tid.get(tid, ()):
        if sc.end >= ctx.lo and sc.start <= ctx.hi and sc.end - sc.start >= min_sc_ticks:
            ctx.add_slice((ppid, tid), (sc.start, sc.end), sc.name, 'mach' if sc.is_mach else 'syscall')
    for f in ctx.idx.faults_of.get(tid, ()):
        if f.end >= ctx.lo and f.start <= ctx.hi:
            ctx.add_slice((ppid, tid), (f.start, f.end), f'VM fault: {f.kind}', 'vm')
    for io in ctx.idx.disk_ios_of.get(tid, ()):
        if io.ts >= ctx.lo and io.ts - io.duration <= ctx.hi:
            op = 'pagein' if io.paging else ('read' if io.read else 'write')
            fname = io.path.rsplit('/', 1)[-1] if io.path else f'vnode 0x{io.vnode:x}'
            ctx.add_slice(
                (ppid, tid),
                (io.ts - io.duration, io.ts),
                f'IO {op}: {fname} ({io.nbytes // 1024}KiB)',
                'io',
                {'path': io.path, 'bytes': io.nbytes, 'tier': io.tier},
            )
    return _emit_thread_kperf_and_wakes(ctx, ppid, tid, sc_by_tid, flow_id)


def build_trace(
    ring: ktrace.Ring,
    names: dumps.Names,
    head: dict[str, str],
    syms: symbols.Symbols | None = None,
    *,
    options: TraceOptions | None = None,
) -> dict:
    """Build a Chrome Trace Event dict ready for json.dump and ui.perfetto.dev."""
    events = ring.events
    if not events:
        return {'traceEvents': [], 'displayTimeUnit': 'ms'}
    opts = options or TraceOptions()
    lo, hi = _select_window(events, head, opts)
    trig_tid = int(head.get('tid', '0') or '0') if head.get('tid', '').isdigit() else 0
    trig_pid = names.thread.get(trig_tid, (0, '', ''))[0] if trig_tid else 0
    ctx = _EmitCtx([], timeline.build_index(events), names, syms, lo, lo, hi, trig_pid, opts, set(), set())

    _emit_cpu_schedule(ctx)
    ctx.out.append(_meta(PID_HW, 0, 'process_name', '02 Display, GPU & Clocks'))
    ctx.out.append(_meta(PID_HW, 0, 'process_sort_index', 1))
    _emit_display_tracks(ctx)
    _emit_gpu_tracks(ctx)
    _emit_sd_and_clocks(ctx, head)

    keep_tids = _select_threads(ctx, trig_tid)
    _emit_ca_uikit_spans(ctx, keep_tids)
    _emit_swap_stages(ctx, keep_tids)
    sc_by_tid = timeline.syscalls(events, keep_tids)
    flow_id = 1
    for tid in sorted(keep_tids):
        flow_id = _emit_one_thread_detail(ctx, tid, sc_by_tid, flow_id)

    trig = ktrace.trigger(events)
    trig_ts = int(head.get('at', '0') or '0') if head.get('at') else (trig[0] if trig else 0)
    if trig_ts and lo <= trig_ts <= hi:
        reason = head.get('reason', trig[1] if trig else 'trigger')
        ctx.out.append(
            {
                'ph': 'i',
                's': 'g',
                'pid': PID_HW,
                'tid': 0,
                'ts': _us(trig_ts - lo),
                'name': f'TRIGGER: {reason}',
                'cat': 'trigger',
                'args': head,
            }
        )
    return {'traceEvents': ctx.out, 'displayTimeUnit': 'ms'}


def export_dump(
    ring_path: str,
    out_path: Path,
    kcdata_py: str | None,
    syms: symbols.Symbols | None = None,
    *,
    options: TraceOptions | None = None,
) -> tuple[int, int]:
    """Export one .rec or .ktrace dump to JSON (or .json.gz) and return (event_count, bytes_written)."""
    shot_path = ring_path if ring_path.endswith('.rec') else str(Path(ring_path).with_suffix('.kcdata'))
    ring, names, dump = dumps.load(ring_path, shot_path, kcdata_py)
    head = dump.head if dump else {}
    if syms is not None:
        with syms.kernel_of(head.get('kernel', '')):
            payload = build_trace(ring, names, head, syms, options=options)
    else:
        payload = build_trace(ring, names, head, None, options=options)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    raw = json.dumps(payload, separators=(',', ':')).encode('utf-8')
    if out_path.suffix == '.gz':
        with gzip.open(out_path, 'wb', compresslevel=6) as f:
            f.write(raw)
    else:
        out_path.write_bytes(raw)
    return len(payload['traceEvents']), os.path.getsize(out_path)
