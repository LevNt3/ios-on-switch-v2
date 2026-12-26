import unittest
from pathlib import Path

from drivers.SwitchWLAN.firmware.tools import a3_cpu_harness as switch_cpu


class ChannelCPU(unittest.TestCase):
    def test_native_gate_preserves_thumb_tailcalls(self):
        switch_cpu.switch_assert_thumb_link(
            self,
            Path(__file__).with_name('channel_link.elf'),
            (
                ('switch_a3_channel_original', '193774'),
                ('switch_a3_channel_mac_enable', '2586c'),
                ('switch_a3_channel_cleanup', '1cfb2e'),
                ('switch_a3_chanim_close_original', '1b157c'),
            ),
        )

    def test_owned_retune_and_pm_gate(self):
        for lto in (False, True):
            with self.subTest(lto=lto):
                results = switch_cpu.switch_run_elf(
                    Path(__file__).with_name('channel_cpu_lto.elf' if lto else 'channel_cpu.elf'),
                    'switch_channel_test_done',
                    (('switch_channel_test_results', 27),),
                    label='ARM channel',
                    prefix='switch-a3-channel-',
                )
                self.assertEqual(results, (0,) * 27, f'failing channel_test.c line numbers: {results}')


if __name__ == '__main__':
    unittest.main()
