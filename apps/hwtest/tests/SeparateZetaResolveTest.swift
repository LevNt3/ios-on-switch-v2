import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A multisampled Depth32Float texture and Stencil8 texture as one pass's attachments, resolved (pass.ds took a pair with a
/// resolve to m2v): cleared to 0.25 and 0x33, a quad at depth 0.5 replacing stencil with 0x5A over the left half, then the
/// depth resolved (sample 0) into a one-sample Depth32Float and, where the device resolves stencil (Apple5), the stencil into a
/// one-sample Stencil8. Read back: 0.5 and 0x5A on the left, 0.25 and 0x33 on the right; the pass on the driver.
struct SeparateZetaResolveTest: HWTest {
    let id = "gpu.gm20b.separate_zeta_resolve"
    let name = "A multisampled Depth32Float and Stencil8 pair resolved, on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = 16, samples = 4
        let stencilResolves = gpu.device.supportsFamily(.apple5)
        let colour = try gpu.texture(.rgba8Unorm, n, n, samples: samples)
        let depth = try gpu.texture(.depth32Float, n, n, usage: [.renderTarget], samples: samples)
        let stencil = try gpu.texture(.stencil8, n, n, usage: [.renderTarget], samples: samples)
        let depthOut = try gpu.texture(.depth32Float, n, n, usage: [.renderTarget])
        let stencilOut = try gpu.texture(.stencil8, n, n, usage: [.renderTarget])
        let state = try gpu.render(
            fragment: "solid_fragment", format: .rgba8Unorm, samples: samples, depth: .depth32Float,
            stencil: .stencil8
        )
        let write = try gpu.stencilState(compare: .always, pass: .replace, depthCompare: .always, depthWrite: true)
        let depths = try gpu.buffer(n * n * 4), stencils = try gpu.buffer(n * n)
        let path = try await gpu.run { commands in
            let p = GPU.pass(
                colour, store: .dontCare, depth: depth, depthStore: .multisampleResolve, clearDepth: 0.25,
                stencil: stencil, stencilStore: stencilResolves ? .multisampleResolve : .dontCare, clearStencil: 0x33
            )
            p.depthAttachment.resolveTexture = depthOut
            p.depthAttachment.depthResolveFilter = .sample0
            if stencilResolves { p.stencilAttachment.resolveTexture = stencilOut }
            let e = commands.makeRenderCommandEncoder(descriptor: p)!
            e.setRenderPipelineState(state)
            e.setDepthStencilState(write)
            e.setStencilReferenceValue(0x5A)
            GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 0, y1: 1, z: 0.5), color: [1, 0, 0, 1])
            e.endEncoding()
            let b = commands.makeBlitCommandEncoder()!
            b.copyTexture(depthOut, to: depths, bytesPerPixel: 4)
            if stencilResolves { b.copyTexture(stencilOut, to: stencils, bytesPerPixel: 1) }
            b.endEncoding()
        }.path
        let z = depths.contents().bindMemory(to: Float.self, capacity: n * n)
        let s = stencils.contents().bindMemory(to: UInt8.self, capacity: n * n)
        var depthWrong = 0, stencilWrong = 0
        for y in 0 ..< n {
            for x in 0 ..< n {
                let left = x < n / 2
                depthWrong += z[y * n + x] == (left ? 0.5 : 0.25) ? 0 : 1
                if stencilResolves { stencilWrong += s[y * n + x] == (left ? 0x5A : 0x33) ? 0 : 1 }
            }
        }
        var metrics = Metrics()
        metrics.set("path", path)
        metrics.set("depth_wrong", depthWrong)
        metrics.set("stencil_wrong", stencilResolves ? "\(stencilWrong)" : "no stencil resolve (Apple5)")
        metrics.set("left_right", String(format: "%.3f/%.3f %02x/%02x", z[2], z[n - 2], s[2], s[n - 2]))
        var failures: [String] = []
        if path != "gm20b" { failures.append("the pass went off the driver (\(path))") }
        if depthWrong != 0 { failures.append("\(depthWrong) resolved depths wrong") }
        if stencilWrong != 0 { failures.append("\(stencilWrong) resolved stencils wrong") }
        return failures.isEmpty ? .pass(metrics, proof: gpu.proof) : .fail(
            failures.joined(separator: "; "),
            metrics
        )
    }
}
