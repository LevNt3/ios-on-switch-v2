"""Fine-grained per-frame and per-thread timeline decoders over a flight-recorder ring.

Decodes Core Animation (0x31ca*), UIKit (0x2b87*), BSD syscalls, Mach traps, turnstile waits, thread off-CPU blocks
(with active kernel cause and waker), and per-sample CPI deltas so `hitches.py` and `trace.py` share one source of
truth.
"""

from __future__ import annotations

import bisect
from collections import Counter, defaultdict
from dataclasses import dataclass, field

from tools.perf import ktrace, ringcpi
from tools.perf.source import TICK_HZ
from tools.perf.wakes import PREEMPTED

# QuartzCore window-server/client tracepoints (class 0x31, subclass 0xca)
CA_COMMIT = ktrace.code(0x31, 0xCA, 0x01)
CA_SERVER_RECV = ktrace.code(0x31, 0xCA, 0x02)
CA_RENDER = ktrace.code(0x31, 0xCA, 0x03)
CA_FRAME_INFO = ktrace.code(0x31, 0xCA, 0x0B)
CA_RENDER_SWAP = ktrace.code(0x31, 0xCA, 0x21)
CA_DISPLAY_LINK = ktrace.code(0x31, 0xCA, 0x34)
CA_CTX_COMMIT = ktrace.code(0x31, 0xCA, 0x77)

# UIKit update-cycle tracepoint (class 0x2b, subclass 0x87)
UIKIT_UPDATE = ktrace.code(0x2B, 0x87, 0x7A)

# Turnstile heap operations (bsd/sys/kdebug.h DBG_TURNSTILE = 53 = 0x35)
TS_THREAD_WAITQ_ADD = ktrace.code(0x35, 0x10, 0x01)
TS_THREAD_WAITQ_REM = ktrace.code(0x35, 0x10, 0x02)
TS_ADDED_TO_THREAD = ktrace.code(0x35, 0x10, 0x07)

BSD_SYSCALL_NAMES: dict[int, str] = {
    3: 'read',
    4: 'write',
    5: 'open',
    6: 'close',
    7: 'wait4',
    20: 'getpid',
    33: 'access',
    47: 'getgid',
    54: 'ioctl',
    73: 'munmap',
    74: 'mprotect',
    75: 'madvise',
    92: 'fcntl',
    95: 'fsync',
    116: 'gettimeofday',
    136: 'mkdir',
    153: 'pread',
    154: 'pwrite',
    169: 'csops',
    186: 'thread_selfcounts',
    197: 'mmap',
    202: 'sysctl',
    220: 'getattrlist',
    221: 'setattrlist',
    294: 'shared_region_check_np',
    295: 'shared_region_map_np',
    301: 'psynch_mutexwait',
    302: 'psynch_mutexdrop',
    303: 'psynch_cvbroad',
    304: 'psynch_cvsignal',
    305: 'psynch_cvwait',
    306: 'psynch_rw_rdlock',
    307: 'psynch_rw_wrlock',
    336: 'proc_info',
    338: 'stat64',
    339: 'fstat64',
    340: 'lstat64',
    344: 'getdirentries64',
    360: 'bsdthread_create',
    363: 'kevent',
    366: 'bsdthread_register',
    368: 'workq_kernreturn',
    369: 'kevent64',
    372: 'thread_selfid',
    374: 'kevent_qos',
    375: 'kevent_id',
    381: '__mac_syscall',
    396: 'read_nocancel',
    397: 'write_nocancel',
    398: 'open_nocancel',
    399: 'close_nocancel',
    400: 'wait4_nocancel',
    401: 'recvmsg_nocancel',
    402: 'sendmsg_nocancel',
    403: 'recvfrom_nocancel',
    404: 'accept_nocancel',
    405: 'msync_nocancel',
    406: 'fcntl_nocancel',
    407: 'select_nocancel',
    408: 'fsync_nocancel',
    423: 'semwait_signal_nocancel',
    430: 'fileport_makeport',
    436: 'shared_region_map_and_slide_np',
    441: 'guarded_open_np',
    442: 'guarded_close_np',
    443: 'guarded_kqueue_np',
    461: 'getattrlistbulk',
    463: 'openat',
    466: 'faccessat',
    478: 'bsdthread_ctl',
    483: 'csrctl',
    484: 'guarded_open_dprotected_np',
    485: 'guarded_write_np',
    486: 'guarded_pwrite_np',
    494: 'persona',
    515: 'ulock_wait',
    516: 'ulock_wake',
    527: 'ntp_adjtime',
    536: 'shared_region_map_and_slide_2_np',
    538: 'task_inspect_for_pid',
    544: 'ulock_wait2',
}

