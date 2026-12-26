"""Unit tests for timeline.py and hitches.py: per-frame critical-path classification, off-CPU blocks, and CPI."""

import json
import unittest

from tools.perf import dumps, hitches, ktrace, timeline
from tools.perf.compositor import RENDER
from tools.perf.source import TICK_HZ

APP_TID = 500
REN_TID = 1400
WAKER_TID = 200
OTHER_TID = 900
CH = 3


def tick(ms: float) -> int:
    return 10_000_000_000 + int(ms * TICK_HZ / 1000)


def ev(ms: float, debugid: int, args: tuple = (), tid: int = APP_TID, cpu: int = 0) -> ktrace.Event:
    return ktrace.Event(tick(ms), (*args, 0, 0, 0, 0)[:4], tid, debugid, cpu)


def ptimer(ms: float) -> int:
    return int(tick(ms) * 1e9 / TICK_HZ * ktrace.PTIMER_PER_NS)


def make_names() -> dumps.Names:
    n = dumps.Names()
    n.thread[APP_TID] = (30, 'SpringBoard', '')
    n.thread[REN_TID] = (69, 'backboardd', RENDER)
    n.thread[WAKER_TID] = (0, 'kernel_task', 'AppleCLCD')
    n.thread[OTHER_TID] = (412, 'amsengagementd', '')
    return n


