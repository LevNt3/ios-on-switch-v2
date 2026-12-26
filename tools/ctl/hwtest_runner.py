"""Automated HW Test execution over USB SSH for development Switch images."""

from __future__ import annotations

import difflib
import json
import os
import shlex
import subprocess
import sys
import time
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import Protocol

from tools.devicerun import hwtest as dev_hwtest
from tools.hwtest.reports import from_journal

DEFAULT_BUNDLE = 'com.brunostjohn.switch.hwtest'
ARM64E_BUNDLE = 'com.brunostjohn.switch.hwtest27e'
MOBILE_OWNER = '501:501'
# Grace window before treating an absent process as a crash (covers normal launch and close races).
LAUNCH_GRACE_S = 10.0


class Transport(Protocol):
    def ctl(self, args: Sequence[str], *, timeout: float | None = None) -> subprocess.CompletedProcess[bytes]: ...

    def run_shell(
        self, script: str, *, input_bytes: bytes | None = None, timeout: float | None = None
    ) -> subprocess.CompletedProcess[bytes]: ...


@dataclass(frozen=True)
class RunOptions:
    bundle: str = DEFAULT_BUNDLE
    out: Path | None = None
    timeout: float = 300.0
    poll: float = 1.0
    wake: bool = True
    run_all: bool = False


@dataclass(frozen=True)
class Clock:
    now: Callable[[], datetime] = lambda: datetime.now(UTC)
    monotonic: Callable[[], float] = time.monotonic
    sleep: Callable[[float], None] = time.sleep


@dataclass(frozen=True)
class _StagedRun:
    run_id: str
    hwtest_dir: str
    proc_name: str
    planned: int
    initial: dict


def process_name_for_bundle(bundle: str) -> str:
    return 'SwitchHWTest27e' if bundle == ARM64E_BUNDLE else 'SwitchHWTest'


def ios_major_from_status(status: dict) -> int:
    version = str(status.get('os_version') or '').strip()
    if version:
        head = version.split('.', 1)[0]
        if head.isdigit():
            return int(head)
    deployed = status.get('deployed')
    if isinstance(deployed, dict):
        ios = deployed.get('ios')
        if isinstance(ios, int) and ios > 0:
            return ios
        if isinstance(ios, str) and ios.isdigit():
            return int(ios)
    return 0


def known_tests(ios: int | None = None) -> dict[str, bool]:
    tests = dict(dev_hwtest.TESTS)
    if ios is None or ios == 0:
        for group in dev_hwtest.BY_IOS.values():
            tests.update(group)
    elif str(ios) in dev_hwtest.BY_IOS:
        tests.update(dev_hwtest.BY_IOS[str(ios)])
    return tests


def validate_test_ids(test_ids: Sequence[str], ios: int | None = None) -> list[str]:
    ordered = list(dict.fromkeys(test_ids))
    if not ordered:
        raise ValueError('specify at least one test id or pass --all')
    every = known_tests(None)
    available = known_tests(ios)
    errors: list[str] = []
    for test_id in ordered:
        if test_id not in every:
            close = difflib.get_close_matches(test_id, list(every), n=3, cutoff=0.5)
            hint = f' (did you mean: {", ".join(close)}?)' if close else ''
            errors.append(f'unknown test id {test_id!r}{hint}')
        elif ios and test_id not in available:
            versions = [ver for ver, group in dev_hwtest.BY_IOS.items() if test_id in group]
            need = '/'.join(sorted(versions)) or 'another iOS version'
            errors.append(f'test {test_id!r} requires iOS {need}, device is running iOS {ios}')
    if errors:
        raise ValueError('; '.join(errors))
    return ordered


def default_non_interactive_tests(ios: int | None = None) -> list[str]:
    return [test_id for test_id, interactive in known_tests(ios).items() if not interactive]


