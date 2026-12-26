"""ca_passes.py over pass lines built from 24B119 QuartzCore's format strings, as the driver logs them again."""

import unittest

from tools.devicerun import ca_passes


def line(  # noqa: PLR0913 (a pass line's fields, each one a test varies)
    render: int,
    name: str = '',
    offscreen: str = '',
    *,
    group: str = '',
    size: tuple[int, int] | None = None,
    kind: str = 'RENDER',
    coalesced: bool = False,
    memoryless: bool = False,
) -> str:
    text = f'[{render}][{kind}{" COALESCED" if coalesced else ""}]'
    if size is None:
        return text + ' s:framebuffer\n'
    text += ' (0xc27d17c00)'
    if name:
        text += f' {name}'
    if offscreen:
        text += f' (offscreen-flags [{offscreen}])'
    if group:
        text += f' (group-flags [{group}])'
    w, h = size
    tail = ', memoryless' if memoryless else ''
    surface = SURFACES.setdefault((name, w, h, memoryless), f'0xc3197{len(SURFACES):04x}')
    return text + f' s:[{w} x {h} (0.15 MB)] b:[{w} x {h} (0.15 MB)] need-clear:1{tail}, id:{surface}\n'


# A surface id for each distinct surface a test names
SURFACES: dict[tuple, str] = {}


def record(message: str, ms: int, pid: int = 69, number: int = 0) -> dict:
    """Return the driver's line for a pass line QuartzCore wrote `ms` milliseconds into the window."""
    return {
        'timestamp': '2026-12-03 09:00:01.000000+0000',
        'processID': pid,
        'subsystem': 'com.brunostjohn.switch.TegraGM20BMetal',
        'eventMessage': f'SwitchMetal: ca-pass {number} {ms * 1_000_000} {message}',
    }


def off(lines: int, dropped: int = 0, pid: int = 69) -> dict:
    return record('', 0, pid) | {'eventMessage': f'SwitchMetal: ca-passes off: {lines} lines, {dropped} dropped'}


def backdrop(rect: tuple[int, int], surface: tuple[int, int], scale: str, group: str = 'glass') -> str:
    """Return capture_backdrop's line of one capture, as CA_PRINT_BACKDROPS has it written."""
    return (
        f'backdrop 0xc27d17c00; update 1; group 0xc2a004000 "{group}" size 1; [0 40; {rect[0]} x {rect[1]}]:\n'
        f'  copying to surface [0 10; {surface[0]} x {surface[1]}] scale {scale}:\n'
        '  surface_count 1 captured_detached 0 (blend=NO):\n'
    )


# One glass layer's first frame on the path a GPU without tile shaders takes (plan/test/fixtures.cpp glassFrame0): the
# framebuffer, a quarter-size capture, the blur pyramid's three levels, the framebuffer again
GLASS = [
    line(7),
    line(7, 'backdrop', 'backdrop-copy', size=(320, 124)),
    line(7, 'variable-blur-mip', 'filter', size=(384, 128)),
    line(7, 'variable-blur-mip', 'filter', size=(192, 64)),
    line(7, 'variable-blur-mip', 'filter', size=(96, 32)),
    line(7),
]


class Lines(unittest.TestCase):
    def test_a_line_gives_its_reasons_size_and_surface(self) -> None:
        p = ca_passes.parse_line(
            line(3, 'platter', 'filter mask', group='opacity bg-filters', size=(100, 40), memoryless=True)
        )
        self.assertEqual((p.kind, p.coalesced, p.framebuffer, p.name), ('RENDER', False, False, 'platter'))
        self.assertEqual((p.offscreen, p.group), (('filter', 'mask'), ('opacity', 'bg-filters')))
        self.assertEqual((p.width, p.height, p.memoryless), (100, 40, True))
        self.assertEqual(p.blocks, 7 * 3)
        self.assertEqual(p.reason, 'filter+mask')

    def test_the_framebuffer_and_a_coalesced_compute_pass(self) -> None:
        fb = ca_passes.parse_line(line(3))
        self.assertTrue(fb.framebuffer)
        self.assertEqual((fb.reason, fb.blocks), ('framebuffer', 0))
        compute = ca_passes.parse_line(line(3, 'blur', size=(64, 64), kind='COMPUTE', coalesced=True))
        self.assertEqual((compute.kind, compute.coalesced, compute.reason), ('COMPUTE', True, '(blur)'))

    def test_a_pass_with_no_reason_and_no_name_says_so(self) -> None:
        self.assertEqual(ca_passes.parse_line(line(3, size=(8, 8))).reason, '(no reason given)')

    def test_other_bracketed_lines_are_not_passes(self) -> None:
        self.assertIsNone(ca_passes.parse_line('[3][RENDER] something else entirely'))
        self.assertIsNone(ca_passes.parse_line('CADebug disabled detached'))


