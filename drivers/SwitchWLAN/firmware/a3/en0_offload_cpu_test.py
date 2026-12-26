import struct
import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.a3 import control_cpu_test as switch_control


class En0OffloadCPU(switch_control.ControlCPU):
    switch_image = 'en0_offload_cpu'
    switch_cases = 11
    switch_timeout = 2.0

    def test_patch_sites_and_guards_match_stock_firmware(self):
        image = (Path(__file__).resolve().parent.parent / 'brcm/brcmfmac4356A3-pcie.bin').read_bytes()
        base = 0x180000
        for site, expected in (
            (0x18FEE4, bytes.fromhex('fef736fd')),
            (0x19BF8A, bytes.fromhex('f2f7e3fc')),
            (0x18CD9A, bytes.fromhex('3ff076fc')),
        ):
            with self.subTest(site=hex(site)):
                self.assertEqual(image[site - base : site - base + 4], expected)
        for addr, words in (
            (0x18CC70, (0x4FF8E92D, 0x460D4604, 0xF7FF4616, 0x4682FFE7)),
            (0x1CC688, (0xB5F7BD38, 0x46047902, 0x0002F012, 0xD147460F)),
            (0x18E954, (0x43F7E92D, 0x461C8B9F, 0xF3C72300, 0x46063780)),
        ):
            with self.subTest(guard=hex(addr)):
                self.assertEqual(struct.unpack_from('<4I', image, addr - base), words)


if __name__ == '__main__':
    unittest.main()
