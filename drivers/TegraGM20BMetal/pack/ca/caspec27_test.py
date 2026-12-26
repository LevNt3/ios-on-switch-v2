#!/usr/bin/env python3
"""caspec.py makes iOS 27's Core Animation states (qc-24B119.json) as QuartzCore 27's library declares them.

The journal holds one iOS 27 state, made from its name as drawn; the rest are held to QuartzCore's own metallib (the
tables record each function's declared constants): every state of the pack's tiers names functions the library
has, gives each fixed function exactly the constants it declares with their types, and every required one.
"""

import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import caset  # noqa: E402
import caspec  # noqa: E402
import caspec27  # noqa: E402

GLASS = (
    'R ok=1 label=com.apple.coreanimation.PBGRABsovXmw_TgbhA3Xhf_Isrc_Isrc samples=1 topo=0 ds=0/0'
    ' c0=80:15:1:1:5:0:1:5:0 c1=115:0:0:1:0:0:1:0:0 c2=55:0:0:1:0:0:1:0:0'
    ' a0=31:0:1:48:1:1 a1=29:16:1:48:1:1 a2=29:24:1:48:1:1 a3=27:32:1:48:1:1'
    ' | v variable_blur_vert_lph  | f glass_background_all_lph  | '
)
DOWNSAMPLE = (
    'R ok=1 label=com.apple.coreanimation.PRGhAXm_Tds4A2Xhf_Isrc samples=1 topo=0 ds=0/0'
    ' c0=115:15:0:1:0:0:1:0:0 c1=115:0:0:1:0:0:1:0:0'
    ' a0=31:0:1:48:1:1 a1=29:16:1:48:1:1 a2=29:24:1:48:1:1 a3=27:32:1:48:1:1'
    ' | v downsample_blur_vert_lph  | f downsample_4_frag_lph  | '
)

XR_FETCH = (
    'R ok=1 label=com.apple.coreanimation.Pb3a8BsovXmw_A3Xhfx samples=1 topo=0 ds=0/0 c0=550:15:1:1:5:0:1:5:0'
    ' c1=115:0:0:1:0:0:1:0:0 c2=55:0:0:1:0:0:1:0:0 a0=31:0:1:48:1:1 a1=29:16:1:48:1:1 a2=29:24:1:48:1:1'
    ' a3=27:32:1:48:1:1 | v fixed_vert_lph_spc fc_generic:53:00 fc_perspective:53:00 fc_texcoord_count0:49:00'
    ' fc_texcoord_count1:49:00 fc_vertex_layout:49:00 | f fixed_frag_lph_cph fc_attachment_count:49:03'
    ' fc_blend_function:49:3f fc_clamp_color:53:00 fc_color_inputs0:49:00 fc_color_inputs1:49:00'
    ' fc_color_opaque0:53:00 fc_color_opaque1:53:00 fc_color_opcodes0:52:00000000'
    ' fc_color_opcodes1:52:00000000 fc_color_opcodes_ext0:50:0000 fc_color_opcodes_ext1:50:0000'
    ' fc_coord_function0:49:00 fc_coord_function1:49:00 fc_debug_xr:53:00 fc_dest_count:49:00'
    ' fc_dest_index:49:00 fc_destination_function:49:00 fc_extended_range:53:01 fc_filter0:49:00'
    ' fc_filter1:49:00 fc_framebuffer_fetch:53:01 fc_generic:53:00 fc_has_asg_77_weights:53:00'
    ' fc_has_attachment_0:53:00 fc_has_attachment_1:53:00 fc_has_attachment_2:53:00 fc_has_color_cube0:53:00'
    ' fc_has_color_cube1:53:00 fc_has_color_params:53:00 fc_has_color_trc0:53:00 fc_has_color_trc1:53:00'
    ' fc_has_edr_factor:53:00 fc_has_gamma_luts:53:00 fc_has_hdr_scale:53:00 fc_has_image_0A:53:00'
    ' fc_has_image_0B:53:00 fc_has_image_0C:53:00 fc_has_image_1A:53:00 fc_has_image_1B:53:00'
    ' fc_has_image_1C:53:00 fc_has_lod_bias:53:00 fc_has_lut_tex:53:00 fc_has_noise_scale:53:00'
    ' fc_has_noise_tex:53:00 fc_has_premultiply:53:00 fc_has_ycbcr_matrix:53:00 fc_image_count:49:00'
    ' fc_image_function0:49:00 fc_image_function1:49:00 fc_memoryless_index0:49:00 fc_memoryless_index1:49:00'
    ' fc_noise_width:49:00 fc_perspective:53:00 fc_plane_count0:49:00 fc_plane_count1:49:00'
    ' fc_texcoord_count0:49:00 fc_texcoord_count1:49:00 fc_texture_function:49:00 fc_unbounded_range:53:00'
    ' fc_vertex_layout:49:00 | '
)