class Frames(unittest.TestCase):
    def test_a_frame_is_the_lines_of_one_render(self) -> None:
        records = [record(m, 100 + i) for i, m in enumerate(GLASS)]
        records += [record(line(8), 117), record(line(8, 'backdrop', 'backdrop-copy', size=(320, 124)), 118)]
        capture = ca_passes.parse(records)
        self.assertEqual(capture.unparsed, [])
        self.assertEqual([(f.render, f.counted) for f in capture.frames], [(7, 6), (8, 2)])
        self.assertEqual(reasons(capture.frames[0]), {'framebuffer': 2, 'backdrop-copy': 1, 'filter': 3})

    def test_a_gap_starts_a_frame_when_the_render_number_does_not_change(self) -> None:
        capture = [line(1), line(1, 'backdrop', 'backdrop-copy', size=(320, 124))]
        records = [record(m, at + i) for at in (100, 117) for i, m in enumerate(capture)]
        frames = ca_passes.parse(records).frames
        self.assertEqual([f.counted for f in frames], [2, 2])

    def test_each_process_has_its_own_frames(self) -> None:
        records = [record(line(1), 100), record(line(1), 100, pid=70), record(line(1, 'a', size=(8, 8)), 101)]
        frames = ca_passes.parse(records).frames
        self.assertEqual(sorted((f.process, f.counted) for f in frames), [(69, 2), (70, 1)])

    def test_a_memoryless_surface_and_the_return_from_it_start_no_encoder(self) -> None:
        inside = line(4, 'group', 'mask', size=(200, 80), memoryless=True)
        lines = [line(4), inside, line(4), line(4, 'backdrop', 'backdrop-copy', size=(320, 124)), line(4)]
        frame = ca_passes.parse([record(m, 100 + i) for i, m in enumerate(lines)]).frames[0]
        self.assertEqual([p.counted for p in frame.passes], [True, False, False, True, True])
        self.assertEqual((frame.counted, len(frame.passes)), (3, 5))

    def test_coalesced_passes_are_lines_the_signpost_does_not_count(self) -> None:
        compute = [line(2, 'blur', size=(64, 64), kind='COMPUTE', coalesced=c) for c in (False, True, True)]
        frames = ca_passes.parse([record(m, 100 + i) for i, m in enumerate([line(2), *compute])]).frames
        self.assertEqual((frames[0].counted, len(frames[0].passes)), (2, 4))

    def test_a_line_the_pattern_misses_is_kept_to_show(self) -> None:
        capture = ca_passes.parse([record('[9][RENDER] a shape this build changed', 100)])
        self.assertEqual((capture.frames, capture.unparsed), ([], ['[9][RENDER] a shape this build changed']))

    def test_a_window_s_end_closes_its_frame_and_counts_what_was_lost(self) -> None:
        records = [record(line(1), 100), off(5, dropped=2), record(line(1), 101), off(1)]
        capture = ca_passes.parse(records)
        self.assertEqual([f.counted for f in capture.frames], [1, 1])
        self.assertEqual((capture.kept, capture.seen, capture.missing, capture.dropped), (6, 2, 4, 2))


