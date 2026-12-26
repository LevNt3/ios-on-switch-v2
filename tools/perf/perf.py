"""One session on the device, one report: pull the log archive and the reports over USB, then attribute what was slow.

`pull` copies the running Switch's log archive (`idevicesyslog archive`) and its crash reports (`idevicecrashreport`)
into a new folder and writes the report there, with every device check (tools/devicerun) in checks.txt; `report`
reads an archive (or ndjson files) already on disk; `symbols` extracts reusable unslid symbol tables under
~/Library/Application Support/switch-ios/symbols/<build>/; `shutdown` (and `pull --shutdown`) shuts the Switch down
cleanly before its card is pulled (shutdown.py).
"""

from __future__ import annotations

import argparse
import contextlib
import shutil
import subprocess
import sys
import tarfile
from datetime import UTC, datetime
from pathlib import Path

from tools.devicerun import devicerun
from tools.perf import dumps, hitches, ips, live, report, session, shutdown, source, symbols, trace

KCDATA = Path(__file__).resolve().parents[2] / 'kernel/xnu-12377.121.6/tools/lldbmacros/kcdata.py'
SESSION = '%Y%m%d-%H%M%S'  # a pulled session's folder: the time of its pull
PULL_OVERLAP_S = 60


def pull_age(out: Path, asked_s: int, now: datetime) -> int:
    """Return the seconds of log a pull takes: what was asked, or back to the last pull under out if that is longer.

    On 25 Nov two pulls of 15 minutes each, at 19:49:44 and 20:13:23, left 19:49:45-19:58:24 pulled by neither.
    """
    pulls = []
    for d in out.iterdir() if out.is_dir() else ():
        try:
            pulls.append(datetime.strptime(d.name, SESSION).replace(tzinfo=UTC))
        except ValueError:
            continue
    if not pulls:
        return asked_s
    return max(asked_s, int((now - max(pulls)).total_seconds()) + PULL_OVERLAP_S)


def pull_commands(out: Path, udid: str | None, age_s: int, *, include_crashes: bool = True) -> list[list[str]]:
    """Return the commands that pull one session into out: the log archive as a tar, then optionally crashes."""
    device = ['-u', udid] if udid else []
    cmds = [['idevicesyslog', *device, 'archive', str(out / 'archive.tar'), '--age-limit', str(age_s)]]
    if include_crashes:
        cmds.append(['idevicecrashreport', *device, '-k', '-e', str(out / 'crash')])
    return cmds


def pull(
    out: Path,
    udid: str | None,
    age_s: int,
    *,
    include_crashes: bool = True,
    exact_age: bool = False,
) -> Path:
    """Pull a session into a new folder under out and return its .logarchive: from the last pull's end at least."""
    now = datetime.now(UTC)
    if not exact_age and (reach := pull_age(out, age_s, now)) > age_s:
        print(f'pulling {reach} s of log, back to the last pull under {out}, not {age_s} s', file=sys.stderr)
        age_s = reach
    folder = out / now.strftime(SESSION)
    (folder / 'crash').mkdir(parents=True)
    for cmd in pull_commands(folder, udid, age_s, include_crashes=include_crashes):
        if not shutil.which(cmd[0]):
            raise SystemExit(f'{cmd[0]} is not installed (brew install libimobiledevice)')
        subprocess.run(cmd, check=True)
    staging = folder / 'archive'
    staging.mkdir()
    with tarfile.open(folder / 'archive.tar') as tar:
        tar.extractall(staging, filter='data')
    (folder / 'archive.tar').unlink()
    archive = folder / 'boot.logarchive'
    archive_root(staging).rename(archive)
    if staging.exists():
        staging.rmdir()
    return archive


def write_checks(logs: str, crashes: str | None, folder: Path, ndjson: bool = False) -> Path:
    """Every devicerun check over the pulled logs into folder/checks.txt (and .tsv), the owed checks' rows last."""
    out = folder / 'checks.txt'
    argv = [logs, '--tsv', str(folder / 'checks.tsv'), *(['--crashes', crashes] if crashes else [])]
    with out.open('w') as text, contextlib.redirect_stdout(text):
        devicerun.main(argv + (['--ndjson'] if ndjson else []))
    return out


def archive_root(folder: Path) -> Path:
    """Return the log archive in an extracted pull: the folder itself, or the one folder in it, holding Info.plist."""
    if (folder / 'Info.plist').exists():
        return folder
    inside = [d for d in folder.iterdir() if d.is_dir() and (d / 'Info.plist').exists()]
    if len(inside) != 1:
        raise SystemExit(f'no log archive in {folder}: no Info.plist at its top or one level down')
    return inside[0]


