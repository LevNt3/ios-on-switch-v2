import AVFoundation
import HWTestCore
import HWTestKit
import HWTestShared
import HWTestVideo
import UIKit

/// A video frame on windows B and C is written by its producers' own completion (host1x's syncpoint interrupt for the
/// VIC or NVDEC job that wrote it), with no hop to the display's work loop, which takes the set into its latch
/// afterwards (drivers/NativeMobileDisplay/SwitchMediaCompletionFlipDisplay.h). Plays the 1080p H.264 clip in a
/// visible AVPlayerLayer, as playback.h264_1080p does, and reads the kernel's counters around it
/// (kern.switch_media_flips_*, debug kernels): completions must have written the sets armed for them, each ahead of
/// the work loop, and none may have failed to latch as written (refused is the boot's total; a refusing unit holds
/// these flips off for a run of sets at each one, with one SwitchDisplay line). A set whose producers finished before
/// its swap goes out at once from the kick and is never armed (d_done_at_swap); one that waited for VIC or NVDEC is
/// d_fenced, and of those d_declined were not armed. With none armed the test is skipped and says which counter shows
/// why (MediaFlipSkip); with no set on windows B and C at all it fails. filter_share
/// is the part host1x's syncpoint filter wrote earlier still. The display is held on the copy route (CopyRouteHold), so the
/// turned clip is a set on windows B and C and not window A's column scan.
struct MediaCompletionFlipTest: HWTest {
    let id = "display.media_completion_flip"
    let name = "Video sets on windows B and C written by their producers' completions"
    let subsystem = Subsystem.display

    static let counters = [
        "completion", "withdrawn", "refused", "lead_us", "armed", "filter", "filter_declined", "done_at_swap", "fenced",
        "declined",
    ]

    func run(_ context: TestContext) async throws -> Outcome {
        let (before, unread) = Self.totals()
        guard !before.isEmpty else {
            return KernelSysctl.skipOutcome("kern.switch_media_flips_*", unread, flag: "--//bazel:stats_frame")
        }
        guard let clip = Clip.all.first(where: { $0.codec == .h264 && $0.height == 1080 }) else {
            return .skip("no 1080p H.264 clip", Metrics())
        }
        let (finished, item) = try await CopyRouteHold.during {
            try await PlayerView.playToEnd(
                context,
                clip: clip,
                timeoutSeconds: Double(clip.frames) / Double(clip.fps) + 15
            )
        }
        let after = Self.totals().values
        let delta = { (name: String) in (after[name] ?? 0) - (before[name] ?? 0) }
        let dropped = (item.accessLog()?.events ?? []).reduce(0) { $0 + max(0, $1.numberOfDroppedVideoFrames) }
        let completion = delta("completion")
        let armed = delta("armed")
        let refused = after["refused"] ?? 0

        var metrics = Metrics()
        for name in Self.counters { metrics.set("d_" + name, delta(name)) }
        metrics.set("refused", refused)
        metrics.set("expected", clip.frames)
        metrics.set("completion_share", Double(completion) / Double(max(1, armed)), digits: 3)
        metrics.set("lead_mean_us", completion > 0 ? Double(delta("lead_us")) / Double(completion) : 0, digits: 1)
        metrics.set("filter_share", completion > 0 ? Double(delta("filter")) / Double(completion) : 0, digits: 3)
        metrics.set("dropped", dropped)
        switch MediaFlipSkip.judge(
            armed: armed, refused: refused, doneAtSwap: delta("done_at_swap"), fenced: delta("fenced"),
            declined: delta("declined")
        ) {
        case .judge: break
        case .skip(let why): return .skip(why, metrics)
        case .fail(let why): return .fail(why, metrics)
        }
        return .judged(
            [
                ("windows B and C latched every completion's set as written (refused = 0)", refused == 0),
                ("played to the end", finished),
                ("completions wrote video sets (d_completion > 0)", completion > 0),
                (
                    "every armed set was written by its completion or withdrawn (one may straddle the end)",
                    completion + delta("withdrawn") + 1 >= armed
                ),
                ("ahead of the display's work loop (d_lead_us > 0)", delta("lead_us") > 0),
                ("no frames dropped", dropped == 0),
            ], metrics
        )
    }

    static func totals() -> (values: [String: Int], unread: Int32) {
        KernelSysctl.totals(counters) { "kern.switch_media_flips_" + $0 }
    }
}
