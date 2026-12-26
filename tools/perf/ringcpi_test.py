"""Cycles per instruction from a recorder ring's thread counter readings, and rings recorded before they existed."""

import unittest

from tools.perf import compositor, ktrace, ringcpi
from tools.perf.compositor_test import off, on, parsed
from tools.perf.dumps_test import event, tick

RENDER, APP_MAIN, APP_WORKER, DAEMON = 100, 200, 201, 400
THREADS = {
    RENDER: (69, 'backboardd', compositor.RENDER),
    APP_MAIN: (426, 'Preferences', ''),
    APP_WORKER: (426, 'Preferences', ''),
    DAEMON: (90, 'cfprefsd', ''),
}


def reading(ms: float, tid: int, instructions: int, cycles: int) -> bytes:
    return event(ms, ktrace.PERF_TI_INSCYC, (instructions, cycles, instructions, cycles), tid)


def busy() -> list[bytes]:
    return [*on(0, APP_MAIN, 0), off(40, APP_MAIN, 0), *on(0, RENDER, 1), off(10, RENDER, 1)]


class RingCpiTest(unittest.TestCase):
    def test_a_thread_sampled_twice_gets_its_cycles_per_instruction(self):
        ring = parsed(
            [
                *busy(),
                reading(4, APP_MAIN, 1_000_000, 3_000_000),
                reading(8, APP_MAIN, 3_000_000, 9_000_000),
                reading(12, APP_MAIN, 5_000_000, 12_000_000),
                reading(2, RENDER, 10_000_000, 15_000_000),
                reading(6, RENDER, 12_000_000, 18_000_000),
            ]
        )
        self.assertEqual(
            ringcpi.lines(ring, THREADS, tick(0), tick(50)),
            [
                (
                    'cycles per instruction: backboardd com.apple.coreanimation.display.primary 1.50 '
                    '(2.0 M instructions, 2 samples); Preferences main 2.25 (4.0 M instructions, 3 samples)'
                )
            ],
        )

    def test_counts_cover_only_readings_inside_the_window(self):
        thread = ringcpi.readings(
            parsed(
                [reading(1, APP_MAIN, 100, 300), reading(5, APP_MAIN, 200, 500), reading(9, APP_MAIN, 400, 700)]
            ).events
        )[APP_MAIN]
        self.assertEqual(ringcpi.counts(thread, tick(4), tick(10)), ringcpi.Counts(200, 200, 2))
        self.assertIsNone(ringcpi.counts(thread, tick(4), tick(6)))

    def test_a_ring_without_counter_readings_gets_no_lines(self):
        self.assertEqual(ringcpi.lines(parsed(busy()), THREADS, tick(0), tick(50)), [])

    def test_a_thread_whose_instruction_counter_never_ran_is_flagged(self):
        ring = parsed([*busy(), reading(4, APP_MAIN, 7, 1_000_000), reading(12, APP_MAIN, 7, 5_000_000)])
        self.assertEqual(
            ringcpi.lines(ring, THREADS, tick(0), tick(50)),
            ['cycles per instruction: Preferences main NO INSTRUCTIONS COUNTED over 4.0 M cycles (2 samples)'],
        )

    def test_threads_with_one_reading_each_say_so(self):
        ring = parsed([*busy(), reading(4, APP_MAIN, 1, 3), reading(2, RENDER, 1, 1)])
        self.assertEqual(
            ringcpi.lines(ring, THREADS, tick(0), tick(50)),
            ['cycles per instruction: no thread sampled twice in the window'],
        )


if __name__ == '__main__':
    unittest.main()
