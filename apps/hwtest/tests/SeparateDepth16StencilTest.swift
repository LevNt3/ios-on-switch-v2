import Foundation
import HWTestCore
import HWTestGPU
import HWTestKit
import Metal

/// A Depth16Unorm texture and a Stencil8 texture as one pass's attachments (pass.ds: GM20B has no 16-bit depth zeta with
/// stencil, so the driver renders a Depth32Float_Stencil8 and converts the depth in and out by draws). The first pass
/// clears depth to 0.25 (Metal's code 0x3fff), writes depth 0.5 and stencil 0x5A over the left half and stores both; the
/// second loads both, draws red at 0.2 where the stencil is 0x5A and stores them again. Every depth code read back after
/// the second pass is the one the first stored (the load and store through the float depth keep each code), the right
/// half 0x3fff, the colour red on the left alone, the stencil 0x5A on the left; both passes on the driver.
struct SeparateDepth16StencilTest: HWTest {
    let id = "gpu.gm20b.separate_depth16_stencil"
    let name = "Depth16Unorm and Stencil8 textures as one pass's attachments, on the driver"
    let subsystem = Subsystem.metal
    var timeout: TimeInterval { 60 }

    func run(_ context: TestContext) async throws -> Outcome {
        let gpu = try FacadeRun.device()
        let n = 32
        let colour = try gpu.texture(.rgba8Unorm, n, n)
        let depth = try gpu.texture(.depth16Unorm, n, n, usage: [.renderTarget])
        let stencil = try gpu.texture(.stencil8, n, n, usage: [.renderTarget])
        let state = try gpu.render(
            fragment: "solid_fragment", format: .rgba8Unorm, depth: .depth16Unorm, stencil: .stencil8
        )
        let first = try gpu.stencilState(compare: .always, pass: .replace, depthCompare: .always, depthWrite: true)
        let second = try gpu.stencilState(compare: .equal, pass: .keep, depthCompare: .less, depthWrite: false)
        func pass(_ load: Bool) -> MTLRenderPassDescriptor {
            GPU.pass(
                colour, load: load ? .load : .clear, clear: GPU.black,
                depth: depth, depthLoad: load ? .load : .clear, clearDepth: 0.25,
                stencil: stencil, stencilLoad: load ? .load : .clear
            )
        }
        let afterFirst = try gpu.buffer(n * n * 2), afterSecond = try gpu.buffer(n * n * 2)
        let stencilBytes = try gpu.buffer(n * n)
        var paths: [String] = []
        paths.append(
            try await gpu.run { commands in
                let e = commands.makeRenderCommandEncoder(descriptor: pass(false))!
                e.setRenderPipelineState(state)
                e.setDepthStencilState(first)
                e.setStencilReferenceValue(0x5A)
                GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 0, y1: 1, z: 0.5), color: [0, 0, 1, 1])
                e.endEncoding()
                let b = commands.makeBlitCommandEncoder()!
                b.copyTexture(depth, to: afterFirst, bytesPerPixel: 2)
                b.endEncoding()
            }.path
        )
        paths.append(
            try await gpu.run { commands in
                let e = commands.makeRenderCommandEncoder(descriptor: pass(true))!
                e.setRenderPipelineState(state)
                e.setDepthStencilState(second)
                e.setStencilReferenceValue(0x5A)
                GPU.draw(e, corners: GPU.quad(x0: -1, y0: -1, x1: 1, y1: 1, z: 0.2), color: [1, 0, 0, 1])
                e.endEncoding()
                let b = commands.makeBlitCommandEncoder()!
                b.copyTexture(depth, to: afterSecond, bytesPerPixel: 2)
                b.copyTexture(stencil, to: stencilBytes, bytesPerPixel: 1)
                b.endEncoding()
            }.path
        )
        let pixels = try await gpu.read(colour, bytesPerPixel: 4)
        let d1 = afterFirst.contents().bindMemory(to: UInt16.self, capacity: n * n)
        let d2 = afterSecond.contents().bindMemory(to: UInt16.self, capacity: n * n)
        let s = stencilBytes.contents().bindMemory(to: UInt8.self, capacity: n * n)
        var colourWrong = 0, changed = 0, clearWrong = 0, stencilWrong = 0
        for y in 0 ..< n {
            for x in 0 ..< n {
                let i = x + n * y, left = x < n / 2
                let want: [UInt8] = left ? [255, 0, 0, 255] : [0, 0, 0, 255]
                colourWrong += Array(pixels[4 * i ..< 4 * i + 4]) == want ? 0 : 1
                changed += d1[i] == d2[i] ? 0 : 1
                if !left { clearWrong += d2[i] == 0x3fff ? 0 : 1 }
                stencilWrong += s[i] == (left ? 0x5A : 0) ? 0 : 1
            }
        }
        var metrics = Metrics()
        metrics.set("paths", paths.joined(separator: ","))
        metrics.set("colour_wrong", colourWrong)
        metrics.set("depth_changed", changed)
        metrics.set("clear_wrong", clearWrong)
        metrics.set("stencil_wrong", stencilWrong)
        metrics.set("left_right", String(format: "%04x/%04x->%04x/%04x", d1[2], d1[n - 2], d2[2], d2[n - 2]))
        var failures: [String] = []
        if paths.contains(where: { $0 != "gm20b" }) { failures.append("a pass went off the driver") }
        if colourWrong != 0 { failures.append("\(colourWrong) colour pixels wrong") }
        if changed != 0 { failures.append("\(changed) depth codes changed by a load and store") }
        if clearWrong != 0 { failures.append("\(clearWrong) cleared codes not 0x3fff") }
        if stencilWrong != 0 { failures.append("\(stencilWrong) stencil texels wrong") }
        return failures.isEmpty ? .pass(metrics, proof: gpu.proof) : .fail(
            failures.joined(separator: "; "),
            metrics
        )
    }
}
