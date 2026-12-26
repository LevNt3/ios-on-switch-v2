import io
import json
import os
import struct
import subprocess
import tempfile
import unittest
from collections.abc import Sequence
from dataclasses import dataclass, field
from datetime import UTC, datetime
from pathlib import Path
from unittest import mock

from tools.ctl import ctl, hwtest_runner
from tools.shell import shell


def _fake_png(width: int = 1280, height: int = 720) -> bytes:
    ihdr_data = struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)
    ihdr = struct.pack('>I', len(ihdr_data)) + b'IHDR' + ihdr_data + b'\x00\x00\x00\x00'
    iend = struct.pack('>I', 0) + b'IEND' + b'\x00\x00\x00\x00'
    return ctl.PNG_MAGIC + ihdr + iend


def _completed(stdout: bytes = b'', stderr: bytes = b'', returncode: int = 0) -> subprocess.CompletedProcess[bytes]:
    return subprocess.CompletedProcess(args=['ssh'], returncode=returncode, stdout=stdout, stderr=stderr)


@dataclass
class _FakeDevice:
    polls: Sequence[bytes] = ()
    os_version: str = '27.2'
    display_on: bool = True
    initial_pid: int | None = None
    container_ready_on: int = 1
    alive_after_launch: bool = True
    ctl_calls: list[list[str]] = field(default_factory=list)
    shell_calls: list[tuple[str, bytes | None]] = field(default_factory=list)
    staged: list[dict] = field(default_factory=list)
    _status_count: int = 0
    _container_count: int = 0
    _poll_index: int = 0
    _launched: bool = False

    def _status_bytes(self) -> bytes:
        self._status_count += 1
        procs = [
            {'pid': 100, 'name': 'SpringBoard', 'path': '/System/Library/CoreServices/SpringBoard.app/SpringBoard'}
        ]
        pid = (5000 if self.alive_after_launch else None) if self._launched else self.initial_pid
        if pid is not None:
            procs.append({'pid': pid, 'name': 'SwitchHWTest', 'path': '/Applications/SwitchHWTest.app/SwitchHWTest'})
        return json.dumps(
            {
                'boot_uuid': 'BOOT-UUID',
                'os_build': '24B119',
                'os_version': self.os_version,
                'screen': {'display_on': self.display_on},
                'processes': procs,
            }
        ).encode()

    def ctl(self, args: Sequence[str], *, timeout: float | None = None) -> subprocess.CompletedProcess[bytes]:
        del timeout
        cmd = list(args)
        self.ctl_calls.append(cmd)
        if cmd == ['status']:
            return _completed(self._status_bytes())
        if cmd == ['button', 'wake']:
            self.display_on = True
            return _completed()
        if cmd[:1] == ['container']:
            self._container_count += 1
            if self._container_count < self.container_ready_on:
                return _completed(stderr=b'no Data container\n', returncode=1)
            return _completed(b'/private/var/mobile/Containers/Data/Application/UUID-1\n')
        if cmd[:1] == ['open']:
            self._launched = True
            return _completed()
        raise AssertionError(f'unexpected ctl {cmd}')

    def run_shell(
        self, script: str, *, input_bytes: bytes | None = None, timeout: float | None = None
    ) -> subprocess.CompletedProcess[bytes]:
        del timeout
        self.shell_calls.append((script, input_bytes))
        if 'kill -9' in script:
            self.initial_pid = None
            return _completed()
        if '.autorun' in script and input_bytes is not None:
            self.staged.append(json.loads(input_bytes.decode()))
            return _completed()
        if 'echo JOURNAL' in script:
            idx = min(self._poll_index, len(self.polls) - 1)
            self._poll_index += 1
            return _completed(self.polls[idx])
        raise AssertionError(f'unexpected shell {script}')


class CtlCliTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.state = self.root / 'Application Support' / 'switch-ios'

    def _run_ctl(
        self,
        argv: list[str],
        *,
        stdout: bytes = b'',
        stderr: bytes = b'',
        returncode: int = 0,
    ) -> tuple[int, list[list[str]]]:
        ssh_calls: list[list[str]] = []

        def fake_which(name: str) -> str | None:
            return {'inetcat': '/opt/homebrew/bin/inetcat', 'idevice_id': '/opt/homebrew/bin/idevice_id'}.get(name)

        def fake_run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess[bytes]:
            if command[0].endswith('idevice_id'):
                return subprocess.CompletedProcess(command, 0, stdout='00008020-UNITTEST\n', stderr='')
            ssh_calls.append(command)
            return subprocess.CompletedProcess(command, returncode, stdout=stdout, stderr=stderr)

        with (
            mock.patch.dict(os.environ, {'SWITCH_HOME': str(self.state), 'BUILD_WORKING_DIRECTORY': str(self.root)}),
            mock.patch.object(ctl.shutil, 'which', side_effect=fake_which),
            mock.patch.object(shell.shutil, 'which', side_effect=fake_which),
            mock.patch.object(ctl.subprocess, 'run', side_effect=fake_run),
            mock.patch.object(shell.subprocess, 'run', side_effect=fake_run),
        ):
            rc = ctl.main(argv)
        return rc, ssh_calls

    def test_reuses_shell_transport_and_quotes_remote_arguments(self) -> None:
        rc, (cmd,) = self._run_ctl(['text', "hello 'world' $HOME", '--delay-ms', '40'])
        self.assertEqual(rc, 0)
        self.assertIn('ProxyCommand=/opt/homebrew/bin/inetcat -u 00008020-UNITTEST 22', cmd)
        self.assertIn('StrictHostKeyChecking=accept-new', cmd)
        self.assertIn('HostKeyAlias=switch-dev-00008020-UNITTEST', cmd)
        self.assertIn('BatchMode=yes', cmd)
        remote = cmd[cmd.index('root@switch-dev-00008020-UNITTEST') + 1 :]
        self.assertEqual(remote, ["/var/jb/usr/bin/switch-ctl text 'hello '\"'\"'world'\"'\"' $HOME' --delay-ms 40"])

    def test_all_input_and_system_subcommands(self) -> None:
        cases = [
            (
                ['--udid', 'dev1', 'tap', '640', '360', '--hold-ms', '80'],
                '/var/jb/usr/bin/switch-ctl tap 640 360 --hold-ms 80',
            ),
            (
                ['--udid', 'dev1', 'swipe', '10', '20', '300', '400', '--ms', '250', '--steps', '12', '--panel'],
                '/var/jb/usr/bin/switch-ctl swipe 10 20 300 400 --ms 250 --steps 12 --panel',
            ),
            (
                ['--udid', 'dev1', 'touch', 'down', '1', '100', '200', '--edge'],
                '/var/jb/usr/bin/switch-ctl touch down 1 100 200 --edge',
            ),
            (['--udid', 'dev1', 'touch', 'up', '1'], '/var/jb/usr/bin/switch-ctl touch up 1'),
            (
                ['--udid', 'dev1', 'button', 'capture', '--hold-ms', '50'],
                '/var/jb/usr/bin/switch-ctl button capture --hold-ms 50',
            ),
            (
                ['--udid', 'dev1', 'key', 'return', '--mod', 'cmd+shift'],
                '/var/jb/usr/bin/switch-ctl key return --mod cmd+shift',
            ),
            (
                ['--udid', 'dev1', 'open', 'com.brunostjohn.switch.hwtest'],
                '/var/jb/usr/bin/switch-ctl open com.brunostjohn.switch.hwtest',
            ),
            (
                ['--udid', 'dev1', 'container', 'com.brunostjohn.switch.hwtest'],
                '/var/jb/usr/bin/switch-ctl container com.brunostjohn.switch.hwtest',
            ),
            (['--udid', 'dev1', 'status'], '/var/jb/usr/bin/switch-ctl status'),
        ]
        for argv, expected in cases:
            rc, (cmd,) = self._run_ctl(argv)
            self.assertEqual(rc, 0, argv)
            self.assertEqual(cmd[-1], expected)

    def test_touch_down_requires_coordinates(self) -> None:
        with self.assertRaises(SystemExit):
            ctl.main(['--udid', 'dev1', 'touch', 'down', '0'])

    def test_screenshot_validates_png_and_writes_relative_to_working_dir(self) -> None:
        png = _fake_png(1280, 720)
        rc, (cmd,) = self._run_ctl(['--udid', 'dev1', 'screenshot', 'shots/live.png', '--rotate', 'auto'], stdout=png)
        self.assertEqual(rc, 0)
        self.assertEqual(cmd[-1], '/var/jb/usr/bin/switch-ctl screenshot - --rotate auto --source auto')
        self.assertEqual((self.root / 'shots' / 'live.png').read_bytes(), png)

        rc_bad, _ = self._run_ctl(['--udid', 'dev1', 'screenshot', 'shots/bad.png'], stdout=b'not a png')
        self.assertEqual(rc_bad, 1)
        self.assertFalse((self.root / 'shots' / 'bad.png').exists())

    def test_hwtest_list_works_offline(self) -> None:
        buf = io.StringIO()
        with mock.patch('sys.stdout', buf):
            rc = ctl.main(['hwtest', '--list'])
        self.assertEqual(rc, 0)
        self.assertIn('gpu.clear.formats', buf.getvalue())
        self.assertIn('metal4.device', buf.getvalue())

    def test_build_file_has_no_bootstrap_dependency_or_keys(self) -> None:
        build_text = (Path(__file__).absolute().parent / 'BUILD.bazel').read_text()
        self.assertNotIn('//bootstrap', build_text)
        self.assertNotIn('client-key', build_text)
        self.assertNotIn('host-public', build_text)


class HWTestRunnerTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.fixed_now = datetime(2026, 12, 5, 15, 30, 0, tzinfo=UTC)

    def _step_clock(self, step: float = 0.5) -> hwtest_runner.Clock:
        state = {'t': 0.0}

        def mono() -> float:
            state['t'] += step
            return state['t']

        return hwtest_runner.Clock(now=lambda: self.fixed_now, monotonic=mono, sleep=lambda _s: None)

    def test_validate_test_ids_handles_dedup_typos_and_ios_versions(self) -> None:
        self.assertEqual(
            hwtest_runner.validate_test_ids(['gpu.clear.formats', 'cpu.async_timers', 'gpu.clear.formats'], ios=17),
            ['gpu.clear.formats', 'cpu.async_timers'],
        )
        self.assertEqual(hwtest_runner.validate_test_ids(['metal4.device'], ios=27), ['metal4.device'])
        with self.assertRaises(ValueError) as bad_ios:
            hwtest_runner.validate_test_ids(['metal4.device'], ios=17)
        self.assertIn('requires iOS 27', str(bad_ios.exception))
        with self.assertRaises(ValueError) as typo:
            hwtest_runner.validate_test_ids(['gpu.clear.formts'], ios=27)
        self.assertIn('gpu.clear.formats', str(typo.exception))

    def test_build_pending_report_matches_schema_2(self) -> None:
        ts = datetime(2026, 12, 5, 15, 30, 0, 123000, tzinfo=UTC)
        rep = hwtest_runner.build_pending_report('BOOT-1-20261205-153000', 'BOOT-1', 27, ['gpu.clear.formats'], ts)
        self.assertEqual(rep['schema'], 2)
        self.assertEqual(rep['run']['status'], 'running')
        self.assertIsNone(rep['run']['current'])
        self.assertEqual(rep['run']['started'], '2026-12-05T15:30:00.123Z')
        self.assertEqual(rep['run']['order'], ['gpu.clear.formats'])
        self.assertEqual(rep['summary']['planned'], 1)
        self.assertEqual(rep['identity'], {})
        self.assertEqual(rep['results'], [])

    def test_run_hwtest_wakes_stages_polls_journal_and_writes_output(self) -> None:
        run_id = 'BOOT-UUID-20261205-153000'
        base = hwtest_runner.build_pending_report(run_id, 'BOOT-UUID', 27, ['gpu.clear.formats'], self.fixed_now)
        journal = b'JOURNAL\n' + (json.dumps(base) + '\n' + json.dumps({'begin': 'gpu.clear.formats'}) + '\n').encode()
        done = {
            **base,
            'run': {**base['run'], 'status': 'done', 'finished': '2026-12-05T15:30:05.000Z'},
            'identity': {'build': '24B119', 'ios': '27'},
            'summary': {'pass': 1, 'fail': 0, 'skip': 0, 'crashed': 0, 'planned': 1},
            'results': [{'id': 'gpu.clear.formats', 'verdict': 'pass', 'milliseconds': 42.5, 'detail': ''}],
        }
        dev = _FakeDevice(
            display_on=False,
            initial_pid=4242,
            container_ready_on=2,
            polls=[journal, b'JSON\n' + json.dumps(done).encode()],
        )
        out_path = self.root / 'out' / 'hwtest.json'
        rc = hwtest_runner.run_hwtest(
            dev,
            ['gpu.clear.formats'],
            hwtest_runner.RunOptions(out=out_path, timeout=60.0, poll=0.1),
            clock=self._step_clock(0.5),
        )
        self.assertEqual(rc, 0)
        self.assertIn(['button', 'wake'], dev.ctl_calls)
        self.assertEqual(dev.staged[0]['run']['id'], run_id)
        self.assertTrue(any('chown 501:501' in script for script, _ in dev.shell_calls))
        self.assertTrue(any('kill -9 5000' in script for script, _ in dev.shell_calls))
        written = json.loads(out_path.read_text())
        self.assertEqual(written['run']['status'], 'done')
        self.assertEqual(written['summary']['pass'], 1)

    def test_run_hwtest_detects_crash_without_waiting_for_timeout(self) -> None:
        base = hwtest_runner.build_pending_report(
            'BOOT-UUID-20261205-153000', 'BOOT-UUID', 27, ['gpu.clear.formats'], self.fixed_now
        )
        journal = b'JOURNAL\n' + (json.dumps(base) + '\n' + json.dumps({'begin': 'gpu.clear.formats'}) + '\n').encode()
        dev = _FakeDevice(polls=[journal], alive_after_launch=False)
        out_path = self.root / 'crash.json'
        buf = io.StringIO()
        with mock.patch('sys.stdout', buf):
            rc = hwtest_runner.run_hwtest(
                dev,
                ['gpu.clear.formats'],
                hwtest_runner.RunOptions(out=out_path, timeout=300.0, poll=0.1),
                clock=self._step_clock(1.0),
            )
        self.assertEqual(rc, 1)
        self.assertIn('exited while running gpu.clear.formats', buf.getvalue())
        self.assertEqual(json.loads(out_path.read_text())['run']['current'], 'gpu.clear.formats')

    def test_run_hwtest_returns_1_on_failing_test(self) -> None:
        base = hwtest_runner.build_pending_report(
            'BOOT-UUID-20261205-153000', 'BOOT-UUID', 17, ['cpu.async_timers'], self.fixed_now
        )
        failed = {
            **base,
            'run': {**base['run'], 'status': 'done'},
            'summary': {'pass': 0, 'fail': 1, 'skip': 0, 'crashed': 0, 'planned': 1},
            'results': [{'id': 'cpu.async_timers', 'verdict': 'fail', 'milliseconds': 12.0, 'detail': 'late'}],
        }
        dev = _FakeDevice(os_version='17.7', polls=[b'JSON\n' + json.dumps(failed).encode()])
        rc = hwtest_runner.run_hwtest(
            dev,
            ['cpu.async_timers'],
            hwtest_runner.RunOptions(timeout=30.0, poll=0.1),
            clock=self._step_clock(0.5),
        )
        self.assertEqual(rc, 1)

    def test_run_hwtest_returns_1_on_timeout(self) -> None:
        base = hwtest_runner.build_pending_report(
            'BOOT-UUID-20261205-153000', 'BOOT-UUID', 17, ['cpu.async_timers'], self.fixed_now
        )
        dev = _FakeDevice(os_version='17.7', polls=[b'JSON\n' + json.dumps(base).encode()])
        rc = hwtest_runner.run_hwtest(
            dev,
            ['cpu.async_timers'],
            hwtest_runner.RunOptions(timeout=2.0, poll=0.1),
            clock=self._step_clock(1.5),
        )
        self.assertEqual(rc, 1)


if __name__ == '__main__':
    unittest.main()
