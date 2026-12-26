"""The render server's frames from a recorder ring: one encoded after its commit, and ones with two groups of work."""

import unittest

from tools.perf import compositor, ktrace
from tools.perf.dumps_test import event, pack_ring, tick

IDLE, RENDER, WORKER, VSYNC = 0, 100, 300, 900
THREADS = {
    RENDER: (69, 'backboardd', compositor.RENDER),
    WORKER: (69, 'backboardd', compositor.WORKER),
    VSYNC: (0, 'kernel_task', ''),
}


def on(ms: float, tid: int, cpu: int, waker: int = VSYNC) -> list[bytes]:
    return [
        event(ms, ktrace.MACH_MAKE_RUNNABLE, (tid,), waker, cpu),
        event(ms, ktrace.MACH_SCHED, (0, tid), IDLE, cpu),
    ]


def off(ms: float, tid: int, cpu: int) -> bytes:
    return event(ms, ktrace.MACH_SCHED, (0, IDLE), tid, cpu)


def parsed(events: list[bytes]) -> ktrace.Ring:
    return ktrace.parse(pack_ring(sorted(events, key=lambda raw: ktrace.EVENT.unpack(raw)[0])))


def encoded_after_commit(kick: int) -> list[bytes]:
    """Return a frame that records 14 ms, commits, then waits 7 ms while the worker encodes and submits it."""
    return [
        *on(0, RENDER, 0),
        off(14, RENDER, 0),
        *on(14, WORKER, 1, RENDER),
        event(15, kick, (7, 1, 0), WORKER, 1),
        event(20.5, kick, (7, 2, 0), WORKER, 1),
        off(21, WORKER, 1),
        *on(21, RENDER, 0, WORKER),
        off(22, RENDER, 0),
        *on(40, RENDER, 0),
        off(41.5, RENDER, 0),
    ]


class CompositorFramesTest(unittest.TestCase):
    def test_a_frame_encoded_after_its_commit_waits_for_the_driver(self):
        ring = parsed(encoded_after_commit(ktrace.SUBMIT))
        first, second = compositor.frames(ring.events, RENDER, WORKER, {WORKER})
        ms = compositor._ms
        self.assertEqual((ms(first.end - first.start), ms(first.ran), ms(first.waited)), (22.0, 15.0, 7.0))
        self.assertEqual((first.submissions, ms(first.first - first.start), ms(first.ran_after)), (2, 15.0, 1.0))
        self.assertEqual(first.groups, 2)
        self.assertEqual((ms(first.worker_before), ms(first.worker_after)), (1.0, 6.0))
        self.assertEqual((second.submissions, second.waited, ms(second.ran)), (0, 0, 1.5))
        text = '\n'.join(compositor.lines(ring, THREADS, tick(0), tick(50)))
        self.assertIn('2 frames; render thread on a core 15.0 ms, waiting for the driver 7.0 ms', text)
        self.assertIn('first GPU submission 15.0 ms into its frame; after it the render thread ran 1.0 ms', text)
        self.assertIn('was off a core 6.0 ms; submit worker on a core 1.0 ms before it, 6.0 ms after', text)

    def test_a_frame_that_goes_on_recording_after_its_first_submission_has_two_groups(self):
        ring = parsed(
            [
                *on(0, RENDER, 0),
                *on(2, WORKER, 1, RENDER),
                event(14.5, ktrace.SUBMIT, (7, 1, 0), WORKER, 1),
                event(21.5, ktrace.SUBMIT, (7, 2, 0), WORKER, 1),
                off(21.8, WORKER, 1),
                off(22, RENDER, 0),
            ]
        )
        (frame,) = compositor.frames(ring.events, RENDER, WORKER, {WORKER})
        ms = compositor._ms
        self.assertEqual((ms(frame.ran), frame.waited, frame.submissions, frame.groups), (22.0, 0, 2, 2))
        self.assertEqual((ms(frame.first - frame.start), ms(frame.ran_after)), (14.5, 7.5))
        self.assertEqual(ms(frame.worker_before), 12.5)

    def test_a_late_frame_that_runs_into_the_next_reads_as_one_frame_of_two_groups(self):
        """Capture 17 of 2 Dec at 1061 ms: 21 ms on a core, a vsync between two groups of three kernel calls."""
        ring = parsed(
            [
                *on(0, RENDER, 0),
                *on(13, WORKER, 1, RENDER),
                *[event(14.4 + i * 0.1, ktrace.SUBMIT, (7, 1 + i, 0), WORKER, 1) for i in range(3)],
                *[event(24.7 + i * 0.1, ktrace.SUBMIT, (7, 4 + i, 0), WORKER, 1) for i in range(3)],
                off(25.5, WORKER, 1),
                off(25.9, RENDER, 0),
            ]
        )
        (frame,) = compositor.frames(ring.events, RENDER, WORKER, {WORKER})
        self.assertEqual((frame.submissions, frame.groups), (6, 2))
        text = '\n'.join(compositor.lines(ring, THREADS, tick(0), tick(50)))
        self.assertIn('(medians of 1); 1 had submissions in more than one group', text)

    def test_a_ring_with_no_submit_events_reads_the_workers_kernel_calls(self):
        ring = parsed(encoded_after_commit(ktrace.MACH_MSG2 | ktrace.FUNC_START))
        text = '\n'.join(compositor.lines(ring, THREADS, tick(0), tick(50)))
        self.assertIn('first kernel call of the submit worker 15.0 ms into its frame', text)

    def test_a_block_the_display_ends_starts_the_next_frame(self):
        ring = parsed([*on(0, RENDER, 0), off(6, RENDER, 0), *on(16, RENDER, 0), off(23, RENDER, 0)])
        self.assertEqual(
            [compositor._ms(f.ran) for f in compositor.frames(ring.events, RENDER, WORKER, {WORKER})], [6.0, 7.0]
        )
        self.assertEqual(compositor.lines(ring, {}, tick(0), tick(50)), [])


if __name__ == '__main__':
    unittest.main()
