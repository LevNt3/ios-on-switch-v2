"""One-command live USB hitch capture and scenario harness for a development Switch.

Drives a deterministic UI scenario via switch-ctl (`tools/ctl`), warns on background CPU noise, and captures either:
  - Recorder mode (`recorder_enabled`): triggers `debug.switch_recorder_mark=1`, pulls ONLY the single new `.rec` file
    over SSH, dissects every hitch (`hitches.py`), and exports a Perfetto trace (`trace.py`).
  - Debug mode (non-recorder): captures a rapid `stackshot -i -p <pid>` burst during the gesture, optionally triggers
    `ca-passes` / `frame-weights`, pulls a fast targeted `idevicesyslog archive` (no crash-folder scan), and reports
    stalled-frame signposts, symbolized hot stacks, per-thread CPI, and Metal pass/weight tables.
"""

from __future__ import annotations

import json
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import threading
import time
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from datetime import UTC, datetime, timedelta
from pathlib import Path

from tools.ctl import ctl
from tools.devicerun import ca_passes, devicerun, frame_weights
from tools.perf import dumps, hitches, signposts, source, symbols, trace

SYSCTL_BIN = '/var/jb/usr/sbin/sysctl'
STACKSHOT_BIN = '/var/jb/usr/bin/stackshot'
TOP_BIN = '/var/jb/usr/bin/top'
CRASH_DIR = '/var/mobile/Library/Logs/CrashReporter'
NOTIFY_CA_PASSES = 'com.brunostjohn.switch.debug.ca-passes.backboardd'
NOTIFY_FRAME_WEIGHTS = 'com.brunostjohn.switch.debug.frame-weights.backboardd'

# Thread snapshot ths_state bits (osfmk/kern/sched_prim.h)
TH_WAIT = 0x01
TH_RUN = 0x04

NOISE_EXEMPT = frozenset({'SpringBoard', 'backboardd', 'kernel_task', 'top', 'sshd', 'ssh', 'dash', 'sh', 'zsh'})
NOISE_CPU_PCT = 15.0

SCENARIOS = (
    'switcher-scroll',
    'home-swipe',
    'spotlight',
    'control-center',
    'app-launch',
    'idle',
    'manual',
)


@dataclass(frozen=True)
class LiveOptions:
    udid: str | None = None
    kcdata_py: str | None = None
    dsc: str | None = None
    kernel: str | None = None
    symbols_dir: str | None = None
    build_override: str = ''
    duration_s: float = 3.5
    bundle: str = 'com.apple.Preferences'
    period_us: int | None = None
    min_ms: float = hitches.DEFAULT_MIN_MS
    targets: tuple[str, ...] = ('SpringBoard', 'backboardd')
    want_ca_passes: bool = False
    want_frame_weights: bool = False
    pack_path: Path | None = None
    samples: int = 32
    interval_ms: int = 50
    check_noise: bool = True


@dataclass
class Preflight:
    build: str
    commit: str
    recorder_enabled: bool
    power: dict
    processes: dict[str, int]
    noisy_daemons: list[tuple[str, float]] = field(default_factory=list)


def parse_top_noise(top_output: str, threshold: float = NOISE_CPU_PCT) -> list[tuple[str, float]]:
    """Return non-UI processes above `threshold`% CPU from the second sample of `top -l 2`."""
    blocks = top_output.split('Processes:')
    sample = blocks[-1] if len(blocks) >= 2 else top_output
    noisy: list[tuple[str, float]] = []
    header_seen = False
    for line in sample.splitlines():
        s = line.strip()
        if not s:
            continue
        if s.startswith('PID ') and 'COMMAND' in s:
            header_seen = True
            continue
        if header_seen and (m := re.match(r'^\d+\s+(.+?)\s+(\d+(?:\.\d+)?)\s*$', s)):
            cmd, pct = m.group(1).strip(), float(m.group(2))
            if pct >= threshold and cmd not in NOISE_EXEMPT:
                noisy.append((cmd, pct))
    noisy.sort(key=lambda kv: -kv[1])
    return noisy