def _detect_build(reports: list[ips.Report], boots: set[str]) -> str:
    for r in reports:
        if r.build and (not boots or r.boot in boots):
            return r.build
    return next((r.build for r in reports if r.build), '')


def dumps_only(crashes: str, kcdata: str | None, syms: symbols.Symbols) -> str:
    """Return the recorder dumps of a crash folder pulled without its log archive, each summarised."""
    found = dumps.find(crashes)
    out = [f'# Flight recorder dumps in {crashes}: {len(found)}, no log archive (pull one for the rest of the report)']
    for ring, shot in found:
        try:
            out += ['', *dumps.summary(ring, shot, kcdata, {}, syms)]
        except (ValueError, OSError) as exc:
            out += ['', f'{Path(ring).name}: unreadable dump ({exc})']
    return '\n'.join(out) + '\n'


def write_reports(paths: list[str], crashes: str | None, args: argparse.Namespace) -> list[str]:
    kcdata = args.kcdata or (str(KCDATA) if KCDATA.is_file() else None)
    if not paths:
        if not crashes:
            raise SystemExit('report needs a log archive, a crash folder (--crashes), or both')
        return [dumps_only(crashes, kcdata, symbols.load(args.dsc, args.kernel, args.symbols, args.build))]
    recs, images = source.read(paths, args.start, args.end)
    scanned = ips.scan(crashes)
    boots = {b.upper() for b in source.by_boot(recs) if b}
    build = args.build or _detect_build(scanned, boots)
    syms = symbols.load(args.dsc, args.kernel, args.symbols, build)
    pulled = report.Pulled(scanned, images, ips.spin_files(crashes), dumps.find(crashes), kcdata, syms)
    texts = []
    for boot, boot_recs in source.by_boot(recs).items():
        if not boot or (args.boot and not boot.upper().startswith(args.boot.upper())):
            continue
        texts.append(report.render(session.build(boot, boot_recs), pulled))
    return texts


def run_symbols(args: argparse.Namespace) -> int:
    if (args.dsc or args.binary) and not args.build and not args.out:
        raise SystemExit('--dsc and --binary need --build (or --out)')
    out_dir = Path(args.out) if args.out else symbols.SYMBOLS_ROOT / args.build
    written = 0
    if args.dsc:
        n = symbols.extract_dsc(Path(args.dsc), out_dir / 'dsc.tsv')
        print(f'wrote {n} shared-cache image ranges to {out_dir / "dsc.tsv"}', file=sys.stderr)
        written += n
    for kernel in args.kernel or []:
        uuid, out, n = symbols.extract_kernel(Path(kernel))
        print(f'wrote {n} symbols of kernel {uuid} to {out}', file=sys.stderr)
        written += n
    for bin_path in args.binary or []:
        bp = Path(bin_path)
        n = symbols.extract_macho(bp, out_dir / f'{bp.name}.tsv', relative=True)
        print(f'wrote {n} symbols to {out_dir / (bp.name + ".tsv")}', file=sys.stderr)
        written += n
    if written == 0:
        raise SystemExit('pass at least one of --dsc, --kernel, or --binary')
    return 0


def _add_symbol_flags(p: argparse.ArgumentParser) -> None:
    p.add_argument('--dsc', help='unslid shared-cache .tsv table, symbol directory, or dyld_shared_cache file')
    p.add_argument('--kernel', help="a kernel Mach-O, or a <UUID>.tsv table: names that kernel's addresses alone")
    p.add_argument('--symbols', help='symbol dir (default: ~/Library/Application Support/switch-ios/symbols/<build>)')
    p.add_argument('--build', default='', help='IPSW build id (e.g. 24B119) for symbol directory lookup')


def _add_report_flags(p: argparse.ArgumentParser) -> None:
    p.add_argument('--out', help='write the report here instead of printing it')
    p.add_argument('--boot', help='only the boot whose UUID starts with this')
    p.add_argument('--start', help="log show's --start, e.g. '2026-11-23 00:15:00'")
    p.add_argument('--end', help="log show's --end")
    _add_symbol_flags(p)


