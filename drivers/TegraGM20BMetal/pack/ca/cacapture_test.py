#!/usr/bin/env python3
"""cacapture.py makes the backdrop capture's states as QuartzCore 24B119 names them and as its library declares them."""

import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import cacapture  # noqa: E402
import caspec  # noqa: E402

SHAPE = (
    'D ok=1 tg=32,32,1 edge=0,0,0 threads=0 ib=32,32 tex=0:115:2:1:1:02030405,1:115:2:1:1:02030405 os=24B119'
    ' | form=d opt=0 max=1024 tgm=0 icb=0 depth=1 abf=0 mut=0000000000000000000000000000000 label=-'
    ' | k backdrop_capture_compute_tile_lph lib=/System/Library/Frameworks/QuartzCore.framework/default.metallib  | '
)


def layers() -> list[str]:
    names = []
    for path in ('../../precompile/ca-names/24B119.txt', 'drawn-24B119.txt'):
        with open(os.path.join(HERE, path)) as f:
            names += [line.strip() for line in f if line.strip()]
    return names


class Capture(unittest.TestCase):
    def setUp(self) -> None:
        self.tables = caspec.Tables(os.path.join(HERE, 'qc-24B119.json')).v27
        self.declared = {name: dtype for name, dtype, _ in self.tables.t['functions'][cacapture.KERNEL]}

    def constants(self, name: str) -> dict[str, str]:
        return {n: v for n, _, v in cacapture.constants(self.tables, name)}

    def test_a_capture_keeps_the_layers_functions_and_clears_what_its_spec_does(self) -> None:
        under = {
            # the layer's flags f, c, v, g, n, l and r, its S and its vertex layout go
            'PBGRAXm_TimgA2Xhf_Isrc': 'Kbd_TimgA2Xh_Isrc',
            'PBGRABaddXmw_TcimA3S1Xhfu_Icir': 'Kbd_TcimA3Xhu_Icir',
            'P0071Xmw_A3Xghfc': 'Kbd_A3Xh',
            # its texture, blend and destination functions, and h, x, u, p, e and s stay
            'Pb3a8BsovXmw_A3Xhfx': 'Kbd_A3Xhx',
            'PBGRABdotXm_Tm1aA2Xhf_Icir_Icir': 'Kbd_Tm1aA2Xh_Icir_Icir',
        }
        for layer, state in under.items():
            self.assertEqual(cacapture.state_under(self.tables, layer), state)
        self.assertEqual(cacapture.state_under(self.tables, 'PBGRAXm_TimgA2Xhf_Isrc', 'sd'), 'Kbdsd_TimgA2Xh_Isrc')

    def test_a_capture_takes_no_mask_image(self) -> None:
        masked = [name for name in layers() if 'M' in name.partition('_')[2]]
        self.assertTrue(masked)
        for layer in masked:
            state = cacapture.state_under(self.tables, layer)
            values = self.constants(state)
            self.assertEqual((values['fc_memoryless_index0'], values['fc_memoryless_index1']), ('00', '00'), state)

    def test_every_state_under_the_devices_layers_gives_the_constants_the_kernel_declares_and_no_other(self) -> None:
        states = cacapture.states_under(self.tables, layers())
        self.assertGreater(len(states), 2000)
        for state in states:
            constants = cacapture.constants(self.tables, state)
            given = {name: dtype for name, dtype, _ in constants}
            self.assertEqual(given, self.declared, state)
            self.assertEqual(len(constants), len(given), state)

    def test_each_letter_sets_its_own_flag(self) -> None:
        for letters in ('', 's', 'd', 'e', 'm', 'se', 'sdem'):
            values = self.constants(f'Kbd{letters}_TimgA2Xh_Isrc')
            for letter, constant in cacapture.FLAGS:
                self.assertEqual(values[constant], '01' if letter in letters else '00', (letters, letter))

    def test_the_fragment_spec_is_the_names_own(self) -> None:
        plain, circle = self.constants('Kbd_TimgA2Xh_Isrc'), self.constants('Kbd_TcimA3Xhu_Icir')
        self.assertNotEqual(plain['fc_texture_function'], circle['fc_texture_function'])
        self.assertNotEqual(plain['fc_image_function0'], circle['fc_image_function0'])
        self.assertEqual((plain['fc_unbounded_range'], circle['fc_unbounded_range']), ('00', '01'))

    def test_a_name_that_is_no_capture_states_gives_none(self) -> None:
        for name in ('PBGRAXm_TimgA2Xh_Isrc', 'Kbd', 'Kbdx_TimgA2Xh_Isrc', 'Kbdds_TimgA2Xh_Isrc', 'Kbdss_A2Xh'):
            self.assertIsNone(cacapture.constants(self.tables, name), name)

    def test_a_states_line_is_the_kernels_shape_with_its_label_and_constants(self) -> None:
        line = cacapture.line(self.tables, SHAPE, 'Kbdd_TimgA2Xh_Isrc')
        head, state, stage, tail = line.split(' | ')
        shape, _, shaped = SHAPE.split(' | ')[:3]
        self.assertEqual(head, shape)
        self.assertTrue(state.endswith(' label=com.apple.coreanimation.Kbdd_TimgA2Xh_Isrc'), state)
        function, library, *constants = stage.split()[1:]
        self.assertEqual((function, library), (cacapture.KERNEL, shaped.split()[2]))
        self.assertEqual(constants, sorted(constants))
        self.assertEqual({c.split(':')[0] for c in constants}, set(self.declared))
        self.assertIn('fc_backdrop_downsample:53:01', constants)
        self.assertEqual(tail, '')


if __name__ == '__main__':
    unittest.main()