def preflight(transport: ctl.DeviceTransport, check_noise: bool = True) -> Preflight:
    """Query switch-ctl status and optional background CPU noise before a live capture."""
    res = transport.ctl(['status'], timeout=15)
    if res.returncode != 0:
        raise RuntimeError(f'switch-ctl status failed: {res.stderr.decode("utf-8", "replace").strip()}')
    status = json.loads(res.stdout.decode('utf-8'))
    procs = {p['name']: int(p['pid']) for p in status.get('processes') or [] if 'name' in p and 'pid' in p}
    screen = status.get('screen') or {}
    deployed = status.get('deployed') or {}
    pf = Preflight(
        build=str(status.get('os_build') or ''),
        commit=str(deployed.get('commit') or '')[:9],
        recorder_enabled=bool(screen.get('recorder_enabled')),
        power=status.get('power') or {},
        processes=procs,
    )
    if check_noise:
        top = transport.run_argv(
            [TOP_BIN, '-l', '2', '-s', '1', '-o', 'cpu', '-n', '12', '-stats', 'pid,command,cpu'], timeout=15
        )
        if top.returncode == 0:
            pf.noisy_daemons = parse_top_noise(top.stdout.decode('utf-8', 'replace'))
    return pf


def scenario_steps(
    name: str, *, duration_s: float = 3.5, bundle: str = 'com.apple.Preferences'
) -> list[tuple[list[str] | None, float]]:
    """Return a list of (switch-ctl argv or None for sleep-only, pause_after_s) steps for a scenario."""
    if name == 'switcher-scroll':
        return [
            (['button', 'home'], 0.35),
            (['double-home'], 0.65),
            (['swipe', '220', '360', '1040', '360', '--ms', '260', '--steps', '22'], 0.25),
            (['swipe', '1040', '360', '220', '360', '--ms', '260', '--steps', '22'], 0.25),
            (['swipe', '220', '360', '1040', '360', '--ms', '260', '--steps', '22'], 0.25),
            (['swipe', '1040', '360', '220', '360', '--ms', '260', '--steps', '22'], 0.20),
        ]
    if name == 'home-swipe':
        return [
            (['button', 'home'], 0.35),
            (['swipe', '1050', '360', '200', '360', '--ms', '240', '--steps', '18'], 0.35),
            (['swipe', '200', '360', '1050', '360', '--ms', '240', '--steps', '18'], 0.35),
            (['swipe', '1050', '360', '200', '360', '--ms', '240', '--steps', '18'], 0.35),
            (['swipe', '200', '360', '1050', '360', '--ms', '240', '--steps', '18'], 0.25),
        ]
    if name == 'spotlight':
        return [
            (['button', 'home'], 0.35),
            (['swipe', '640', '240', '640', '560', '--ms', '260', '--steps', '20'], 0.90),
            (['swipe', '640', '640', '640', '180', '--ms', '240', '--steps', '18'], 0.45),
        ]
    if name == 'control-center':
        return [
            (['button', 'home'], 0.35),
            (['swipe', '1180', '12', '1180', '460', '--ms', '260', '--steps', '20'], 0.85),
            (['swipe', '640', '690', '640', '200', '--ms', '240', '--steps', '18'], 0.45),
        ]
    if name == 'app-launch':
        return [(['button', 'home'], 0.35), (['open', bundle], max(1.5, duration_s)), (['button', 'home'], 0.4)]
    if name in ('idle', 'manual'):
        return [(None, max(1.0, duration_s))]
    raise ValueError(f'unknown scenario {name!r}; expected one of {", ".join(SCENARIOS)}')


def build_scenario_shell(steps: list[tuple[list[str] | None, float]], *, mark: bool = False) -> str:
    """Build one shell command for all scenario steps so sshd/switch-sshd.sh never forks mid-capture."""
    c = shlex.quote(ctl.CTL_BIN)
    parts: list[str] = []
    for argv, pause in steps:
        if argv == ['double-home']:
            parts.append(f'{c} button home; sleep 0.10; {c} button home')
        elif argv is not None:
            parts.append(f'{c} ' + ' '.join(shlex.quote(a) for a in argv))
        if pause > 0:
            parts.append(f'sleep {pause:.2f}')
    if mark:
        parts.append(f'{shlex.quote(SYSCTL_BIN)} -w debug.switch_recorder_mark=1')
    return '; '.join(parts)


