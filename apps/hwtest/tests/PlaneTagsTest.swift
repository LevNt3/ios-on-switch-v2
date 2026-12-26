import Foundation
import HWTestCore
import HWTestKit
import HWTestShared
import HWTestVideo

/// Detached video on the display's window B with the colour tags IOSurface's bulk attachments carry: the H.264 1080p
/// clip (BT.709 matrix, Left or no siting: window B's own CSC) and the MPEG-1 720p clip (the decoder tags Center
/// siting: TegraVIC converts each new frame to BGRA), each played to its end in an AVPlayerLayer full screen, with the
/// kernel's plane counters (kern.switch_planes_*, debug kernels) read around it. A detached layer that goes unshown
/// (plane_tags_<clip>_dropped above 0) is a tag the display or TegraVIC refuses; window B must flip for the 709 clip
/// (plane_tags_h264_flips). Which CSC window B programs is not readable from the app.
struct PlaneTagsTest: HWTest {
    let id = "display.plane_tags"
    let name = "Tagged 709 and Center-sited video detach onto window B with no plane dropped"
    let subsystem = Subsystem.compositor
    var timeout: TimeInterval { 90 }

    static let clips: [(key: String, codec: VideoCodec, height: Int)] = [("h264", .h264, 1080), ("mpeg1", .mpeg1, 720)]

    func run(_ context: TestContext) async throws -> Outcome {
        let (first, unread) = PlanesTest.totals()
        guard !first.isEmpty else {
            return KernelSysctl.skipOutcome("kern.switch_planes_*", unread, flag: "--//bazel:stats_frame")
        }
        var metrics = Metrics()
        var checks: [(String, Bool)] = []
        for arm in Self.clips {
            guard let clip = Clip.all.first(where: { $0.codec == arm.codec && $0.height == arm.height }) else {
                checks.append(("no \(arm.key) clip", false))
                continue
            }
            let before = PlanesTest.totals().values
            let (finished, _) = try await PlayerView.playToEnd(context, clip: clip, clearAfter: true)
            let after = PlanesTest.totals().values
            let delta = { (name: String) in (after[name] ?? 0) - (before[name] ?? 0) }
            for name in ["flips", "latched", "dropped"] { metrics.set("plane_tags_\(arm.key)_\(name)", delta(name)) }
            checks.append(("\(arm.key) played to the end", finished))
            let dropped = delta("dropped"), flips = delta("flips")
            checks.append(("\(arm.key): no detached layer went unshown (dropped \(dropped))", dropped == 0))
            if arm.codec == .h264 { checks.append(("h264: window B flipped (flips \(flips))", flips > 0)) }
        }
        return .judged(checks, metrics)
    }
}