class HitchesTest(unittest.TestCase):
    def test_missed_vsync_classified_as_compositor_plus_gpu_with_cpi(self):
        job_a = 10 << 32 | 1 << 16 | CH
        events = [
            # Frame 1 latches on time at 16.7ms
            ev(0.0, ktrace.VSYNC, (1,), tid=WAKER_TID),
            ev(2.0, ktrace.SWAP, (100, 100, 0, 1), tid=REN_TID),
            ev(2.1, ktrace.FLIP, (0x10000000,), tid=REN_TID),
            ev(16.7, ktrace.LATCH, (0x10000000, 1), tid=WAKER_TID),
            ev(16.8, ktrace.FRAME_TICKET, (100, 100, 100, 0), tid=WAKER_TID),
            # Frame 2: UIKit 1.5ms, Commit 0.5ms, Render 9.5ms CPU, GPU 8.0ms -> misses 33.3ms vsync, latches at 50.0ms
            ev(17.0, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=0, cpu=0),
            ev(17.0, timeline.UIKIT_UPDATE | ktrace.FUNC_START, (0xAAA, 0xBBB, 0xCCC), tid=APP_TID),
            ev(18.0, timeline.CA_COMMIT | ktrace.FUNC_START, (0, 0x42, 0xAAA), tid=APP_TID),
            ev(18.5, timeline.CA_COMMIT | ktrace.FUNC_END, (), tid=APP_TID),
            ev(18.6, timeline.UIKIT_UPDATE | ktrace.FUNC_END, (), tid=APP_TID),
            ev(18.6, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=APP_TID, cpu=0),
            ev(19.0, ktrace.MACH_SCHED, (0, REN_TID, 0, 55), tid=0, cpu=1),
            ev(19.0, timeline.CA_RENDER | ktrace.FUNC_START, (), tid=REN_TID, cpu=1),
            ev(21.0, ktrace.PERF_TI_INSCYC, (1_000_000, 2_000_000), tid=REN_TID, cpu=1),
            ev(25.0, ktrace.PERF_TI_INSCYC, (3_000_000, 8_000_000), tid=REN_TID, cpu=1),
            ev(25.0, ktrace.PERF_CS_UHDR, (0, 2), tid=REN_TID, cpu=1),
            ev(25.0, ktrace.PERF_CS_UDATA, (0x1000, 0x2000, 0, 0), tid=REN_TID, cpu=1),
            ev(28.0, timeline.CA_RENDER_SWAP, (101,), tid=REN_TID, cpu=1),
            ev(28.1, ktrace.SUBMIT, (CH, 10, 1), tid=REN_TID, cpu=1),
            ev(28.2, ktrace.SWAP, (101, 101, 0, 2), tid=REN_TID, cpu=1),
            ev(28.3, ktrace.PRESENT, (5, 101, 101, 1), tid=REN_TID, cpu=1),
            ev(28.5, timeline.CA_RENDER | ktrace.FUNC_END, (), tid=REN_TID, cpu=1),
            ev(28.5, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=REN_TID, cpu=1),
            ev(36.3, ktrace.GPU_JOB, (job_a, ptimer(28.3), ptimer(36.3)), tid=WAKER_TID),
            ev(36.4, ktrace.PRESENT_DONE, (5, 0), tid=WAKER_TID),
            ev(36.5, ktrace.FLIP, (0x10400000,), tid=WAKER_TID),
            ev(50.0, ktrace.LATCH, (0x10400000, 1), tid=WAKER_TID),
            ev(50.1, ktrace.FRAME_TICKET, (101, 101, 101, 5), tid=WAKER_TID),
            ev(50.2, timeline.CA_FRAME_INFO, (101, 0xAAA, tick(50.0), tick(31.2)), tid=REN_TID),
        ]
        events.sort(key=lambda e: e.ts)
        ring = ktrace.Ring(0, events)
        names = make_names()
        hs = hitches.analyze_ring(ring, names, {'cpu_khz': '1785000', 'gpu_khz': '921600'})
        self.assertEqual(len(hs), 1)
        h = hs[0]
        self.assertEqual(h.cause, 'compositor+gpu')
        self.assertEqual(h.swap_id, 101)
        self.assertEqual(h.missed_vsyncs, 1)
        self.assertAlmostEqual(h.gpu_ms, 8.0, delta=0.2)
        self.assertAlmostEqual(h.render_ms, 9.5, delta=0.2)
        ren_bd = next(tb for tb in h.threads if tb.role == 'compositor')
        self.assertAlmostEqual(ren_bd.cpi, 3.0, delta=0.1)
        text = hitches.format_hitches('test.rec', hs, names)
        self.assertIn('HITCH #1 [compositor+gpu]', text)
        self.assertIn('CPI 3.00', text)
        payload = json.loads(json.dumps(hitches.to_json_dict('test.rec', hs, names)))
        self.assertEqual(payload['total_hitches'], 1)

    def test_idle_low_cadence_frames_are_filtered_by_default(self):
        events = [
            ev(0.0, ktrace.SWAP, (1, 1, 0, 1), tid=REN_TID),
            ev(0.1, ktrace.FLIP, (0x1000,), tid=REN_TID),
            ev(10.0, ktrace.LATCH, (0x1000, 1), tid=WAKER_TID),
            ev(10.1, ktrace.FRAME_TICKET, (1, 1, 1, 0), tid=WAKER_TID),
            # App sleeps idle in mach_msg2 for 45ms, then tiny 0.5ms UIKit update
            ev(10.2, ktrace.MACH_MSG2 | ktrace.FUNC_START, (), tid=APP_TID),
            ev(10.2, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=APP_TID),
            ev(55.0, ktrace.MACH_MAKE_RUNNABLE, (APP_TID,), tid=WAKER_TID),
            ev(55.1, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=0),
            ev(55.1, ktrace.MACH_MSG2 | ktrace.FUNC_END, (), tid=APP_TID),
            ev(55.2, timeline.UIKIT_UPDATE | ktrace.FUNC_START, (0x1, 0x2, 0x3), tid=APP_TID),
            ev(55.6, timeline.UIKIT_UPDATE | ktrace.FUNC_END, (), tid=APP_TID),
            ev(55.6, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=APP_TID),
            ev(56.0, ktrace.SWAP, (2, 2, 0, 2), tid=REN_TID),
            ev(56.1, ktrace.FLIP, (0x2000,), tid=REN_TID),
            ev(60.0, ktrace.LATCH, (0x2000, 1), tid=WAKER_TID),
            ev(60.1, ktrace.FRAME_TICKET, (2, 2, 2, 0), tid=WAKER_TID),
            ev(60.2, timeline.CA_FRAME_INFO, (2, 0x1, tick(60.0), tick(57.9)), tid=REN_TID),
        ]
        events.sort(key=lambda e: e.ts)
        ring = ktrace.Ring(0, events)
        names = make_names()
        self.assertEqual(hitches.analyze_ring(ring, names, {}), [])
        with_low = hitches.analyze_ring(ring, names, {}, options=hitches.AnalyzeOptions(include_low_cadence=True))
        self.assertEqual(len(with_low), 1)
        self.assertEqual(with_low[0].cause, 'low-cadence')

    def test_app_pagein_stall_attributed_with_disk_read_and_waker(self):
        dk_read_start = ktrace.code(3, 2, ktrace.DKIO_READ | ktrace.DKIO_PAGING)
        dk_read_done = ktrace.code(3, 2, ktrace.DKIO_READ | ktrace.DKIO_PAGING | ktrace.DKIO_DONE)
        events = [
            ev(0.0, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=0),
            ev(1.0, timeline.UIKIT_UPDATE | ktrace.FUNC_START, (0x10, 0x20, 0x30), tid=APP_TID),
            ev(2.0, ktrace.VM_FAULT | ktrace.FUNC_START, (), tid=APP_TID),
            ev(2.1, dk_read_start, (0xBEEF, 0, 0, 65536), tid=APP_TID),
            ev(2.2, ktrace.MACH_SCHED, (0, OTHER_TID, 0, 20), tid=APP_TID),
            ev(20.0, dk_read_done, (0xBEEF, 0x999), tid=WAKER_TID),
            ev(20.1, ktrace.MACH_MAKE_RUNNABLE, (APP_TID,), tid=WAKER_TID),
            ev(20.2, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=OTHER_TID),
            ev(20.3, ktrace.VM_FAULT | ktrace.FUNC_END, (0, 0, 0, 2), tid=APP_TID),
            ev(22.0, timeline.UIKIT_UPDATE | ktrace.FUNC_END, (), tid=APP_TID),
            ev(22.1, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=APP_TID),
        ]
        events.sort(key=lambda e: e.ts)
        ring = ktrace.Ring(0, events)
        names = make_names()
        hs = hitches.analyze_ring(ring, names, {})
        self.assertEqual(len(hs), 1)
        self.assertEqual(hs[0].kind, 'stall')
        self.assertEqual(hs[0].cause, 'app-pagein-io')
        text = hitches.format_hitches('stall.rec', hs, names)
        self.assertIn('vm-fault:page-in', text)
        self.assertIn('64 KiB', text)
        self.assertIn('AppleCLCD', text)
        self.assertIn('amsengagementd', text)


if __name__ == '__main__':
    unittest.main()