MACH_TRAP_NAMES: dict[int, str] = {
    10: 'mach_vm_allocate',
    11: 'mach_vm_purgable_control',
    12: 'mach_vm_deallocate',
    14: 'mach_vm_protect',
    15: 'mach_vm_map',
    16: 'mach_port_allocate',
    18: 'mach_port_deallocate',
    19: 'mach_port_mod_refs',
    22: 'mach_port_insert_member',
    23: 'mach_port_extract_member',
    24: 'mach_port_construct',
    25: 'mach_port_destruct',
    26: 'mach_reply_port',
    27: 'thread_self',
    28: 'task_self',
    29: 'host_self',
    31: 'mach_msg',
    32: 'mach_msg_overwrite',
    33: 'semaphore_signal',
    34: 'semaphore_signal_all',
    35: 'semaphore_signal_thread',
    36: 'semaphore_wait',
    37: 'semaphore_wait_signal',
    38: 'semaphore_timedwait',
    39: 'semaphore_timedwait_signal',
    44: 'task_name_for_pid',
    45: 'task_for_pid',
    46: 'pid_for_task',
    47: 'mach_msg2',
    51: 'thread_get_special_reply_port',
    59: 'pfz_exit',
    60: 'swtch_pri',
    61: 'swtch',
    62: 'thread_switch',
    63: 'clock_sleep',
    64: 'mach_vm_reclaim',
    92: 'mach_wait_until',
    93: 'mk_timer_create',
    94: 'mk_timer_destroy',
    95: 'mk_timer_arm',
    96: 'mk_timer_cancel',
    97: 'mk_timer_arm_leeway',
    102: 'iokit_user_client_trap',
}

CPI_PAIR_MAX_TICKS = int(TICK_HZ * 10 / 1000)


@dataclass(frozen=True)
class UiUpdate:
    tid: int
    start: int
    end: int
    model_time: int
    target_time: int
    present_time: int


@dataclass(frozen=True)
class DisplayLink:
    tid: int
    start: int
    end: int
    model_time: int
    target_time: int


@dataclass(frozen=True)
class CaCommit:
    tid: int
    start: int
    end: int
    tx_seq: int
    model_time: int


@dataclass(frozen=True)
class CaCtxCommit:
    tid: int
    start: int
    end: int
    ctx_id: int
    tx_seq: int


@dataclass(frozen=True)
class CaServerRecv:
    tid: int
    start: int
    end: int
    ctx_id: int
    tx_seq: int
    client_pid: int


@dataclass(frozen=True)
class CaRender:
    tid: int
    start: int
    end: int
    swap_id: int


@dataclass(frozen=True)
class CaFrameInfo:
    ts: int
    swap_id: int
    model_time: int
    actual_latch: int
    target_time: int


@dataclass(frozen=True)
class SyscallSpan:
    tid: int
    start: int
    end: int
    name: str
    is_mach: bool = False


@dataclass(frozen=True)
class OffCpuBlock:
    start: int
    end: int
    kind: str  # 'blocked', 'preempted', 'sfi-parked'
    cause: str
    detail: str = ''
    waker_tid: int = 0
    wake_wait_ticks: int = 0
    preempted_by: int = 0
    inheritor_tid: int = 0

    @property
    def ticks(self) -> int:
        return max(0, self.end - self.start)


@dataclass
class ThreadActivity:
    tid: int
    on_cpu_ticks: int = 0
    preempted_ticks: int = 0
    runnable_wait_ticks: int = 0
    blocked_ticks: int = 0
    sfi_parks: int = 0
    preempted_by: Counter[int] = field(default_factory=Counter)
    blocks: list[OffCpuBlock] = field(default_factory=list)


