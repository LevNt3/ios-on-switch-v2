import os
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.gpu import compute_corpus
from tools.gpu.make_pack import (
    FORMAT_STAND_INS,
    OS_BUILD,
    YCBCR_RENDERED,
    YCBCR_TARGETS,
    app_line,
    app_states,
    archive_backdrop_capture_lines,
    extension_line,
    filter_staged_data,
    framework_line,
    own_build,
    probe_lines,
    relocate_library,
    stand_in,
    stand_in_lines,
)
from tools.gpu.shaders import metallib

STATE = (
    'samples=1 topo=0 ds=260/260 c0=80:15:0:1:0:0:1:0:0 | v a lib=/x/default.metallib  | f b lib=/x/default.metallib | '
)


class BuildTags(unittest.TestCase):
    def test_a_pack_takes_the_lines_of_its_build_and_counts_the_rest(self):
        lines = [
            f'R ok=1 label=x os=24B119 {STATE}',
            f'R ok=1 label=x os=21H461 {STATE}',
            f'R ok=1 label=x os=21H461,24B119 {STATE}',
            'D ok=1 tg=64,1,1 edge=64,1,1 threads=64 os=21H461 | form=0 | k sum',
        ]
        taken, report = own_build(lines, '24B119')
        self.assertEqual(taken, [f'R ok=1 label=x {STATE}', f'R ok=1 label=x {STATE}'])
        want = 'corpus for 24B119: 2 lines taken; 2 of other builds left out (21H461 2), of them 0 Core Animation'
        self.assertEqual(report, [want + ' lines kept for their names'])

    def test_another_builds_core_animation_line_stays_for_its_name(self):
        ca = f'R ok=1 label=com.apple.coreanimation.PBGRAXm_A2Xhf os=21H461 {STATE}'
        taken, report = own_build([ca], '24B119')
        self.assertEqual(taken, [ca])
        self.assertIn('1 Core Animation lines kept for their names', report[0])

    def test_another_builds_core_animation_kernel_is_left_out(self):
        label = 'label=com.apple.coreanimation.compute_sum_luma'
        lines = [
            f'C ok=1 form=d opt=0 {label} os=24B119 | k compute_sum_luma',
            f'D ok=1 tg=1,1,1 edge=0,0,0 threads=0 os=24B119 | form=d opt=0 {label} | k compute_sum_luma',
        ]
        taken, report = own_build(lines, '21H461')
        self.assertEqual(taken, [])
        self.assertIn('0 Core Animation lines kept for their names', report[0])

    def test_a_line_that_names_no_build_fails_the_step(self):
        with self.assertRaises(SystemExit):
            own_build([f'R ok=1 label=x os=24B119 {STATE}', f'R ok=1 label=x {STATE}'], '24B119')

    def test_a_functions_constants_are_not_a_build_tag(self):
        line = 'R ok=1 label=x samples=1 topo=0 ds=0/0 | v a os=1  | f b | '
        with self.assertRaises(SystemExit):
            own_build([line], '24B119')


class CorpusTags(unittest.TestCase):
    """Every line of the checked-in corpus a pack reads names the builds it is a state of."""

    def test_every_render_and_dispatch_line_names_known_builds(self):
        corpus = Path(os.environ['RAWPACK_CORPUS']).read_text().splitlines()
        builds = set(os.environ['RAWPACK_BUILDS'].split())
        lines = probe_lines('\n'.join(corpus))
        self.assertGreater(len(lines), 1000)
        for line in lines:
            tag = OS_BUILD.search(line.split(' | ', 1)[0])
            self.assertIsNotNone(tag, line[:200])
            self.assertLessEqual(set(tag[1].split(',')), builds, line[:200])

    def test_no_truncated_os_log_lines(self):
        corpus = Path(os.environ['RAWPACK_CORPUS']).read_text().splitlines()
        truncated = [line[:120] for line in corpus if '<…>' in line]
        self.assertEqual(truncated, [])