def _run_scenario(
    transport: ctl.DeviceTransport,
    steps: list[tuple[list[str] | None, float]],
    on_midpoint: list[threading.Thread] | None = None,
    *,
    mark: bool = False,
) -> subprocess.CompletedProcess | None:
    if not on_midpoint:
        timeout = max(20, int(sum(p for _, p in steps) + len(steps) * 3 + 15))
        cmd = build_scenario_shell(steps, mark=mark)
        return transport.run_shell(cmd, timeout=timeout) if cmd else None
    mid = max(1, len(steps) // 2)
    fired = False
    for i, (argv, pause) in enumerate(steps):
        if not fired and i >= mid:
            fired = True
            for th in on_midpoint:
                th.start()
        if argv == ['double-home']:
            c = shlex.quote(ctl.CTL_BIN)
            transport.run_shell(f'{c} button home; sleep 0.10; {c} button home', timeout=15)
        elif argv is not None:
            transport.ctl(argv, timeout=15)
        if pause > 0:
            time.sleep(pause)
    if not fired:
        for th in on_midpoint:
            th.start()
    return None


def _recorder_fields(transport: ctl.DeviceTransport) -> dict[str, str]:
    raw = _read_sysctl(transport, 'debug.switch_recorder') or ''
    return dict(tok.split('=', 1) for tok in raw.split() if '=' in tok)


def _wait_new_rec(transport: ctl.DeviceTransport, before: dict[str, str], timeout_s: float = 20.0) -> str | None:
    before_dumps = int(before.get('dumps', '0') or '0')
    before_marks = int(before.get('mark', '0') or '0')
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        cur = _recorder_fields(transport)
        dumps_n = int(cur.get('dumps', '0') or '0')
        marks_n = int(cur.get('mark', '0') or '0')
        pending = int(cur.get('pending', '0') or '0')
        slot = cur.get('last_slot', '')
        if dumps_n > before_dumps and marks_n > before_marks and pending == 0 and slot.isdigit():
            cand = f'{CRASH_DIR}/Switch-recorder-{slot}.rec'
            chk = transport.run_shell(f'head -c 17 {shlex.quote(cand)} 2>/dev/null', timeout=10)
            if chk.stdout.startswith(b'SwitchRecorder 2 '):
                return cand
        time.sleep(0.35)
    return None


def _read_sysctl(transport: ctl.DeviceTransport, key: str) -> str | None:
    res = transport.run_argv([SYSCTL_BIN, '-n', key], timeout=10)
    return res.stdout.decode('utf-8', 'replace').strip() if res.returncode == 0 else None


@dataclass
class _CaptureEnv:
    transport: ctl.DeviceTransport
    pf: Preflight
    scenario: str
    steps: list[tuple[list[str] | None, float]]
    out_dir: Path
    syms: symbols.Symbols | None
    opts: LiveOptions


def _capture_recorder(env: _CaptureEnv) -> str:
    prev_period = None
    if env.opts.period_us is not None:
        prev_period = _read_sysctl(env.transport, 'debug.switch_recorder_period_us')
        if prev_period is not None:
            env.transport.run_argv(
                [SYSCTL_BIN, '-w', f'debug.switch_recorder_period_us={env.opts.period_us}'], timeout=10
            )
            print(f'set debug.switch_recorder_period_us={env.opts.period_us} (was {prev_period})', file=sys.stderr)
    try:
        before = _recorder_fields(env.transport)
        mark = _run_scenario(env.transport, env.steps, mark=True)
        if mark is None or mark.returncode != 0:
            err = mark.stderr.decode('utf-8', 'replace').strip() if mark is not None else 'empty scenario'
            raise RuntimeError(f'failed to trigger mark: {err}')
        remote_rec = _wait_new_rec(env.transport, before)
        if not remote_rec:
            raise RuntimeError('timed out waiting for Switch-recorder-*.rec after mark')
        local_rec = env.out_dir / Path(remote_rec).name
        pulled = env.transport.run_argv(['cat', remote_rec], timeout=30)
        if pulled.returncode != 0 or not pulled.stdout:
            raise RuntimeError(f'failed to stream {remote_rec} over SSH')
        local_rec.write_bytes(pulled.stdout)
        print(f'pulled {local_rec} ({len(pulled.stdout) // 1024} KiB)', file=sys.stderr)
    finally:
        if prev_period is not None:
            env.transport.run_argv([SYSCTL_BIN, '-w', f'debug.switch_recorder_period_us={prev_period}'], timeout=10)

    hitch_text = hitches.analyze_path(
        str(local_rec), env.opts.kcdata_py, env.syms, options=hitches.AnalyzeOptions(min_ms=env.opts.min_ms)
    )
    (env.out_dir / 'hitches.txt').write_text(hitch_text)
    trace_path = env.out_dir / 'trace.json.gz'
    nev, nbytes = trace.export_dump(str(local_rec), trace_path, env.opts.kcdata_py, env.syms)
    return (
        f'# Live recorder capture: {env.scenario} (build {env.pf.build}, commit {env.pf.commit})\n'
        f'rec: {local_rec}\n'
        f'trace: {trace_path} ({nev} events, {nbytes // 1024} KiB — open in https://ui.perfetto.dev)\n\n' + hitch_text
    )


def _stream_stackshots(
    transport: ctl.DeviceTransport, pids: list[int], count: int, interval_ms: int
) -> list[tuple[int, bytes]]:
    if not pids:
        return []
    sleep_s = max(0.01, interval_ms / 1000.0)
    pid_list = ' '.join(str(p) for p in pids)
    script = (
        f'i=0; while [ $i -lt {count} ]; do '
        f'for p in {pid_list}; do '
        f'tmp=/tmp/sw_ss_$$.bin; '
        f'{STACKSHOT_BIN} -i -p "$p" "$tmp" >/dev/null 2>&1 && '
        f'sz=$(wc -c < "$tmp" | tr -d " ") && '
        f'printf "SWSS %s %s\\n" "$p" "$sz" && cat "$tmp"; '
        f'rm -f "$tmp"; '
        f'done; '
        f'sleep {sleep_s:.3f}; i=$((i+1)); '
        f'done'
    )
    res = transport.run_shell(script, timeout=max(30.0, count * sleep_s * 3 + 15.0))
    return parse_stackshot_stream(res.stdout)


def parse_stackshot_stream(data: bytes) -> list[tuple[int, bytes]]:
    r"""Decode `SWSS <pid> <size>\n<bytes>` frames produced by `_stream_stackshots`."""
    out: list[tuple[int, bytes]] = []
    pos, n = 0, len(data)
    while pos < n and (nl := data.find(b'\n', pos)) >= 0:
        hdr = data[pos:nl].decode('ascii', 'replace').split()
        pos = nl + 1
        if len(hdr) != 3 or hdr[0] != 'SWSS' or not hdr[1].isdigit() or not hdr[2].isdigit():
            continue
        pid, sz = int(hdr[1]), int(hdr[2])
        if pos + sz > n:
            break
        out.append((pid, data[pos : pos + sz]))
        pos += sz
    return out


@dataclass
class _ShotStats:
    runs: dict[str, Counter[str]] = field(default_factory=lambda: defaultdict(Counter))
    waits: dict[str, Counter[str]] = field(default_factory=lambda: defaultdict(Counter))
    active: Counter[str] = field(default_factory=Counter)
    total: Counter[str] = field(default_factory=Counter)
    ic_first: dict[tuple[str, int], tuple[int, int]] = field(default_factory=dict)
    ic_last: dict[tuple[str, int], tuple[int, int]] = field(default_factory=dict)


def _accumulate_shot(decoded: dict, syms: symbols.Symbols | None, st: _ShotStats) -> None:
    names = dumps.names(decoded)
    for task in ((decoded.get('kcdata_stackshot') or {}).get('task_snapshots') or {}).values():
        proc = (task.get('task_snapshot') or {}).get('ts_p_comm', '?')
        threads = task.get('thread_snapshots') or {}
        if not threads:
            continue
        main_tid = min(int((th.get('thread_snapshot') or {}).get('ths_thread_id', 1 << 62)) for th in threads.values())
        for th in threads.values():
            tsnap = th.get('thread_snapshot') or {}
            tid, tname = int(tsnap.get('ths_thread_id', 0)), th.get('pth_name', '')
            if not (tid == main_tid or 'display.primary' in tname or 'gm20b' in tname):
                continue
            label = f'{proc} ({tname or "main"})'
            st.total[label] += 1
            ics = th.get('instrs_cycles_snapshot') or {}
            inst, cyc = int(ics.get('ics_instructions', 0)), int(ics.get('ics_cycles', 0))
            if inst or cyc:
                st.ic_first.setdefault((label, tid), (inst, cyc))
                st.ic_last[(label, tid)] = (inst, cyc)
            frames = [int(f['lr']) for f in (th.get('user_stack_frames') or []) if int(f.get('lr', 0))]
            state = int(tsnap.get('ths_state', 0))
            if state & TH_RUN or not (state & TH_WAIT):
                st.active[label] += 1
                if frames:
                    st.runs[label][' < '.join(names.where(tid, pc, {}, syms) for pc in frames[:5])] += 1
            else:
                leaf = names.where(tid, frames[0], {}, syms) if frames else '?'
                st.waits[label][f'{names.waited(tid) or "waiting"} @ {leaf}'] += 1


def summarize_stackshots(
    blobs: list[tuple[int, bytes]], kcdata_py: str | None, syms: symbols.Symbols | None
) -> list[str]:
    """Symbolize a burst of `stackshot -i` blobs into active stacks, waits, and per-thread CPI."""
    if not blobs:
        return ['stackshots: none captured']
    st = _ShotStats()
    for _pid, raw in blobs:
        if decoded := dumps.decode_shot(raw, kcdata_py):
            _accumulate_shot(decoded, syms, st)
    out = [f'## Stackshot burst ({len(blobs)} snapshots)']
    for label, total in sorted(st.total.items()):
        cpi_text = ''
        for (lbl, tid), (i0, c0) in st.ic_first.items():
            if lbl == label:
                di, dc = st.ic_last[(lbl, tid)][0] - i0, st.ic_last[(lbl, tid)][1] - c0
                if di > 0 and dc > 0:
                    cpi_text = f', CPI {dc / di:.2f} ({di / 1e6:.1f}M inst)'
                break
        out.append(f'  {label}: {st.active[label]}/{total} active{cpi_text}')
        out.extend(f'    active {n}x: {chain}' for chain, n in st.runs[label].most_common(4))
        out.extend(f'    blocked {n}x: {w}' for w, n in st.waits[label].most_common(2))
    return out


def _post_notification(udid: str, name: str) -> None:
    if shutil.which('idevicenotificationproxy'):
        subprocess.run(['idevicenotificationproxy', '-u', udid, 'post', name], check=False)


def _pull_fast_archive(udid: str, out_dir: Path, age_s: int) -> Path | None:
    if not shutil.which('idevicesyslog'):
        return None
    tar_path = out_dir / 'archive.tar'
    res = subprocess.run(
        ['idevicesyslog', '-u', udid, 'archive', str(tar_path), '--age-limit', str(age_s)],
        capture_output=True,
        check=False,
    )
    if res.returncode != 0 or not tar_path.is_file():
        return None
    staging = out_dir / 'archive'
    staging.mkdir(exist_ok=True)
    with tarfile.open(tar_path) as tar:
        tar.extractall(staging, filter='data')
    tar_path.unlink(missing_ok=True)
    archive = out_dir / 'boot.logarchive'
    root = (
        staging
        if (staging / 'Info.plist').exists()
        else next((d for d in staging.iterdir() if d.is_dir() and (d / 'Info.plist').exists()), None)
    )
    if root is None:
        return None
    root.rename(archive)
    if staging.exists():
        shutil.rmtree(staging, ignore_errors=True)
    return archive


def _format_archive_sections(archive: Path, start_arg: str, opts: LiveOptions) -> list[str]:
    out: list[str] = []
    recs, _ = source.read([str(archive)], start_arg, None)
    if recs:
        fs, apps = signposts.frame_stalls(recs), signposts.app_spans(recs)
        out += ['', f'## Apple stall signposts ({len(fs)} FrameUpdate stalls, {len(apps)} slow app spans)']
        for label, vals in (
            ('lifetime ms', [source.ms(f.life) for f in fs if f.life]),
            ('compositor render ms', [source.ms(f.render[1] - f.render[0]) for f in fs if f.render[1]]),
            ('GPU execute ms', [source.ms(f.gpu[1] - f.gpu[0]) for f in fs if f.gpu[1]]),
        ):
            if vals:
                s = sorted(vals)
                out.append(f'  {label}: p50 {s[len(s) // 2]:.1f}, max {s[-1]:.1f}')
        by_app: dict[tuple[str, str], list[float]] = defaultdict(list)
        for a in apps:
            by_app[(a.proc, a.kind)].append(source.ms(a.ticks))
        for (proc, kind), vals in sorted(by_app.items(), key=lambda kv: -sum(kv[1]))[:6]:
            out.append(f'  {proc} {kind}: {len(vals)}x, max {max(vals):.1f}ms')
    if opts.want_ca_passes:
        cap = ca_passes.parse(devicerun.log_show(str(archive), ca_passes.PREDICATE, start_arg, None))
        out += ['', '## Core Animation passes', ca_passes.report(cap, each=False)]
    if opts.want_frame_weights:
        caps = frame_weights.parse(devicerun.log_show(str(archive), frame_weights.PREDICATE, start_arg, None))
        out += ['', '## Metal frame weights']
        if not caps:
            out.append('  no SwitchMetal: fw lines captured')
        for c in caps.values():
            statics = (
                frame_weights.static_rows(opts.pack_path, {(s.key, s.form) for s in c.states.values()})[0]
                if opts.pack_path
                else {}
            )
            out.append(frame_weights.report(c, {}, statics, top=15))
    return out


def _capture_debug(env: _CaptureEnv) -> str:
    pids = [env.pf.processes[name] for name in env.opts.targets if name in env.pf.processes]
    blobs: list[tuple[int, bytes]] = []
    ss_err: list[str] = []

    def ss_worker() -> None:
        try:
            blobs.extend(_stream_stackshots(env.transport, pids, env.opts.samples, env.opts.interval_ms))
        except Exception as exc:  # noqa: BLE001
            ss_err.append(str(exc))

    mid_threads = [
        threading.Thread(target=_post_notification, args=(env.transport.udid, name))
        for enabled, name in (
            (env.opts.want_ca_passes, NOTIFY_CA_PASSES),
            (env.opts.want_frame_weights, NOTIFY_FRAME_WEIGHTS),
        )
        if enabled
    ]
    t_start = datetime.now(UTC)
    start_arg = (t_start - timedelta(seconds=2)).astimezone().strftime('%Y-%m-%d %H:%M:%S')
    ss_thread = threading.Thread(target=ss_worker)
    ss_thread.start()
    _run_scenario(env.transport, env.steps, on_midpoint=mid_threads)
    ss_thread.join(timeout=30)
    for mt in mid_threads:
        mt.join(timeout=10)
    elapsed_s = max(5, int((datetime.now(UTC) - t_start).total_seconds()) + 12)

    out = [
        f'# Live debug capture (non-recorder): {env.scenario} (build {env.pf.build}, commit {env.pf.commit})',
        'note: kernel booted without --//kernel:recorder; boot a recorder kernel for microsecond hitches + Perfetto.',
    ]
    if ss_err:
        out.append(f'stackshot warning: {ss_err[0]}')
    out += ['', *summarize_stackshots(blobs, env.opts.kcdata_py, env.syms)]
    if (archive := _pull_fast_archive(env.transport.udid, env.out_dir, elapsed_s)) is not None:
        out.extend(_format_archive_sections(archive, start_arg, env.opts))
    return '\n'.join(out) + '\n'


def run_live(scenario: str, out_root: Path, *, options: LiveOptions | None = None) -> Path:
    """Run one live hitch capture scenario over USB and write its report + artifacts to a timestamped folder."""
    opts = options or LiveOptions()
    transport = ctl.DeviceTransport.connect(udid=opts.udid)
    pf = preflight(transport, check_noise=opts.check_noise)
    syms = symbols.load(opts.dsc, opts.kernel, opts.symbols_dir, opts.build_override or pf.build)

    out_dir = out_root / f'live-{scenario}-{datetime.now(UTC).strftime("%Y%m%d-%H%M%S")}'
    out_dir.mkdir(parents=True, exist_ok=True)
    pwr = pf.power
    print(
        f'device: build {pf.build} commit {pf.commit} recorder={"on" if pf.recorder_enabled else "off"} '
        f'CPU {pwr.get("cpu_khz", 0) // 1000}MHz GPU {pwr.get("gpu_khz", 0) // 1000}MHz '
        f'EMC {pwr.get("emc_khz", 0) // 1000}MHz T={pwr.get("gpu_temp_c", "?")}C',
        file=sys.stderr,
    )
    if pf.noisy_daemons:
        noise_str = ', '.join(f'{c} {p:.0f}%' for c, p in pf.noisy_daemons[:5])
        print(f'WARNING: background CPU noise detected before capture: {noise_str}', file=sys.stderr)

    env = _CaptureEnv(
        transport,
        pf,
        scenario,
        scenario_steps(scenario, duration_s=opts.duration_s, bundle=opts.bundle),
        out_dir,
        syms,
        opts,
    )
    report_text = _capture_recorder(env) if pf.recorder_enabled else _capture_debug(env)
    if pf.noisy_daemons:
        noise = ', '.join(f'{c} {p:.0f}%' for c, p in pf.noisy_daemons[:5])
        report_text = f'WARNING: background CPU noise during preflight: {noise}\n' + report_text
    report_path = out_dir / 'live-report.txt'
    report_path.write_text(report_text)
    sys.stdout.write(report_text)
    print(f'wrote {report_path}', file=sys.stderr)
    return out_dir
