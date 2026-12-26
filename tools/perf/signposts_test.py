"""Apple's stall signposts decoded per window (signposts.py), over two Control Center frames of boot 5860740C."""

import unittest
from pathlib import Path

from tools.perf import signposts, source
from tools.perf.windows import Window

TESTDATA = Path(__file__).resolve().parent / 'testdata' / 'stall-signposts.ndjson'


def recs() -> list[source.Rec]:
    return source.read([str(TESTDATA)])[0]


class SignpostsTest(unittest.TestCase):
    def test_a_frame_update_unpacks_its_stages_from_base_mct(self):
        frames = signposts.frame_stalls(recs())
        self.assertEqual([f.swap_id for f in frames], [3583, 3607])
        heavy = frames[1]
        self.assertEqual((heavy.passes, heavy.cost, heavy.period), (118, 83468, 320000))
        self.assertAlmostEqual(source.ms(heavy.render[1] - heavy.render[0]), 33.1, places=1)
        self.assertAlmostEqual(source.ms(heavy.gpu[1] - heavy.gpu[0]), 11.4, places=1)
        self.assertEqual(heavy.contributors, (69, 317, 425, 438, 30))

    def test_every_stage_starts_before_it_ends_and_ends_within_the_frames_life(self):
        for f in signposts.frame_stalls(recs()):
            for begin, end in (f.render, f.gpu):
                self.assertLessEqual(begin, end)
                self.assertLessEqual(end, f.life + f.period)
            self.assertLessEqual(f.render[0], f.gpu[0])

    def test_the_apps_update_cycles_and_commits_run_from_their_begin_time(self):
        spans = signposts.app_spans(recs())
        self.assertEqual(sum(1 for a in spans if a.kind == 'update cycle'), 7)
        self.assertEqual(sum(1 for a in spans if a.kind == 'commit'), 2)
        self.assertAlmostEqual(source.ms(max(a.ticks for a in spans)), 934.7, places=1)

    def test_a_window_prints_the_apps_beside_the_compositor(self):
        rs = recs()
        w = Window('mark', 'cc', rs[0].time, rs[-1].time)
        text = '\n'.join(signposts.section(rs, [w]))
        self.assertIn('mark cc 19:08:12-19:08:12 (0.5 s): 2 stalled frames', text)
        self.assertIn('passes (inferred) p50 118 p90 118 max 118', text)
        self.assertIn('SpringBoard update cycle: 7, ms', text)
        self.assertIn('SpringBoard commit: 2, ms', text)
        self.assertIn('render start to GPU end over a period in 2 of 2', text)
        self.assertIn('bursts of under 5 stalled frames, not listed: 1', text)

    def test_the_recorders_frames_take_their_passes_by_swap_id(self):
        self.assertEqual(signposts.passes_by_swap(recs()), {3583: 10, 3607: 118})


if __name__ == '__main__':
    unittest.main()
