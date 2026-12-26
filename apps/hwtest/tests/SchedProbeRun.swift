import Foundation
import HWTestCommon
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import UIKit

enum SchedProbeRun {
    static let syncKeys = ["sync_subs", "behind", "behind_sync_us", "sync_max_us", "windows", "holds"]
    static let preemptKeys = [
        "preempts", "preempt_max_us", "preempt_mid_job", "preempt_job_end", "preempt_unknown", "preempt_lt250_us",
        "preempt_lt500_us", "preempt_lt1000_us", "preempt_lt2000_us", "preempt_lt4000_us", "preempt_ge4000_us",
    ]

    struct ArmResult {
        let count: Int
        let totalMs: Double
        let counts: [String: Int]?
        let sync: [String: Int]?
    }

    static func bandsPipeline(
        _ gpu: GPU, fragment: String = "bands_blend_fragment", samples: Int = 1, blend: Bool = true
    ) throws -> MTLRenderPipelineState {
        try gpu.render(vertex: "bands_vertex", fragment: fragment, format: .bgra8Unorm, samples: samples) {
            let target = $0.colorAttachments[0]!
            target.isBlendingEnabled = blend
            target.sourceRGBBlendFactor = .sourceAlpha
            target.destinationRGBBlendFactor = .oneMinusSourceAlpha
        }
    }

    static func piecesEncoder(_ gpu: GPU) throws -> (out: MTLBuffer, encode: (MTLCommandBuffer) -> Void) {
        let kernel = try gpu.compute("pieces_kernel")
        let out = try gpu.buffer(DispatchPiecesTest.threads * 16)
        let encode: (MTLCommandBuffer) -> Void = { commands in
            let encoder = commands.makeComputeCommandEncoder()!
            encoder.setComputePipelineState(kernel)
            encoder.setBuffer(out, offset: 0, index: 0)
            var steps = DispatchPiecesTest.steps
            encoder.setBytes(&steps, length: 4, index: 1)
            encoder.dispatchThreadgroups(
                MTLSize(width: DispatchPiecesTest.threads / DispatchPiecesTest.groupSize, height: 1, depth: 1),
                threadsPerThreadgroup: MTLSize(width: DispatchPiecesTest.groupSize, height: 1, depth: 1)
            )
            encoder.endEncoding()
        }
        return (out, encode)
    }

    static func teachPass(_ gpu: GPU) throws -> (MTLCommandBuffer) -> Void {
        let buffer = try gpu.buffer(4)
        return { commands in
            let blit = commands.makeBlitCommandEncoder()!
            blit.fill(buffer: buffer, range: 0 ..< 4, value: 0)
            blit.endEncoding()
        }
    }

    static func preemptUnavailable(_ connection: GPUConnection?) -> String? {
        if case .unreadable("release_kernel", ENOENT) = GPUPaths.read(connection) {
            return KernelSysctl.statsSkip("preemption counters", flag: "--//bazel:stats_gpu")
        }
        return nil
    }

    static func measurePreemptArm(
        _ gpu: GPU,
        connection: GPUConnection?,
        seconds: Double,
        arm: String,
        metrics: inout Metrics,
        encode: (MTLCommandBuffer) -> Void
    ) async throws -> ArmResult {
        _ = GPUPaths.read(connection)
        let syncBefore = connection.flatMap { LaunchHitchTest.spans($0) }
        var count = 0
        var totalMs = 0.0
        let until = CFAbsoluteTimeGetCurrent() + seconds
        while CFAbsoluteTimeGetCurrent() < until {
            let timing = try await gpu.run(encode)
            count += 1
            totalMs += timing.gpuMilliseconds
        }
        guard case .counts(let after) = GPUPaths.read(connection) else {
            return ArmResult(count: count, totalMs: totalMs, counts: nil, sync: nil)
        }
        var syncCounts: [String: Int]?
        if syncBefore != nil, let line = connection.flatMap({ LaunchHitchTest.spans($0) }) {
            let parsed = SpanReading.parse(line).counts
            syncCounts = parsed
            for key in syncKeys { metrics.set(key + arm, parsed[key] ?? 0) }
        }
        for key in preemptKeys { metrics.set(key + arm, after.counts[key] ?? 0) }
        return ArmResult(count: count, totalMs: totalMs, counts: after.counts, sync: syncCounts)
    }
}