@dataclass(frozen=True)
class CpiSample:
    sample: ktrace.Sample
    instructions: int
    cycles: int


def syscall_name(debugid: int) -> tuple[str, bool] | None:
    prefix = debugid >> 16
    num = (debugid >> 2) & 0x3FFF
    if prefix == ktrace.DBG_BSD_SC_PREFIX:
        return BSD_SYSCALL_NAMES.get(num, f'bsd#{num}'), False
    if prefix == ktrace.DBG_MACH_SC_PREFIX:
        return MACH_TRAP_NAMES.get(num, f'mach#{num}'), True
    return None


@dataclass
class CaEvents:
    uikit_updates: list[UiUpdate] = field(default_factory=list)
    display_links: list[DisplayLink] = field(default_factory=list)
    commits: list[CaCommit] = field(default_factory=list)
    ctx_commits: list[CaCtxCommit] = field(default_factory=list)
    server_recvs: list[CaServerRecv] = field(default_factory=list)
    renders: list[CaRender] = field(default_factory=list)
    frame_info: dict[int, CaFrameInfo] = field(default_factory=dict)


def _pair_simple(
    events: list[ktrace.Event],
    event_id: int,
    *,
    close_at_end: bool = False,
) -> list[tuple[ktrace.Event, ktrace.Event | None]]:
    open_ev: dict[int, ktrace.Event] = {}
    out: list[tuple[ktrace.Event, ktrace.Event | None]] = []
    for e in events:
        if e.id != event_id:
            continue
        if e.func == ktrace.FUNC_START:
            open_ev[e.tid] = e
        elif e.func == ktrace.FUNC_END and (b := open_ev.pop(e.tid, None)):
            out.append((b, e))
    if close_at_end:
        out.extend((b, None) for b in open_ev.values())
    return out


def _decode_renders(events: list[ktrace.Event], last_ts: int) -> list[CaRender]:
    open_ren: dict[int, tuple[int, int]] = {}
    out: list[CaRender] = []
    for e in events:
        if e.id == CA_RENDER:
            if e.func == ktrace.FUNC_START:
                open_ren[e.tid] = (e.ts, 0)
            elif e.func == ktrace.FUNC_END and (cur := open_ren.pop(e.tid, None)):
                out.append(CaRender(e.tid, cur[0], e.ts, cur[1]))
        elif e.id == CA_RENDER_SWAP and e.tid in open_ren:
            open_ren[e.tid] = (open_ren[e.tid][0], e.args[0])
    out.extend(CaRender(tid, start, last_ts, swap_id) for tid, (start, swap_id) in open_ren.items())
    return out


def decode_ca_uikit(events: list[ktrace.Event]) -> CaEvents:
    """Decode UIKit UpdateCycle and Core Animation client/compositor spans."""
    if not events:
        return CaEvents()
    last_ts = events[-1].ts
    return CaEvents(
        uikit_updates=[
            UiUpdate(b.tid, b.ts, e.ts if e else last_ts, b.args[0], b.args[1], b.args[2])
            for b, e in _pair_simple(events, UIKIT_UPDATE, close_at_end=True)
        ],
        display_links=[
            DisplayLink(b.tid, b.ts, e.ts, b.args[2], b.args[3])
            for b, e in _pair_simple(events, CA_DISPLAY_LINK)
            if e is not None
        ],
        commits=[
            CaCommit(b.tid, b.ts, e.ts if e else last_ts, b.args[1], b.args[2])
            for b, e in _pair_simple(events, CA_COMMIT, close_at_end=True)
        ],
        ctx_commits=[
            CaCtxCommit(b.tid, b.ts, e.ts, b.args[0], b.args[2])
            for b, e in _pair_simple(events, CA_CTX_COMMIT)
            if e is not None
        ],
        server_recvs=[
            CaServerRecv(b.tid, b.ts, e.ts, e.args[1] or b.args[0], e.args[2], e.args[3])
            for b, e in _pair_simple(events, CA_SERVER_RECV)
            if e is not None
        ],
        renders=_decode_renders(events, last_ts),
        frame_info={
            e.args[0]: CaFrameInfo(e.ts, e.args[0], e.args[1], e.args[2], e.args[3])
            for e in events
            if e.id == CA_FRAME_INFO
        },
    )


