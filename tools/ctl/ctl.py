"""Host-side USB control harness for a development Switch running iPadOS.

    bazel run //tools/ctl -- [--udid UDID] [-i KEY] tap <x> <y> [--hold-ms N] [--panel]
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] swipe <x0> <y0> <x1> <y1> [--ms N] [--steps N] [--panel]
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] touch down|move|up <id> [<x> <y>] [--panel] [--edge]
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] button home|lock|wake|power|volup|voldown|screenshot|capture
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] key <key> [--mod M] [--hold-ms N] [--action click|down|up]
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] text "<ascii>" [--delay-ms N]
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] open <bundle_id>
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] container <bundle_id>
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] status
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] screenshot <local.png> [--rotate auto|none|90|180|270]
    bazel run //tools/ctl -- [--udid UDID] [-i KEY] hwtest [--out result.json] [--timeout S] <test_id...>

Reuses tools/shell's libusbmuxd (`inetcat 22`) SSH transport and per-UDID known_hosts pinning.
"""

from __future__ import annotations

import argparse
import os
import shlex
import shutil
import struct
import subprocess
import sys
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path

from tools.ctl import hwtest_runner
from tools.shell import shell

CTL_BIN = '/var/jb/usr/bin/switch-ctl'
PNG_MAGIC = b'\x89PNG\r\n\x1a\n'


@dataclass(frozen=True)
class DeviceTransport:
    udid: str
    known_hosts: Path
    inetcat: str
    identity: Path | None = None

    @classmethod
    def connect(
        cls,
        *,
        udid: str | None = None,
        identity: Path | None = None,
        known_hosts: Path | None = None,
    ) -> DeviceTransport:
        inetcat = shutil.which('inetcat')
        if not inetcat:
            raise SystemExit(
                'inetcat (libusbmuxd, `brew install libimobiledevice`) is not on PATH: it carries ssh over USB'
            )
        resolved_udid = shell.discover_udid(udid)
        kh = shell.resolve_user_path(known_hosts) if known_hosts else shell.default_known_hosts()
        kh.parent.mkdir(parents=True, exist_ok=True)
        ident = shell.resolve_user_path(identity) if identity else None
        return cls(udid=resolved_udid, known_hosts=kh, inetcat=inetcat, identity=ident)

    def _run_remote(
        self,
        remote: str,
        *,
        input_bytes: bytes | None = None,
        timeout: float | None = None,
    ) -> subprocess.CompletedProcess[bytes]:
        options = shell.SshOptions(identity=self.identity, remote=(remote,), batch=True)
        command = shell.ssh_command(self.udid, self.known_hosts, self.inetcat, options)
        return subprocess.run(command, input=input_bytes, capture_output=True, timeout=timeout, check=False)

    def run_argv(
        self,
        argv: Sequence[str],
        *,
        input_bytes: bytes | None = None,
        timeout: float | None = None,
    ) -> subprocess.CompletedProcess[bytes]:
        return self._run_remote(shlex.join(argv), input_bytes=input_bytes, timeout=timeout)

    def run_shell(
        self,
        script: str,
        *,
        input_bytes: bytes | None = None,
        timeout: float | None = None,
    ) -> subprocess.CompletedProcess[bytes]:
        return self._run_remote(script, input_bytes=input_bytes, timeout=timeout)

    def ctl(self, args: Sequence[str], *, timeout: float | None = None) -> subprocess.CompletedProcess[bytes]:
        return self.run_argv([CTL_BIN, *args], timeout=timeout)


def parse_png_dimensions(data: bytes) -> tuple[int, int]:
    if len(data) < 24 or data[:8] != PNG_MAGIC or data[12:16] != b'IHDR':
        raise ValueError('output is not a valid PNG image')
    width, height = struct.unpack('>II', data[16:24])
    if width == 0 or height == 0:
        raise ValueError(f'PNG has invalid dimensions {width}x{height}')
    return width, height


def write_bytes_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f'.{path.name}.tmp.{os.getpid()}')
    tmp.write_bytes(data)
    os.replace(tmp, path)


