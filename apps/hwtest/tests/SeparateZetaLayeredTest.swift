import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A layered pass (renderTargetArrayLength 2) of a Depth32Float array beside a Stencil8 array, cleared to 0.25 and 0x33 and
/// stored: both layers of each read back hold the clears, on the driver (a layered pair was pass.ds, m2v's). The driver renders
/// layers on both builds (21H461 answers layered rendering above its A10X: NativeAnswers).
struct SeparateZetaLayeredTest: HWTest {
    let id = "gpu.gm20b.separate_zeta_layered"
    let name = "A layered pass of Depth32Float and Stencil8 arrays clears every layer, on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = 16
        let depth = try gpu.texture(.depth32Float, n, n, usage: [.renderTarget], arrayLength: 2)
        let stencil = try gpu.texture(.stencil8, n, n, usage: [.renderTarget], arrayLength: 2)
        let depthBytes = try gpu.buffer(2 * n * n * 4), stencilBytes = try gpu.buffer(2 * n * n)
        let timing = try await gpu.run(tolerateError: true) { commands in
            let p = GPU.pass(depth: depth, clearDepth: 0.25, stencil: stencil, clearStencil: 0x33, arrayLength: 2)
            p.renderTargetWidth = n
            p.renderTargetHeight = n
            commands.makeRenderCommandEncoder(descriptor: p)!.endEncoding()
            let b = commands.makeBlitCommandEncoder()!
            b.copySlices(depth, to: depthBytes, bytesPerPixel: 4, slices: 2)
            b.copySlices(stencil, to: stencilBytes, bytesPerPixel: 1, slices: 2)
            b.endEncoding()
        }
        let d = depthBytes.contents().bindMemory(to: Float.self, capacity: 2 * n * n)
        let s = stencilBytes.contents().bindMemory(to: UInt8.self, capacity: 2 * n * n)
        let depthWrong = (0 ..< (2 * n * n)).filter { d[$0] != 0.25 }.count
        let stencilWrong = (0 ..< (2 * n * n)).filter { s[$0] != 0x33 }.count
        var metrics = Metrics()
        metrics.set("path", timing.path)
        metrics.set("depth_wrong", depthWrong)
        metrics.set("stencil_wrong", stencilWrong)
        metrics.set("layer1", "\(d[n * n])/\(s[n * n])")
        var failures: [String] = []
        if timing.path != "gm20b" { failures.append("the pass went \(timing.path)") }
        if depthWrong != 0 { failures.append("\(depthWrong) depth texels not 0.25") }
        if stencilWrong != 0 { failures.append("\(stencilWrong) stencil texels not 0x33") }
        return failures.isEmpty ? .pass(metrics, proof: gpu.proof) : .fail(
            failures.joined(separator: "; "),
            metrics
        )
    }
}
