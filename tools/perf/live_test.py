"""Unit tests for live USB hitch capture helpers (live.py) and fast pull flags (perf.py)."""

import unittest
from pathlib import Path

from tools.perf import live, perf

SAMPLE_TOP = """Processes: 180 total, 2 running, 178 sleeping, 900 threads
PID   COMMAND          %CPU
30    SpringBoard      32.5
412   amsengagementd   89.4
143   searchd          18.2
69    backboardd       22.0
1     launchd          1.2

Processes: 180 total, 2 running, 178 sleeping, 900 threads
PID   COMMAND          %CPU
412   amsengagementd   102.3
30    SpringBoard      18.0
143   searchd          16.5
69    backboardd       14.0
28    logd             4.2
"""


class LiveCaptureTest(unittest.TestCase):
    def test_parse_top_noise_reads_second_sample_and_exempts_ui(self):
        noisy = live.parse_top_noise(SAMPLE_TOP)
        self.assertEqual(noisy, [('amsengagementd', 102.3), ('searchd', 16.5)])

    def test_scenario_steps_cover_all_registered_scenarios(self):
        for name in live.SCENARIOS:
            steps = live.scenario_steps(name, duration_s=2.0, bundle='com.apple.Preferences')
            self.assertGreater(len(steps), 0, name)
        self.assertEqual(live.scenario_steps('control-center')[0][0], ['button', 'home'])
        with self.assertRaises(ValueError):
            live.scenario_steps('no-such-scenario')

    def test_build_scenario_shell_batches_steps_and_mark(self):
        cmd = live.build_scenario_shell([(['double-home'], 0.5), (['swipe', '1', '2', '3', '4'], 0.0)], mark=True)
        self.assertIn('button home; sleep 0.10;', cmd)
        self.assertIn('sleep 0.50', cmd)
        self.assertIn('swipe 1 2 3 4', cmd)
        self.assertTrue(cmd.endswith('debug.switch_recorder_mark=1'))

    def test_parse_stackshot_stream_decodes_multiple_frames(self):
        blob1 = b'\x01\x02\x03\x04'
        blob2 = b'hello-kcdata'
        stream = b'SWSS 30 4\n' + blob1 + b'SWSS 69 12\n' + blob2 + b'SWSS 30 999\ntruncated'
        got = live.parse_stackshot_stream(stream)
        self.assertEqual(got, [(30, blob1), (69, blob2)])

    def test_pull_commands_respects_no_crashes(self):
        out = Path('/tmp/session')
        full = perf.pull_commands(out, 'UDID1', 60, include_crashes=True)
        self.assertEqual(len(full), 2)
        fast = perf.pull_commands(out, 'UDID1', 60, include_crashes=False)
        self.assertEqual(len(fast), 1)
        self.assertEqual(fast[0][0], 'idevicesyslog')


if __name__ == '__main__':
    unittest.main()