def fetched_attachments(tables: caspec27.Tables27, s: caspec27.Spec) -> set[int]:
    """Give the colours QuartzCore's uber shader reads as framebuffer fetch inputs (its has_dest_k).

    With the 'f' flag, that is every one a generic state has, else its destination run, its memoryless image sources
    and bcm's backdrop.
    """
    if not s.flag('f'):
        return set()
    images = {img.M for img in s.images[: s.decoded] if img.M >= 0}
    dest = caspec27._reads_dest(tables, s)
    bcm = tables.dec['BlendFunction']['bcm']
    return {k for k in range(s.A) if s.flag('g') or s.S <= k < s.S + dest or k in images or (k == 1 and s.fragB == bcm)}


def written_attachments(tables: caspec27.Tables27, s: caspec27.Spec) -> set[int]:
    atts, _ = caspec27.color_attachments(tables, s)
    return {k for k, a in enumerate(atts) if a[1]}


def functions(line: str) -> list[tuple[str, dict[str, tuple[int, str]]]]:
    """Give the vertex and fragment function of an R line with their constants: name -> (type, value)."""
    out = []
    for part in (line[line.index(' | v ') + 5 : line.index(' | f ')], line[line.index(' | f ') + 5 :]):
        words = part.rstrip(' |').split()
        consts = {}
        for word in words[1:]:
            name, dtype, value = word.split(':')
            consts[name] = (int(dtype), value)
        out.append((words[0], consts))
    return out