def syscalls(events: list[ktrace.Event], tids: set[int] | None = None) -> dict[int, list[SyscallSpan]]:
    """Pair BSD syscall and Mach trap START/END events per thread."""
    if not events:
        return {}
    first_ts, last_ts = events[0].ts, events[-1].ts
    open_sc: dict[int, tuple[int, str, bool]] = {}
    out: dict[int, list[SyscallSpan]] = defaultdict(list)
    for e in events:
        if tids is not None and e.tid not in tids:
            continue
        found = syscall_name(e.debugid)
        if found is None:
            continue
        name, is_mach = found
        if e.func == ktrace.FUNC_START:
            open_sc[e.tid] = (e.ts, name, is_mach)
        elif e.func == ktrace.FUNC_END:
            cur = open_sc.pop(e.tid, None)
            out[e.tid].append(SyscallSpan(e.tid, cur[0] if cur else first_ts, e.ts, cur[1] if cur else name, is_mach))
    for tid, (start, name, is_mach) in open_sc.items():
        out[tid].append(SyscallSpan(tid, start, last_ts, name, is_mach))
    return out


@dataclass
class RingIndex:
    """Pre-indexed scheduling, wakeup, fault, I/O, turnstile and sample data for fast per-frame queries."""

    events: list[ktrace.Event]
    first_ts: int
    last_ts: int
    runs: dict[int, list[tuple[int, int, int]]]
    switch_outs: dict[int, list[tuple[int, bool, int]]]
    wakes_of: dict[int, list[tuple[int, int]]]
    sfi_of: dict[int, list[tuple[int, str]]]
    faults_of: dict[int, list[ktrace.Fault]]
    disk_ios: list[ktrace.DiskIO]
    disk_ios_of: dict[int, list[ktrace.DiskIO]]
    room_waits_of: dict[int, list[ktrace.RoomWait]]
    turnstile_wait_of: dict[int, list[tuple[int, int]]]
    cpi_samples_of: dict[int, list[CpiSample]]
    ca: CaEvents


def _nearest_delta(ts_list: list[int], d_list: list[tuple[int, int]], ts: int) -> tuple[int, int]:
    idx = bisect.bisect_right(ts_list, ts) - 1
    best: int | None = None
    for cand in (idx, idx + 1):
        if (
            0 <= cand < len(ts_list)
            and abs(ts_list[cand] - ts) <= CPI_PAIR_MAX_TICKS
            and (best is None or abs(ts_list[cand] - ts) < abs(ts_list[best] - ts))
        ):
            best = cand
    return d_list[best] if best is not None else (0, 0)


def _pair_cpi_samples(events: list[ktrace.Event]) -> dict[int, list[CpiSample]]:
    deltas: dict[int, tuple[list[int], list[tuple[int, int]]]] = {}
    for tid, rs in ringcpi.readings(events).items():
        ts_list: list[int] = []
        d_list: list[tuple[int, int]] = []
        for i in range(1, len(rs)):
            di, dc = rs[i].instructions - rs[i - 1].instructions, rs[i].cycles - rs[i - 1].cycles
            if di >= 0 and dc >= 0:
                ts_list.append(rs[i].ts)
                d_list.append((di, dc))
        if ts_list:
            deltas[tid] = (ts_list, d_list)

    out: dict[int, list[CpiSample]] = defaultdict(list)
    for s in ktrace.samples(events):
        if not s.frames:
            continue
        inst, cyc = _nearest_delta(*deltas[s.tid], s.ts) if s.tid in deltas else (0, 0)
        out[s.tid].append(CpiSample(s, inst, cyc))
    return out


def _group_by_tid(items: list, attr: str = 'tid') -> dict[int, list]:
    out: dict[int, list] = defaultdict(list)
    for item in items:
        out[getattr(item, attr)].append(item)
    return out


