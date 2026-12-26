import AVFoundation
import Foundation
import HWTestCore
import HWTestKit
import HWTestShared
import UIKit

/// TegraVIC's gate (drivers/TegraVIC/SwitchVICGateABI.h, debug kernels), little-endian: ARM queues a VIC copy of one of
/// the app's IOSurfaces into another behind a syncpoint the test holds, RELEASE lets it run, QUERY reports.
enum VICGate {
    static let magic: UInt32 = 0x5647_4154
    static let arm: UInt32 = 1
    static let release: UInt32 = 2
    static let query: UInt32 = 3
    static let held: UInt32 = 1
    static let done: UInt32 = 3
    static let replyBytes = 24

    struct Reply {
        var state: UInt32 = 0
        var error: Int32 = 0
        var status: Int32 = 0
    }

    static func call(
        _ session: VICKernelTest.Session, _ op: UInt32, source: UInt32 = 0, destination: UInt32 = 0
    )
        -> Result<Reply, TestFailure>
    {
        let request = [magic, op, source, destination].flatMap { word in
            (0 ..< 4).map { UInt8(truncatingIfNeeded: word >> (8 * $0)) }
        }
        return session.call(request, replyBytes: replyBytes).flatMap { bytes in
            let word = { (at: Int) in (0 ..< 4).reduce(UInt32(0)) { $0 | UInt32(bytes[at + $1]) << (8 * $1) } }
            guard word(0) == magic else { return .failure(TestFailure("malformed gate reply")) }
            return .success(
                Reply(state: word(4), error: Int32(bitPattern: word(8)), status: Int32(bitPattern: word(12)))
            )
        }
    }
}

/// A video set that waits for its producer at its swap, written by that producer's completion
/// (drivers/NativeMobileDisplay/SwitchMediaCompletionFlipDisplay.h). Nothing iOS presents waits so: the decoder emits a
/// picture once NVDEC is done and Core Animation's VIC turns finish before it presents them (display.media_completion_flip
/// skips with d_armed 0). The test makes one with TegraVIC's gate: `gated` then `shown` go on window B, so both are
/// mapped. Each round queues a VIC copy of `source` behind the gate into whichever of the two is not on screen, presents
/// it, and releases the gate once the display has armed that set (kern.switch_media_flips_armed) or a second has passed.
/// A set the display declines (one of the media flip's preconditions not met at that swap) is d_declined; rounds go on,
/// at most Self.rounds, until one is armed and written. The copy's completion has to write the set and windows B and C
/// latch it as written (d_completion, refused 0).
struct MediaCompletionFlipGatedTest: HWTest {
    let id = "display.media_completion_flip_gated"
    let name = "A video set waiting for its VIC copy is written by the copy's completion"
    let subsystem = Subsystem.display
    static let rounds = 4
    static let gated = 0, shown = 1, source = 2
    static let luma: [Int32] = [160, 64, 235]

    struct Round {
        var armError: Int32 = -1
        var releaseError: Int32 = -1
        var copy = VICGate.Reply()
        var armWaitMs = -1.0
        var completed: Bool { armError == 0 && releaseError == 0 && copy.state == VICGate.done && copy.status == 0 }
    }

