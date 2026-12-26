import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import UIKit

/// Hardware probe comparing MME macro scissor bands with class WAIT_FOR_IDLE (0x0110) and no host
/// semaphore (SWITCH_GM20B_MACRO_BAND_DRAW) against CPU-emitted scissor bands with per-band host
/// fences. Checks pixel identity against an unbanded reference, then runs back-to-back long draws
/// under a spinning layer in both modes and reports `preempt_max_us`, `preempt_mid_job`,
/// `preempt_unknown`, and compositor sync latency.
struct ProbeMacroWfiTest: HWTest {
    let id = "gpu.sched.probe_macro_wfi"
    let name = "Macro WFI band draw probe: compositor wait and pixel identity against CPU bands"
    let subsystem = Subsystem.metal

    static let width = DrawBandsTest.width
    static let height = DrawBandsTest.height
    static let draws = DrawBandsTest.draws
    static let budgetUs = DrawBandsTest.budgetUs
    static let kickSeconds = DrawBandsTest.kickSeconds

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        guard let production = DrawBandsTest.budget(gpu.device, Self.budgetUs * 1000) else {
            return .skip(GM20BFacade.missing("switchMetalBandBudget:", on: gpu.device))
        }
        guard GM20BFacade.supports(gpu.device, "switchMetalProbeMacroBands:") else {
            DrawBandsTest.budget(gpu.device, production)
            return .skip(GM20BFacade.missing("switchMetalProbeMacroBands:", on: gpu.device))
        }
        let setMacro = { (on: Bool) in
            _ = GM20BFacade.ask(gpu.device, "switchMetalProbeMacroBands:", with: NSNumber(value: on))
        }
        defer {
            setMacro(false)
            DrawBandsTest.budget(gpu.device, production)
        }

        let pipeline: MTLRenderPipelineState
        do {
            pipeline = try SchedProbeRun.bandsPipeline(gpu)
        } catch {
            return .skip("no blend pipeline: \(GPU.describe(error))")
        }

        let target = try gpu.texture(.bgra8Unorm, Self.width, Self.height)
        let encode = { (commands: MTLCommandBuffer) in
            DrawBandsTest.encode(commands, pipeline, target, samples: 1, resolve: nil)
        }
        var metrics = Metrics()
        var failures: [String] = []

        _ = DrawBandsTest.budget(gpu.device, 0)
        setMacro(false)
        try await gpu.run(encode)
        let wholeBytes = try await gpu.read(target, bytesPerPixel: 4)

        _ = DrawBandsTest.budget(gpu.device, Self.budgetUs * 1000)
        for (arm, macroOn) in [("_cpu", false), ("_macro", true)] {
            setMacro(macroOn)
            let before = GM20BFacade.counters(of: gpu.device)
            try await gpu.run(encode)
            let after = GM20BFacade.counters(of: gpu.device)
            let bands = (after["bands"] ?? 0) - (before["bands"] ?? 0)
            let identical = (try await gpu.read(target, bytesPerPixel: 4)) == wholeBytes
            metrics.set("bands" + arm, bands)
            metrics.set("identical" + arm, identical)
            if !identical { failures.append("macro_wfi\(arm): banded pixels differed from whole draw") }
            if bands < 2 * Self.draws {
                failures.append("macro_wfi\(arm): \(bands) bands for \(Self.draws) draws")
            }
        }

        let layer = await context.onStage { CALayer.spinner(color: .systemPurple, on: $0) }
        let connection = GPUConnection()
        if let skip = SchedProbeRun.preemptUnavailable(connection) {
            await MainActor.run { layer.removeFromSuperlayer() }
            await context.clearStage()
            metrics.fitLog(within: 720, keeping: Self.judged)
            if !failures.isEmpty { return .fail(failures.joined(separator: "; "), metrics) }
            return .skip(skip, metrics)
        }
        for (arm, macroOn) in [("_cpu", false), ("_macro", true)] {
            setMacro(macroOn)
            let result = try await SchedProbeRun.measurePreemptArm(
                gpu, connection: connection, seconds: Self.kickSeconds, arm: arm, metrics: &metrics, encode: encode
            )
            metrics.set("passes" + arm, result.count)
            if result.count > 0 {
                metrics.set("us_per_pass" + arm, result.totalMs * 1000 / Double(result.count), digits: 0)
            }
            guard let counts = result.counts else {
                failures.append("the kernel's paths line is unreadable: no preemption latencies")
                break
            }
            if (counts["preempts"] ?? 0) == 0 {
                failures.append("macro_wfi\(arm): no compositor kick met banded draw in \(Self.kickSeconds) s")
            }
        }
        await MainActor.run { layer.removeFromSuperlayer() }
        await context.clearStage()
        metrics.fitLog(within: 720, keeping: Self.judged)
        return failures.isEmpty ? .pass(metrics, proof: gpu.proof) : .fail(
            failures.joined(separator: "; "),
            metrics
        )
    }

    static let judged: Set<String> = [
        "identical_cpu", "identical_macro", "bands_cpu", "bands_macro", "preempts_cpu", "preempts_macro",
        "preempt_max_us_cpu", "preempt_max_us_macro", "preempt_mid_job_cpu", "preempt_mid_job_macro",
        "preempt_unknown_cpu", "preempt_unknown_macro", "sync_max_us_cpu", "sync_max_us_macro",
        "us_per_pass_cpu", "us_per_pass_macro",
    ]
}
