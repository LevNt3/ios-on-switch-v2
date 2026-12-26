import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class ExcursionCPU(unittest.TestCase):
    def test_native_request_is_thumb_symbol(self):
        switch_cpu.switch_assert_thumb_link(
            self,
            Path(__file__).with_name('excursion_link.elf'),
            (('switch_a3_excursion_scan_request', '2972c'),),
        )

    def test_actual_thumb_native_request_and_lifetime(self):
        for lto in (False, True):
            with self.subTest(lto=lto):
                results = switch_cpu.switch_run_elf(
                    Path(__file__).with_name('excursion_cpu_lto.elf' if lto else 'excursion_cpu.elf'),
                    'switch_excursion_test_done',
                    (('switch_excursion_test_results', 50),),
                    label='ARM excursion',
                    prefix='switch-a3-excursion-',
                )
                self.assertEqual(results, (0,) * 50, f'failing excursion_test.c line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
