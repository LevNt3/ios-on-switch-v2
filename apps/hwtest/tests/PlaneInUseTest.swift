import HWTestCore
import HWTestKit
import HWTestShared
import UIKit

/// A decoder's pool reuses a pixel buffer once IOSurfaceIsInUse says nothing holds its surface. Three 1280x720 '420v'
/// IOSurface buffers go round an AVSampleBufferDisplayLayer at 30 Hz for two seconds, the way a decoder pool feeds a
/// video layer, while Core Animation detaches the layer onto window B. The buffer shown last has to read in use while
/// it is on screen (shown_in_use), or a pool could rewrite it while window B scans it; window B has to have flipped
/// (kern.switch_planes_*, debug kernels), or the check covers the GPU composite rather than the plane.
struct PlaneInUseTest: HWTest {
    let id = "display.plane_in_use"
    let name = "A surface on window B reads in use while the display scans it"
    let subsystem = Subsystem.compositor

    func run(_ context: TestContext) async throws -> Outcome {
        let (before, unread) = PlanesTest.totals()
        guard !before.isEmpty else {
            return KernelSysctl.skipOutcome("kern.switch_planes_*", unread, flag: "--//bazel:stats_frame")
        }
        let run = await context.onStage(fullScreen: true) { stage -> YCbCrSampleRun in
            let run = YCbCrSampleRun(lumas: [64, 112, 160])
            run.layer.frame = stage.bounds
            stage.layer.addSublayer(run.layer)
            return run
        }
        let frames = 60
        for frame in 0 ..< frames {
            await MainActor.run { run.enqueue(frame % max(1, run.buffers.count), frame: frame) }
            try await Task.sleep(nanoseconds: 33_000_000)
        }
        try await Task.sleep(nanoseconds: 300_000_000)
        let shown = (frames - 1) % 3
        let (count, shownInUse, othersInUse) = await MainActor.run {
            (run.buffers.count, run.inUse(shown), (0 ..< 3).filter { $0 != shown && run.inUse($0) }.count)
        }
        let after = PlanesTest.totals().values
        let delta = { (name: String) in (after[name] ?? 0) - (before[name] ?? 0) }

        var metrics = Metrics()
        metrics.set("buffers", count)
        metrics.set("shown_in_use", shownInUse ? 1 : 0)
        metrics.set("others_in_use", othersInUse)
        for name in PlanesTest.counters { metrics.set("d_" + name, delta(name)) }
        return .judged(
            [
                ("three IOSurface buffers", count == 3),
                ("window B flipped (d_flips > 0)", delta("flips") > 0),
                ("the buffer on screen reads in use (shown_in_use 1)", shownInUse),
            ], metrics
        )
    }
}
