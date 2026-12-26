// SPDX-License-Identifier: BSD-2-Clause-Patent
// A set of two overlays the display's memory admission refuses, with no latch coming to restage it: drop the heavier
// overlay by scanout demand first, then try the other if admission still refuses (e.g. a rotated window's buffering
// limit), and only drop both when neither fits alone.
void planeDropUntilAdmitted(PlaneSet &p)
{
    if (p.window[0].on && p.window[1].on) {
        const unsigned heavier =
            planeDemand(p.window[1].image).bytesPerSecond > planeDemand(p.window[0].image).bytesPerSecond ? 1 : 0;
        const unsigned order[2] = {heavier, heavier ^ 1u};
        for (unsigned i = 0; i < 2; ++i) {
            const unsigned drop = order[i];
            PlaneSet one = p;
            one.window[drop] = {};
            if (planeReserveBandwidth(one)) {
                planeDropOverlays(p, 1u << drop);
                return;
            }
        }
    }
    planeDropOverlays(p, 3);
}
