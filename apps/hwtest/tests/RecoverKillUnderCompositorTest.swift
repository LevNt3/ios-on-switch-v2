import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal
import QuartzCore
import UIKit

/// gpu.recover.kill_one's kill again and again while the compositor presents every frame (a probe layer a bench raw
/// device fills, RecoverCompositorProbe) and another bench raw device keeps the copy engine busy (RecoverBystander on
/// the copy engine), so kills land with its copies in flight. Each GR error resets GR, and with the compositor drawing
/// every frame the PBDMA is often on its channel when that reset comes: a reset that leaves the compositor's context
/// load stuck shows as a frame waiting a context-switch timeout tick or more. Each kill fails only its own command
/// buffer (error:none; the process's only failures, failed_cbs=), the raw channel comes back once each time, the
/// copy-engine bystander sees no error or kill, and no frame waits past the bound. kill_ms_max= the longest of the
/// rounds from the fill's end to the poisoned command buffer's failed end (gpu.recover.kill_one's kill_ms).
struct RecoverKillUnderCompositorTest: HWTest {
    let id = "gpu.recover.kill_under_compositor"
    let name = "Channel kills while the compositor presents every frame: each fails only itself, no frame waits"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 90 }

    static let rounds = 16
    static let gapBoundMs = 100.0

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        try RecoverKillOneTest.settle(gpu)
        let start = GM20BFacade.counters(of: gpu.device)
        guard start["reopen_us"] != nil else { return .skip(GM20BFacade.missing("reopen_us", on: gpu.device)) }
        let probeBench: BenchRunner
        let copier: RecoverBystander
        do {
            probeBench = try BenchRunner.open()
            copier = try RecoverBystander(try BenchRunner.open(), on: .copy)
        } catch {
            return .fail("a bench raw device did not open: \(error)")
        }
        let compositor = try await RecoverCompositorProbe.stageAndWarmUp(
            context, device: gpu.device, bench: probeBench, bystanders: [copier]
        )

        let kill = RecoverKillOneTest()
        let ring = try gpu.buffer(2 * Self.rounds * RecoverKillOneTest.slice)
        let scratch = try gpu.texture(.bgra8Unorm, 16, 16, usage: [.shaderRead])
        let ends = CompletionTimes()
        var fills: [MTLCommandBuffer] = []
        var poisoned: [MTLCommandBuffer] = []
        var refusal: String?
        var allEnded = true
        for round in 0 ..< Self.rounds {
            fills.append(try kill.fill(gpu, ring, slot: 2 * round, ends))
            let (bad, refused) = try kill.poison(gpu, ring, slot: 2 * round + 1, scratch, ends)
            refusal = refusal ?? refused
            poisoned.append(bad)
            allEnded = await ends.wait(fills + poisoned, seconds: 10) && allEnded
            // a different point of the compositor's frame for each kill
            try await Task.sleep(nanoseconds: UInt64.random(in: 3_000_000 ... 29_000_000))
        }
        let last = try kill.fill(gpu, ring, slot: 2 * Self.rounds - 1, ends)
        allEnded = await ends.wait([last], seconds: 10) && allEnded
        try await Task.sleep(nanoseconds: 300_000_000)
        let copierStopped = copier.stop(seconds: 5)
        let probeReport = await RecoverCompositorProbe.stopAndClear(compositor, context)
        let end = GM20BFacade.counters(of: gpu.device)

        let bytes = UnsafeRawBufferPointer(start: ring.contents(), count: ring.length)
        let slice = RecoverKillOneTest.slice
        let kept = (0 ..< Self.rounds).filter { round in
            bytes[(2 * round * slice) ..< ((2 * round + 1) * slice)].allSatisfy { $0 == UInt8(2 * round + 1) }
        }.count
        let fillsOK = (fills + [last]).filter { $0.status == .completed && $0.error == nil }.count
        let killed = poisoned.filter { $0.status == .error && GM20BFacade.path(of: $0) == "error:none" }.count
        let delta = { (key: String) in (end[key] ?? 0) - (start[key] ?? 0) }
        let killMs = zip(fills, poisoned).map { ends.millisecondsBetween($0, $1) }.max() ?? 0

        var metrics = Metrics()
        metrics.set("rounds", Self.rounds)
        metrics.set("killed", killed)
        metrics.set("fills_ok", "\(fillsOK)/\(Self.rounds + 1)")
        metrics.set("fill_bytes", kept)
        metrics.set("reopens", delta("reopens"))
        var own = PathTally()
        for buffer in fills + poisoned + [last] { own.add(GM20BFacade.path(of: buffer)) }
        let failed = FailedCounts.judged(
            before: start, after: end, expecting: ["none": Self.rounds], own: own, &metrics
        )
        metrics.set("kill_ms_max", killMs, digits: 1)
        probeReport.recordMetrics(&metrics, gapBoundMs: Self.gapBoundMs, includeFirstError: true)
        copier.recordMetrics(&metrics, prefix: "ce_bystander_")
        if let refusal { return .fail("the illegal method was refused: \(refusal)", metrics) }
        return .judged(
            [
                ("every command buffer ended (none hung)", allEnded),
                ("every poisoned command buffer failed, error:none", killed == Self.rounds), failed,
                ("every fill completed with its bytes", fillsOK == Self.rounds + 1 && kept == Self.rounds),
                (
                    "each kill made one reopen of this channel (\(delta("reopens")))",
                    delta("reopens") == Self.rounds
                ),
                copier.errorCheck(stopped: copierStopped),
                probeReport.presentCheck(gapBoundMs: Self.gapBoundMs),
                probeReport.fillCheck,
            ], metrics
        )
    }
}