class YcbcrStandIn(unittest.TestCase):
    """A state of YCbCr attachments the runtime renders is the runtime's state of their RGBA32Float stand-in."""

    TAIL = ' a0=29:0:0:8:1:1 | v vertexBlur  | f fragmentBlur #0:53:01 | '
    HEAD = 'R ok=1 label=- samples=1 topo=0 ds=0/0 '

    def test_every_format_the_runtime_renders_takes_the_stand_in(self):
        for fmt in (500, 503, 520, 540, 541):
            line = f'{self.HEAD}c0={fmt}:15:0:1:0:0:1:0:0 c1=80:15:1:1:5:0:1:5:0' + self.TAIL
            self.assertEqual(stand_in(line), f'{self.HEAD}c0=125:15:0:1:0:0:1:0:0 c1=80:15:1:1:5:0:1:5:0' + self.TAIL)
        for fmt in (507, 508, 527, 530, 543, 544, 545, 546, 547, 548):
            line = f'{self.HEAD}c0={fmt}:15:0:1:0:0:1:0:0 c1=80:15:1:1:5:0:1:5:0' + self.TAIL
            self.assertEqual(stand_in(line), f'{self.HEAD}c0=115:15:0:1:0:0:1:0:0 c1=80:15:1:1:5:0:1:5:0' + self.TAIL)
        line = f'{self.HEAD}c0=540:15:0:1:0:0:1:0:0 c2=546:14:0:1:0:0:1:0:0' + self.TAIL
        self.assertEqual(stand_in(line), f'{self.HEAD}c0=125:15:0:1:0:0:1:0:0 c2=115:14:0:1:0:0:1:0:0' + self.TAIL)
        for fmt, mask, want in ((588, 8, 55), (589, 12, 105)):
            line = f'{self.HEAD}c0={fmt}:{mask}:0:1:0:0:1:0:0' + self.TAIL
            self.assertEqual(stand_in(line), f'{self.HEAD}c0={want}:{mask}:0:1:0:0:1:0:0' + self.TAIL)

    def test_an_8_bit_code_target_alone_and_in_a_pair_takes_the_stand_in(self):
        for colors, want in (
            ('c0=543:15:0:1:0:0:1:0:0', 'c0=115:15:0:1:0:0:1:0:0'),
            ('c0=540:15:0:1:0:0:1:0:0 c1=544:15:0:1:0:0:1:0:0', 'c0=125:15:0:1:0:0:1:0:0 c1=115:15:0:1:0:0:1:0:0'),
        ):
            self.assertEqual(stand_in(self.HEAD + colors + self.TAIL), self.HEAD + want + self.TAIL)

    def test_a_format_no_target_is_made_of_takes_the_stand_in_too(self):
        for colors, want in (
            ('c0=501:15:0:1:0:0:1:0:0', 'c0=125:15:0:1:0:0:1:0:0'),
            ('c0=540:15:0:1:0:0:1:0:0 c1=521:15:0:1:0:0:1:0:0', 'c0=125:15:0:1:0:0:1:0:0 c1=125:15:0:1:0:0:1:0:0'),
        ):
            self.assertEqual(stand_in(self.HEAD + colors + self.TAIL), self.HEAD + want + self.TAIL)
        for colors in ('c0=542:15:0:1:0:0:1:0:0', 'c0=80:15:0:1:0:0:1:0:0'):
            line = f'{self.HEAD}{colors}' + self.TAIL
            self.assertEqual(stand_in(line), line)

    def test_blended_and_masked_states_take_the_stand_in_reading_a_destination_alpha_of_one(self):
        for colors, want in (
            ('c0=540:15:1:1:5:0:1:5:0', 'c0=125:15:1:1:5:0:1:5:0'),
            ('c0=543:8:0:1:0:0:1:0:0', 'c0=115:8:0:1:0:0:1:0:0'),
            ('c0=589:8:0:1:0:0:1:0:0', 'c0=105:8:0:1:0:0:1:0:0'),
            ('c0=588:15:1:1:5:0:1:5:0', 'c0=55:15:1:1:5:0:1:5:0'),
            ('c0=500:15:1:8:9:0:10:9:0', 'c0=125:15:1:1:0:0:1:0:0'),
            ('c0=520:14:1:10:8:0:8:10:0 c1=80:15:1:8:9:0:8:9:0', 'c0=125:14:1:0:1:0:1:1:0 c1=80:15:1:8:9:0:8:9:0'),
        ):
            line = f'{self.HEAD}{colors}' + self.TAIL
            self.assertEqual(stand_in(line), f'{self.HEAD}{want}' + self.TAIL)

    def test_formats_the_gm20b_renders_none_of_take_their_stand_ins(self):
        for colors, stand_in_colors in (
            ('c0=11:15:1:8:9:0:10:9:0', 'c0=71:15:1:1:0:0:1:0:0'),
            ('c0=93:7:1:4:5:0:1:5:0', 'c0=115:7:1:4:5:0:1:5:0'),
            ('c0=41:15:1:8:9:0:8:9:0', 'c0=125:15:1:8:9:0:8:9:0'),
            ('c0=42:15:0:1:0:0:1:0:0 c1=540:15:0:1:0:0:1:0:0', 'c0=125:15:0:1:0:0:1:0:0 c1=125:15:0:1:0:0:1:0:0'),
        ):
            line = f'{self.HEAD}{colors}' + self.TAIL
            self.assertEqual(stand_in(line), f'{self.HEAD}{stand_in_colors}' + self.TAIL)
        line = f'{self.HEAD}c0=11:15:0:1:0:0:1:0:0 c1=501:15:0:1:0:0:1:0:0' + self.TAIL
        self.assertEqual(stand_in(line), f'{self.HEAD}c0=71:15:0:1:0:0:1:0:0 c1=125:15:0:1:0:0:1:0:0' + self.TAIL)

    def test_an_extended_range_states_line_is_its_own(self):
        # the translator lowers an extended-range attachment onto its RGBA16Float stand-in from the descriptor's own
        # format (translate/NativeMetalDescriptors.rs), so the pack keys the state as Metal's descriptor does
        for fmt in range(550, 556):
            line = f'{self.HEAD}c0={fmt}:15:1:8:9:0:10:9:0 c1=10:15:0:1:0:0:1:0:0' + self.TAIL
            self.assertEqual(stand_in(line), line)

    def test_the_format_stand_ins_are_the_runtimes(self):
        header = Path('drivers/TegraGM20BMetal/format_standin.h').read_text()
        constants = dict(re.findall(r'(k\w+) = (\d+)', header[header.index('constexpr uint32_t kR8UnormSrgb') :]))
        xr = Path('drivers/TegraGM20BMetal/xr.h').read_text()
        constants.update(re.findall(r'constexpr uint32_t (kRgb10A8XrSrgb) = (\d+)', xr))
        body = header[header.index('constexpr uint32_t formatStandIn') :]
        body = body[: body.index('default:')]
        table, cases = {}, []
        for line in body.splitlines():
            if m := re.search(r'case (k\w+):', line):
                cases.append(int(constants[m[1]]))
            elif m := re.search(r'return (\d+);', line):
                table.update(dict.fromkeys(cases, int(m[1])))
                cases = []
        self.assertEqual(table, FORMAT_STAND_INS)

    def test_two_formats_states_are_one_stand_in_state(self):
        lines = [f'{self.HEAD}c0={fmt}:15:0:1:0:0:1:0:0' + self.TAIL for fmt in (540, 80, 500, 543, 546)]
        want_8 = f'{self.HEAD}c0=125:15:0:1:0:0:1:0:0' + self.TAIL
        want_10 = f'{self.HEAD}c0=115:15:0:1:0:0:1:0:0' + self.TAIL
        self.assertEqual(stand_in_lines(lines), [want_8, lines[1], want_10])
        self.assertEqual(stand_in_lines([lines[1], lines[1]]), [lines[1], lines[1]])

    def test_the_formats_are_the_runtimes(self):
        header = Path('drivers/TegraGM20BMetal/ycbcr_store.h').read_text()
        body = header[header.index('inline const char *ycbcrTargetRefusal') :]
        body = body[: body.index('default:')]
        self.assertEqual({int(c) for c in re.findall(r'case (\d+):', body)}, YCBCR_RENDERED)
        self.assertLessEqual(YCBCR_RENDERED, YCBCR_TARGETS)


