import struct
import unittest
from pathlib import Path

from drivers.SwitchBluetooth.firmware import payload_header


class SwitchBtFwLinkTest(unittest.TestCase):
    def test_production_island_layout(self) -> None:
        base = Path('drivers/SwitchBluetooth/firmware')
        elf = (base / 'payload.elf').read_bytes()
        binary = (base / 'payload.bin').read_bytes()

        symbols = payload_header.switch_bt_symbols(elf)
        begin = symbols['switch_bt_island_start']
        bss_start = symbols['switch_bt_bss_start']
        end = symbols['switch_bt_island_end']
        entry = symbols['switch_bt_early_init']
        config = symbols['switch_bt_fw_config']

        self.assertEqual(begin, payload_header.ISLAND_BASE)
        self.assertEqual(config, begin)
        self.assertEqual(entry & 1, 1, 'Cortex-M3 Thumb entry must have LSB set in ELF')
        self.assertGreater(entry & ~1, begin)
        self.assertLess(entry & ~1, bss_start)
        self.assertLessEqual(len(binary), bss_start - begin)
        self.assertLessEqual(end - begin, payload_header.ISLAND_MAX)
        self.assertEqual(end & 3, 0)

        magic, version, type_off, rssi_off, reserved = struct.unpack_from('<IBBBB', binary, 0)
        self.assertEqual(magic, 0x54425753)
        self.assertEqual(version, 1)
        self.assertEqual(type_off, 52)
        self.assertEqual(rssi_off, 53)
        self.assertEqual(reserved, 0)

        code_and_rodata = binary[8:]
        self.assertIn(struct.pack('<I', config), code_and_rodata, 'code must load patched config from RAM')
        self.assertNotIn(struct.pack('<BBBB', 1, 0x0F, 52, 53), code_and_rodata, 'probe reply must not fold config')

        generated = payload_header.switch_bt_header(elf, binary)
        self.assertIn(f'0x{begin:08x}u', generated)
        self.assertIn(f'0x{entry & ~1:08x}u', generated)


if __name__ == '__main__':
    unittest.main()
