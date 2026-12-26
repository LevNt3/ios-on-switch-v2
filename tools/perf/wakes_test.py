"""Wakes and scheduling from a recorder ring: a core in WFI, one back from power-down, a preemption, a move."""

import unittest

from tools.perf import ktrace, wakes
from tools.perf.dumps_test import event, pack_ring

IDLE0, IDLE1, RENDER, WORKER, APP, DAEMON = 1, 2, 100, 300, 500, 700
THREADS = {
    RENDER: (69, 'backboardd', wakes.FRAME_THREADS[0]),
    WORKER: (69, 'backboardd', wakes.FRAME_THREADS[1]),
    APP: (426, 'Preferences', ''),
    DAEMON: (297, 'iconservicesagent', ''),
}
START, END = ktrace.FUNC_START, ktrace.FUNC_END


def switch(  # noqa: PLR0913, PLR0917  a context switch's own fields
    ms: float, old: int, new: int, cpu: int, reason: int = 0, pri: int = 54
) -> bytes:
    return event(ms, ktrace.MACH_SCHED, (reason, new, 0, pri), old, cpu)


def wake_idle(ms: float, tid: int, took_us: float, idle: int, pri: int = 54) -> list[bytes]:
    """Core 1 has idled since 1 ms before; core 0 wakes `tid` onto it and the interrupt lands `took_us` later."""
    at = ms + took_us / 1000
    return [
        event(ms - 1, ktrace.MACH_IDLE | START, (), idle, 1),
        event(ms, ktrace.MACH_MAKE_RUNNABLE, (tid,), APP, 0),
        event(at, ktrace.INTERRUPT | START, (), idle, 1),
        event(at + 0.003, ktrace.INTERRUPT | END, (), idle, 1),
        event(at + 0.004, ktrace.MACH_IDLE | END, (), idle, 1),
        switch(at + 0.006, idle, tid, 1, pri=pri),
    ]


def ring(events: list[bytes]) -> ktrace.Ring:
    return ktrace.parse(pack_ring(sorted(events, key=lambda raw: ktrace.EVENT.unpack(raw)[0])))


class WakesTest(unittest.TestCase):
    def test_a_wake_onto_an_idle_core_carries_the_interrupts_delay(self) -> None:
        r = ring([*wake_idle(10, RENDER, 5, IDLE1), switch(10.5, RENDER, IDLE1, 1), *wake_idle(20, RENDER, 45, IDLE1)])
        found = wakes.wakes(r.events, r.events[0].ts, r.events[-1].ts)
        self.assertEqual([round(wakes.us(w.interrupt - w.made)) for w in found], [5, 45])
        self.assertTrue(all(w.idle_for > 0 and w.cpu == 1 and w.waker_cpu == 0 for w in found))
        text = '\n'.join(wakes.idle_lines(r.events, found, r.events[0].ts, r.events[-1].ts))
        self.assertIn('wakes sent to an idle core: 2', text)
        self.assertIn('1 of them 25 us or more (p50 45 us), 0 with the core inside an interrupt handler', text)

    def test_a_slow_wake_onto_a_core_inside_an_interrupt_handler_is_counted_apart(self) -> None:
        r = ring(
            [
                event(9, ktrace.MACH_IDLE | START, (), IDLE1, 1),
                event(9.99, ktrace.INTERRUPT | START, (), IDLE1, 1),
                event(10, ktrace.MACH_MAKE_RUNNABLE, (RENDER,), APP, 0),
                event(10.03, ktrace.INTERRUPT | END, (), IDLE1, 1),
                event(10.04, ktrace.INTERRUPT | START, (), IDLE1, 1),
                event(10.044, ktrace.MACH_IDLE | END, (), IDLE1, 1),
                switch(10.046, IDLE1, RENDER, 1),
            ]
        )
        (found,) = wakes.wakes(r.events, r.events[0].ts, r.events[-1].ts)
        self.assertTrue(found.in_handler)
        text = '\n'.join(wakes.idle_lines(r.events, [found], r.events[0].ts, r.events[-1].ts))
        self.assertIn('1 of them 25 us or more (p50 40 us), 1 with the core inside an interrupt handler', text)

    def test_a_wake_onto_a_busy_core_is_not_an_idle_one(self) -> None:
        r = ring(
            [
                switch(1, IDLE1, DAEMON, 1, pri=37),
                event(2, ktrace.MACH_MAKE_RUNNABLE, (RENDER,), APP, 0),
                switch(2.03, DAEMON, RENDER, 1, reason=0x5),
            ]
        )
        (found,) = wakes.wakes(r.events, r.events[0].ts, r.events[-1].ts)
        self.assertEqual((found.idle_for, found.interrupt, round(wakes.us(found.on - found.made))), (-1, 0, 30))

    def test_a_preempted_thread_names_who_took_its_core_and_counts_its_move(self) -> None:
        r = ring(
            [
                switch(1, IDLE0, APP, 0, pri=47),
                switch(3, APP, RENDER, 0, reason=0x5),
                switch(3.2, IDLE1, APP, 1, pri=47),
                switch(4, RENDER, IDLE0, 0),
                switch(9, APP, IDLE1, 1),
            ]
        )
        seen = wakes.threads(r.events, r.events[0].ts, r.events[-1].ts)
        app = seen[APP]
        self.assertEqual((app.preempted_by[RENDER], app.moved, app.pris[47]), (1, 1, 2))
        self.assertEqual([round(v) for v in app.requeued], [200])
        self.assertAlmostEqual(wakes.us(app.on_core) / 1000, 7.8, places=2)
        self.assertEqual(wakes.frame_threads(THREADS, seen), [RENDER, APP])
        text = '\n'.join(wakes.lines(r, THREADS, r.events[0].ts, r.events[-1].ts))
        self.assertIn('Preferences[426] (500): priority 47 (2x)', text)
        self.assertIn('another core on 100% of its returns', text)
        self.assertIn('after a preemption 1x: p50 200, p99 200, max 200 us (by backboardd[69] primary (100) 1)', text)

    def test_a_recorder_kernels_power_down_ends_are_reported_by_kind(self) -> None:
        r = ring(
            [
                event(1, ktrace.IDLE_EXIT, (0, 9000, 2496, 0), IDLE1, 1),
                event(2, ktrace.IDLE_EXIT, (1, 9000, 2496, 1920), IDLE1, 1),
                event(3, ktrace.IDLE_EXIT, (2, 100, 2496, 768), IDLE1, 1),
            ]
        )
        text = wakes.idle_lines(r.events, [], r.events[0].ts, r.events[-1].ts)
        self.assertEqual(
            text,
            [
                'power-downs ended by an interrupt: 1',
                'power-downs ended by their timer: 1; the core was back after it p50 100, max 100 us',
                'power-downs the firmware returned from at once: 1; the request took p50 40, max 40 us',
            ],
        )

    def test_a_ring_without_the_frame_threads_says_nothing(self) -> None:
        r = ring([switch(1, IDLE0, DAEMON, 0, pri=37)])
        self.assertEqual(wakes.lines(r, THREADS, r.events[0].ts, r.events[-1].ts), [])


if __name__ == '__main__':
    unittest.main()
