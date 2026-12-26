import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class BeaconCPU(unittest.TestCase):
    def test_station_beacon_bounds(self):
        for lto in (False, True):
            with self.subTest(lto=lto):
                error, checks = switch_cpu.switch_run_elf(
                    Path(__file__).with_name('beacon_cpu_lto.elf' if lto else 'beacon_cpu.elf'),
                    'switch_beacon_test_done',
                    (('switch_beacon_test_results', 2),),
                    label='ARM beacon',
                    prefix='switch-a3-beacon-',
                )
                self.assertEqual(error, 0, f'failed ARM assertion at beacon_test.c:{error}')
                self.assertGreaterEqual(checks, 80)


if __name__ == '__main__':
    unittest.main()