def _add_hitch_trace_live_parsers(sub: argparse._SubParsersAction[argparse.ArgumentParser]) -> None:
    hit = sub.add_parser('hitches', help='dissect every slow or missed-deadline frame in a .rec dump or folder')
    hit.add_argument('target', help='path to a Switch-recorder-*.rec/.ktrace file or a folder of dumps')
    hit.add_argument('--min-ms', type=float, default=hitches.DEFAULT_MIN_MS, help='frame gap threshold in ms')
    hit.add_argument('--stall-ms', type=float, default=hitches.DEFAULT_STALL_MS, help='standalone app stall threshold')
    hit.add_argument('--top', type=int, default=12, help='max hitches to print per dump (default 12)')
    hit.add_argument('--chronological', action='store_true', help='list hitches in time order instead of worst-first')
    hit.add_argument('--include-low-cadence', action='store_true', help='also show idle low-cadence frame gaps')
    hit.add_argument('--json', action='store_true', help='emit structured JSON instead of text')
    hit.add_argument('--out', help='write output to this file instead of stdout')
    _add_symbol_flags(hit)

    trc = sub.add_parser('trace', help='export a .rec/.ktrace dump to Chrome Trace Event JSON for ui.perfetto.dev')
    trc.add_argument('dump', help='path to a Switch-recorder-*.rec or .ktrace file')
    trc.add_argument('--out', required=True, help='output .json or .json.gz path')
    trc.add_argument('--before-ms', type=float, help='export only this many ms before the dump trigger')
    trc.add_argument('--after-ms', type=float, help='export only this many ms after the dump trigger')
    trc.add_argument('--min-syscall-us', type=float, default=trace.DEFAULT_MIN_SYSCALL_US, help='min syscall us')
    _add_symbol_flags(trc)

    liv = sub.add_parser('live', help='run a live USB gesture scenario and capture hitches + trace / stacks')
    liv.add_argument('scenario', choices=list(live.SCENARIOS), help='deterministic UI scenario to drive')
    liv.add_argument('--out', required=True, help='parent folder where the live capture folder is created')
    liv.add_argument('--udid', help='the device, when more than one is plugged in')
    liv.add_argument('--duration', type=float, default=3.5, help='duration in seconds for idle/manual/app-launch')
    liv.add_argument('--bundle', default='com.apple.Preferences', help='bundle ID for app-launch scenario')
    liv.add_argument('--period-us', type=int, help='temporarily set debug.switch_recorder_period_us (recorder boots)')
    liv.add_argument('--min-ms', type=float, default=hitches.DEFAULT_MIN_MS, help='hitch threshold in ms (default 24)')
    liv.add_argument('--target', action='append', help='process name to sample in non-recorder debug mode (repeatable)')
    liv.add_argument('--ca-passes', action='store_true', help='capture QuartzCore per-pass log in non-recorder mode')
    liv.add_argument('--frame-weights', action='store_true', help='capture GPU draw weights in non-recorder mode')
    liv.add_argument('--pack', type=Path, help='shader pack.bin for --frame-weights static instruction counts')
    liv.add_argument('--samples', type=int, default=32, help='stackshot count in non-recorder debug mode (default 32)')
    liv.add_argument('--interval-ms', type=int, default=50, help='ms between stackshots in debug mode (default 50)')
    liv.add_argument('--no-noise-check', action='store_true', help='skip preflight top background CPU check')
    _add_symbol_flags(liv)


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--kcdata', help="XNU's tools/lldbmacros/kcdata.py, which reads a dump's stackshot")
    sub = parser.add_subparsers(dest='command', required=True)
    rep = sub.add_parser('report', help='report on archives already pulled')
    rep.add_argument('logs', nargs='*', help='.logarchive folders (absolute under bazel run) or ndjson files')
    rep.add_argument('--crashes', help='the pulled crash folder (idevicecrashreport -e)')
    pul = sub.add_parser('pull', help='pull a session from the device over USB, then report on it')
    pul.add_argument('folder', help='where the session folder is made (absolute under bazel run)')
    pul.add_argument('--udid', help='the device, when more than one is plugged in')
    pul.add_argument('--age', type=int, default=3600, help='seconds of log to pull (default 3600)')
    pul.add_argument('--no-crashes', action='store_true', help='skip idevicecrashreport (much faster for quick pulls)')
    pul.add_argument('--exact-age', action='store_true', help='do not expand --age back to the previous pull in folder')
    pul.add_argument(
        '--shutdown', action='store_true', help='then shut the Switch down, ready for its card to come out'
    )
    _add_hitch_trace_live_parsers(sub)

    off = sub.add_parser('shutdown', help='shut the Switch down over USB and wait until it has left the bus')
    off.add_argument('--udid', help='the device, when more than one is plugged in')
    for p in (rep, pul):
        _add_report_flags(p)
    sym = sub.add_parser('symbols', help='extract unslid symbol tables for one build or one kernel')
    sym.add_argument('--build', default='', help='IPSW build id (e.g. 24B119 or 21H461), for --dsc and --binary')
    sym.add_argument('--dsc', help='dyld_shared_cache file to extract image ranges from via ipsw dyld')
    sym.add_argument(
        '--kernel',
        action='append',
        help='unstripped kernel Mach-O or kernelcache (repeatable): symbols/kernels/<its UUID>.tsv, via nm',
    )
    sym.add_argument('--binary', action='append', help='unstripped app/bundle Mach-O (repeatable)')
    sym.add_argument('--out', help='output dir (default: ~/Library/Application Support/switch-ios/symbols/<build>)')
    return parser