def make_run_id(boot_uuid: str, started: datetime | None = None) -> str:
    now = started or datetime.now(UTC)
    prefix = boot_uuid.strip() or 'UNKNOWN'
    return f'{prefix}-{now.strftime("%Y%m%d-%H%M%S")}'


def build_pending_report(
    run_id: str,
    boot_uuid: str,
    ios: int,
    test_ids: Sequence[str],
    started: datetime | None = None,
) -> dict:
    now = started or datetime.now(UTC)
    stamp = now.astimezone(UTC).strftime('%Y-%m-%dT%H:%M:%S.') + f'{now.microsecond // 1000:03d}Z'
    return {
        'schema': 2,
        'run': {
            'id': run_id,
            'boot_uuid': boot_uuid,
            'ios': ios,
            'started': stamp,
            'status': 'running',
            'current': None,
            'finished': None,
            'order': list(test_ids),
            'interruption': None,
        },
        'identity': {},
        'summary': {
            'pass': 0,
            'fail': 0,
            'skip': 0,
            'crashed': 0,
            'planned': len(test_ids),
        },
        'results': [],
    }


def _write_json_atomic(path: Path, report: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f'.{path.name}.tmp.{os.getpid()}')
    tmp.write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    os.replace(tmp, path)


def query_status(transport: Transport) -> dict:
    res = transport.ctl(['status'])
    if res.returncode != 0:
        err = res.stderr.decode(errors='replace').strip() or f'exit {res.returncode}'
        raise RuntimeError(f'switch-ctl status failed: {err}')
    try:
        data = json.loads(res.stdout.decode('utf-8'))
    except ValueError as exc:
        raise RuntimeError(f'invalid JSON from switch-ctl status: {exc}') from exc
    if not isinstance(data, dict):
        raise RuntimeError('unexpected non-object response from switch-ctl status')
    return data


def _find_pids(status: dict, proc_name: str) -> list[int]:
    return [
        entry['pid']
        for entry in (status.get('processes') or [])
        if isinstance(entry, dict) and entry.get('name') == proc_name and isinstance(entry.get('pid'), int)
    ]


def _stop_pids(transport: Transport, pids: Sequence[int]) -> None:
    if not pids:
        return
    args = ' '.join(str(pid) for pid in pids)
    transport.run_shell(f'kill -9 {args} 2>/dev/null || true')


def resolve_container(
    transport: Transport,
    bundle: str,
    *,
    sleep_fn: Callable[[float], None] = time.sleep,
) -> str:
    res = transport.ctl(['container', bundle])
    if res.returncode == 0:
        path = res.stdout.decode('utf-8', errors='replace').strip()
        if path:
            return path
    # System apps may not have a Data container until first launch.
    launch = transport.ctl(['open', bundle])
    if launch.returncode != 0:
        err = launch.stderr.decode(errors='replace').strip() or f'exit {launch.returncode}'
        raise RuntimeError(f'no Data container for {bundle} and initial launch failed: {err}')
    for _ in range(10):
        sleep_fn(0.5)
        res = transport.ctl(['container', bundle])
        if res.returncode == 0:
            path = res.stdout.decode('utf-8', errors='replace').strip()
            if path:
                return path
    raise RuntimeError(f'Data container for {bundle} did not appear after initial launch')


