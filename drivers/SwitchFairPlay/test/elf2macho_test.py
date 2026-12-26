import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from python.runfiles import Runfiles

ROOT = Path(os.environ['TEST_SRCDIR']) / os.environ['TEST_WORKSPACE']


def _store_services_path() -> Path:
    rlocation = os.environ['SWITCH_STORESERVICESCORE_RLOCATION']
    resolved = Runfiles.Create().Rlocation(rlocation)
    assert resolved, f'could not resolve {rlocation}'
    return Path(resolved)


class ELF2MachOTests(unittest.TestCase):
    def test_guard_thunk_does_not_overwrite_text(self):
        store_services = _store_services_path()
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'libSwitchStoreServicesCore.dylib'
            result = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / 'drivers/SwitchFairPlay/tools/elf2macho.py'),
                    str(store_services),
                    str(output),
                    '--install-name',
                    '/usr/lib/libSwitchStoreServicesCore.dylib',
                    '--shim-dylib',
                    '/usr/lib/libSwitchBionicShim.dylib',
                    '--platform',
                    'macos',
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            source = store_services.read_bytes()
            converted = output.read_bytes()
            shift = 0x4000
            self.assertEqual(source[0x1CAA30:0x1CABAC], converted[0x1CAA30 + shift : 0x1CABAC + shift])
            self.assertEqual(source[0x2374E0:0x2375E0], converted[0x2374E0 + shift : 0x2375E0 + shift])
            self.assertNotEqual(converted[0x23B5E0:0x23B608], b'\x00' * 40)


if __name__ == '__main__':
    unittest.main()
