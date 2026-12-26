import struct
import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class AddressMatchCPU(unittest.TestCase):
    def test_factory_address_dispatch_patches(self):
        image = (Path(__file__).resolve().parent.parent / 'brcm/brcmfmac4356A3-pcie.bin').read_bytes()
        for index, target, payload, replacement in (
            (187, 0x2E0DC, 0x181DD8, '6ff16bbd'),
            (188, 0x2A7BC, 0x181DE0, '6af12bba'),
        ):
            self.assertEqual(struct.unpack_from('<III', image, 0x2000 + 12 * index), (target, 4, payload))
            self.assertEqual(image[payload - 0x180000 : payload - 0x180000 + 4], bytes.fromhex(replacement))

    def test_native_symbols_preserve_thumb_calls(self):
        switch_cpu.switch_assert_thumb_link(
            self,
            Path(__file__).with_name('ack_link.elf'),
            (
                ('switch_a3_key_allocate', '550e4'),
                ('switch_a3_amt_clear', '2e0d0'),
                ('switch_a3_receiver_set', '5bc70'),
                ('switch_a3_network_set', '5bc2c'),
                ('switch_a3_amt_info_set', '2ce48'),
            ),
        )

    def test_actual_thumb_reservation_lifecycle(self):
        results = switch_cpu.switch_run_elf(
            Path(__file__).with_name('ack_cpu.elf'),
            'switch_ack_test_done',
            (('switch_ack_test_results', 45),),
            label='ARM ACK',
            prefix='switch-a3-ack-',
        )
        self.assertEqual(results, (0,) * 45, f'failing ACK/BSSID test line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