class Report(unittest.TestCase):
    def test_the_summary_counts_passes_by_reason(self) -> None:
        text = ca_passes.report(ca_passes.parse([record(m, 100 + i) for i, m in enumerate(GLASS)]), each=True)
        self.assertIn('1 frames, 6 pass lines', text)
        self.assertIn('passes a frame: min 6 median 6 max 6', text)
        self.assertRegex(text, r'\n\s+3\s+3\s+252\s+filter\n')
        self.assertRegex(text, r'\n\s+1\s+1\s+160\s+backdrop-copy\n')
        self.assertIn('frame 7 pid 69: 6 passes (6 lines)', text)
        self.assertIn('compute lines 0; memoryless (inside an open encoder) a frame: median 0', text)

    def test_the_drivers_own_lines_are_tabled_and_are_no_pass(self) -> None:
        texture = '[switch] texture format 115 levels 4 size 320x180 usage 0x10005'
        copy = '[switch] dispatch copy_base source format 550 levels 1 into format 115 levels 4'
        down = '[switch] dispatch downsample source format 115 levels 4 into format 115 levels 4'
        records = [record(line(7, 'a', 'filter', size=(64, 64)), 1), record(texture, 2), record(texture, 3)]
        records += [record(copy, 4), record(down, 5), record(down, 6), off(6)]
        capture = ca_passes.parse(records)
        self.assertEqual(capture.textures, {(115, 4): 2})
        self.assertEqual(capture.dispatches, {('copy_base', 550, 1, 115, 4): 1, ('downsample', 115, 4, 115, 4): 2})
        self.assertEqual((len(capture.frames), len(capture.frames[0].passes), capture.unparsed), (1, 1, []))
        self.assertEqual(capture.missing, 0)
        report = ca_passes.report(capture, each=False)
        self.assertIn('    2  format 115 with 4 levels', report)
        self.assertIn('    1  copy_base reads format 550 with 1 levels, stores format 115 with 4 levels', report)

    def test_the_fresh_queue_is_reported_by_process(self) -> None:
        records = [record('[switch] fresh waiting 3 named 0', 1), record('[switch] fresh waiting 2 named 1', 2)]
        records += [record('[switch] fresh waiting 0 named 2', 3), off(3)]
        records += [record('[switch] fresh waiting 7 named 0', 4, pid=90), off(1, pid=90)]
        capture = ca_passes.parse(records)
        self.assertEqual(capture.fresh, {69: [(3, 0), (2, 1), (0, 2)], 90: [(7, 0)]})
        self.assertEqual((capture.frames, capture.unparsed, capture.missing), ([], [], 0))
        text = ca_passes.report(capture, each=False)
        self.assertIn(
            'fresh queue, pid 69: 3 submissions; waiting after each: min 0 median 2 max 3; 2 named a waiting object '
            '(3 objects)',
            text,
        )
        self.assertIn('fresh queue, pid 90: 1 submissions; waiting after each: min 7 median 7 max 7; 0 named', text)

    def test_backdrop_lines_give_each_capture_s_rectangle_surface_and_scale_and_are_no_pass(self) -> None:
        quarter, half, whole = (
            backdrop((1280, 496), (320, 124), '0.25'),
            backdrop((400, 300), (200, 150), '0.5'),
            backdrop((64, 64), (64, 64), '1', group='lens'),
        )
        eighth = backdrop((1280, 720), (160, 90), '0.125')
        messages = [GLASS[0], quarter, GLASS[1], quarter, half, whole, eighth, '  -> compute capture succeeded\n']
        capture = ca_passes.parse([record(m, 100 + i) for i, m in enumerate(messages)])
        self.assertEqual(capture.unparsed, [])
        self.assertEqual(len(capture.frames[0].passes), 2)
        self.assertEqual(capture.backdrops[('glass', 1280, 496, 320, 124, 0.25)], 2)
        self.assertEqual(capture.backdrops[('lens', 64, 64, 64, 64, 1.0)], 1)
        self.assertEqual(capture.routes, {'compute capture succeeded': 1})
        text = ca_passes.report(capture, each=False)
        self.assertIn('    2  [1280 x 496] copied to a surface of [320 x 124] at scale 0.25  "glass"', text)
        self.assertIn('backdrop captures by scale: 0.5 or more 2, 0.25 to under 0.5 2, under 0.25 1', text)
        self.assertIn('compute captures: compute capture succeeded 1', text)
        self.assertNotIn('backdrop-copy passes', text)

    def test_a_scale_s_band_is_what_the_capture_does_at_it(self) -> None:
        bands = [ca_passes.band(scale) for scale in (1.0, 0.5, 0.499, 0.25, 0.249, 0.0)]
        self.assertEqual(bands[:2], ['0.5 or more'] * 2)
        self.assertEqual(bands[2:4], ['0.25 to under 0.5'] * 2)
        self.assertEqual(bands[4:], ['under 0.25'] * 2)

    def test_without_backdrop_lines_the_captures_are_listed_by_size_and_the_scale_is_said_to_be_missing(self) -> None:
        text = ca_passes.report(ca_passes.parse([record(m, 100 + i) for i, m in enumerate(GLASS)]), each=False)
        self.assertIn(
            'backdrop captures: 1 backdrop-copy passes, by the surface each is drawn into; no rectangle', text
        )
        self.assertIn('    1  [320 x 124]', text)
        self.assertNotIn('by scale', text)
    def test_unmatched_and_lost_lines_are_reported(self) -> None:
        text = ca_passes.report(ca_passes.parse([record('[9][RENDER] odd', 100), off(4, dropped=3)]), each=False)
        self.assertIn('1 lines the pattern does not match', text)
        self.assertIn('incomplete: the driver dropped 3 lines and the archive lacks 3', text)


def reasons(frame: ca_passes.Frame) -> dict[str, int]:
    counts: dict[str, int] = {}
    for p in frame.passes:
        counts[p.reason] = counts.get(p.reason, 0) + 1
    return counts


if __name__ == '__main__':
    unittest.main()