def stage_pending_run(transport: Transport, container: str, run_id: str, report: dict) -> str:
    app_support = f'{container.rstrip("/")}/Library/Application Support'
    hwtest_dir = f'{app_support}/hwtest'
    payload = (json.dumps(report, indent=2, sort_keys=True) + '\n').encode('utf-8')
    script = (
        'set -eu\n'
        f'SUP={shlex.quote(app_support)}\n'
        f'DIR={shlex.quote(hwtest_dir)}\n'
        f'ID={shlex.quote(run_id)}\n'
        'mkdir -p "$DIR"\n'
        'TMP_J="$DIR/$ID.json.tmp.$$"\n'
        'TMP_A="$DIR/.autorun.tmp.$$"\n'
        'cat > "$TMP_J"\n'
        'printf \'%s\\n\' "$ID" > "$TMP_A"\n'
        f'chown {MOBILE_OWNER} "$SUP" "$DIR" "$TMP_J" "$TMP_A" 2>/dev/null || true\n'
        'chmod 0644 "$TMP_J" "$TMP_A"\n'
        'mv -f "$TMP_J" "$DIR/$ID.json"\n'
        'mv -f "$TMP_A" "$DIR/.autorun"\n'
    )
    res = transport.run_shell(script, input_bytes=payload)
    if res.returncode != 0:
        err = res.stderr.decode(errors='replace').strip() or f'exit {res.returncode}'
        raise RuntimeError(f'failed staging {run_id} into {hwtest_dir}: {err}')
    return hwtest_dir


def poll_run_file(transport: Transport, hwtest_dir: str, run_id: str) -> tuple[str, dict | None]:
    q_j = shlex.quote(f'{hwtest_dir}/{run_id}.journal')
    q_f = shlex.quote(f'{hwtest_dir}/{run_id}.json')
    script = (
        f'if [ -f {q_j} ]; then echo JOURNAL; cat {q_j}; '
        f'elif [ -f {q_f} ]; then echo JSON; cat {q_f}; '
        'else echo MISSING; fi'
    )
    res = transport.run_shell(script)
    if res.returncode != 0:
        return 'ERROR', None
    head, _, body = res.stdout.partition(b'\n')
    kind = head.decode('ascii', errors='replace').strip()
    if kind == 'JOURNAL':
        return kind, from_journal(body)
    if kind == 'JSON':
        try:
            parsed = json.loads(body.decode('utf-8'))
        except ValueError:
            return kind, None
        return kind, parsed if isinstance(parsed, dict) else None
    return kind or 'MISSING', None


def format_summary(report: dict, *, note: str | None = None) -> str:
    run = report.get('run') or {}
    summary = report.get('summary') or {}
    results = report.get('results') or []
    header = (
        f'hwtest {run.get("id", "?")} status={run.get("status", "?")} '
        f'pass={summary.get("pass", 0)} fail={summary.get("fail", 0)} '
        f'skip={summary.get("skip", 0)} crashed={summary.get("crashed", 0)} '
        f'planned={summary.get("planned", len(run.get("order") or []))}'
    )
    lines = [header]
    if note:
        lines.append(f'note: {note}')
    for entry in results:
        if not isinstance(entry, dict):
            continue
        verdict = str(entry.get('verdict', '?')).upper()
        ms = entry.get('milliseconds', 0)
        detail = str(entry.get('detail') or '').strip()
        suffix = f'  {detail}' if detail and verdict != 'PASS' else ''
        lines.append(f'  {verdict:<5} {entry.get("id", "?")} ({ms} ms){suffix}')
    return '\n'.join(lines)


def report_succeeded(report: dict) -> bool:
    run = report.get('run') or {}
    summary = report.get('summary') or {}
    if run.get('status') != 'done':
        return False
    return int(summary.get('fail', 0)) == 0 and int(summary.get('crashed', 0)) == 0


def _finish(report: dict, options: RunOptions, *, note: str | None = None) -> int:
    if options.out is not None:
        _write_json_atomic(options.out, report)
    print(format_summary(report, note=note))
    if note is not None:
        return 1
    return 0 if report_succeeded(report) else 1


