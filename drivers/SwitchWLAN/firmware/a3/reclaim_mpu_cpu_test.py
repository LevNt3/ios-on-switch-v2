import json
import tempfile
import time
import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu
from drivers.SwitchWLAN.firmware.tools.arm_tools import switch_tool

SWITCH_RAM_BASE = 0x180000
SWITCH_GUARD_PATCHES = (
    (0x18EBC0, bytes((0xFD, 0xF7, 0xFA, 0xF9)), bytes((0x00, 0x20, 0x00, 0xBF))),
    (0x18EA6E, bytes((0x46, 0xF0, 0xA9, 0xF8)), bytes((0x00, 0x20, 0x00, 0xBF))),
    (0x1EAD7C, bytes((0xA0, 0x68, 0x2A, 0x46)), bytes((0x00, 0xF0, 0x88, 0xB8))),
    (0x1E8E24, bytes((0x00, 0xF0, 0xBE, 0xFF)), bytes((0x00, 0x20, 0x00, 0xBF))),
    (0x1E8EFC, bytes((0x09, 0xF0, 0x38, 0xFB)), bytes((0x00, 0x20, 0x00, 0xBF))),
)


class ReclaimMpuCPU(unittest.TestCase):
    def test_reclaim_succeeds_under_stock_cortex_r4_mpu(self):
        qemu = switch_tool('qemu-system-arm')
        source = Path(__file__).resolve().parent
        stock = (source.parent / 'brcm/brcmfmac4356A3-pcie.bin').read_bytes()
        patched = bytearray(stock)
        for address, orig, replacement in SWITCH_GUARD_PATCHES:
            off = address - SWITCH_RAM_BASE
            self.assertEqual(bytes(patched[off : off + 4]), orig, hex(address))
            patched[off : off + 4] = replacement

        elf = source / 'reclaim_mpu_cpu.elf'
        symbols = switch_cpu.switch_nm_symbols(elf)

        with tempfile.TemporaryDirectory(prefix='switch-a3-mpu-', dir='/private/tmp') as directory:
            path = Path(directory)
            fw = path / 'fw.bin'
            fw.write_bytes(patched)
            arguments = [
                qemu,
                '-M',
                'versatilepb',
                '-cpu',
                'cortex-r5',
                '-m',
                '16M',
                '-display',
                'none',
                '-serial',
                'none',
                '-monitor',
                'none',
                '-audio',
                'none',
                '-device',
                f'loader,file={fw},addr={SWITCH_RAM_BASE:#x}',
                '-device',
                f'loader,file={elf},cpu-num=0',
            ]
            with (
                switch_cpu.switch_qemu(arguments, path) as (qmp, qtest),
                qmp.makefile('rwb', buffering=0) as control,
                qtest.makefile('rwb', buffering=0) as memory,
            ):
                json.loads(control.readline())
                switch_cpu.switch_qmp_command(control, 'qmp_capabilities')
                switch_cpu.switch_qmp_command(control, 'cont')
                done = ()
                for _ in range(40):
                    time.sleep(0.05)
                    switch_cpu.switch_qmp_command(control, 'stop')
                    done = switch_cpu.switch_read_words(memory, symbols['switch_mpu_test_done'], 1)
                    if done == (0x53574133,):
                        break
                    switch_cpu.switch_qmp_command(control, 'cont')
                self.assertEqual(done, (0x53574133,), 'Cortex-R5 MPU reclaim test did not finish')
                results = switch_cpu.switch_read_words(memory, symbols['switch_mpu_test_results'], 8)

        self.assertEqual(results, (1, 0x1A1B78, 0, 9, 16136, 0, 1, 0x1A4000))


if __name__ == '__main__':
    unittest.main()
