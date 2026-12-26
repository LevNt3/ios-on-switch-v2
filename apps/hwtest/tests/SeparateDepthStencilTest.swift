import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A pass whose depth and stencil attachments are two textures, a Depth32Float and a Stencil8 (boot 21 pass.ds a=252 b=253:
/// such a pass went to m2v). The first pass clears both, writes depth 0.5 and stencil 0x5A over the left half and stores
/// them; the second loads both and draws red at depth 0.25 where the stencil is 0x5A, then green at depth 0.75 where it is,
/// which the depth test keeps out. The colour is red on the left and black on the right, and each texture read back holds
/// what the first pass stored. The two passes' command buffers run on the driver.
struct SeparateDepthStencilTest: HWTest {
    let id = "gpu.gm20b.separate_depth_stencil"
    let name = "Depth32Float and Stencil8 textures as one pass's attachments, on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let size = 32

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = Self.size
        let colour = try gpu.texture(.rgba8Unorm, n, n)
        let depth = try gpu.texture(.depth32Float, n, n, usage: [.renderTarget])
        let stencil = try gpu.texture(.stencil8, n, n, usage: [.renderTarget])
        let state = try gpu.render(
            fragment: "solid_fragment", format: .rgba8Unorm, depth: .depth32Float, stencil: .stencil8
        )
        let writeBoth = try gpu.stencilState(compare: .always, pass: .replace, depthCompare: .always, depthWrite: true)
        let tested = try gpu.stencilState(compare: .equal, pass: .keep, depthCompare: .less, depthWrite: false)
        func pass(_ load: Bool) -> MTLRenderPassDescriptor {
            GPU.pass(
                colour, load: load ? .load : .clear, clear: GPU.black,
                depth: depth, depthLoad: load ? .load : .clear, clearDepth: 1,
                stencil: stencil, stencilLoad: load ? .load : .clear, clearStencil: 0
            )
        }
        var metrics = Metrics()
        var failures: [String] = []
        var paths: [String] = []
        paths.append(
            try await gpu.run { commands in
                let e = commands.makeRenderCommandEncoder(descriptor: pass(false))!
                e.setRenderPipelineState(state)
                e.setDepthStencilState(writeBoth)
                e.setStencilReferenceValue(0x5A)
                GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 0, y1: 1, z: 0.5), color: [0, 0, 1, 1])
                e.endEncoding()
            }.path
        )
        paths.append(
            try await gpu.run { commands in
                let e = commands.makeRenderCommandEncoder(descriptor: pass(true))!
                e.setRenderPipelineState(state)
                e.setDepthStencilState(tested)
                e.setStencilReferenceValue(0x5A)
                GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: 0.25), color: [1, 0, 0, 1])
                GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: 0.75), color: [0, 1, 0, 1])
                e.endEncoding()
            }.path
        )
        metrics.set("paths", paths.joined(separator: ","))
        if paths.contains(where: { $0 != "gm20b" }) { failures.append("a pass went off the driver") }
        let pixels = try await gpu.read(colour, bytesPerPixel: 4)
        var colourWrong = 0
        for y in 0 ..< n {
            for x in 0 ..< n {
                let at = 4 * (x + n * y)
                let want: [UInt8] = x < n / 2 ? [255, 0, 0, 255] : [0, 0, 0, 255]
                colourWrong += Array(pixels[at ..< at + 4]) == want ? 0 : 1
            }
        }
        metrics.set("colour_wrong", colourWrong)
        metrics.set(
            "colour_left_right",
            "\(pixels[4 * 2]).\(pixels[4 * 2 + 1])/\(pixels[4 * (n - 2)]).\(pixels[4 * (n - 2) + 1])"
        )
        if colourWrong != 0 { failures.append("\(colourWrong) colour pixels wrong") }
        let depthBytes = try gpu.buffer(n * n * 4)
        let stencilBytes = try gpu.buffer(n * n)
        let readback = try await gpu.run { commands in
            let b = commands.makeBlitCommandEncoder()!
            b.copyTexture(depth, to: depthBytes, bytesPerPixel: 4)
            b.copyTexture(stencil, to: stencilBytes, bytesPerPixel: 1)
            b.endEncoding()
        }
        metrics.set("readback_path", readback.path)
        let d = depthBytes.contents().bindMemory(to: Float.self, capacity: n * n)
        let s = stencilBytes.contents().bindMemory(to: UInt8.self, capacity: n * n)
        var depthWrong = 0
        var stencilWrong = 0
        for y in 0 ..< n {
            for x in 0 ..< n {
                let left = x < n / 2
                depthWrong += d[x + n * y] == (left ? 0.5 : 1.0) ? 0 : 1
                stencilWrong += s[x + n * y] == (left ? 0x5A : 0) ? 0 : 1
            }
        }
        metrics.set("depth_wrong", depthWrong)
        metrics.set("stencil_wrong", stencilWrong)
        metrics.set("depth_left_right", "\(d[2])/\(d[n - 2])")
        metrics.set("stencil_left_right", "\(s[2])/\(s[n - 2])")
        if depthWrong != 0 { failures.append("\(depthWrong) depth texels wrong") }
        if stencilWrong != 0 { failures.append("\(stencilWrong) stencil texels wrong") }
        return failures.isEmpty
            ? .pass(metrics, proof: gpu.proof) : .fail(failures.joined(separator: "; "), metrics, proof: gpu.proof)
    }
}