def _prepare_and_launch(
    transport: Transport,
    test_ids: Sequence[str],
    options: RunOptions,
    clock: Clock,
) -> _StagedRun:
    if not options.run_all:
        # Validate test names upfront before waking or touching device state.
        validate_test_ids(test_ids, ios=None)

    status = query_status(transport)
    ios = ios_major_from_status(status)
    chosen = default_non_interactive_tests(ios) if options.run_all else validate_test_ids(test_ids, ios=ios)

    screen = status.get('screen') or {}
    if options.wake and screen.get('display_on') is False:
        wake = transport.ctl(['button', 'wake'])
        if wake.returncode != 0:
            err = wake.stderr.decode(errors='replace').strip() or f'exit {wake.returncode}'
            raise RuntimeError(f'failed waking display: {err}')
        clock.sleep(0.5)

    proc_name = process_name_for_bundle(options.bundle)
    container = resolve_container(transport, options.bundle, sleep_fn=clock.sleep)

    # Refresh status in case resolve_container had to launch the app once, then kill any running instance.
    pids = _find_pids(query_status(transport), proc_name)
    if pids:
        _stop_pids(transport, pids)
        clock.sleep(0.3)

    boot_uuid = str(status.get('boot_uuid') or '')
    started = clock.now()
    run_id = make_run_id(boot_uuid, started)
    pending = build_pending_report(run_id, boot_uuid, ios or 27, chosen, started=started)
    hwtest_dir = stage_pending_run(transport, container, run_id, pending)

    launch = transport.ctl(['open', options.bundle])
    if launch.returncode != 0:
        err = launch.stderr.decode(errors='replace').strip() or f'exit {launch.returncode}'
        raise RuntimeError(f'failed launching {options.bundle}: {err}')
    return _StagedRun(
        run_id=run_id,
        hwtest_dir=hwtest_dir,
        proc_name=proc_name,
        planned=len(chosen),
        initial=pending,
    )


def _handle_process_exit(transport: Transport, staged: _StagedRun, latest: dict, options: RunOptions) -> int:
    # Re-check once in case the app exited immediately after RunStore.close.
    _, final_parsed = poll_run_file(transport, staged.hwtest_dir, staged.run_id)
    if final_parsed is not None:
        latest = final_parsed
        if (final_parsed.get('run') or {}).get('status') in ('done', 'cancelled'):
            return _finish(final_parsed, options)
    cur = (latest.get('run') or {}).get('current')
    reason = (
        f'{staged.proc_name} exited while running {cur}'
        if cur
        else f'{staged.proc_name} exited before finishing run {staged.run_id}'
    )
    return _finish(latest, options, note=reason)


def run_hwtest(
    transport: Transport,
    test_ids: Sequence[str],
    options: RunOptions,
    *,
    clock: Clock | None = None,
) -> int:
    clk = clock or Clock()
    staged = _prepare_and_launch(transport, test_ids, options, clk)
    start_mono = clk.monotonic()
    deadline = start_mono + max(options.timeout, 1.0)
    latest = staged.initial
    saw_journal = False
    last_progress: tuple[int, object] = (-1, None)
    dead_streak = 0

    while True:
        kind, parsed = poll_run_file(transport, staged.hwtest_dir, staged.run_id)
        if parsed is not None:
            latest = parsed
            saw_journal = saw_journal or kind == 'JOURNAL'
            run_obj = parsed.get('run') or {}
            progress = (len(parsed.get('results') or []), run_obj.get('current'))
            if progress != last_progress:
                last_progress = progress
                cur_text = f' running={progress[1]}' if progress[1] else ''
                print(f'[{progress[0]}/{staged.planned}]{cur_text}', file=sys.stderr, flush=True)
            if run_obj.get('status') in ('done', 'cancelled'):
                return _finish(parsed, options)

        now_mono = clk.monotonic()
        if now_mono >= deadline:
            cur = (latest.get('run') or {}).get('current')
            return _finish(latest, options, note=f'timed out after {options.timeout:.0f}s (current={cur})')

        if saw_journal or (now_mono - start_mono) >= LAUNCH_GRACE_S:
            dead_streak = 0 if _find_pids(query_status(transport), staged.proc_name) else dead_streak + 1
            if dead_streak >= 2:
                return _handle_process_exit(transport, staged, latest, options)

        clk.sleep(max(options.poll, 0.1))