def lines_of(vertex: str, fragment: str, linked: str = '') -> str:
    return f'R ok=1 label=- samples=1 topo=0 ds=0/0 | v a lib={vertex}  | f b lib={fragment} {linked}| '


class Lookups(unittest.TestCase):
    FRAMEWORK = '/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
    BUNDLE = '/System/Library/VideoProcessors/NRFV1.bundle/default.metallib'
    RESOURCES = '/System/Library/PrivateFrameworks/AppleCVAPhoto.framework/Resources/default.metallib'

    def test_a_framework_library_and_a_bundles_are_looked_up(self):
        for library in (self.FRAMEWORK, self.BUNDLE, self.RESOURCES):
            self.assertTrue(framework_line(lines_of(library, library)), library)

    def test_quartzcore_an_apps_and_mixed_libraries_are_not(self):
        quartzcore = '/System/Library/Frameworks/QuartzCore.framework/default.metallib'
        app = '/Applications/SwitchHWTest.app/default.metallib'
        realitykit = '/System/Library/PrivateFrameworks/CoreRE.framework/mxi.metallib'
        for vertex, fragment in [
            (quartzcore, quartzcore),
            (app, app),
            (realitykit, realitykit),
            (self.BUNDLE, self.RESOURCES),
        ]:
            self.assertFalse(framework_line(lines_of(vertex, fragment)), (vertex, fragment))

    def test_a_bundle_state_links_nothing(self):
        linked = f'| fl c lib={self.BUNDLE} '
        self.assertFalse(framework_line(lines_of(self.BUNDLE, self.BUNDLE, linked)))


