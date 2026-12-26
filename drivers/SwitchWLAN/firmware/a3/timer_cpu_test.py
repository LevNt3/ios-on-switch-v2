import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class TimerCPU(unittest.TestCase):
    def test_clock_and_timer_ownership(self):
        for variant in range(5):
            with self.subTest(variant=variant):
                results = switch_cpu.switch_run_elf(
                    Path(__file__).with_name(f'timer_cpu_variant{variant}.elf'),
                    'switch_timer_test_done',
                    (('switch_timer_test_results', 11),),
                    label='ARM timer',
                    prefix='switch-a3-timer-',
                )
                self.assertEqual(results, (0,) * 11, f'failing timer_test.c line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
