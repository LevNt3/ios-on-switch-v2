import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A fragment function's [[stencil]] output on the driver: GM20B's fragment program header has no stencil output, so
/// the program tests and writes a stand-in of the stencil inside the interlock (m2v's shader-side stencil, before this
/// m2v's alone). A 32x32 Depth32Float_Stencil8 pass cleared to stencil 16 draws red with each pixel's column x as its
/// reference under LessEqual (pass Replace, stencil failure Zero), then green with x + 256 (low 8 bits x) under Equal
/// (pass IncrementWrap): columns 0-16 end green with stencil x + 1, the rest black with stencil 0. A pass of only a
/// Depth32Float attachment draws the same function blue everywhere: nothing tests its output. PASS: no pixel or stencil
/// texel off and every command buffer on the driver.
struct ShadowStencilTest: HWTest {
    let id = "gpu.gm20b.shadow_stencil"
    let name = "A fragment function's [[stencil]] output tested in its program on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    static let size = 32, cleared: UInt8 = 16

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = Self.size
        let colour = try gpu.texture(.rgba8Unorm, n, n)
        let zeta = try gpu.texture(.depth32Float_stencil8, n, n, usage: [.renderTarget])
        let depthOnly = try gpu.texture(.depth32Float, n, n, usage: [.renderTarget])
        let state = try gpu.render(
            fragment: "shadow_stencil_fragment", format: .rgba8Unorm, depth: .depth32Float_stencil8,
            stencil: .depth32Float_stencil8
        )
        let unattached = try gpu.render(
            fragment: "shadow_stencil_fragment", format: .rgba8Unorm, depth: .depth32Float
        )
        let first = try gpu.stencilState(
            compare: .lessEqual, pass: .replace, fail: .zero, depthFail: .replace, depthCompare: .less, depthWrite: true
        )
        let second = try gpu.stencilState(
            compare: .equal, pass: .incrementWrap, fail: .keep, depthFail: .incrementWrap, depthCompare: .less,
            depthWrite: true
        )
        func quad(_ e: MTLRenderCommandEncoder, z: Float, _ rgba: SIMD4<Float>, offset: UInt32) {
            var o = offset
            e.setFragmentBytes(&o, length: 4, index: 1)
            GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: z), color: rgba)
        }
        var paths: [String] = []
        paths.append(
            try await gpu.run { commands in
                let p = GPU.pass(
                    colour, clear: GPU.black, depth: zeta, clearDepth: 1, stencil: zeta,
                    clearStencil: UInt32(Self.cleared)
                )
                let e = commands.makeRenderCommandEncoder(descriptor: p)!
                e.setRenderPipelineState(state)
                e.setDepthStencilState(first)
                quad(e, z: 0.5, [1, 0, 0, 1], offset: 0)
                e.setDepthStencilState(second)
                quad(e, z: 0.25, [0, 1, 0, 1], offset: 256)
                e.endEncoding()
            }.path
        )
        let plain = try gpu.texture(.rgba8Unorm, n, n)
        paths.append(
            try await gpu.run { commands in
                let e = commands.makeRenderCommandEncoder(
                    descriptor: GPU.pass(plain, depth: depthOnly, depthStore: .dontCare, clearDepth: 1)
                )!
                e.setRenderPipelineState(unattached)
                quad(e, z: 0.5, [0, 0, 1, 1], offset: 0)
                e.endEncoding()
            }.path
        )
        let s = try await gpu.read(zeta, bytesPerPixel: 1, options: .stencilFromDepthStencil)
        let pixels = try await gpu.read(colour, bytesPerPixel: 4)
        let blue = try await gpu.read(plain, bytesPerPixel: 4)
        var colourWrong = 0, stencilWrong = 0, unattachedWrong = 0
        for y in 0 ..< n {
            for x in 0 ..< n {
                let kept = x <= Int(Self.cleared)
                let at = 4 * (x + n * y)
                colourWrong += Array(pixels[at ..< at + 4]) == (kept ? [0, 255, 0, 255] : [0, 0, 0, 255]) ? 0 : 1
                stencilWrong += s[x + n * y] == (kept ? UInt8(x + 1) : 0) ? 0 : 1
                unattachedWrong += Array(blue[at ..< at + 4]) == [0, 0, 255, 255] ? 0 : 1
            }
        }
        var metrics = Metrics()
        metrics.set("paths", paths.joined(separator: ","))
        metrics.set("colour_wrong", colourWrong)
        metrics.set("stencil_wrong", stencilWrong)
        metrics.set("unattached_wrong", unattachedWrong)
        metrics.set("stencil_x0_x16_x17", "\(s[0])/\(s[16])/\(s[17])")
        metrics.set("colour_x16_x17", "\(pixels[4 * 16 + 1])/\(pixels[4 * 17])")
        var failures: [String] = []
        if paths.contains(where: { $0 != "gm20b" }) { failures.append("a pass went off the driver") }
        if colourWrong != 0 { failures.append("\(colourWrong) pixels wrong") }
        if stencilWrong != 0 { failures.append("\(stencilWrong) stencil texels wrong") }
        if unattachedWrong != 0 { failures.append("\(unattachedWrong) pixels wrong without a stencil") }
        return failures.isEmpty
            ? .pass(metrics, proof: gpu.proof) : .fail(failures.joined(separator: "; "), metrics, proof: gpu.proof)
    }
}
