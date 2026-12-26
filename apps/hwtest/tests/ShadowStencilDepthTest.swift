import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A fragment function's [[stencil]] output whose stencil write follows the depth test (a depth compare other than Always,
/// a depth-failure operation other than the pass one): the hardware tests depth after the program, so the driver draws
/// the state's variant whose program runs both tests on stand-ins (m2v refused these draws). A 32x32
/// Depth32Float_Stencil8 pass cleared to depth 1 and stencil 16 writes depth 0.5 over the left half, then draws green at
/// depth 0.75 under Less with each column x as reference, stencil Always, IncrementClamp on depth failure and Replace on
/// pass: the left half keeps its colour with stencil 17, the right is green with stencil x. PASS: no pixel or texel off
/// and every command buffer on the driver.
struct ShadowStencilDepthTest: HWTest {
    let id = "gpu.gm20b.shadow_stencil_depth"
    let name =
        "A [[stencil]] output whose stencil write follows the depth test, both tests in its program on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 90 }

    static let size = 32

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = Self.size
        let colour = try gpu.texture(.rgba8Unorm, n, n)
        let zeta = try gpu.texture(.depth32Float_stencil8, n, n, usage: [.renderTarget])
        let solid = try gpu.render(
            fragment: "solid_fragment", format: .rgba8Unorm, depth: .depth32Float_stencil8,
            stencil: .depth32Float_stencil8
        )
        let shadow = try gpu.render(
            fragment: "shadow_stencil_fragment", format: .rgba8Unorm, depth: .depth32Float_stencil8,
            stencil: .depth32Float_stencil8
        )
        let first = try gpu.depthStencil(.always, write: true)
        let second = try gpu.stencilState(
            compare: .always, pass: .replace, depthFail: .incrementClamp, depthCompare: .less, depthWrite: true
        )
        func quad(_ e: MTLRenderCommandEncoder, x1: Float, z: Float, _ rgba: SIMD4<Float>) {
            var offset: UInt32 = 0
            e.setFragmentBytes(&offset, length: 4, index: 1)
            GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: x1, y1: 1, z: z), color: rgba)
        }
        let path = try await gpu.run { commands in
            let e = commands.makeRenderCommandEncoder(descriptor: GPU.pass(
                colour, clear: GPU.black, depth: zeta, clearDepth: 1, stencil: zeta, clearStencil: 16
            ))!
            e.setRenderPipelineState(solid)
            e.setDepthStencilState(first)
            quad(e, x1: 0, z: 0.5, [0, 0, 1, 1])
            e.setRenderPipelineState(shadow)
            e.setDepthStencilState(second)
            quad(e, x1: 1, z: 0.75, [0, 1, 0, 1])
            e.endEncoding()
        }.path
        let s = try await gpu.read(zeta, bytesPerPixel: 1, options: .stencilFromDepthStencil)
        let pixels = try await gpu.read(colour, bytesPerPixel: 4)
        var colourWrong = 0, stencilWrong = 0
        for y in 0 ..< n {
            for x in 0 ..< n {
                let left = x < n / 2
                let at = 4 * (x + n * y)
                colourWrong += Array(pixels[at ..< at + 4]) == (left ? [0, 0, 255, 255] : [0, 255, 0, 255]) ? 0 : 1
                stencilWrong += s[x + n * y] == (left ? 17 : UInt8(x)) ? 0 : 1
            }
        }
        var metrics = Metrics()
        metrics.set("path", path)
        metrics.set("colour_wrong", colourWrong)
        metrics.set("stencil_wrong", stencilWrong)
        metrics.set("stencil_x2_x20", "\(s[2])/\(s[20])")
        var failures: [String] = []
        if path != "gm20b" { failures.append("the pass went off the driver (\(path))") }
        if colourWrong != 0 { failures.append("\(colourWrong) pixels wrong") }
        if stencilWrong != 0 { failures.append("\(stencilWrong) stencil texels wrong") }
        return failures.isEmpty
            ? .pass(metrics, proof: gpu.proof) : .fail(failures.joined(separator: "; "), metrics, proof: gpu.proof)
    }
}