def build_index(events: list[ktrace.Event]) -> RingIndex:
    """Index one flight-recorder ring once for O(log N) per-frame hitch and trace queries."""
    first_ts = events[0].ts if events else 0
    last_ts = events[-1].ts if events else 0
    on: dict[int, tuple[int, int]] = {}
    runs: dict[int, list[tuple[int, int, int]]] = defaultdict(list)
    switch_outs: dict[int, list[tuple[int, bool, int]]] = defaultdict(list)
    wakes_of: dict[int, list[tuple[int, int]]] = defaultdict(list)
    sfi_of: dict[int, list[tuple[int, str]]] = defaultdict(list)
    ts_inheritor: dict[int, int] = {}
    turnstile_wait_of: dict[int, list[tuple[int, int]]] = defaultdict(list)

    for e in events:
        eid = e.id
        if eid in ktrace.SWITCHES:
            old_tid, since = on.get(e.cpu, (e.tid, first_ts))
            new_tid = e.args[1]
            runs[old_tid].append((since, e.ts, e.cpu))
            switch_outs[old_tid].append((e.ts, bool(e.args[0] & PREEMPTED), new_tid))
            on[e.cpu] = (new_tid, e.ts)
        elif eid == ktrace.MACH_MAKE_RUNNABLE:
            wakes_of[e.args[0]].append((e.ts, e.tid))
        elif eid == ktrace.SFI_DEFER:
            sfi_of[e.args[0]].append((e.ts, ktrace.SFI_CLASSES.get(e.args[1], f'class {e.args[1]:#x}')))
        elif eid == TS_ADDED_TO_THREAD:
            ts_inheritor[e.args[1]] = e.args[0]
        elif eid == TS_THREAD_WAITQ_ADD:
            turnstile_wait_of[e.args[1]].append((e.ts, ts_inheritor.get(e.args[0], 0)))

    for cpu, (tid, since) in on.items():
        runs[tid].append((since, last_ts, cpu))

    disk_ios, _ = ktrace.pageins(events)
    return RingIndex(
        events=events,
        first_ts=first_ts,
        last_ts=last_ts,
        runs=runs,
        switch_outs=switch_outs,
        wakes_of=wakes_of,
        sfi_of=sfi_of,
        faults_of=_group_by_tid(ktrace.faults(events)),
        disk_ios=disk_ios,
        disk_ios_of=_group_by_tid(disk_ios),
        room_waits_of=_group_by_tid(ktrace.room_waits(events)),
        turnstile_wait_of=turnstile_wait_of,
        cpi_samples_of=_pair_cpi_samples(events),
        ca=decode_ca_uikit(events),
    )


def _fault_or_io_cause(idx: RingIndex, tid: int, a: int, b: int) -> tuple[str, str] | None:
    for rw in idx.room_waits_of.get(tid, ()):
        if rw.end >= a and rw.start <= b:
            return 'gpu-ring-full', f'ch {rw.channel} ({rw.unfinished} unfinished)'
    for f in idx.faults_of.get(tid, ()):
        if f.end >= a and f.start <= b:
            ios = [io for io in idx.disk_ios if io.read and io.ts >= f.start and io.ts - io.duration <= f.end]
            if ios:
                top = max(ios, key=lambda x: x.duration)
                name = top.path.rsplit('/', 1)[-1] if top.path else f'vnode 0x{top.vnode:x}'
                return f'vm-fault:{f.kind}', f'{name} ({top.nbytes // 1024} KiB, tier {top.tier})'
            return f'vm-fault:{f.kind}', ''
    for io in idx.disk_ios_of.get(tid, ()):
        if io.ts >= a and io.ts - io.duration <= b:
            name = io.path.rsplit('/', 1)[-1] if io.path else f'vnode 0x{io.vnode:x}'
            return f'disk-{"read" if io.read else "write"}', f'{name} ({io.nbytes // 1024} KiB)'
    return None


def _overlap_cause(
    idx: RingIndex,
    tid: int,
    a: int,
    b: int,
    sc_spans: list[SyscallSpan],
) -> tuple[str, str, int]:
    """Identify the kernel activity explaining an off-CPU interval [a, b] on thread `tid`."""
    if direct := _fault_or_io_cause(idx, tid, a, b):
        return direct[0], direct[1], 0
    best_sc: SyscallSpan | None = None
    best_ov = 0
    for sc in sc_spans:
        if sc.start > b:
            break
        if sc.end >= a and (ov := min(sc.end, b) - max(sc.start, a)) > best_ov:
            best_ov, best_sc = ov, sc
    pad = int(TICK_HZ * 0.2 / 1000)
    inheritor = next((inh for ts, inh in idx.turnstile_wait_of.get(tid, ()) if a - pad <= ts <= b), 0)
    if best_sc is not None:
        return best_sc.name, '', inheritor
    return ('turnstile-wait', '', inheritor) if inheritor else ('sleep', '', 0)


