import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class ReceiveLimit(unittest.TestCase):
    def test_candidate_reserves_native_fetch_opportunity(self):
        for candidate, lto in ((0, False), (1, False), (0, True), (1, True)):
            with self.subTest(candidate=candidate, lto=lto):
                elf = Path(__file__).with_name(f'rx_limit_cpu_candidate{candidate}{"_lto" if lto else ""}.elf')
                results = switch_cpu.switch_run_elf(
                    elf,
                    'switch_rx_limit_test_done',
                    (('switch_rx_limit_test_results', 3),),
                    label='ARM receive admission',
                    prefix='switch-a3-rx-limit-',
                )
                self.assertEqual(results, (0, 16 if candidate else 17, 17))


if __name__ == '__main__':
    unittest.main()
