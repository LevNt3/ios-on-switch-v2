"""boot.py's nested Bazel call, against a fake bazel emitting Build Event Protocol JSON."""

import json
import os
import subprocess
import unittest
from pathlib import Path
from unittest import mock

from tools.emu import boot

OUTPUT_BASE = '/fake/output_base'
EXECUTION_ROOT = '/fake/output_base/execroot/_main'
PREFIX = ['bazel-out', 'cfg', 'bin']
FILES = {'//:boot': 'boot/ios', '//kernel:prelinked': 'kernel/kernel.macho'}


class FakeBazel:
    """Records each call and writes a minimal BEP JSON log for build invocations."""

    def __init__(self) -> None:
        self.calls = []

    def __call__(self, command: list, **_: object) -> subprocess.CompletedProcess:
        binary, startup, verb, *rest = command
        self.calls.append((verb, rest))
        if binary != 'bazel' or startup != f'--output_base={OUTPUT_BASE}':
            return subprocess.CompletedProcess(command, 2, '')
        if verb == 'build':
            bep_flag = next((a for a in rest if a.startswith('--build_event_json_file=')), None)
            if bep_flag is None:
                return subprocess.CompletedProcess(command, 2, 'missing --build_event_json_file')
            bep = Path(bep_flag.split('=', 1)[1])
            events = [
                {'id': {'workspace': {}}, 'workspaceInfo': {'localExecRoot': EXECUTION_ROOT}},
                {
                    'id': {'namedSet': {'id': '0'}},
                    'namedSetOfFiles': {'files': [{'name': 'boot/ios/switchroot/ios/bl33.bin', 'pathPrefix': PREFIX}]},
                },
                {
                    'id': {'targetCompleted': {'label': '//:boot'}},
                    'completed': {
                        'success': True,
                        'outputGroup': [{'name': 'default', 'fileSets': [{'id': '0'}]}],
                        'directoryOutput': [{'name': FILES['//:boot'], 'pathPrefix': PREFIX}],
                    },
                },
                {
                    'id': {'namedSet': {'id': '1'}},
                    'namedSetOfFiles': {'files': [{'name': FILES['//kernel:prelinked'], 'pathPrefix': PREFIX}]},
                },
                {
                    'id': {'targetCompleted': {'label': '//kernel:prelinked'}},
                    'completed': {
                        'success': True,
                        'outputGroup': [{'name': 'default', 'fileSets': [{'id': '1'}]}],
                    },
                },
            ]
            bep.write_text('\n'.join(json.dumps(e) for e in events) + '\n')
        return subprocess.CompletedProcess(command, 0, '')


class BuildPackageTest(unittest.TestCase):
    def setUp(self):
        runfiles = f'{EXECUTION_ROOT}/bazel-out/cfg/bin/tools/emu/boot.runfiles'
        environment = mock.patch.dict(os.environ, {'RUNFILES_DIR': runfiles, 'BUILD_WORKSPACE_DIRECTORY': '/fake/ws'})
        environment.start()
        self.addCleanup(environment.stop)
        self.bazel = FakeBazel()
        run = mock.patch.object(boot.subprocess, 'run', self.bazel)
        run.start()
        self.addCleanup(run.stop)

    def test_builds_the_kind_and_finds_both_outputs(self):
        package, kernel = boot.build_package('ios27', ['--config=agent'])
        self.assertEqual(package, Path(EXECUTION_ROOT, *PREFIX, FILES['//:boot']))
        self.assertEqual(kernel, Path(EXECUTION_ROOT, *PREFIX, FILES['//kernel:prelinked']))
        self.assertEqual([verb for verb, _ in self.bazel.calls], ['build'])
        rest = self.bazel.calls[0][1]
        self.assertIn('--//ipsw:kind=24B119', rest)
        self.assertIn('--config=agent', rest)
        self.assertEqual(rest[-2:], ['//:boot', '//kernel:prelinked'])

    def test_every_kind_has_a_build(self):
        for kind in boot.KINDS:
            boot.build_package(kind, [])
        self.assertEqual(len(self.bazel.calls), len(boot.KINDS))


class CardTimeTest(unittest.TestCase):
    def test_card_time_reaches_every_sd_controller(self):
        inputs = boot.machine.Inputs(
            qemu=Path('/q'), package=Path('/p'), regwrite=Path('/r'), sd=None, qmp=Path('/s'), sd_card_time=(580, 10)
        )
        with mock.patch.object(boot.machine, 'stage', return_value=[]):
            args = boot.machine.command(Path('/run'), inputs)
        self.assertIn('driver=generic-sdhci,property=latency-us,value=580', args)
        self.assertIn('driver=generic-sdhci,property=us-per-kib,value=10', args)

    def test_no_card_time_leaves_the_model_as_it_was(self):
        inputs = boot.machine.Inputs(qemu=Path('/q'), package=Path('/p'), regwrite=Path('/r'), sd=None, qmp=Path('/s'))
        with mock.patch.object(boot.machine, 'stage', return_value=[]):
            args = boot.machine.command(Path('/run'), inputs)
        self.assertFalse([arg for arg in args if 'generic-sdhci' in arg])
        self.assertEqual(boot.card_time('580,10'), (580, 10))
        with self.assertRaises(ValueError):
            boot.card_time('-1,10')


if __name__ == '__main__':
    unittest.main()