def _thread_gaps(stretches: list[tuple[int, int, int]], lo: int, hi: int) -> tuple[int, list[tuple[int, int]]]:
    on_cpu = 0
    gaps: list[tuple[int, int]] = []
    cursor = lo
    for a, b, _ in stretches:
        if b <= lo:
            continue
        if a >= hi:
            break
        ca, cb = max(a, lo), min(b, hi)
        if cb > ca:
            if ca > cursor:
                gaps.append((cursor, ca))
            on_cpu += cb - ca
            cursor = cb
    if cursor < hi:
        gaps.append((cursor, hi))
    return on_cpu, gaps


def _classify_gap(
    idx: RingIndex,
    tid: int,
    gap: tuple[int, int],
    sc_spans: list[SyscallSpan],
    tables: tuple[list[int], list[int], list[int]],
) -> OffCpuBlock:
    ga, gb = gap
    out_ts, wake_ts, sfi_ts = tables
    outs = idx.switch_outs.get(tid, [])
    oi = bisect.bisect_right(out_ts, ga) - 1
    preempted = oi >= 0 and ga - out_ts[oi] <= int(TICK_HZ * 0.05 / 1000) and outs[oi][1]
    preemptor = outs[oi][2] if preempted else 0

    sfis = idx.sfi_of.get(tid, [])
    si = bisect.bisect_left(sfi_ts, ga - int(TICK_HZ * 0.1 / 1000))
    sfi_cls = sfis[si][1] if si < len(sfi_ts) and sfi_ts[si] <= gb else ''

    wakes = idx.wakes_of.get(tid, [])
    wi = bisect.bisect_left(wake_ts, ga)
    waker, wake_wait = (wakes[wi][1], max(0, gb - wakes[wi][0])) if wi < len(wake_ts) and wake_ts[wi] <= gb else (0, 0)

    if sfi_cls:
        return OffCpuBlock(ga, gb, 'sfi-parked', f'SFI ({sfi_cls})', '', waker, wake_wait)
    if preempted:
        return OffCpuBlock(ga, gb, 'preempted', 'preempted', '', waker, wake_wait, preemptor)
    cause, detail, inh = _overlap_cause(idx, tid, ga, gb, sc_spans)
    return OffCpuBlock(ga, gb, 'blocked', cause, detail, waker, wake_wait, 0, inh)


def analyze_thread(
    idx: RingIndex,
    tid: int,
    lo: int,
    hi: int,
    sc_by_tid: dict[int, list[SyscallSpan]] | None = None,
) -> ThreadActivity:
    """Break a thread's wall time in [lo, hi] into on-CPU, preempted, runnable wait, and attributed off-CPU blocks."""
    act = ThreadActivity(tid=tid)
    if lo >= hi:
        return act
    act.on_cpu_ticks, gaps = _thread_gaps(idx.runs.get(tid, []), lo, hi)
    sc_spans = syscalls(idx.events, {tid}).get(tid, []) if sc_by_tid is None else sc_by_tid.get(tid, [])
    tables = (
        [o[0] for o in idx.switch_outs.get(tid, ())],
        [w[0] for w in idx.wakes_of.get(tid, ())],
        [s[0] for s in idx.sfi_of.get(tid, ())],
    )
    for gap in gaps:
        blk = _classify_gap(idx, tid, gap, sc_spans, tables)
        act.blocks.append(blk)
        if blk.kind == 'sfi-parked':
            act.sfi_parks += 1
            act.blocked_ticks += blk.ticks
        elif blk.kind == 'preempted':
            act.preempted_ticks += blk.ticks
            if blk.preempted_by:
                act.preempted_by[blk.preempted_by] += blk.ticks
        else:
            act.blocked_ticks += blk.ticks
            act.runnable_wait_ticks += blk.wake_wait_ticks
    return act
