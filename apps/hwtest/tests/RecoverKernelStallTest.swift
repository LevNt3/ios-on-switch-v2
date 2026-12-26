import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import HWTestShared
import Metal
import QuartzCore
import UIKit

/// A kernel channel stuck again before its redone work landed, while a client's context is resident (debug kernels,
/// drivers/TegraGM20B/TegraGM20BCopyResetABI.h ArmAgain): the kernel cuts the present's copy as a context-switch timeout
/// tick on the present's channel would, then cuts its redo too, while this app keeps GR busy with long draws. The second
/// cut kills the client contexts the GPU holds, resets the copy engine and copies the frame again; the display flips it
/// and the compositor's frames keep coming. On T-v4 the second cut panicked the system. Direct scanout copies nothing,
/// so the test holds it off (GPUCopyHold); a kernel that cannot hold it skips.
struct RecoverKernelStallTest: HWTest {
    let id = "gpu.recover.kernel_second_timeout"
    let name = "The present stuck again before its redo landed: resident clients die, the frame is redone, no panic"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let armAgain: UInt32 = 3
    /// enum tgm_ctxsw's TGM_CTXSW_REDO and TGM_CTXSW_FATAL
    static let redo: Int32 = 3, fatal: Int32 = 5
    static let loadBuffers = 24, drawsPerBuffer = 3
    static let gapBoundMs = 600.0

    func run(_ context: TestContext) async throws -> Outcome {
        guard let connection = GPUConnection() else { return .fail("no TegraGM20B connection") }
        let gpu = try FacadeRun.device()
        let probeBench: BenchRunner
        do {
            probeBench = try BenchRunner.open()
        } catch {
            return .fail("the compositor probe's bench did not open: \(error)")
        }
        let bands = try gpu.render(vertex: "bands_vertex", fragment: "bands_blend_fragment", format: .bgra8Unorm)
        let target = try gpu.texture(.bgra8Unorm, 1280, 720)
        let compositor = try await RecoverCompositorProbe.stageAndWarmUp(context, device: gpu.device, bench: probeBench)
        defer { _ = PresentCopyResetTest.call(connection, PresentCopyResetTest.disarm) }

        let load = try (0 ..< Self.loadBuffers).map { _ in try Self.bands(gpu, bands, target) }
        let (kr, reply, held) = try await GPUCopyHold.during { held in
            let (kr, _) = PresentCopyResetTest.call(connection, Self.armAgain)
            var reply: [UInt8] = []
            if kr == KERN_SUCCESS { reply = await PresentCopyResetTest.settle(connection, {}) }
            return (kr, reply, held)
        }
        load.forEach { $0.waitUntilCompleted() }
        try await Task.sleep(nanoseconds: 300_000_000)
        let probeReport = await RecoverCompositorProbe.stopAndClear(compositor, context)
        if kr == GPUConnection.kIOReturnUnsupported { return .skip("a release kernel has no copy reset") }
        guard kr == KERN_SUCCESS else { return .fail("arm: \(GPUConnection.hex(kr))") }

        let state = GPUConnection.int32(reply, 0)
        let status = GPUConnection.int32(reply, 4)
        let redone = Int(GPUConnection.uint32(reply, 12))
        let killed = Int(GPUConnection.uint32(reply, 16))
        let verdict = GPUConnection.int32(reply, 20)
        var metrics = Metrics()
        metrics.set("state", Int(state))
        metrics.set("status", Int(status))
        metrics.set("redone", redone)
        metrics.set("killed", killed)
        metrics.set("second_verdict", Int(verdict))
        metrics.set("engine_status", String(format: "%08x", GPUConnection.uint32(reply, 8)))
        metrics.set("load_failed", load.filter { $0.status == .error }.count)
        probeReport.recordMetrics(&metrics, gapBoundMs: Self.gapBoundMs)
        metrics.set("copy_held", held)
        if state == PresentCopyResetTest.armed { return PresentCopyResetTest.uncut(held, metrics) }
        return .judged(
            [
                ("the copy engine was reset under the present and under its redo", state == PresentCopyResetTest.done),
                ("the second cut reset and redid the work, never the hardware-failure row", verdict == Self.redo),
                ("the frame was copied again on the GPU", redone >= 2),
                ("the display flipped it: status 0, no CPU copy", status == 0),
                probeReport.presentCheck(gapBoundMs: Self.gapBoundMs),
            ], metrics
        )
    }

    /// One command buffer of full-screen draws, each over ten milliseconds of GR's work (DrawBands.metal), committed
    static func bands(_ gpu: GPU, _ pipeline: MTLRenderPipelineState, _ target: MTLTexture) throws -> MTLCommandBuffer {
        try gpu.commit { commands in
            let encoder = commands.makeRenderCommandEncoder(descriptor: GPU.pass(target, load: .dontCare))!
            encoder.setRenderPipelineState(pipeline)
            for _ in 0 ..< drawsPerBuffer { encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3) }
            encoder.endEncoding()
        }
    }
}