class States27(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tables = caspec.Tables(os.path.join(HERE, 'qc-24B119.json'))

    def test_read_only_fetchers(self):
        """Check the iOS 27 states whose fetches read only colours they never write.

        The driver draws their barrier form (storage_form.h fetchesOnlyUnwritten). Every other fetching state
        writes a colour it fetches.
        """
        tables = caspec.Tables(os.path.join(HERE, 'qc-24B119.json')).v27
        with open(os.path.join(HERE, '../../precompile/ca-names/24B119.txt')) as f:
            names = [line.strip() for line in f if line.strip()]
        read_only, own = [], []
        for name in names:
            s = caspec27.decode(tables, name)
            fetched = fetched_attachments(tables, s)
            if not fetched:
                continue
            written = written_attachments(tables, s)
            (own if fetched & written else read_only).append(name)
        self.assertEqual(len(read_only), 35)
        self.assertEqual(len(own), 155)
        for name in read_only:
            self.assertRegex(name, r'_IsrcM[01]($|_)')
        for name in ('PBGRABxorXm_TcimA2Xhf_IsrcM1', 'PBGRABsapXm_TcimA2Xhf_IsrcM1', 'PBGRABsovXm_TimgA2S1Xhfu_IsrcM0'):
            self.assertIn(name, read_only)
        for name in ('PBGRAXmw_A3Xghfc', 'PBGRAXmw_BvcmA3Xhf', 'PBGRAXm_Tc4pA2S1Xhf_Idst', 'PBGRAXmw_BpldA3Xhf'):
            self.assertIn(name, own)

    def test_glass_and_blur_states(self):
        self.assertEqual(caspec.state_line(self.tables, 'PBGRABsovXmw_TgbhA3Xhf_Isrc_Isrc'), GLASS)
        self.assertEqual(caspec.state_line(self.tables, 'PRGhAXm_Tds4A2Xhf_Isrc'), DOWNSAMPLE)

    def test_hw_tests_xr_fetch_state(self):
        """Check gpu.gm20b.xr_two_plane's fetch state as iOS 27 makes it (apps/hwtest/gpu/CACorpus.swift lines27).

        21H461's line (corpus.log) has a 'b3a8' colour 1, no perspective or extended opcodes and blend 0x3a; 27's
        colour 1 is RGBA16Float and its blend indexes the 64-entry table.
        """
        self.assertEqual(caspec.state_line(self.tables, 'Pb3a8BsovXmw_A3Xhfx'), XR_FETCH)

    def test_the_journals_states_are_made_as_drawn(self):
        with open(os.path.join(HERE, '../../precompile/corpus.log')) as corpus:
            drawn = [caspec.corpus_fields(line) for line in corpus if ' fc_color_opcodes_ext0:' in line]
        drawn = [(name, fields) for name, fields in drawn if name]
        self.assertTrue(drawn)
        for name, fields in drawn:
            self.assertEqual(caspec.state_fields(self.tables, name), fields, name)

    def test_generic_manifest_states_are_in_the_pack(self):
        generic = [m[0] for m in self.tables.t['manifest'] if 'Xg' in m[0]]
        self.assertEqual(len(generic), 19)
        manifest = caset.labels(self.tables, [], ('manifest',))['manifest']
        for name in generic:
            self.assertIn(name, manifest)
            line = caspec.state_line(self.tables, name)
            self.assertIn(' | v fixed_vert_lph_gen fc_base_color:53:00 fc_generic:53:01 ', line)
            self.assertIn(' | f fixed_frag_lph_cpf ', line)
            self.assertNotIn(' a0=', line)

    def test_every_tier_state_is_one_the_library_declares(self):
        declared = self.tables.t['functions']
        checked = 0
        for names in caset.labels(self.tables, []).values():
            for name in names:
                line = caspec.state_line(self.tables, name)
                for function, consts in functions(line):
                    self.assertIn(function, declared, name)
                    wanted = {c: (dtype, required) for c, dtype, required in declared[function]}
                    for const, (dtype, _value) in consts.items():
                        self.assertEqual(wanted.get(const, (None,))[0], dtype, f'{name}: {function} {const}')
                    for const, (_dtype, required) in wanted.items():
                        self.assertTrue(const in consts or not required, f'{name}: {function} lacks {const}')
                checked += 1
        self.assertGreater(checked, 10000)

    def test_a_fragment_blend_names_the_rung_it_is_a_candidate_for(self):
        rungs = {
            'Pb3a8Xmw_BclrA3Xhfx': 2,  # clear: a fixed-function equation
            'PBGRAXm_BvdsA2S1Xhf': 3,  # vivid dodge: none
            'Pb3a8Xm_TlubA2Xhf_Isrc': 0,  # its texture function reads the destination
            'PBGRABaddXm_TcimA2Xhf_IsrcM1': 0,  # no blend of its own
        }
        for name, rung in rungs.items():
            self.assertEqual(caset.fetch_rung(self.tables, name), rung, name)
        line = caset.with_fetch_rung(self.tables, caspec.state_line(self.tables, 'PBGRAXm_BvdsA2S1Xhf'))
        self.assertIn('.PBGRAXm_BvdsA2S1Xhf rung=3 samples=1 ', line)
        self.assertEqual(caspec.corpus_fields(line)[0], 'PBGRAXm_BvdsA2S1Xhf')


if __name__ == '__main__':
    unittest.main()