class AppStates(unittest.TestCase):
    APP = '/Applications/SwitchHWTest.app/default.metallib'
    OTHER = '/Applications/SwitchOther.app/default.metallib'

    def test_an_apps_state_is_one_app_library_linking_nothing(self):
        self.assertTrue(app_line(lines_of(self.APP, self.APP)))
        for vertex, fragment, linked in [
            (self.APP, self.OTHER, ''),
            (self.APP, Lookups.FRAMEWORK, ''),
            ('/Applications/SwitchHWTest.app/Frameworks/x.metallib',) * 2 + ('',),
            (self.APP, self.APP, f'| fl c lib={self.APP} '),
            ('/Applications/MTLReplayer.app/default.metallib',) * 2 + ('',),
        ]:
            self.assertFalse(app_line(lines_of(vertex, fragment, linked)), (vertex, fragment, linked))

    def test_the_corpus_takes_no_apps_state_or_kernel(self):
        shape = 'D ok=1 tg=8,8,1 edge=0,0,0 threads=1 | form=f opt=0 | k {} lib={}  |'
        framework = shape.format('blur', Lookups.FRAMEWORK)
        corpus = '\n'.join([lines_of(self.APP, self.APP), shape.format('multiply_add', self.APP), framework])
        self.assertEqual(probe_lines(corpus), [framework])

    def test_an_app_states_file_is_only_apps_states(self):
        self.assertEqual(app_states(lines_of(self.APP, self.APP) + '\n\n'), [lines_of(self.APP, self.APP)])
        with self.assertRaises(SystemExit):
            app_states(lines_of(Lookups.FRAMEWORK, Lookups.FRAMEWORK))


class ArchiveBackdropCapture(unittest.TestCase):
    def test_emits_matched_formats_regions_and_sdr_closure_for_device_compute_rows(self):
        base = (
            'C ok=1 form=d opt=0 max=1024 tgm=0 label=- | k backdrop_capture_compute_tile_lph '
            'lib=/System/Library/Frameworks/QuartzCore.framework/default.metallib '
        )
        rows = '\n'.join(
            [
                (
                    f'compute\tQuartzCore.framework\t/x\tdevice\t{base}fc_backdrop_downsample:53:01 '
                    'fc_blend_function:49:3f fc_extended_range:53:01 fc_unbounded_range:53:00 | '
                ),
                (
                    f'compute\tQuartzCore.framework\t/x\tdevice\t{base}fc_backdrop_downsample:53:00 '
                    'fc_blend_function:49:03 fc_extended_range:53:00 fc_unbounded_range:53:01 | '
                ),
                (
                    f'compute\tQuartzCore.framework\t/x\tapple4\t{base}fc_backdrop_downsample:53:01 '
                    'fc_blend_function:49:3f fc_extended_range:53:00 fc_unbounded_range:53:00 | '
                ),
            ]
        )
        lines = archive_backdrop_capture_lines(rows)
        # XR ds=1 blend=3f (4 pairs * 2 regions = 8) +
        # unbounded ds=0 blend=03 (3 pairs * 2 samplers * 2 regions = 12) +
        # SDR closure for blend=3f (ds=0: 3*2*2=12, ds=1: 3*1*2=6 -> 18) +
        # SDR closure for blend=03 (ds=0: 3*2*2=12, ds=1: 3*1*2=6 -> 18) = 56
        self.assertEqual(len(lines), 56)
        self.assertTrue(all(line.startswith('D ok=1 tg=32,32,1 ') for line in lines))
        self.assertTrue(any('edge=1,1,0 threads=1' in line and ':xr2p' in line for line in lines))
        self.assertTrue(any('smp=0:1:1:0:0:0:0:0:7f7fffff:1:0:0:1:0' in line for line in lines))
        self.assertTrue(any('tex=0:80:2:1:1:02030405,1:80:2:1:1:02030405' in line for line in lines))
        self.assertTrue(
            any(
                'fc_blend_function:49:03' in line
                and 'fc_backdrop_downsample:53:00' in line
                and 'fc_extended_range:53:00' in line
                and 'fc_unbounded_range:53:00' in line
                for line in lines
            )
        )