    func run(_ context: TestContext) async throws -> Outcome {
        let (first, unread) = MediaCompletionFlipTest.totals()
        guard !first.isEmpty else {
            return KernelSysctl.skipOutcome("kern.switch_media_flips_*", unread, flag: "--//bazel:stats_frame")
        }
        let session: VICKernelTest.Session
        switch VICKernelTest.Session.open() {
        case .failure(let failure): return .skip("no TegraVIC kernel-test connection: \(failure)")
        case .success(let opened): session = opened
        }
        defer { session.close() }
        let run = await context.onStage(fullScreen: true) { stage -> YCbCrSampleRun in
            let run = YCbCrSampleRun(lumas: Self.luma, alignment: 256)
            run.layer.frame = stage.bounds
            stage.layer.addSublayer(run.layer)
            return run
        }
        let ids = await MainActor.run { run.surfaceIDs }
        guard ids.count == 3 else { return .fail("three IOSurface buffers (\(ids.count) made)") }
        var frame = 0
        for index in [Self.gated, Self.shown] {
            for _ in 0 ..< 10 {
                let at = frame
                await MainActor.run { run.enqueue(index, frame: at) }
                frame += 1
                try await Task.sleep(nanoseconds: 33_000_000)
            }
        }
        try await Task.sleep(nanoseconds: 300_000_000)

        let before = MediaCompletionFlipTest.totals().values
        var onScreen = Self.shown
        var rounds: [Round] = []
        for _ in 0 ..< Self.rounds {
            let target = onScreen == Self.shown ? Self.gated : Self.shown
            let round = try await gatedRound(
                session, run, source: ids[Self.source], target: target, ids: ids, frame
            )
            rounds.append(round)
            frame += 1
            onScreen = target
            let now = MediaCompletionFlipTest.totals().values
            let armed = (now["armed"] ?? 0) - (before["armed"] ?? 0)
            let written = (now["completion"] ?? 0) - (before["completion"] ?? 0)
            if round.armError != 0 || (armed > 0 && written > 0) { break }
            try await Task.sleep(nanoseconds: 300_000_000)
        }
        let after = MediaCompletionFlipTest.totals().values
        let delta = { (name: String) in (after[name] ?? 0) - (before[name] ?? 0) }

        var metrics = Metrics()
        for name in MediaCompletionFlipTest.counters { metrics.set("d_" + name, delta(name)) }
        metrics.set("refused", after["refused"] ?? 0)
        metrics.set("rounds", rounds.count)
        if let last = rounds.last {
            metrics.set("arm_error", Int(last.armError))
            metrics.set("release_error", Int(last.releaseError))
            metrics.set("copy_state", Int(last.copy.state))
            metrics.set("copy_status", Int(last.copy.status))
            metrics.set("arm_wait_ms", last.armWaitMs, digits: 1)
        }
        return .judged(
            [
                (
                    "every gated copy was held, released and completed (arm_error, release_error, copy_status 0)",
                    !rounds.isEmpty && rounds.allSatisfy(\.completed)
                ),
                ("the sets waited for VIC at their swaps (d_fenced > 0)", delta("fenced") > 0),
                ("the display armed one for its producer's completion (d_armed > 0)", delta("armed") > 0),
                ("the copy's completion wrote it (d_completion > 0)", delta("completion") > 0),
                ("windows B and C latched it as written (d_refused 0)", delta("refused") == 0),
            ], metrics
        )
    }

    func gatedRound(
        _ session: VICKernelTest.Session, _ run: YCbCrSampleRun, source: UInt32, target: Int, ids: [UInt32],
        _ frame: Int
    ) async throws -> Round {
        var round = Round()
        let before = MediaCompletionFlipTest.totals().values["armed"] ?? 0
        guard case .success(let held) = VICGate.call(session, VICGate.arm, source: source, destination: ids[target])
        else { return round }
        round.armError = held.state == VICGate.held ? held.error : max(held.error, 1)
        guard round.armError == 0 else { return round }
        let presented = DispatchTime.now()
        await MainActor.run { run.enqueue(target, frame: frame) }
        for _ in 0 ..< 100 {
            try await Task.sleep(nanoseconds: 10_000_000)
            if (MediaCompletionFlipTest.totals().values["armed"] ?? 0) > before {
                round.armWaitMs = Double(DispatchTime.now().uptimeNanoseconds - presented.uptimeNanoseconds) / 1e6
                break
            }
        }
        if case .success(let released) = VICGate.call(session, VICGate.release) { round.releaseError = released.error }
        for _ in 0 ..< 100 {
            guard case .success(let reply) = VICGate.call(session, VICGate.query) else { break }
            round.copy = reply
            if reply.state == VICGate.done { break }
            try await Task.sleep(nanoseconds: 10_000_000)
        }
        try await Task.sleep(nanoseconds: 200_000_000)
        return round
    }
}