def _forward_remote(res: subprocess.CompletedProcess[bytes]) -> int:
    if res.stdout:
        sys.stdout.buffer.write(res.stdout)
        sys.stdout.buffer.flush()
    if res.stderr:
        sys.stderr.buffer.write(res.stderr)
        sys.stderr.buffer.flush()
    return res.returncode


def _opt(flag: str, value: object | None) -> list[str]:
    return [flag, str(value)] if value is not None else []


def _flag(name: str, enabled: bool) -> list[str]:
    return [name] if enabled else []


def _tap_args(a: argparse.Namespace) -> list[str]:
    return ['tap', str(a.x), str(a.y), *_opt('--hold-ms', a.hold_ms), *_flag('--panel', a.panel)]


def _swipe_args(a: argparse.Namespace) -> list[str]:
    return [
        'swipe',
        str(a.x0),
        str(a.y0),
        str(a.x1),
        str(a.y1),
        *_opt('--ms', a.ms),
        *_opt('--steps', a.steps),
        *_flag('--panel', a.panel),
    ]


def _touch_args(a: argparse.Namespace) -> list[str]:
    coords = [str(v) for v in (a.x, a.y) if v is not None]
    return ['touch', a.action, str(a.id), *coords, *_flag('--panel', a.panel), *_flag('--edge', a.edge)]


def _button_args(a: argparse.Namespace) -> list[str]:
    return ['button', a.name, *_opt('--hold-ms', a.hold_ms), *_opt('--action', a.action)]


def _key_args(a: argparse.Namespace) -> list[str]:
    return ['key', a.key, *_opt('--mod', a.mod), *_opt('--hold-ms', a.hold_ms), *_opt('--action', a.action)]


def _text_args(a: argparse.Namespace) -> list[str]:
    return ['text', a.string, *_opt('--delay-ms', a.delay_ms)]


_REMOTE_BUILDERS: dict[str, Callable[[argparse.Namespace], list[str]]] = {
    'tap': _tap_args,
    'swipe': _swipe_args,
    'touch': _touch_args,
    'button': _button_args,
    'key': _key_args,
    'text': _text_args,
    'open': lambda a: ['open', a.bundle_id],
    'container': lambda a: ['container', a.bundle_id],
    'status': lambda _a: ['status'],
}


def _add_input_commands(sub: argparse._SubParsersAction[argparse.ArgumentParser]) -> None:
    tap = sub.add_parser('tap', help='tap screen at (x, y)')
    tap.add_argument('x', type=int)
    tap.add_argument('y', type=int)
    tap.add_argument('--hold-ms', type=int)
    tap.add_argument('--panel', action='store_true')

    swipe = sub.add_parser('swipe', help='swipe from (x0, y0) to (x1, y1)')
    swipe.add_argument('x0', type=int)
    swipe.add_argument('y0', type=int)
    swipe.add_argument('x1', type=int)
    swipe.add_argument('y1', type=int)
    swipe.add_argument('--ms', type=int)
    swipe.add_argument('--steps', type=int)
    swipe.add_argument('--panel', action='store_true')

    touch = sub.add_parser('touch', help='explicit multi-touch contact control')
    touch.add_argument('action', choices=['down', 'move', 'up'])
    touch.add_argument('id', type=int)
    touch.add_argument('x', nargs='?', type=int)
    touch.add_argument('y', nargs='?', type=int)
    touch.add_argument('--panel', action='store_true')
    touch.add_argument('--edge', action='store_true')

    btn = sub.add_parser('button', help='press consumer/system/capture button')
    btn.add_argument('name', choices=['home', 'lock', 'wake', 'power', 'volup', 'voldown', 'screenshot', 'capture'])
    btn.add_argument('--hold-ms', type=int)
    btn.add_argument('--action', choices=['click', 'down', 'up'])

    key = sub.add_parser('key', help='inject a single HID keyboard key')
    key.add_argument('key')
    key.add_argument('--mod')
    key.add_argument('--hold-ms', type=int)
    key.add_argument('--action', choices=['click', 'down', 'up'])

    txt = sub.add_parser('text', help='type an ASCII string via HID keyboard')
    txt.add_argument('string')
    txt.add_argument('--delay-ms', type=int)