class ExtensionsAndStagedData(unittest.TestCase):
    MERCURY = '/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib'
    INSTALLED = (
        '/private/var/containers/Bundle/Application/F7D686ED-248C-4E54-B17D-4CEB80C94774/'
        'PridePosterApp.app/Extensions/PridePosterExtension.appex/default.metallib'
    )
    STAGED = '/private/var/staged_system_apps/PridePosterApp.app/Extensions/PridePosterExtension.appex/default.metallib'

    def test_relocates_installed_system_apps_and_keeps_extension_render_lines(self):
        self.assertEqual(relocate_library(f'lib={self.INSTALLED}'), f'lib={self.STAGED}')
        installed_r = lines_of(self.INSTALLED, self.INSTALLED)
        mercury_r = lines_of(self.MERCURY, self.MERCURY)
        installed_d = f'D ok=1 tg=32,1,1 edge=0,0,0 threads=0 | form=f opt=0 | k setup lib={self.INSTALLED}  |'
        self.assertFalse(framework_line(mercury_r))
        self.assertTrue(extension_line(mercury_r))
        self.assertTrue(extension_line(relocate_library(installed_r)))
        self.assertEqual(
            probe_lines('\n'.join((installed_r, mercury_r, installed_d))),
            [
                lines_of(self.STAGED, self.STAGED),
                mercury_r,
                f'D ok=1 tg=32,1,1 edge=0,0,0 threads=0 | form=f opt=0 | k setup lib={self.STAGED}  |',
            ],
        )

    def test_filters_unstaged_device_data_libraries(self):
        present = 'a' * 64
        missing = 'b' * 64
        with tempfile.TemporaryDirectory() as td:
            data_dir = Path(td) / 'data'
            data_dir.mkdir()
            (data_dir / f'{present}.metallib').write_bytes(b'')
            lines = [
                f'D ok=1 tg=1,1,1 edge=0,0,0 threads=0 | form=f opt=0 | k ok lib=data:{present}  |',
                f'D ok=1 tg=1,1,1 edge=0,0,0 threads=0 | form=f opt=0 | k gone lib=data:{missing}  |',
                f'D ok=1 tg=1,1,1 edge=0,0,0 threads=0 | form=f opt=0 | k fw lib={Lookups.FRAMEWORK}  |',
            ]
            kept, dropped = filter_staged_data(lines, str(data_dir), [])
            self.assertEqual(kept, [lines[0], lines[2]])
            self.assertEqual(dropped, 1)


