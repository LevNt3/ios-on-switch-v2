import os
import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class ControlCPU(unittest.TestCase):
    switch_image = 'control_cpu'
    switch_cases = 14
    switch_timeout = 0.5

    def test_control_protocol_in_development_and_release(self):
        images = os.environ.get('SWITCH_A3_IMAGES')
        image_list = tuple(images.split(',')) if images else (self.switch_image,)
        cases = int(os.environ.get('SWITCH_A3_CASES', str(self.switch_cases)))
        timeout = float(os.environ.get('SWITCH_A3_TIMEOUT', str(self.switch_timeout)))
        for image in image_list:
            for development in (0, 1):
                with self.subTest(image=image, development=development):
                    elf = Path(__file__).with_name(f'{image}_dev{development}.elf')
                    results = switch_cpu.switch_run_elf(
                        elf,
                        'switch_control_test_done',
                        (('switch_control_test_results', cases),),
                        timeout_s=timeout,
                        label=f'ARM {image}',
                        prefix='switch-a3-control-',
                    )
                    self.assertEqual(results, (0,) * cases, f'failing control test line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