def _add_system_commands(sub: argparse._SubParsersAction[argparse.ArgumentParser]) -> None:
    open_cmd = sub.add_parser('open', help='launch an app by bundle ID')
    open_cmd.add_argument('bundle_id')

    cont = sub.add_parser('container', help='print Data container path for bundle ID')
    cont.add_argument('bundle_id')

    sub.add_parser('status', help='print JSON device status')

    shot = sub.add_parser('screenshot', help='capture live screen PNG to local file')
    shot.add_argument('out', type=Path)
    shot.add_argument('--rotate', choices=['auto', 'none', '0', '90', '180', '270'], default='auto')
    shot.add_argument('--source', choices=['auto', 'render', 'scanout'], default='auto')

    hwt = sub.add_parser('hwtest', help='stage, run, and collect HW Test results')
    hwt.add_argument('tests', nargs='*', help='test IDs to run (or pass --all)')
    hwt.add_argument('--all', dest='run_all', action='store_true', help='run all non-interactive tests for device iOS')
    hwt.add_argument('--list', dest='list_tests', action='store_true', help='list known test IDs and exit')
    hwt.add_argument('--out', type=Path, help='write final run JSON report to this path')
    hwt.add_argument('--timeout', type=float, default=300.0, help='timeout in seconds (default: 300)')
    hwt.add_argument('--poll', type=float, default=1.0, help='poll interval in seconds (default: 1.0)')
    hwt.add_argument('--bundle', default=hwtest_runner.DEFAULT_BUNDLE, help='HW Test bundle ID')
    hwt.add_argument('--no-wake', action='store_true', help='do not wake display before running')


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('-i', '--identity', type=Path, help='private key file (default: ~/.ssh and ssh-agent)')
    parser.add_argument('--udid', help='target device UDID (default: discover via idevice_id -l)')
    parser.add_argument('--known-hosts', type=Path, help='known_hosts file override')
    sub = parser.add_subparsers(dest='command', required=True)
    _add_input_commands(sub)
    _add_system_commands(sub)
    return parser


def _cmd_screenshot(transport: DeviceTransport, args: argparse.Namespace) -> int:
    remote = ['screenshot', '-', '--rotate', args.rotate, '--source', args.source]
    res = transport.ctl(remote)
    if res.returncode != 0:
        if res.stderr:
            sys.stderr.buffer.write(res.stderr)
            sys.stderr.buffer.flush()
        else:
            print(f'switch-ctl screenshot failed with exit {res.returncode}', file=sys.stderr)
        return res.returncode
    try:
        width, height = parse_png_dimensions(res.stdout)
    except ValueError as exc:
        print(f'screenshot failed: {exc}', file=sys.stderr)
        return 1
    out = shell.resolve_user_path(args.out)
    write_bytes_atomic(out, res.stdout)
    print(f'wrote {out} ({width}x{height}, {len(res.stdout)} bytes)', file=sys.stderr)
    return 0


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    if args.command == 'hwtest' and args.list_tests:
        for test_id, interactive in hwtest_runner.known_tests(None).items():
            tag = ' [interactive]' if interactive else ''
            print(f'{test_id}{tag}')
        return 0
    if args.command == 'touch' and args.action in ('down', 'move') and (args.x is None or args.y is None):
        raise SystemExit(f'touch {args.action}: requires <id> <x> <y>')

    transport = DeviceTransport.connect(udid=args.udid, identity=args.identity, known_hosts=args.known_hosts)
    if args.command == 'screenshot':
        return _cmd_screenshot(transport, args)
    if args.command == 'hwtest':
        out = shell.resolve_user_path(args.out) if args.out else None
        opts = hwtest_runner.RunOptions(
            bundle=args.bundle,
            out=out,
            timeout=args.timeout,
            poll=args.poll,
            wake=not args.no_wake,
            run_all=args.run_all,
        )
        try:
            return hwtest_runner.run_hwtest(transport, args.tests, opts)
        except (ValueError, RuntimeError) as exc:
            print(f'hwtest: {exc}', file=sys.stderr)
            return 1
    return _forward_remote(transport.ctl(_REMOTE_BUILDERS[args.command](args)))


if __name__ == '__main__':
    sys.exit(main())
