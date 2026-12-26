"""Unit tests for Perfetto / Chrome Trace Event exporter (trace.py)."""

import gzip
import json
import tempfile
import unittest
from pathlib import Path

from tools.perf import dumps, ktrace, timeline, trace
from tools.perf.compositor import RENDER
from tools.perf.source import TICK_HZ

APP_TID = 500
REN_TID = 1400
WAKER_TID = 200
CH = 3


def tick(ms: float) -> int:
    return 10_000_000_000 + int(ms * TICK_HZ / 1000)


def ev(ms: float, debugid: int, args: tuple = (), tid: int = APP_TID, cpu: int = 0) -> ktrace.Event:
    return ktrace.Event(tick(ms), (*args, 0, 0, 0, 0)[:4], tid, debugid, cpu)


def ptimer(ms: float) -> int:
    return int(tick(ms) * 1e9 / TICK_HZ * ktrace.PTIMER_PER_NS)


class TraceExportTest(unittest.TestCase):
    def test_build_trace_emits_all_core_tracks_and_flows(self):
        job = 10 << 32 | 1 << 16 | CH
        events = [
            ev(0.0, ktrace.CLOCK, (0, 1785000, 1020000), tid=WAKER_TID),
            ev(0.0, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=0, cpu=0),
            ev(1.0, timeline.UIKIT_UPDATE | ktrace.FUNC_START, (0x1, 0x2, 0x3), tid=APP_TID, cpu=0),
            ev(2.0, ktrace.VM_FAULT | ktrace.FUNC_START, (), tid=APP_TID, cpu=0),
            ev(2.1, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=APP_TID, cpu=0),
            ev(5.0, ktrace.MACH_MAKE_RUNNABLE, (APP_TID,), tid=WAKER_TID, cpu=1),
            ev(5.1, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=0, cpu=0),
            ev(5.2, ktrace.VM_FAULT | ktrace.FUNC_END, (0, 0, 0, 2), tid=APP_TID, cpu=0),
            ev(6.0, ktrace.PERF_TI_INSCYC, (1000, 2000), tid=APP_TID, cpu=0),
            ev(7.0, ktrace.PERF_TI_INSCYC, (2000, 5000), tid=APP_TID, cpu=0),
            ev(7.0, ktrace.PERF_CS_UHDR, (0, 1), tid=APP_TID, cpu=0),
            ev(7.0, ktrace.PERF_CS_UDATA, (0x1000, 0, 0, 0), tid=APP_TID, cpu=0),
            ev(8.0, timeline.UIKIT_UPDATE | ktrace.FUNC_END, (), tid=APP_TID, cpu=0),
            ev(9.0, timeline.CA_RENDER | ktrace.FUNC_START, (), tid=REN_TID, cpu=1),
            ev(10.0, ktrace.SUBMIT, (CH, 10, 1), tid=REN_TID, cpu=1),
            ev(10.5, ktrace.SWAP, (50, 50, 0, 1), tid=REN_TID, cpu=1),
            ev(11.0, timeline.CA_RENDER | ktrace.FUNC_END, (), tid=REN_TID, cpu=1),
            ev(13.0, ktrace.GPU_JOB, (job, ptimer(10.2), ptimer(12.8)), tid=WAKER_TID, cpu=1),
            ev(13.1, ktrace.FLIP, (0x1000,), tid=WAKER_TID, cpu=1),
            ev(16.7, ktrace.LATCH, (0x1000, 1), tid=WAKER_TID, cpu=1),
            ev(16.8, ktrace.FRAME_TICKET, (50, 50, 50, 0), tid=WAKER_TID, cpu=1),
            ev(17.0, ktrace.SD_SERVED, (0x100, 16, 0, 400), tid=WAKER_TID, cpu=1),
        ]
        events.sort(key=lambda e: e.ts)
        names = dumps.Names()
        names.thread[APP_TID] = (30, 'SpringBoard', '')
        names.thread[REN_TID] = (69, 'backboardd', RENDER)
        names.thread[WAKER_TID] = (0, 'kernel_task', 'AppleCLCD')
        payload = trace.build_trace(ktrace.Ring(0, events), names, {'reason': 'mark', 'at': str(tick(16.8))})
        evs = payload['traceEvents']
        cats = {e.get('cat') for e in evs if 'cat' in e}
        self.assertTrue({'sched', 'display', 'gpu', 'uikit', 'ca', 'vm', 'sd', 'kperf-u', 'wake', 'trigger'} <= cats)
        flows_s = [e for e in evs if e.get('ph') == 's']
        flows_f = [e for e in evs if e.get('ph') == 'f']
        self.assertEqual(len(flows_s), len(flows_f))
        self.assertGreaterEqual(len(flows_s), 1)
        sample_ev = next(e for e in evs if e.get('cat') == 'kperf-u')
        self.assertAlmostEqual(sample_ev['args']['cpi'], 3.0, delta=0.05)

    def test_window_filtering_limits_trace_span(self):
        events = [
            ev(0.0, ktrace.MACH_SCHED, (0, APP_TID, 0, 47), tid=0, cpu=0),
            ev(50.0, ktrace.MACH_SCHED, (0, REN_TID, 0, 55), tid=APP_TID, cpu=0),
            ev(100.0, ktrace.MACH_SCHED, (0, 0, 0, 0), tid=REN_TID, cpu=0),
        ]
        names = dumps.Names()
        names.thread[APP_TID] = (30, 'SpringBoard', '')
        names.thread[REN_TID] = (69, 'backboardd', RENDER)
        payload = trace.build_trace(
            ktrace.Ring(0, events),
            names,
            {'at': str(tick(100.0))},
            options=trace.TraceOptions(before_ms=30.0, after_ms=0.0),
        )
        sched = [e for e in payload['traceEvents'] if e.get('cat') == 'sched']
        self.assertEqual(len(sched), 1)
        self.assertAlmostEqual(sched[0]['dur'], 30_000.0, delta=10.0)

    def test_gzip_export_round_trip(self):
        ring_bytes = ktrace.HEADER.pack(ktrace.RAW_VERSION1, 0, 0, 0).ljust(ktrace.PAGE, b'\0') + ktrace.EVENT.pack(
            tick(1.0), 0, APP_TID, 0, 47, 0, ktrace.MACH_SCHED, 0, 0
        )
        with tempfile.TemporaryDirectory() as td:
            kpath = Path(td) / 'test.ktrace'
            kpath.write_bytes(ring_bytes)
            out_gz = Path(td) / 'out.trace.json.gz'
            nev, nbytes = trace.export_dump(str(kpath), out_gz, None, None)
            self.assertGreater(nev, 0)
            self.assertGreater(nbytes, 0)
            with gzip.open(out_gz, 'rt') as gz:
                decoded = json.loads(gz.read())
            self.assertEqual(len(decoded['traceEvents']), nev)


if __name__ == '__main__':
    unittest.main()
