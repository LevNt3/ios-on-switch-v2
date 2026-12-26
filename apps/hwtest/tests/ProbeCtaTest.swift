import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import UIKit

/// Hardware probe of GM20B compute CTA preemption (ctxsw main image option 0x60,
/// TegraGM20BGrPreemptABI.h). Runs a whole long compute dispatch (band budget 0 so CPU grid
/// piecing is off) back to back under a spinning layer, first with WFI (0) and then with CTA (1),
/// reporting `preempt_max_us`, compositor sync latency, option 0x60 readback, and output identity.
struct ProbeCtaTest: HWTest {
    let id = "gpu.sched.probe_cta"
    let name = "Compute CTA preemption probe: compositor wait with and without ctxsw option 0x60"
    let subsystem = Subsystem.metal

    static let kickSeconds = DrawBandsTest.kickSeconds

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        guard let production = DrawBandsTest.budget(gpu.device, 0) else {
            return .skip(GM20BFacade.missing("switchMetalBandBudget:", on: gpu.device))
        }
        guard GM20BFacade.supports(gpu.device, "switchMetalProbeComputeCta:") else {
            DrawBandsTest.budget(gpu.device, production)
            return .skip(GM20BFacade.missing("switchMetalProbeComputeCta:", on: gpu.device))
        }
        defer {
            _ = GM20BFacade.ask(gpu.device, "switchMetalProbeComputeCta:", with: NSNumber(value: false))
            DrawBandsTest.budget(gpu.device, production)
        }
        let (out, encode) = try SchedProbeRun.piecesEncoder(gpu)
        try await gpu.run(encode)
        let reference = Data(bytes: out.contents(), count: out.length)

        let layer = await context.onStage { CALayer.spinner(color: .systemOrange, on: $0) }
        var metrics = Metrics()
        var failures: [String] = []
        let connection = GPUConnection()
        if let skip = SchedProbeRun.preemptUnavailable(connection) {
            await MainActor.run { layer.removeFromSuperlayer() }
            await context.clearStage()
            return .skip(skip, metrics)
        }
        for (arm, cta) in [("_wfi", false), ("_cta", true)] {
            let reply = GM20BFacade.ask(gpu.device, "switchMetalProbeComputeCta:", with: NSNumber(value: cta))
                as? String ?? "missing"
            let parsed = SpanReading.parse(reply)
            let want = cta ? 1 : 0
            if let old = parsed.counts["old"] { metrics.set("cta_old" + arm, old) }
            if let readback = parsed.counts["readback"] {
                metrics.set("cta_readback" + arm, readback)
                if readback != want {
                    failures.append("cta\(arm): option 0x60 read back \(readback), expected \(want)")
                }
            } else {
                failures.append("cta\(arm): switchMetalProbeComputeCta failed (\(reply))")
            }
            memset(out.contents(), 0, out.length)
            let result = try await SchedProbeRun.measurePreemptArm(
                gpu, connection: connection, seconds: Self.kickSeconds, arm: arm, metrics: &metrics, encode: encode
            )
            metrics.set("dispatches" + arm, result.count)
            if result.count > 0 {
                metrics.set("us_per_dispatch" + arm, result.totalMs * 1000 / Double(result.count), digits: 0)
            }
            let identical = Data(bytes: out.contents(), count: out.length) == reference
            metrics.set("identical" + arm, identical)
            if !identical { failures.append("cta\(arm): compute output differed from reference") }
            guard let counts = result.counts else {
                failures.append("the kernel's paths line is unreadable: no preemption latencies")
                break
            }
            if (counts["preempts"] ?? 0) == 0 {
                failures.append("cta\(arm): no compositor kick met the compute dispatch in \(Self.kickSeconds) s")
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
        "cta_readback_wfi", "cta_readback_cta", "identical_wfi", "identical_cta", "preempts_wfi", "preempts_cta",
        "preempt_max_us_wfi", "preempt_max_us_cta", "sync_max_us_wfi", "sync_max_us_cta", "us_per_dispatch_wfi",
        "us_per_dispatch_cta",
    ]
}