def _run_hitches(args: argparse.Namespace, kcdata: str | None) -> int:
    syms = symbols.load(args.dsc, args.kernel, args.symbols, args.build)
    opts = hitches.AnalyzeOptions(
        min_ms=args.min_ms,
        stall_ms=args.stall_ms,
        top=args.top,
        chronological=args.chronological,
        include_low_cadence=args.include_low_cadence,
        as_json=args.json,
    )
    text = hitches.analyze_path(args.target, kcdata, syms, options=opts)
    if args.out:
        Path(args.out).write_text(text)
        print(f'wrote {args.out}', file=sys.stderr)
    else:
        sys.stdout.write(text)
    return 0


def _run_trace(args: argparse.Namespace, kcdata: str | None) -> int:
    syms = symbols.load(args.dsc, args.kernel, args.symbols, args.build)
    opts = trace.TraceOptions(before_ms=args.before_ms, after_ms=args.after_ms, min_syscall_us=args.min_syscall_us)
    nev, nbytes = trace.export_dump(args.dump, Path(args.out), kcdata, syms, options=opts)
    print(f'wrote {args.out} ({nev} events, {nbytes // 1024} KiB — open in https://ui.perfetto.dev)', file=sys.stderr)
    return 0


def _run_live(args: argparse.Namespace, kcdata: str | None) -> int:
    opts = live.LiveOptions(
        udid=args.udid,
        kcdata_py=kcdata,
        dsc=args.dsc,
        kernel=args.kernel,
        symbols_dir=args.symbols,
        build_override=args.build,
        duration_s=args.duration,
        bundle=args.bundle,
        period_us=args.period_us,
        min_ms=args.min_ms,
        targets=tuple(args.target) if args.target else ('SpringBoard', 'backboardd'),
        want_ca_passes=args.ca_passes,
        want_frame_weights=args.frame_weights,
        pack_path=args.pack,
        samples=args.samples,
        interval_ms=args.interval_ms,
        check_noise=not args.no_noise_check,
    )
    live.run_live(args.scenario, Path(args.out), options=opts)
    return 0


def main(argv: list[str] | None = None) -> int:
    args = _build_parser().parse_args(argv)
    kcdata = args.kcdata or (str(KCDATA) if KCDATA.is_file() else None)
    direct = {
        'symbols': lambda: run_symbols(args),
        'shutdown': lambda: shutdown.shut_down(args.udid),
        'hitches': lambda: _run_hitches(args, kcdata),
        'trace': lambda: _run_trace(args, kcdata),
        'live': lambda: _run_live(args, kcdata),
    }
    if fn := direct.get(args.command):
        return fn()
    if args.command == 'pull':
        archive = pull(
            Path(args.folder),
            args.udid,
            args.age,
            include_crashes=not args.no_crashes,
            exact_age=args.exact_age,
        )
        logs, crashes = [str(archive)], None if args.no_crashes else str(archive.parent / 'crash')
        args.out = args.out or str(archive.parent / 'report.txt')
    else:
        logs, crashes = args.logs, args.crashes
    text = '\n'.join(write_reports(logs, crashes, args))
    if args.out:
        Path(args.out).write_text(text)
        print(f'wrote {args.out}', file=sys.stderr)
    else:
        sys.stdout.write(text)
    if args.command == 'pull':
        print(f'wrote {write_checks(logs[0], crashes, Path(logs[0]).parent)}', file=sys.stderr)
        if args.shutdown:
            return shutdown.shut_down(args.udid)
        print(shutdown.HINT, file=sys.stderr)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
