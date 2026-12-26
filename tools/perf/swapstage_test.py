"""The swap submit's stages: ours, the family's, and the trap around them."""

import unittest

from tools.perf import compositor, ktrace, swapstage
from tools.perf.compositor_test import parsed
from tools.perf.dumps_test import event, tick

RENDER = 100
THREADS = {RENDER: (69, 'backboardd', compositor.RENDER)}


def stage(ms: float, which: int, func: int) -> bytes:
    return event(ms, swapstage.STAGE | func, (which,), RENDER)


def swap(at: float) -> list[bytes]:
    """Return one submit: trap 180 us, submit 160, validate 20, kick 70 with a 40 us offer (15 us flip) and a nested
    kick."""
    start, end = ktrace.FUNC_START, ktrace.FUNC_END
    return [
        event(at, ktrace.MACH_MSG2 | start, (0, 0, swapstage.SWAP_MESSAGE << 32), RENDER),
        stage(at + 0.010, swapstage.SUBMIT, start),
        stage(at + 0.020, swapstage.VALIDATE, start),
        stage(at + 0.040, swapstage.VALIDATE, end),
        stage(at + 0.080, swapstage.KICK, start),
        stage(at + 0.090, swapstage.KICK, start),
        stage(at + 0.095, swapstage.KICK, end),
        stage(at + 0.100, swapstage.OFFER, start),
        stage(at + 0.120, swapstage.FLIP, start),
        stage(at + 0.135, swapstage.FLIP, end),
        stage(at + 0.140, swapstage.OFFER, end),
        stage(at + 0.150, swapstage.KICK, end),
        stage(at + 0.170, swapstage.SUBMIT, end),
        event(at + 0.180, ktrace.MACH_MSG2 | end, (0,), RENDER),
    ]


class SwapStageTest(unittest.TestCase):
    def test_a_submit_splits_into_ours_the_family_and_the_trap(self):
        ring = parsed([raw for n in range(4) for raw in swap(n * 16.667)])
        text = '\n'.join(swapstage.lines(ring, THREADS, tick(0), tick(100)))
        self.assertIn('4 on the render thread, p50 160 us', text)
        self.assertIn('validateSwap p50 20 us, kick p50 70 us, the family p50 70 us', text)
        self.assertIn('in the kick, offerDirect p50 40 us, of which the completion flip p50 15 us', text)
        self.assertIn('the Mach trap around it p50 180 us, of which IPC and the user client p50 20 us', text)

    def test_a_kernel_without_the_stages_says_nothing(self):
        ring = parsed([event(1, ktrace.MACH_MSG2 | ktrace.FUNC_START, (0, 0, swapstage.SWAP_MESSAGE << 32), RENDER)])
        self.assertEqual(swapstage.lines(ring, THREADS, tick(0), tick(10)), [])


if __name__ == '__main__':
    unittest.main()
