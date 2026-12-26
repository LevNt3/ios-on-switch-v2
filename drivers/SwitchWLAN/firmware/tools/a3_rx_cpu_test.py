import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu

SWITCH_IMAGES = Path(__file__).parent.parent / 'a3'


class ReceiveCPU(unittest.TestCase):
    def test_native_symbols_preserve_thumb_calls(self):
        disassembly = switch_cpu.switch_assert_thumb_link(
            self,
            SWITCH_IMAGES / 'rx_link.elf',
            raw_patterns=(r'beq\.w\s+19cff8 <switch_a3_rx_original>',),
        )
        for name in (
            'packet_get',
            'packet_free',
            'malloc_zero',
            'free',
            'packet_fetch',
            'raw_sendup',
            'tsf_read',
            'tsf_receive',
        ):
            self.assertIn(f'<switch_a3_{name}>', disassembly)

    def test_actual_thumb_receiver_and_dma_ownership(self):
        results = switch_cpu.switch_run_elf(
            SWITCH_IMAGES / 'rx_cpu.elf',
            'switch_rx_test_done',
            (('switch_rx_test_results', 31),),
            label='ARM RX',
            prefix='switch-a3-rx-',
        )
        self.assertEqual(results, (0,) * 31, f'failing rx_test.c line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