class ComputeCorpusExpansion(unittest.TestCase):
    def test_archive_compute_facts_checks_required_constants_and_exclusions(self):
        qc = compute_corpus.QUARTZCORE_LIB
        fake_fns = [
            metallib.Function(name='ok_no_const', type=2, constants=(), air='air 2.9'),
            metallib.Function(
                name='ok_req',
                type=2,
                constants=(metallib.Constant(name='fc_mode', index=0, type=53, required=True),),
                air='air 2.9',
            ),
            metallib.Function(
                name='missing_req',
                type=2,
                constants=(metallib.Constant(name='fc_mode', index=0, type=53, required=True),),
                air='air 2.9',
            ),
        ]
        head = 'compute\tQuartzCore.framework\t/x\tdevice\tC ok=1 form=d opt=0 max=0 tgm=0 label=-'
        ci_lib = '/System/Library/Frameworks/CoreImage.framework/ci_ubershader.metallib'
        ci_head = 'compute\tCoreImage.framework\t/x\tdevice\tC ok=1 form=d opt=0 max=0 tgm=0 label=-'
        rows = '\n'.join(
            [
                f'{head} | k ok_no_const lib={qc}  | ',
                f'{head} | k ok_req lib={qc} fc_mode:53:01 | ',
                f'{head} | k ok_req lib={qc} #0:43: | ',
                f'{head} | k missing_req lib={qc}  | ',
                f'{ci_head} | k u lib={ci_lib}  | ',
            ]
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            lib = root / qc.lstrip('/')
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b'MTLB')
            with mock.patch.object(metallib, 'functions', return_value=fake_fns):
                lines = compute_corpus.archive_compute_facts_lines(rows, root)
        prefix = 'D ok=1 tg=0,0,0 edge=0,0,0 threads=0 | form=d opt=0 max=0 tgm=0 label=-'
        self.assertEqual(
            lines,
            [
                f'{prefix} | k ok_no_const lib={qc}  |',
                f'{prefix} | k ok_req lib={qc} fc_mode:53:01 |',
            ],
        )

    def test_ui_compute_facts_skips_tile_and_required_constant_kernels(self):
        qc = compute_corpus.QUARTZCORE_LIB
        fake_fns = [
            metallib.Function(name='compute_clear', type=2, constants=(), air='air 2.9'),
            metallib.Function(name='tile_downsample_2', type=2, constants=(), air='air 2.9'),
            metallib.Function(
                name='needs_const',
                type=2,
                constants=(metallib.Constant(name='c', index=0, type=53, required=True),),
                air='air 2.9',
            ),
            metallib.Function(name='vert_only', type=0, constants=(), air='air 2.9'),
        ]
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            lib = root / qc.lstrip('/')
            lib.parent.mkdir(parents=True)
            lib.write_bytes(b'MTLB')
            with mock.patch.object(metallib, 'functions', return_value=fake_fns):
                lines = compute_corpus.ui_compute_facts_lines(root)
        self.assertEqual(
            lines,
            [f'D ok=1 tg=0,0,0 edge=0,0,0 threads=0 | form=f opt=0 | k compute_clear lib={qc}  |'],
        )

    def test_amx_compute_dispatches_finds_staged_embedded_metallib(self):
        sha = 'c' * 64
        fake_fns = [
            metallib.Function(name=name, type=2, constants=(), air='air 2.6')
            for name, _ in compute_corpus.AMX_COMPUTE_DISPATCHES
        ]
        with tempfile.TemporaryDirectory() as td:
            data_dir = Path(td)
            (data_dir / f'{sha}.metallib').write_bytes(b'MTLB')
            with mock.patch.object(metallib, 'functions', return_value=fake_fns):
                lines = compute_corpus.amx_compute_dispatch_lines(data_dir)
        self.assertEqual(len(lines), 5)
        self.assertIn(
            f'D ok=1 tg=16,16,1 edge=0,0,0 threads=0 | form=d opt=0 max=0 tgm=0 label=- | '
            f'k switch_sgemm_tiled lib=data:{sha}  |',
            lines,
        )
        self.assertIn(
            f'D ok=1 tg=128,1,1 edge=0,0,0 threads=0 | form=d opt=0 max=0 tgm=0 label=- | '
            f'k switch_blur_h_argb8888 lib=data:{sha}  |',
            lines,
        )

    def test_quartzcore_compute_dispatches_are_well_formed(self):
        lines = compute_corpus.quartzcore_compute_dispatch_lines()
        self.assertEqual(len(lines), 70)
        self.assertTrue(all(line.startswith('D ok=1 ') for line in lines))
        self.assertTrue(any('compute_clear' in line and 'ib=32,32' in line for line in lines))
        self.assertTrue(any('variable_blur_downsample_compute' in line and 'ib=16,32' in line for line in lines))
        self.assertTrue(any('compute_simd_blur_27' in line and 'edge=1,1,0' in line for line in lines))


if __name__ == '__main__':
    unittest.main()
