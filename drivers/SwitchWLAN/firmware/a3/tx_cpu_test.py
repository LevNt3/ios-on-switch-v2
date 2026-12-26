import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class TransmitCPU(unittest.TestCase):
    def test_native_pm_tailcall_preserves_thumb_state(self):
        switch_cpu.switch_assert_thumb_link(
            self,
            Path(__file__).with_name('pm_status_link.elf'),
            (('switch_a3_pm_status_original', '195f30'),),
        )

    def test_native_symbols_preserve_thumb_calls(self):
        switch_cpu.switch_assert_thumb_link(
            self,
            Path(__file__).with_name('tx_link.elf'),
            (
                ('switch_a3_tx_sendctl', '197754'),
                ('switch_a3_tx_register', '5d6f0'),
                ('switch_a3_tx_unregister', '1b20c8'),
                ('switch_a3_tx_original', '18c7a4'),
                ('switch_a3_tx_status_original', '5d6cc'),
            ),
        )

    def test_actual_thumb_ingress_dma_and_completion(self):
        for lto in (False, True):
            with self.subTest(lto=lto):
                results = switch_cpu.switch_run_elf(
                    Path(__file__).with_name('tx_cpu_lto.elf' if lto else 'tx_cpu.elf'),
                    'switch_tx_test_done',
                    (('switch_tx_test_results', 89), ('switch_timing_test_results', 27)),
                    label='ARM TX',
                    prefix='switch-a3-tx-',
                )
                self.assertEqual(results, (0,) * 116, f'failing tx_test.c/tx_timing_test.c line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
